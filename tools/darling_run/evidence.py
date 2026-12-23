"""Read what a guest run left behind. Everything the guest wrote is untrusted."""
import errno
import hashlib
import os
import re
import stat
from dataclasses import dataclass

from .paths import GUEST_ROOT
from .verdict import evaluate

MAX_LOG = 8 << 20
MAX_COLLECT = 64 << 20
MAX_LINE = 4096
MAX_FRAMES = 128
MAX_ITEMS = 64
MAX_LOADED = 4000

_RAISE = re.compile(r"Terminating app due to uncaught exception '([^']*)', reason: '(.*)")
_SELECTOR = re.compile(r"[-+]\[[^\]]+\]: unrecognized selector sent to \S+ \S+")
_FRAME = re.compile(r"^\s*\d+\s+(.+?)\s+0x[0-9a-fA-F]+\s+(.*?),?$")
# dyld prints images from its shared cache without a UUID.
_LOADED = re.compile(r"^dyld(?:\[\d+\])?: (?:loaded: (?:<[0-9A-Fa-f-]{36}> )?|<[0-9A-Fa-f-]{36}> )(/.+)$")
_LOAD_FAILURE = re.compile(r"(?:^|dyld(?:\[\d+\])?: )(Symbol not found|Library not loaded): (.+)$")
_SIGNAL = re.compile(r"^signal: (\w+) \((\d+)\)")
_REPORT, _REPORT_END = "=== darling crash report v1 ===", "=== end darling crash report"
_PROCESS = re.compile(r"process: pid (\d{1,10}) tid \d+$")
# Unanchored, unlike _LOAD_FAILURE: an app may report a failed dlopen or dlsym in the middle of a line of its own.
_ANY_FAILURE = re.compile(r"symbol not found|library not loaded|image not found|no suitable image found", re.IGNORECASE)


@dataclass(frozen=True)
class Frame:
    image: str
    symbol: str


@dataclass(frozen=True)
class Raise:
    name: str
    reason: str
    frames: tuple


@dataclass(frozen=True)
class Crash:
    signal: str
    number: int
    pc: str
    lr: str
    fault: str
    frames: tuple
    reason: str
    pid: int  # None when the report names no process


@dataclass(frozen=True)
class ChildCrashes:
    count: int
    first: Crash


@dataclass(frozen=True)
class LogEvidence:
    crash: Crash  # the started program's
    child_crashes: ChildCrashes  # of every other process, None without one
    raises: tuple
    load_failures: tuple
    loaded: tuple  # None when dyld printed no loaded-image lines
    verdict: dict  # verdict.evaluate(), None without expect
    truncated: bool
    clipped: bool  # some line was longer than MAX_LINE, and its end was dropped
    cache: dict  # cache_problems() of the names parse_log was asked about


@dataclass(frozen=True)
class Missing:
    path: str
    strong: int
    weak: int
    truncated: bool


def clean(text):
    return "".join(c for c in text[:MAX_LINE] if c.isprintable() or c == "\t")


def _open_guest(path):
    """Regular files only: a guest-made symlink or FIFO is refused."""
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    if not stat.S_ISREG(os.fstat(fd).st_mode):
        os.close(fd)
        raise OSError(f"not a regular file: {path}")
    return os.fdopen(fd, "rb")


def read_lines(path, limit=MAX_LOG):
    """(lines, truncated). Over the limit, keeps the head and the tail."""
    lines, truncated = _raw_lines(path, limit)
    return [clean(x) for x in lines], truncated


def _raw_lines(path, limit=MAX_LOG):
    with _open_guest(path) as f:
        size = os.fstat(f.fileno()).st_size
        if size <= limit:
            data, truncated = f.read(limit), False
        else:
            head = f.read(limit // 2)
            f.seek(size - limit // 2)
            data, truncated = head + b"\n" + f.read(limit // 2), True
    return data.decode("utf-8", "replace").split("\n"), truncated


def sha256_file(path):
    """For host files (exe, overrides, policy); symlinks are followed."""
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
    if not stat.S_ISREG(os.fstat(fd).st_mode):  # before fdopen, which names a directory by its descriptor only
        os.close(fd)
        raise OSError(errno.EINVAL, "not a regular file", str(path))
    with os.fdopen(fd, "rb") as f:
        digest = hashlib.sha256()
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def changed_file(path, sha256):
    """Why the host file at path is not the one with this hash, or None."""
    try:
        found = sha256_file(path)
    except OSError as error:
        return f"cannot hash {path}: {error}"
    return None if found == sha256 else f"{path} has sha256 {found}, not the expected {sha256}"


def _same_selector(reason):
    return re.sub(r"0x[0-9a-fA-F]+", "0x?", reason)


def _raises(lines):
    """(raises, the last uncaught one). Caught selectors repeat in loops: one per selector, and they never push out an
    uncaught exception."""
    found, caught, uncaught = [], {}, None
    i = 0
    while i < len(lines):
        m = _RAISE.search(lines[i])
        if m:
            name, reason = m.group(1), m.group(2)
            for _ in range(10):
                if "', stack:" in reason or reason.endswith("'") or i + 1 >= len(lines):
                    break
                i += 1
                reason += " " + lines[i]
            reason = clean(reason.split("', stack:")[0].rstrip("'"))
            frames = []
            while i + 1 < len(lines) and len(frames) < MAX_FRAMES:
                frame = _FRAME.match(lines[i + 1])
                if not frame:
                    break
                frames.append(Frame(frame.group(1), frame.group(2)))
                i += 1
            uncaught = Raise(name, reason, tuple(frames))
            found = found[-(MAX_ITEMS - 1):] + [uncaught]
        else:
            s = _SELECTOR.search(lines[i])
            if s and len(caught) < MAX_ITEMS:
                caught.setdefault(_same_selector(s.group(0)), Raise("NSInvalidArgumentException", s.group(0), ()))
        i += 1
    said = {_same_selector(r.reason) for r in found}
    others = [r for key, r in caught.items() if key not in said]
    return tuple(others[:MAX_ITEMS - len(found)] + found), uncaught


def _reason(raised):
    outside = next((f for f in raised.frames
                    if f.image != "CoreFoundation" and not f.image.startswith("libobjc")), None)
    where = f" [{outside.image} {outside.symbol}]" if outside else ""
    return f"{raised.name}: {raised.reason}{where}"


def _crash(lines, start, pid, uncaught):
    """The report whose fields begin at lines[start]. A cut-off report is still read."""
    fields = {}
    signal, number = "", 0
    for line in lines[start:start + 15]:
        if line.startswith(_REPORT_END) or line.endswith(_REPORT) or _PROCESS.search(line):
            break
        m = _SIGNAL.match(line)
        if m:
            signal, number = m.group(1), int(m.group(2)[:4])
        key, sep, value = line.partition(": ")
        if sep:
            fields[key] = value
    return Crash(signal, number, fields.get("pc", ""), fields.get("lr", ""), fields.get("fault", ""),
                 uncaught.frames if uncaught else (), _reason(uncaught) if uncaught else "", pid)


def parse_crashes(lines, program=None, uncaught=None):
    """(the last v1 report of the process `program`, ChildCrashes of all others), None for a side without one. A report
    that names no process counts as the program's, and so does every report when program is None: in doubt it is
    the program that crashed. Processes are read off their own lines, since reports written at once interleave."""
    reports = [i for i, x in enumerate(lines) if x.endswith(_REPORT)]
    if not reports:
        return None, None
    named = [(i, int(m.group(1))) for i, m in enumerate(map(_PROCESS.search, lines)) if m]
    own = [(i, pid) for i, pid in named if program is None or pid == program]
    others = [(i, pid) for i, pid in named if program is not None and pid != program]
    crash = None
    if own:
        crash = _crash(lines, own[-1][0] + 1, own[-1][1], uncaught)
    elif len(reports) > len(named):
        crash = _crash(lines, reports[-1] + 1, None, uncaught)
    children = ChildCrashes(len(others), _crash(lines, others[0][0] + 1, others[0][1], None)) if others else None
    return crash, children


def _load_failures(lines):
    found = []
    for i, line in enumerate(lines):
        m = _LOAD_FAILURE.search(line)
        if not m:
            continue
        detail = [f"{m.group(1)}: {m.group(2)}"]
        for extra in lines[i + 1:i + 4]:
            if not extra.startswith(("  Referenced from:", "  Expected in:", "  Reason:")):
                break
            detail.append(extra.strip())
        text = "; ".join(detail)
        if text not in found and len(found) < MAX_ITEMS:
            found.append(text)
    return tuple(found)


def cache_problems(lines, names, cut):
    """{install path: why the output does not show that dyld took it from the shared cache, or None}. dyld prints its
    choice before it binds, and errors need not name the library, so any load error counts against every name."""
    if cut:
        return dict.fromkeys(names, "the output was cut")
    failed = next((line for line in lines if _ANY_FAILURE.search(line)), None)
    problems = {}
    for name in names:
        marker, image = f"cache load source {name}: policy=", f"cache image {name}: "
        seen = {(index == 0 and line.startswith(marker), part.split(" ")[0])
                for line in lines if marker in line for index, part in enumerate(line.split(marker)[1:])}
        other = sorted(policy for _, policy in seen if policy != "cache")
        if other:
            problem = f"dyld chose policy={other[0][:32]}"
        elif any("-> disk" in part for line in lines if image in line for part in line.split(image)[1:]):
            problem = "dyld went to disk after all"
        elif (True, "cache") not in seen:
            problem = "no policy=cache line (a runtime that knows only DYLD_PRINT_CACHE_POLICY prints none)"
        else:
            problem = failed and f"a load error is in the output: {failed[:200]}"
        problems[name] = problem
    return problems


def parse_log(path, expect=None, stderr=None, cached=(), pid=None):
    """expect is None or {"regex": str, "want": str}. A missing log raises. stderr is the file of an app that keeps it
    apart from path: expect does not see it, everything else reads both. pid is the started program's."""
    raw, truncated = _raw_lines(path)
    printed = "\n".join(map(clean, raw))
    if stderr:
        more, cut = _raw_lines(stderr)
        # The empty line keeps a report at the end of one file from running on into the other.
        raw, truncated = raw + [""] + more, truncated or cut
    clipped = any(len(line) > MAX_LINE for line in raw)
    lines = [clean(line) for line in raw]
    raises, uncaught = _raises(lines)
    loaded = tuple(dict.fromkeys(m.group(1) for m in map(_LOADED.match, lines) if m))[:MAX_LOADED]  # each process prints its own
    verdict = evaluate(expect, printed, truncated or clipped) if expect else None
    return LogEvidence(*parse_crashes(lines, pid, uncaught), raises, _load_failures(lines), loaded or None,
                       verdict, truncated, clipped,
                       cache_problems(lines, cached, truncated or clipped))


def _host(image):
    """The host file of a loaded image; None for one dyld took from the guest system."""
    return os.path.realpath(image[len(GUEST_ROOT):]) if image.startswith(GUEST_ROOT + "/") else None


def classify(evidence, expect_loaded=()):
    """(status, reason) where the log overrides the exit status, else (None, None).
    expect_loaded is a list of {"name": str, "path": host path} or {"name": install path, "source": "cache"}. Meeting
    one only removes an objection: exit code, crash and expect still decide."""
    if evidence.load_failures:
        if evidence.verdict and evidence.verdict["verdict"] is None:
            return "INVALID", "no verdict printed: " + evidence.load_failures[0]
        return "load_failed", evidence.load_failures[0]
    files = [entry for entry in expect_loaded if "path" in entry]
    for entry in files:
        want = os.path.realpath(entry["path"])
        # Anything else that goes by the replaced library's file name may be what the app really used.
        leaves = {os.path.basename(want), os.path.basename(entry["name"])}
        for image in evidence.loaded or ():
            if os.path.basename(image) in leaves and _host(image) != want:
                return "load_failed", f"{entry['name']}: another image provides the replaced library: {image}"
    absent = [e["name"] for e in files
              if evidence.loaded is None or os.path.realpath(e["path"]) not in map(_host, evidence.loaded)]
    if absent:
        why = "dyld reported no loaded images" if evidence.loaded is None else "not loaded"
        return "unverified", f"{why}: {', '.join(absent)}"
    for name in (entry["name"] for entry in expect_loaded if "source" in entry):
        problem = ("dyld reported no loaded images" if evidence.loaded is None else
                   "not loaded" if name not in evidence.loaded else evidence.cache.get(name, "not looked for"))
        twin = next((i for i in evidence.loaded or () if i != name and os.path.basename(i) == os.path.basename(name)), None)
        problem = problem or (twin and f"another image of that name was loaded: {twin}")
        if len(evidence.loaded or ()) >= MAX_LOADED:
            problem = problem or "the list of loaded images was cut"
        if problem:
            return "unverified", f"not shown to come from the shared cache: {name}: {problem}"
    return None, None


def collect_rows(path, limit=MAX_COLLECT):
    """({(importer, symbol, provider): whether any use is strong}, cut off or not); None if dyld wrote no file."""
    rows, read = {}, 0
    try:
        f = _open_guest(path)
    except FileNotFoundError:
        return None
    with f:
        for raw in iter(lambda: f.readline(MAX_LINE), b""):
            read += len(raw)
            if read > limit:
                return rows, True
            fields = raw.decode("utf-8", "replace").rstrip("\n").split("\t")
            if raw.startswith(b"#") or len(fields) < 5:
                continue
            row = tuple(fields[:3])
            rows[row] = rows.get(row, False) or fields[4] != "weak"
    return rows, False


def parse_collect(path, limit=MAX_COLLECT):
    """Distinct strong and weak imports by (symbol, provider); None if dyld wrote no file."""
    found = collect_rows(path, limit)
    if found is None:
        return None
    strong = {row[1:] for row, is_strong in found[0].items() if is_strong}
    weak = {row[1:] for row in found[0]} - strong
    return Missing(str(path), len(strong), len(weak), found[1])
