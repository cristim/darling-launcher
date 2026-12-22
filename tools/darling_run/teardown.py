"""Find and stop what this run started on its dprefix, and nothing else. Whose run a process belongs to is told by
ancestry alone: the job is a subreaper, so what it started stays below it, orphaned or not. A prefix, DPREFIX or
working directory says which slot, never whose run."""
import ctypes
import os
import signal
import subprocess
import time
from dataclasses import dataclass

DARLING_PROGRAMS = ("darling", "darlingserver", "mldr", "mldr32")
SHUTDOWN_TIMEOUT = 90.0
PR_SET_CHILD_SUBREAPER = 36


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


def container_mode(pid):
    """"root", "rootless" or "nonroot" of the running darlingserver pid, from /proc alone; None when it cannot be told.
    A setuid root server drops to the user's ids and stays in the user namespace, so only its mount namespace tells it
    from a non-root one (`darling status` answers unknown there)."""
    uids = next((line.split() for line in _read(pid, "status").splitlines() if line.startswith(b"Uid:")), ())
    if len(uids) > 2 and uids[2] == b"0":
        return "root"
    mapped = _read(pid, "uid_map").split()
    if mapped == [b"0", str(os.getuid()).encode(), b"1"]:
        return "rootless"
    if not mapped or mapped != _read("self", "uid_map").split():
        return None
    theirs, own = _link(pid, "ns/mnt"), _link("self", "ns/mnt")
    if not theirs or not own:
        return None
    return "nonroot" if theirs == own else "root"


def adopt_orphans():
    """Before the first start: what outlives its parent (the darlingserver does) is re-parented here, not to init."""
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0):
        raise OSError(ctypes.get_errno(), "cannot become a child subreaper")


def reap_orphans():
    """Zombies of adopted processes. Only between sessions, when no Popen child is left to wait for."""
    for pid in filter(str.isdigit, os.listdir("/proc")):
        fields = _read(pid, "stat").rpartition(b")")[2].split()
        if len(fields) > 1 and fields[0] == b"Z" and int(fields[1]) == os.getpid():
            try:
                os.waitpid(int(pid), os.WNOHANG)
            except ChildProcessError:
                pass


def descends(pid, root):
    """True when pid is below root."""
    chain = [pid]
    while True:
        parent = parent_of(chain[-1])
        if parent == root:
            break
        if not parent or parent <= 1 or parent in chain:
            return False
        chain.append(parent)
    # Read again: a link that changed may have led through a reused pid.
    return all(parent_of(child) == parent for child, parent in zip(chain, chain[1:] + [root]))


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


def find_processes(dprefix, root):
    """(owned, unclear) Darling programs. Owned: below root. Unclear: not below it although its DPREFIX, server argument,
    working directory or a mapping points into dprefix; reported, never signalled. A user's shell is never either."""
    dprefix = os.path.realpath(dprefix)
    owned, unclear = [], []
    for proc in _scan(DARLING_PROGRAMS):
        if descends(proc.pid, root):
            owned.append(proc)
        elif (_env_prefix(proc.pid) == dprefix
              or proc.program == "darlingserver" and _server_prefix(proc.pid, proc.argv) == dprefix
              or any(p == dprefix or _below(p, dprefix) for p in _paths(proc.pid))):
            unclear.append(proc)
    return owned, unclear


def _signal(proc, sig, root):
    try:
        fd = os.pidfd_open(proc.pid)
    except ProcessLookupError:
        return
    try:
        # The pidfd pins the process; checked now that it is still the one we listed, and still ours.
        if _start_time(proc.pid) == proc.start and descends(proc.pid, root):
            signal.pidfd_send_signal(fd, sig)
    except (ProcessLookupError, PermissionError):
        pass
    finally:
        os.close(fd)


def stop_processes(procs, root, grace=5.0):
    """TERM, then KILL. Returns those still alive."""
    alive = list(procs)
    for sig in (signal.SIGTERM, signal.SIGKILL):
        for proc in alive:
            _signal(proc, sig, root)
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


def teardown(darling, env, root, grace=5.0):
    """Stops what root started on env's DPREFIX, always. `darling shutdown` acts on the whole prefix, so it is skipped
    when another run has a server there (our gate's locks are gone, or ours never came up): shutdown_skipped says so."""
    dprefix = env["DPREFIX"]
    servers = find_servers(dprefix)
    foreign = [server.pid for server in servers if not descends(server.pid, root)]
    skipped = f"another run's darlingserver is on the slot (pid {foreign[0]}): only our processes were signalled" if foreign else None
    rc, output = None, "not requested: no darlingserver of this run on the slot"
    used = next((container_mode(server.pid) for server in servers if server.pid not in foreign), None)
    if servers and not foreign:
        rc, output = shutdown(darling, env)
    leftovers, unclear = find_processes(dprefix, root)
    survivors = stop_processes(leftovers, root, grace)
    return {"mode_used": used, "shutdown_rc": rc, "shutdown_output": output, "shutdown_skipped": skipped,
            "leftovers": [p.pid for p in leftovers], "survivors": [p.pid for p in survivors],
            "unclear": [p.pid for p in unclear]}
