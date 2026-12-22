"""The host side of guest.sh: write its NUL-delimited spec, read its records."""
import os
import re
from dataclasses import dataclass

from .evidence import read_lines

MAGIC = "DRSPEC1"
_ID = re.compile(r"(?!\.\.?$)[A-Za-z0-9._-]+")
_NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
_RECORD = re.compile(r"(START|END|LEFTOVER) (\S+) (.*)")


@dataclass(frozen=True)
class GuestApp:
    id: str
    exe: str  # exe and log are guest paths
    args: tuple
    env: dict
    bound_s: int
    log: str
    errlog: str = ""  # empty: stderr goes into log


@dataclass
class AppRecord:
    start: int = None
    end: int = None
    rc: int = None  # stays None for an app that never ran
    timed_out: bool = False
    noexec: bool = False
    leftovers: tuple = ()
    pid: int = None  # the started program's, as the guest numbers it


def write_spec(path, apps):
    tokens = [MAGIC]
    seen = set()
    for app in apps:
        if not _ID.fullmatch(app.id) or app.id in seen:
            raise ValueError(f"bad or duplicate app id: {app.id!r}")
        seen.add(app.id)
        if type(app.bound_s) is not int or app.bound_s <= 0:
            raise ValueError(f"bad bound_s: {app.bound_s!r}")
        if not (app.exe.startswith("/") and app.log.startswith("/")):
            raise ValueError(f"exe and log must be absolute: {app.id}")
        if app.errlog and (not app.errlog.startswith("/") or app.errlog == app.log):
            raise ValueError(f"errlog must be an absolute path other than log: {app.id}")
        bad = [n for n in app.env if not _NAME.fullmatch(n)]
        if bad:
            raise ValueError(f"bad env name: {bad[0]!r}")
        tokens += ["app", app.id, app.exe, str(app.bound_s), app.log, app.errlog, str(len(app.env))]
        tokens += [f"{n}={v}" for n, v in app.env.items()]
        tokens += [str(len(app.args)), *app.args]
    tokens.append("end")
    if any("\0" in t for t in tokens):
        raise ValueError("NUL byte in spec value")
    with open(path, "xb") as f:
        f.write(b"".join(os.fsencode(t) + b"\0" for t in tokens))


def read_records(path, ids):
    """{id: AppRecord} for the given ids. Lines for other ids are ignored."""
    records = {i: AppRecord() for i in ids}
    lines, _ = read_lines(path)
    for line in lines:
        m = _RECORD.fullmatch(line)
        if not m or m.group(2) not in records:
            continue
        kind, record, rest = m.group(1), records[m.group(2)], m.group(3)
        if kind == "START" and rest.isdigit():
            record.start = int(rest)
        elif kind == "LEFTOVER" and len(record.leftovers) < 64:
            record.leftovers += (rest,)
        elif kind == "END":
            end = re.fullmatch(r"rc=(\d{1,3}|noexec) timeout=([01])(?: pid=(\d{1,10}))? (\d+)", rest)
            if end:
                record.noexec = end.group(1) == "noexec"
                record.rc = None if record.noexec else int(end.group(1))
                record.timed_out = end.group(2) == "1"
                record.pid = end.group(3) and int(end.group(3))
                record.end = int(end.group(4))
    return records
