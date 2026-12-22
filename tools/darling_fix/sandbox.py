# SPDX-License-Identifier: GPL-3.0-or-later
"""The sandbox for steps that handle agent-edited input: a bubblewrap prefix, and a probe that any prefix
has to pass from the inside. Its base matches the agent sandbox (src/agentrun.cpp): empty root,
--unshare-all, --die-with-parent, --new-session, read-only /usr. It differs in that a build gets no /etc,
home, credentials or network proxy."""
import json
import os
import re
import time

from . import FixError, run

_SYSTEM = ("/usr", "/bin", "/sbin", "/lib", "/lib64")

# argv[1] is JSON {work, roots, sockets}; prints what the inside can see and write
_REPORT = r"""import json, os, re, stat, sys, uuid
want = json.loads(sys.argv[1])
roots = want["roots"]
above = {"/"}
for path in roots:
    while path != "/":
        path = os.path.dirname(path)
        above.add(path)
mounts = []
with open("/proc/self/mountinfo") as table:
    for line in table:
        fields = line.split()
        point = re.sub(r"\\([0-7]{3})", lambda m: chr(int(m.group(1), 8)), fields[4])
        device = os.path.exists(point) and stat.S_ISCHR(os.stat(point).st_mode)
        mounts.append([point, "rw" in fields[5].split(","), fields[fields.index("-") + 1], device])
stray, pending = [], ["/"]
while pending and len(stray) < 5:
    directory = pending.pop()
    for name in sorted(os.listdir(directory)):
        path = os.path.join(directory, name)
        if path in roots:
            continue
        if path in above:
            pending.append(path)
        elif not (os.path.islink(path) and os.readlink(path).lstrip("/").startswith("usr/")):
            stray.append(path)
writable = []
for directory in [*above, *roots]:
    if directory != want["work"] and directory not in ("/proc", "/dev") and os.path.isdir(directory):
        probe = os.path.join(directory, ".probe-" + uuid.uuid4().hex)
        try:
            os.close(os.open(probe, os.O_WRONLY | os.O_CREAT | os.O_EXCL))
            os.unlink(probe)
            writable.append(directory)
        except OSError:
            pass
print(json.dumps({"pid": os.readlink("/proc/self/ns/pid"), "net": os.readlink("/proc/self/ns/net"),
                  "mounts": mounts, "stray": stray, "writable": writable,
                  "work": os.access(want["work"], os.W_OK),
                  "sockets": [s for s in want["sockets"] if os.path.exists(s)]}))
"""

# starts a child in a session of its own that keeps writing to argv[1], then never ends
_LINGER = """import subprocess, sys, time
beat = "import sys, time\\nfor _ in range(200):\\n open(sys.argv[1], 'a').write('.'); time.sleep(0.05)"
subprocess.Popen([sys.executable, "-I", "-c", beat, sys.argv[1]], start_new_session=True,
                 stdin=-3, stdout=-3, stderr=-3)
time.sleep(600)
"""


def bubblewrap(read_only, work):
    """The standard prefix: only /usr, the given inputs and the one writable directory exist inside."""
    argv = ["bwrap", "--unshare-all", "--die-with-parent", "--new-session", "--ro-bind", "/usr", "/usr"]
    for path in _SYSTEM[1:]:
        if os.path.islink(path):
            argv += ["--symlink", os.readlink(path), path]
        elif os.path.isdir(path):
            argv += ["--ro-bind", path, path]
    argv += ["--proc", "/proc", "--dev", "/dev"]
    for path in read_only:
        argv += ["--ro-bind", path, path]
    return argv + ["--bind", work, work, "--remount-ro", "/dev", "--remount-ro", "/"]


def judge(report, read_only, work, host):
    """Raises unless the report shows that only the bound paths exist and only work is writable."""
    def refuse(why):
        raise FixError(f"refused the sandbox: {why}")

    for kind, key in (("PID", "pid"), ("network", "net")):
        if report[key] == host[key]:
            refuse(f"it has no {kind} namespace of its own")
    expected = {"/", "/proc", "/dev", work, *_SYSTEM, *read_only}
    for point, writable, filesystem, device in report["mounts"]:
        kernel = filesystem == "proc" and (point == "/proc" or point.startswith("/proc/"))
        node = point.startswith("/dev/") and (device or filesystem == "devpts")
        # the host's own mounts inside /usr come along with it, read-only
        system = point in host["mounts"] and point.startswith(tuple(s + "/" for s in _SYSTEM))
        if point not in expected and not (kernel or node or system):
            refuse(f"something else is mounted at {point}")
        if writable and point != work and not (kernel or device or filesystem == "devpts"):
            refuse(f"{point} is mounted writable")
    if not report["work"]:
        refuse(f"it cannot write {work}")
    for key, why in (("writable", "it can write"), ("stray", "it shows more than the bound paths:"),
                     ("sockets", "host sockets are reachable:")):
        if report[key]:
            refuse(f"{why} {', '.join(report[key][:5])}")


def _mount_points():
    with open("/proc/self/mountinfo") as table:
        return {re.sub(r"\\([0-7]{3})", lambda m: chr(int(m.group(1), 8)), line.split()[4]) for line in table}


def _host_sockets():
    with open("/proc/net/unix", errors="surrogateescape") as table:
        found = {m.group(1) for m in map(re.compile(r"(?:\S+\s+){7}(/.*)").match, table.read().splitlines()) if m}
    return sorted(s for s in found if os.path.exists(s))[:500]


def check(sandbox, work, read_only, scratch, timeout=60, linger=3):
    """Probes a sandbox prefix before any agent-edited input is used: what it shows and lets one write, and
    that a child in a session of its own is gone once the step is killed."""
    host = {key: os.readlink(f"/proc/self/ns/{key}") for key in ("pid", "net")}
    host["mounts"] = _mount_points()
    roots = ["/proc", "/dev", work, *read_only, *(p for p in _SYSTEM if os.path.isdir(p) and not os.path.islink(p))]
    want = json.dumps({"work": work, "roots": roots, "sockets": _host_sockets()})
    output = run.run(["/usr/bin/python3", "-I", "-c", _REPORT, want], work, scratch, sandbox, timeout)
    try:
        report = json.loads(output)
        judge(report, read_only, work, host)
    except (ValueError, KeyError, TypeError):
        raise FixError("refused the sandbox: the probe gave no usable answer")

    beat = os.path.join(scratch, "linger")
    try:
        run.run(["/usr/bin/python3", "-I", "-c", _LINGER, beat], work, scratch, sandbox, linger)
    except FixError as error:
        if "time limit" not in str(error):
            raise
    try:
        time.sleep(0.3)
        before = os.path.getsize(beat)
        time.sleep(0.5)
        if os.path.getsize(beat) != before:
            raise FixError("refused the sandbox: a process it started outlives the step")
    except OSError:
        raise FixError("refused the sandbox: the probe's child did not start")
