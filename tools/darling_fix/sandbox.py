# SPDX-License-Identifier: GPL-3.0-or-later
"""The sandbox for steps that handle agent-edited input: a bubblewrap prefix, and a probe that any prefix
has to pass from the inside. Its base matches the agent sandbox (src/agentrun.cpp): empty root,
--unshare-all, --die-with-parent, --new-session, read-only /usr. It differs in that a build gets no /etc,
home, credentials or network proxy."""
import hashlib
import json
import os
import re
import stat
import time

from . import FixError, run

_SYSTEM = ("/usr", "/bin", "/sbin", "/lib", "/lib64")

# argv[1] is JSON {work, roots, sockets, overlays}; prints what the inside can see and write
_REPORT = r"""import hashlib, json, os, re, stat, sys, uuid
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
                  "sockets": [s for s in want["sockets"] if os.path.exists(s)],
                  "overlays": {p: hashlib.sha256(open(p, "rb").read()).hexdigest() for p in want["overlays"]}}))
"""

# starts a child in a session of its own that keeps writing to argv[1], then never ends
_LINGER = """import subprocess, sys, time
beat = "import sys, time\\nfor _ in range(200):\\n open(sys.argv[1], 'a').write('.'); time.sleep(0.05)"
subprocess.Popen([sys.executable, "-I", "-c", beat, sys.argv[1]], start_new_session=True,
                 stdin=-3, stdout=-3, stderr=-3)
time.sleep(600)
"""


def _regular(path):
    try:
        return stat.S_ISREG(os.lstat(path).st_mode)
    except (OSError, ValueError):
        return False


def overlaid(read_only, work, overlays):
    """{file of a read-only input: host file to show in its place}, refused unless both are regular files,
    not links, the covered one exists inside an input, and no step can write either."""
    found = {}
    for target, host in (overlays or {}).items():
        if not (_regular(target) and os.path.realpath(target) == target and not target.startswith(work + os.sep)
                and any(target.startswith(root + os.sep) for root in read_only)):
            raise FixError(f"refused: {target} is not an existing regular file in the source tree "
                           "(added, deleted and renamed files and links cannot be built)")
        real = os.path.realpath(host)
        if not _regular(host) or real.startswith(work + os.sep):
            raise FixError(f"refused the overlay {host}: it is not a regular file outside the writable directory")
        found[target] = real
    return found


def bubblewrap(read_only, work, overlays=None):
    """The standard prefix: only /usr, the given inputs and the one writable directory exist inside. An
    overlay is bound read-only over one file of an input."""
    argv = ["bwrap", "--unshare-all", "--die-with-parent", "--new-session", "--ro-bind", "/usr", "/usr"]
    for path in _SYSTEM[1:]:
        if os.path.islink(path):
            argv += ["--symlink", os.readlink(path), path]
        elif os.path.isdir(path):
            argv += ["--ro-bind", path, path]
    argv += ["--proc", "/proc", "--dev", "/dev"]
    for path in read_only:
        argv += ["--ro-bind", path, path]
    for target, host in overlaid(read_only, work, overlays).items():
        argv += ["--ro-bind", host, target]
    return argv + ["--bind", work, work, "--remount-ro", "/dev", "--remount-ro", "/"]


def _digest(path):
    with open(path, "rb") as stream:
        return hashlib.sha256(stream.read()).hexdigest()


def judge(report, read_only, work, host, overlays=None):
    """Raises unless the report shows that only the bound paths exist, only work is writable and every
    overlay is in place."""
    def refuse(why):
        raise FixError(f"refused the sandbox: {why}")

    for kind, key in (("PID", "pid"), ("network", "net")):
        if report[key] == host[key]:
            refuse(f"it has no {kind} namespace of its own")
    overlays = overlays or {}
    expected = {"/", "/proc", "/dev", work, *_SYSTEM, *read_only, *overlays}
    for point, writable, filesystem, device in report["mounts"]:
        kernel = filesystem == "proc" and (point == "/proc" or point.startswith("/proc/"))
        node = point.startswith("/dev/") and (device or filesystem == "devpts")
        # the host's own mounts inside /usr come along with it, read-only
        system = point in host["mounts"] and point.startswith(tuple(s + "/" for s in _SYSTEM))
        if point not in expected and not (kernel or node or system):
            refuse(f"something else is mounted at {point}")
        if writable and point != work and not (kernel or device or filesystem == "devpts"):
            refuse(f"{point} is mounted writable")
    points = {point for point, *_ in report["mounts"]}
    for target, file in overlays.items():
        # without this a prefix that ignores an overlay would build the unpatched file
        if target not in points or report["overlays"][target] != _digest(file):
            refuse(f"{target} does not show its overlay")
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


def check(sandbox, work, read_only, scratch, timeout=60, linger=3, overlays=None):
    """Probes a sandbox prefix before any agent-edited input is used: what it shows and lets one write, and
    that a child in a session of its own is gone once the step is killed."""
    host = {key: os.readlink(f"/proc/self/ns/{key}") for key in ("pid", "net")}
    host["mounts"] = _mount_points()
    roots = ["/proc", "/dev", work, *read_only, *(p for p in _SYSTEM if os.path.isdir(p) and not os.path.islink(p))]
    overlays = overlaid(read_only, work, overlays)
    want = json.dumps({"work": work, "roots": roots, "sockets": _host_sockets(), "overlays": list(overlays)})
    output = run.run(["/usr/bin/python3", "-I", "-c", _REPORT, want], work, scratch, sandbox, timeout)
    try:
        report = json.loads(output)
        judge(report, read_only, work, host, overlays)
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
