# SPDX-License-Identifier: GPL-3.0-or-later
"""Reads a saved file manifest and compares a tree with it, by the rules of src/manifest.cpp, which writes it; keep them
alike. Standard library only."""
import ctypes
import errno
import hashlib
import json
import math
import os
import stat
from typing import NamedTuple
from urllib.parse import quote_from_bytes, unquote_to_bytes

FORMAT, VERSION = "darling-prefix-manifest", 1
MAX_DEPTH = 256  # one descriptor is held per level
MAX_LINE = 1 << 20
CLASSES = ("app", "library", "runtime", "other")
NUMBERS = ("mode", "uid", "size", "mtime", "ctime", "inode")
FIELDS = {"path", *NUMBERS, "rdev", "sha256", "target", "class", "needed_by", "overlay"}
AT_SYMLINK_NOFOLLOW, AT_NO_AUTOMOUNT, AT_EMPTY_PATH, STATX_MNT_ID = 0x100, 0x800, 0x1000, 0x1000


_LIBC = ctypes.CDLL(None)


class Damaged(Exception):
    """Why a manifest or a tree cannot be told."""


class Entry(NamedTuple):
    path: bytes
    mode: int
    size: int = 0
    mtime: int = 0
    ctime: int = 0
    inode: int = 0
    rdev: int = 0
    sha256: str = ""
    target: bytes = b""
    overlay: dict = {}
    extra: dict = {}  # class and needed_by, which only the shipped form needs


def _not_json(constant):
    raise ValueError(constant)


def _finite(text):
    value = float(text)
    return value if math.isfinite(value) else _not_json(text)


def parse_json(data):
    """JSON as the C++ parser takes it: UTF-8, with or without a byte order mark, and no number that is not finite."""
    return json.loads(data.decode("utf-8-sig"), parse_constant=_not_json, parse_float=_finite)


def _escaped(raw):
    return quote_from_bytes(raw, safe="/ ")


def _order(path):
    """Component-wise byte order, the order the walk produces."""
    return path.split(b"/")


def shipped(entry):
    """What of an entry was shipped, as C++ serializes it: keys sorted, no whitespace."""
    content = {"path": _escaped(entry.path), "mode": entry.mode, "uid": 0, "size": 0, "mtime": 0, "ctime": 0, "inode": 0,
               **entry.extra}
    if entry.rdev:
        content["rdev"] = entry.rdev
    if entry.sha256:
        content["sha256"] = entry.sha256
    if stat.S_ISLNK(entry.mode):
        content["target"] = _escaped(entry.target)
    if entry.overlay:
        content["overlay"] = {_escaped(name): _escaped(value) for name, value in entry.overlay.items()}
    return (json.dumps(content, sort_keys=True, separators=(",", ":"), ensure_ascii=False) + "\n").encode("utf-8", "surrogatepass")


def open_regular(path):
    """A binary file object for path, which must be a regular file and not a link."""
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC)
    if not stat.S_ISREG(os.fstat(fd).st_mode):
        os.close(fd)
        raise OSError(errno.EINVAL, "not a regular file")
    return os.fdopen(fd, "rb")


def _unescaped(text):
    """The bytes of a value; only the exact spelling the writer produces is accepted."""
    if isinstance(text, str) and text.isascii():
        raw = unquote_to_bytes(text)
        if _escaped(raw) == text:
            return raw
    return None


def _integer(value):
    return type(value) is int and -(1 << 63) <= value < 1 << 63


def _decode(content):
    """An entry, or raises Damaged with why it is refused."""
    refuse = lambda why: Damaged("Manifest has an invalid entry: " + why)
    unknown = sorted(set(content) - FIELDS)
    if unknown:
        raise refuse("unknown field " + unknown[0])
    for key in NUMBERS:
        if not _integer(content.get(key)):
            raise refuse("bad " + key)
    if not 0 <= content["mode"] < 1 << 32:
        raise refuse("bad mode")
    path = _unescaped(content.get("path"))
    if path is None or b"\0" in path or any(part in (b"", b".", b"..") for part in path.split(b"/")):
        raise refuse("bad path")
    mode, rdev = content["mode"], content.get("rdev", 0)
    if "rdev" in content and not (_integer(rdev) and rdev > 0):
        raise refuse("bad rdev")
    sha256 = content.get("sha256", "")
    if not isinstance(sha256, str) or len(sha256) not in (0, 64):
        raise refuse("bad sha256")
    link = stat.S_ISLNK(mode)
    target = _unescaped(content.get("target")) if link else b""
    if link != ("target" in content) or target is None:
        raise refuse("bad target")
    if "class" in content and content["class"] not in CLASSES:
        raise refuse("bad class")
    values = content.get("overlay", {})
    if not isinstance(values, dict):
        raise refuse("bad overlay")
    overlay = {_unescaped(name): _unescaped(value) for name, value in values.items()}
    if None in overlay or None in overlay.values():
        raise refuse("bad overlay")
    return Entry(path, mode, content["size"], content["mtime"], content["ctime"], content["inode"], rdev, sha256, target,
                 overlay, {key: content[key] for key in ("class", "needed_by") if key in content})


def load(path):
    """{path: Entry} of a saved manifest; raises Damaged or OSError."""
    entries, body, last = {}, hashlib.sha256(), None
    with open_regular(path) as handle:
        header = True
        while True:
            line = handle.readline(MAX_LINE + 1)
            if not line.endswith(b"\n"):
                raise Damaged("Manifest is truncated or damaged")
            try:
                content = parse_json(line)
            except (ValueError, RecursionError):
                content = None
            if not isinstance(content, dict):
                raise Damaged("Manifest is damaged")
            if header:
                if content.get("format") != FORMAT:
                    raise Damaged("Not a manifest")
                if type(content.get("version")) is bool or content.get("version") != VERSION:
                    raise Damaged("Unknown manifest version")
                if set(content) - {"format", "version"}:
                    raise Damaged("Manifest header has an unknown field")
                header = False
            elif "entries" in content:
                if set(content) - {"entries", "sha256"}:
                    raise Damaged("Manifest trailer has an unknown field")
                if type(content["entries"]) is bool or content["entries"] != len(entries) or content.get("sha256") != body.hexdigest() or handle.read(1):
                    raise Damaged("Manifest is damaged")
                return entries
            else:
                entry = _decode(content)
                if last is not None and not last < _order(entry.path):
                    raise Damaged("Manifest has a duplicate or misordered path")
                last = _order(entry.path)
                entries[entry.path] = entry
            body.update(line)


class _Statx(ctypes.Structure):
    _fields_ = [("mask", ctypes.c_uint32), ("before", ctypes.c_byte * 140), ("mnt_id", ctypes.c_uint64),
                ("after", ctypes.c_byte * 104)]


def _mount_id(folder, name):
    """st_dev cannot tell a bind mount of the same filesystem apart; the mount id can. None: the kernel gives none."""
    result = _Statx()
    flags = AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | (0 if name else AT_EMPTY_PATH)
    statx = getattr(_LIBC, "statx", None)
    if not statx or statx(folder, name, flags, STATX_MNT_ID, ctypes.byref(result)) != 0 or not result.mask & STATX_MNT_ID:
        return None
    return result.mnt_id


def _unchanged(a, b):
    return all(getattr(a, key) == getattr(b, key) for key in ("st_dev", "st_ino", "st_size", "st_mode", "st_mtime_ns", "st_ctime_ns"))


def _overlay(fd):
    try:
        names = os.listxattr(fd)
    except OSError as error:
        if error.errno == errno.ENOTSUP:
            return {}
        raise
    return {os.fsencode(name)[len("user.overlay."):]: os.getxattr(fd, name) for name in names if name.startswith("user.overlay.")}


class _Walk:
    """The entries of a tree in manifest order, without following links or leaving its mount. What cannot be read
    completely and unchanged goes to problems, and the walk goes on."""

    def __init__(self, want_hash, stop, skip=lambda path: False):
        self.want_hash, self.stop, self.skip, self.problems, self.mount = want_hash, stop, skip, [], None

    def problem(self, path, reason, error=None):
        self.problems.append((path, f"{reason}: {error.strerror}" if error else reason))

    def tree(self, root):
        try:
            fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        except OSError as error:
            raise Damaged(f"Cannot open the directory to scan: {error.strerror}")
        try:
            self.mount = _mount_id(fd, b"")
            if self.mount is None:
                raise Damaged("The kernel does not report mount ids, so the scan is refused")
            yield from self.directory(fd, b"", 1, os.fstat(fd))
        finally:
            os.close(fd)

    def directory(self, fd, prefix, depth, seen):
        try:
            names = sorted(map(os.fsencode, os.listdir(fd)))
        except OSError as error:
            return self.problem(prefix[:-1], "Cannot list", error)
        for name in names:
            if self.stop():
                return
            yield from self.entry(fd, name, prefix + name, depth)
        now = os.fstat(fd)
        if (now.st_ino, now.st_mtime_ns, now.st_ctime_ns) != (seen.st_ino, seen.st_mtime_ns, seen.st_ctime_ns):
            self.problem(prefix[:-1], "Changed during the scan")

    def entry(self, folder, name, path, depth):
        if self.skip(path):
            return
        try:
            info = os.stat(name, dir_fd=folder, follow_symlinks=False)
        except OSError as error:
            return self.problem(path, "Cannot inspect", error)
        mount = _mount_id(folder, name)
        if mount is None:
            return self.problem(path, "Cannot tell which mount it is on")
        if mount != self.mount:
            return self.problem(path, "On another mount, not scanned")
        entry = Entry(path, info.st_mode, info.st_size, info.st_mtime_ns, info.st_ctime_ns, info.st_ino, info.st_rdev)
        if stat.S_ISLNK(info.st_mode):
            try:
                entry = entry._replace(target=os.readlink(name, dir_fd=folder))
            except OSError as error:
                return self.problem(path, "Cannot read the link", error)
        folder_entry, file_entry = stat.S_ISDIR(info.st_mode), stat.S_ISREG(info.st_mode)
        if not folder_entry and not file_entry:
            yield entry
            return
        flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC | (os.O_DIRECTORY if folder_entry else 0)
        try:
            fd = os.open(name, flags, dir_fd=folder)
        except OSError as error:
            return self.problem(path, "Cannot open", error)
        try:
            opened = os.fstat(fd)
            # a directory's own changes are found after its subtree
            if (opened.st_dev, opened.st_ino) != (info.st_dev, info.st_ino) if folder_entry else not _unchanged(info, opened):
                return self.problem(path, "Changed during the scan")
            try:
                entry = entry._replace(overlay=_overlay(fd))
            except OSError as error:
                return self.problem(path, "Cannot read the attributes", error)
            if file_entry and self.want_hash(entry):
                try:
                    digest = self.hash(fd, info)
                except OSError as error:
                    return self.problem(path, "Cannot read", error)
                if not digest:
                    return None if self.stop() else self.problem(path, "Changed while it was hashed")
                entry = entry._replace(sha256=digest)
            yield entry
            if folder_entry:
                if depth >= MAX_DEPTH:
                    return self.problem(path, "Too deeply nested")
                yield from self.directory(fd, path + b"/", depth + 1, info)
        finally:
            os.close(fd)

    def hash(self, fd, start):
        """None when stopped, or the content is not to be trusted."""
        digest, total = hashlib.sha256(), 0
        while total <= start.st_size:  # one that is still growing is not chased
            if self.stop():
                return None
            chunk = os.read(fd, 1 << 16)
            if not chunk:
                break
            digest.update(chunk)
            total += len(chunk)
        return digest.hexdigest() if total == start.st_size and _unchanged(start, os.fstat(fd)) else None


def changes(tree, path, sha256, stop=lambda: False):
    """Empty when tree still is what the manifest at path says, and that manifest's shipped digest is sha256; else the
    first difference found, or why that cannot be told. A file is hashed again only when its size, times or inode differ,
    and then differs only if its content, type or mode does. stop() ending it is reported as Cancelled."""
    name = os.path.basename(path)
    try:
        saved = load(path)
    except (Damaged, OSError) as error:
        reason = f"Cannot open {name}: {error.strerror}" if isinstance(error, OSError) else str(error)
        return f"the manifest {name} cannot be read: {reason}"
    digest = hashlib.sha256()
    for entry in saved.values():
        digest.update(shipped(entry))
    if digest.hexdigest() != sha256:
        return f"the manifest {name} does not describe what was installed"
    named = lambda raw: quote_from_bytes(raw[:300], safe="/ +")

    def touched(entry):
        was = saved.get(entry.path)
        return was is not None and (was.size, was.mtime, was.ctime, was.inode) != (entry.size, entry.mtime, entry.ctime, entry.inode)

    walk = _Walk(touched, stop)
    try:
        for entry in walk.tree(tree):
            was = saved.pop(entry.path, None)
            if was is None:
                return f"{named(entry.path)} was added"
            if (entry.mode, entry.target, entry.overlay) != (was.mode, was.target, was.overlay) or entry.sha256 not in ("", was.sha256):
                return f"{named(entry.path)} was changed"
    except (Damaged, OSError) as error:
        return f"the files cannot be checked: {error}"
    if stop():
        return "the files cannot be checked: Cancelled"
    if walk.problems:
        where, reason = walk.problems[0]
        return (f"the files cannot be checked: {len(walk.problems)} entries could not be scanned, first: "
                f"{where.decode('utf-8', 'replace')}: {reason}")
    return f"{named(min(saved, key=_order))} was removed" if saved else ""
