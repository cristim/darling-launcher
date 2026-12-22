"""Read what a guest run left behind. Everything the guest wrote is untrusted."""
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


@dataclass(frozen=True)
class LogEvidence:
    crash: Crash
    raises: tuple
    load_failures: tuple
    loaded: tuple  # None when dyld printed no loaded-image lines
    verdict: dict  # verdict.evaluate(), None without expect
    truncated: bool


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
    with _open_guest(path) as f:
        size = os.fstat(f.fileno()).st_size
        if size <= limit:
            data, truncated = f.read(limit), False
        else:
            head = f.read(limit // 2)
            f.seek(size - limit // 2)
            data, truncated = head + b"\n" + f.read(limit // 2), True
    return [clean(x) for x in data.decode("utf-8", "replace").split("\n")], truncated


def sha256_file(path):
    """For host files (exe, overrides, policy); symlinks are followed."""
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as f:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise OSError(f"not a regular file: {path}")
        digest = hashlib.sha256()
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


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


def parse_crash(lines, uncaught=None):
    """The last v1 report in the log, or None. A cut-off report is still read."""
    starts = [i for i, x in enumerate(lines) if x.endswith("=== darling crash report v1 ===")]
    if not starts:
        return None
    fields = {}
    signal, number = "", 0
    for line in lines[starts[-1] + 1:starts[-1] + 16]:
        if line.startswith("=== end darling crash report"):
            break
        m = _SIGNAL.match(line)
        if m:
            signal, number = m.group(1), int(m.group(2)[:4])
        key, sep, value = line.partition(": ")
        if sep:
            fields[key] = value
    return Crash(signal, number, fields.get("pc", ""), fields.get("lr", ""), fields.get("fault", ""),
                 uncaught.frames if uncaught else (), _reason(uncaught) if uncaught else "")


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


def parse_log(path, expect=None, stderr=None):
    """expect is None or {"regex": str, "want": str}. A missing log raises. stderr is the file of an app that keeps it
    apart from path: expect does not see it, everything else reads both."""
    lines, truncated = read_lines(path)
    printed = "\n".join(lines)
    if stderr:
        more, cut = read_lines(stderr)
        # The empty line keeps a report at the end of one file from running on into the other.
        lines, truncated = lines + [""] + more, truncated or cut
    raises, uncaught = _raises(lines)
    loaded = tuple(dict.fromkeys(m.group(1) for m in map(_LOADED.match, lines) if m))[:MAX_LOADED]  # each process prints its own
    verdict = evaluate(expect, printed) if expect else None
    return LogEvidence(parse_crash(lines, uncaught), raises, _load_failures(lines), loaded or None,
                       verdict, truncated)


def _host(image):
    """The host file of a loaded image; None for one dyld took from the guest system."""
    return os.path.realpath(image[len(GUEST_ROOT):]) if image.startswith(GUEST_ROOT + "/") else None


def classify(evidence, expect_loaded=()):
    """(status, reason) where the log overrides the exit status, else (None, None).
    expect_loaded is a list of {"name": str, "path": host path}."""
    if evidence.load_failures:
        if evidence.verdict and evidence.verdict["verdict"] is None:
            return "INVALID", "no verdict printed: " + evidence.load_failures[0]
        return "load_failed", evidence.load_failures[0]
    for entry in expect_loaded:
        want = os.path.realpath(entry["path"])
        # Anything else that goes by the replaced library's file name may be what the app really used.
        leaves = {os.path.basename(want), os.path.basename(entry["name"])}
        for image in evidence.loaded or ():
            if os.path.basename(image) in leaves and _host(image) != want:
                return "load_failed", f"{entry['name']}: another image provides the replaced library: {image}"
    absent = [e["name"] for e in expect_loaded
              if evidence.loaded is None or os.path.realpath(e["path"]) not in map(_host, evidence.loaded)]
    if absent:
        why = "dyld reported no loaded images" if evidence.loaded is None else "not loaded"
        return "unverified", f"{why}: {', '.join(absent)}"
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
