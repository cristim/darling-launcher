# SPDX-License-Identifier: GPL-3.0-or-later
"""Keeps the script tests from starting a real pkexec, sudo, mount, umount, losetup or cryptsetup. Importing it
installs the guard over subprocess, os.system, os.execv/execve and os.posix_spawn*, and leaves only fakes on PATH.

Checked: the program itself, and every word of the arguments of a shell, env or `python -c`.
Not covered: what a script file run by a test does; a program name assembled at run time; a bare name after
`env -i` or a reassigned PATH; a tool started through a wrapper such as
timeout, setsid or nohup; a copy or link of a tool under another name; direct exec calls from C code."""
import atexit
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

FORBIDDEN = {"pkexec", "sudo", "mount", "umount", "losetup", "cryptsetup"}
INTERPRETERS = {"sh", "bash", "dash", "zsh", "env"}
WORD = re.compile(r"[^\s;|&()<>'\"`$=\[\],]+")
TEMPORARY = os.path.realpath(tempfile.gettempdir())
FAKES = tempfile.mkdtemp(prefix="fake-tools-")
atexit.register(shutil.rmtree, FAKES)
for name in FORBIDDEN:
    Path(FAKES, name).write_text("#!/bin/sh\nexit 97\n")
    os.chmod(Path(FAKES, name), 0o755)
os.environ["PATH"] = FAKES


def check(program, path=None):
    program = os.fsdecode(program)
    if os.path.basename(program) not in FORBIDDEN:
        return
    found = program if os.sep in program else shutil.which(program, path=path or os.environ.get("PATH", FAKES)) or program
    if os.path.commonpath([os.path.abspath(found), TEMPORARY]) != TEMPORARY:
        raise AssertionError(f"a test tried to run the real {program}")


def check_command(words, path=None):
    words = [os.fsdecode(word) for word in words]
    check(words[0], path)
    name = os.path.basename(words[0])
    if name in INTERPRETERS or (name.startswith("python") and "-c" in words):
        for argument in words[1:]:
            for word in WORD.findall(argument):
                check(word, path)


real_popen = subprocess.Popen.__init__


def guarded_popen(self, args, *rest, **options):
    words = [args] if isinstance(args, (str, bytes, os.PathLike)) else list(args)
    environment = dict(os.environ if options.get("env") is None else options["env"])
    if options.get("shell"):
        words = ["/bin/sh", "-c", *words]
    check_command(words, environment.get("PATH"))
    if options.get("executable") is not None:
        check(options["executable"])
    # Children see only the fake tools, unless a test planted its own directory in front.
    planted = [p for p in environment.get("PATH", "").split(os.pathsep) if p.startswith(TEMPORARY + os.sep)]
    options["env"] = dict(environment, PATH=os.pathsep.join(planted or [FAKES]))
    real_popen(self, args, *rest, **options)


subprocess.Popen.__init__ = guarded_popen


def guard(name):
    real = getattr(os, name)

    def guarded(program, argv, *rest, **options):
        check_command([program, *argv[1:]])
        return real(program, argv, *rest, **options)

    setattr(os, name, guarded)


# os.execl* and os.execvp* end in these; os.spawn* forks and then calls them.
for name in ("execv", "execve", "posix_spawn", "posix_spawnp"):
    guard(name)

real_system = os.system


def guarded_system(command):
    check_command(["/bin/sh", "-c", command])
    return real_system(command)


os.system = guarded_system
