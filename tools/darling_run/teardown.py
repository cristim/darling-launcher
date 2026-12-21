"""Find and stop what runs on one dprefix, and nothing else."""
import os
import signal
import subprocess
import time
from dataclasses import dataclass

DARLING_PROGRAMS = ("darling", "darlingserver", "mldr", "mldr32")
SHUTDOWN_TIMEOUT = 90.0


@dataclass(frozen=True)
class Proc:
    pid: int
    start: int
    program: str
    argv: tuple


def _read(pid, name):
    try:
        with open(f"/proc/{pid}/{name}", "rb") as f:
            return f.read(1 << 20)
    except OSError:
        return b""


def _link(pid, name):
    try:
        return os.readlink(f"/proc/{pid}/{name}").removesuffix(" (deleted)")
    except OSError:
        return ""


def _stat(pid):
    """The stat fields after the command name; None once the process is gone or a zombie."""
    fields = _read(pid, "stat").rpartition(b")")[2].split()
    return None if len(fields) < 20 or fields[0] in (b"Z", b"X") else fields


def _start_time(pid):
    fields = _stat(pid)
    return fields and int(fields[19])


def parent_of(pid):
    """None once the process is gone or a zombie."""
    fields = _stat(pid)
    return fields and int(fields[1])


def _argv(pid):
    return tuple(os.fsdecode(a) for a in _read(pid, "cmdline").split(b"\0")[:-1])


def _program(pid, argv, programs):
    names = {os.path.basename(_link(pid, "exe")), os.path.basename(argv[0])}
    return next((p for p in programs if p in names), None)


def _env_prefix(pid):
    """DPREFIX, or None when unset or unreadable."""
    try:
        with open(f"/proc/{pid}/environ", "rb") as f:
            entries = f.read(1 << 20).split(b"\0")
    except OSError:
        return None
    value = next((e[8:] for e in entries if e.startswith(b"DPREFIX=/")), None)
    return os.path.realpath(os.fsdecode(value)) if value else None


def _server_prefix(pid, argv):
    if len(argv) > 1 and argv[1].startswith("/"):
        return os.path.realpath(argv[1])
    return _env_prefix(pid)


def _owner(pid):
    """The prefix of the darlingserver above pid, else an orphan's own DPREFIX; None when that cannot be told."""
    chain, current = [], pid
    while current != 1:
        parent = parent_of(current)
        # An ancestor that left takes with it what we could have known.
        if not parent or current in chain:
            return None
        argv = _argv(current)
        if argv and _program(current, argv, ("darlingserver",)):
            prefix = _server_prefix(current, argv)
            break
        chain.append(current)
        current = parent
    else:
        prefix = _env_prefix(pid)
    # A link that changed while climbing: the child was adopted by someone else.
    if any(parent_of(child) != parent for child, parent in zip(chain, chain[1:] + [current])):
        return None
    return prefix


def _paths(pid):
    """cwd, executable and mapped files."""
    paths = [_link(pid, "cwd"), _link(pid, "exe")]
    for line in _read(pid, "maps").splitlines():
        fields = line.split(None, 5)
        if len(fields) == 6:
            paths.append(os.fsdecode(fields[5]))
    return paths


def _below(path, directory):
    return path.startswith(directory + "/")


def _ancestors():
    pid, found = os.getpid(), set()
    while pid and pid > 1 and pid not in found:
        found.add(pid)
        pid = parent_of(pid)
    return found


def _scan(programs):
    skip = _ancestors()
    for entry in os.listdir("/proc"):
        if not entry.isdigit() or int(entry) in skip:
            continue
        pid = int(entry)
        start = _start_time(pid)
        argv = _argv(pid)
        if start is None or not argv:
            continue
        program = _program(pid, argv, programs)
        if program:
            yield Proc(pid, start, program, argv)


def find_servers(dprefix):
    """darlingservers on this dprefix or on a prefix inside it; non-empty before a run means: refuse it."""
    dprefix = os.path.realpath(dprefix)
    found = []
    for proc in _scan(("darlingserver",)):
        prefix = _server_prefix(proc.pid, proc.argv)
        if prefix and (prefix == dprefix or _below(prefix, dprefix)):
            found.append(proc)
    return found


def find_processes(dprefix, ours=frozenset()):
    """(owned, unclear) Darling programs. Owned: by its darlingserver ancestor, by an orphan's DPREFIX, or listed in
    ours as (pid, start) proven earlier. A working directory or mapping inside dprefix proves nothing: such a process,
    or one that lost an ancestor, is unclear; it is reported and never signalled. A user's shell is never either."""
    dprefix = os.path.realpath(dprefix)
    owned, unclear = [], []
    for proc in _scan(DARLING_PROGRAMS):
        prefix = _owner(proc.pid)
        if prefix == dprefix or (prefix is None and (proc.pid, proc.start) in ours):
            owned.append(proc)
        elif prefix is None and (_env_prefix(proc.pid) == dprefix
                                 or any(p == dprefix or _below(p, dprefix) for p in _paths(proc.pid))):
            unclear.append(proc)
    return owned, unclear


def _signal(proc, sig):
    try:
        fd = os.pidfd_open(proc.pid)
    except ProcessLookupError:
        return
    try:
        # The pidfd pins the process; the start time proves it is still the one we listed.
        if _start_time(proc.pid) == proc.start:
            signal.pidfd_send_signal(fd, sig)
    except (ProcessLookupError, PermissionError):
        pass
    finally:
        os.close(fd)


def stop_processes(procs, grace=5.0):
    """TERM, then KILL. Returns those still alive."""
    alive = list(procs)
    for sig in (signal.SIGTERM, signal.SIGKILL):
        for proc in alive:
            _signal(proc, sig)
        deadline = time.monotonic() + grace
        while alive and time.monotonic() < deadline:
            alive = [p for p in alive if _start_time(p.pid) == p.start]
            time.sleep(0.05)
        if not alive:
            break
    return alive


def shutdown(darling, env, timeout=SHUTDOWN_TIMEOUT):
    """(rc, output) of `darling shutdown`; rc is None on timeout. env carries DPREFIX."""
    try:
        done = subprocess.run([darling, "shutdown"], env=env, stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None, "timed out"
    return done.returncode, done.stdout[-4096:].decode("utf-8", "replace")


def teardown(darling, env, grace=5.0):
    """Only for a dprefix this run started: shut it down, then stop what is left."""
    # Proven while the server still runs: once it is gone its descendants are orphans with no history.
    ours = {(p.pid, p.start) for p in find_processes(env["DPREFIX"])[0]}
    rc, output = shutdown(darling, env)
    leftovers, unclear = find_processes(env["DPREFIX"], ours)
    survivors = stop_processes(leftovers, grace)
    return {"shutdown_rc": rc, "shutdown_output": output,
            "leftovers": [p.pid for p in leftovers], "survivors": [p.pid for p in survivors],
            "unclear": [p.pid for p in unclear]}
