# SPDX-License-Identifier: GPL-3.0-or-later
"""The rules for running an installed darlinghq nightly, shared by the MCP server and the run engine. They mirror
src/nightlyruntime.cpp, which the GUI uses; keep them alike. Standard library only."""
import fcntl
import hashlib
import json
import mmap
import os
from pathlib import Path
import re
import stat
import tempfile
from urllib.parse import quote

from . import manifest

PARTS = ("libexec/darling/private/etc", "bin/darling", "bin/darlingserver")
# Only a launcher that has `darling status` holds this string. An older one must not be run: it takes `status` for a
# guest command.
STATUS_MARKER = b"userns_allowed"


class Refused(Exception):
    """Why nothing was started."""


def data_dirs(data_dir, home):
    """The launcher data folders a nightly can be installed in, the configured one first."""
    return list(dict.fromkeys([str(data_dir)] + ([str(home) + "/.darling-launcher"] if home else [])))


def locate(dirs, launcher):
    """(id, data folder) when launcher is an installed (or deleted) nightly's bin/darling, else (None, None)."""
    for spell in (os.path.normpath, os.path.realpath):
        for data in dirs:
            match = re.fullmatch(re.escape(spell(data + "/runtimes")) + r"/(nightly-\d{8}-[0-9a-f]{10})/opt/darling/bin/darling",
                                 spell(launcher))
            if match:
                return match.group(1), data
    return None, None


def identity(dirs, launcher):
    """{"version": id, "commit": commit} of a nightly whose receipt matches its folder, else {}. Read from the files:
    running the launcher to ask would set up, or change, a prefix."""
    nightly, data = locate(dirs, launcher)
    if not nightly:
        return {}
    try:
        receipt = manifest.parse_json(Path(data, "runtimes", nightly, "nightly-receipt.json").read_bytes()[:1 << 20])
        date, commit = receipt["date"], receipt["commit"]
    except (OSError, ValueError, KeyError, TypeError, RecursionError):
        return {}
    return {"version": nightly, "commit": commit} if nightly == f"nightly-{date}-{commit}" else {}


def check(dirs, launcher):
    """Refuses a deleted, half-installed or too old nightly; does nothing for another runtime."""
    nightly = locate(dirs, launcher)[0]
    if not nightly:
        return
    root = os.path.realpath(os.path.dirname(os.path.dirname(launcher)))
    for part in PARTS:
        path = os.path.join(root, part)
        info = os.lstat(path) if os.path.lexists(path) else None
        whole = info is not None and os.path.realpath(path) == path and (
            stat.S_ISDIR(info.st_mode) if part.endswith("etc") else
            stat.S_ISREG(info.st_mode) and info.st_mode & stat.S_IXUSR and not info.st_mode & (stat.S_ISUID | stat.S_ISGID))
        if not whole:
            raise Refused(f"the Darling nightly {nightly} is deleted, incomplete or damaged ({part}); install it again "
                          "or pick another runtime in the launcher")
    try:
        with open(os.path.join(root, "bin/darling"), "rb") as handle, mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ) as content:
            current = content.find(STATUS_MARKER) >= 0
    except (OSError, ValueError):
        current = False
    if not current:
        raise Refused(f"the Darling nightly {nightly} is too old: its launcher has no `darling status`, so it cannot be checked "
                      "without running it. Use a nightly dated 2026-12-18 or later.")


def read_receipt(data, nightly):
    """The receipt of nightly; empty when it has none."""
    try:
        with manifest.open_regular(os.path.join(data, "runtimes", nightly, "nightly-receipt.json")) as handle:
            content = handle.read((1 << 20) + 1)
    except FileNotFoundError:
        return {}
    except OSError as error:
        raise Refused(f"nightly-receipt.json cannot be read: {error.strerror}")
    try:
        receipt = manifest.parse_json(content) if len(content) <= 1 << 20 else None
    except (ValueError, RecursionError):
        receipt = None
    if not isinstance(receipt, dict):
        raise Refused("nightly-receipt.json is damaged")
    return receipt


def manifest_digest(data, nightly):
    """The manifest digest in the receipt of nightly; empty for one installed before there were manifests."""
    digest = read_receipt(data, nightly).get("manifest_sha256")
    return digest if isinstance(digest, str) else ""


def _hashes_by_name(programs):
    return isinstance(programs, dict) and all(isinstance(value, str) and re.fullmatch("[0-9a-f]{64}", value)
                                              for value in programs.values())


def program_changes(folder, recorded, stop=lambda: False):
    """The first difference, by name, between the programs the receipt lists and those in folder, or why that cannot be
    told, else empty. As programChanges does."""
    # What lies deeper is left alone, as by hashPrograms: its folder already differs.
    walk = manifest._Walk(lambda entry: True, stop, skip=lambda path: b"/" in path)
    try:
        # A sha256 only for a regular file.
        found = {os.fsdecode(entry.path): entry.sha256 for entry in walk.tree(folder)}
    except (manifest.Damaged, OSError) as error:
        return f"the files cannot be checked: {error}"
    if stop():
        return "the files cannot be checked: Cancelled"
    if walk.problems:
        where, reason = walk.problems[0]
        return f"the files cannot be checked: {where.decode('utf-8', 'replace')}: {reason}"
    for name in sorted(recorded.keys() | found.keys()):
        if recorded.get(name) != found.get(name):
            how = "added" if name not in recorded else "removed" if name not in found else "changed"
            return f"opt/darling/bin/{quote(name.encode('utf-8', 'replace')[:300], safe='/ +')} was {how}"
    return ""


def check_files(dirs, launcher, stop=lambda: False):
    """Compares a nightly's files with its manifest and receipt before a start, as changedFiles does. None for another
    runtime, else "checked" or "no_manifest"; raises Refused when they differ, cannot be told, or stop() ended the
    comparison."""
    nightly, data = locate(dirs, launcher)
    if not nightly:
        return None
    runtimes = os.path.join(data, "runtimes")
    refused = f"Nothing was started: the files of the Darling nightly {nightly}"
    way_out = (f"move {runtimes}/{nightly} out of {runtimes} and install {nightly} again. "
               "Your prefix and its record stay valid.")
    try:
        receipt = read_receipt(data, nightly)
        if "programs" in receipt and not _hashes_by_name(receipt["programs"]):
            raise Refused("nightly-receipt.json is damaged")
        digest = manifest_digest(data, nightly)
    except Refused as error:
        raise Refused(f"{refused} cannot be checked: {error}. To go on, {way_out}")
    difference = ""
    if digest:
        difference = manifest.changes(os.path.join(runtimes, nightly, "opt/darling/libexec/darling"),
                                      os.path.join(runtimes, nightly + ".manifest"), digest, stop)
    if not difference and "programs" in receipt:
        difference = program_changes(os.path.join(runtimes, nightly, "opt/darling/bin"), receipt["programs"], stop)
    if difference:
        raise Refused(f"{refused} are not those that were installed: {difference}. Undo the change, or {way_out}")
    return "checked" if digest else "no_manifest"


def _record_path(data, prefix):
    return Path(data) / "prefix-records" / (hashlib.sha256(os.fsencode(os.path.realpath(prefix))).hexdigest() + ".json")


def prefix_update(dirs, launcher, prefix):
    """(recorded, selected) when the prefix needs an update before this launcher may start it, else None. Only a
    change from or to a nightly counts, and only for an initialized prefix."""
    if not os.path.isdir(os.path.join(prefix, "private/etc")):
        return None
    version = lambda runtime: locate(dirs, runtime)[0] or runtime
    nightly, data = locate(dirs, launcher)
    recorded = False
    for folder in ([data] if data else []) + dirs:
        path = _record_path(folder, prefix)
        if not os.path.lexists(path):
            continue
        recorded = True
        try:
            last = json.loads(path.read_text("utf-8"))["launcher"]
        except OSError as error:
            return ("unknown", version(launcher), f"Cannot read the record {path}: {error.strerror}. Make it readable and try again.")
        except (ValueError, KeyError, TypeError):
            last = None
        if not isinstance(last, str) or not last:
            return ("unknown", version(launcher), f"The record {path} is damaged.")
        same = last == launcher or not (nightly or locate(dirs, last)[0])
        return None if same else (version(last), version(launcher))
    return ("unknown", version(launcher)) if recorded or nightly else None


def update_message(update, prefix):
    again = "Initialize" if update[0] == "unknown" else f"Select {update[0]} again, or initialize"
    return (f"prefix_needs_update: {prefix} was last started by {update[0]}, and the selected Darling runtime is {update[1]}. "
            f"Nothing was started. {' '.join([again, 'another, empty folder.', *update[2:]])}")


def start(dirs, launcher, prefix):
    """The hold and record of one start, for a caller with no preflight of its own."""
    update = prefix_update(dirs, launcher, prefix)
    if update:
        raise Refused(update_message(update, prefix))
    record(dirs, launcher, prefix)


def _read_record(path):
    """What the record at path holds, {} when it is damaged, None when there is none. Refused when it cannot be read."""
    try:
        content = json.loads(path.read_bytes())
    except FileNotFoundError:
        return None
    except (ValueError, RecursionError):
        return {}
    except OSError as error:
        raise Refused(f"cannot read the record {path}: {error.strerror}; make it readable and try again")
    return content if isinstance(content, dict) else {}


def _write_record(path, content):
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=path.parent, delete=False) as handle:
        json.dump(content, handle)
    os.replace(handle.name, path)


def _allows_never_setuid(dirs, held):
    """As allowsNeverSetuid."""
    if "never_setuid" in held:
        return held["never_setuid"] is True
    launcher = held.get("launcher")
    return isinstance(launcher, str) and locate(dirs, launcher)[0] is not None


def _absent_or_empty(folder):
    """Only proof counts, as for absentOrEmpty."""
    try:
        with os.scandir(folder) as entries:
            return next(entries, None) is None
    except FileNotFoundError:
        return not os.path.lexists(folder)
    except OSError:
        return False


def _record_content(content, data, nightly, prefix, launcher):
    """The record to write, as the launcher's recordRuntime makes it: what the old one held stays,
    runtime_manifest goes with the runtime, and a prefix update's pins go once nothing needs them."""
    try:
        digest = manifest_digest(data, nightly) if nightly else ""
    except Refused as error:
        raise Refused(f"cannot record the file manifest of {nightly}: {error}")
    if digest:
        content["runtime_manifest"] = digest
    elif content.get("launcher") != launcher:
        content.pop("runtime_manifest", None)
    from . import prefixgate  # which takes Refused from this module
    if prefixgate.open_journal(prefix) is None:
        content.pop("update_to", None)
    if _absent_or_empty(prefix):
        content.pop("rollback_runtime", None)
    content.update(prefix=prefix, launcher=launcher)
    return content


def _lock_records(home):
    """The lock recordRuntime takes too, held while records are read and written. Always after .archive.lock."""
    path = Path(home) / "prefix-records" / ".lock"
    try:
        path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        lock = os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
        try:
            fcntl.flock(lock, fcntl.LOCK_EX)
        except OSError:
            os.close(lock)
            raise
    except OSError as error:
        raise Refused(f"cannot record which Darling runtime starts this prefix: cannot lock {path}: {error.strerror}")
    return lock


def record(dirs, launcher, prefix):
    """Records the runtime about to start prefix, in the data folder a nightly comes from, so that the store keeps it."""
    # The per-prefix start lock (a separate task) is to be taken here.
    nightly, data = locate(dirs, launcher)
    path = _record_path(data or dirs[0], prefix)
    home = _record_path(dirs[-1], prefix)  # the one the window and `prefix plan` read
    lock = records = None
    try:
        if nightly:
            # `nightly remove` holds this exclusively and looks for records under it.
            lock = os.open(os.path.join(data, "runtimes", ".archive.lock"), os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
            try:
                fcntl.flock(lock, fcntl.LOCK_SH | fcntl.LOCK_NB)
            except BlockingIOError:
                raise Refused("a nightly is being removed; try again")
            check(dirs, launcher)
        records = _lock_records(dirs[-1])
        # As recordRuntime: a record of this prefix in any data folder can rule never_setuid out, and then all say so.
        held = {at: _read_record(at) for at in dict.fromkeys([path] + [_record_path(folder, prefix) for folder in dirs])}
        setuid = not nightly or any(old is not None and not _allows_never_setuid(dirs, old) for old in held.values())
        content = _record_content(dict(held[path] or {}), data, nightly, str(prefix), launcher)
        if setuid:
            content["never_setuid"] = False
            for other, old in held.items():
                if other != path and old and old.get("never_setuid") is not False:
                    _write_record(other, {**old, "never_setuid": False})
        elif _absent_or_empty(prefix):
            content["never_setuid"] = True
        _write_record(path, content)
        if not nightly and home != path and held[home] is None:
            _write_record(home, content)
    except OSError as error:
        raise Refused(f"cannot record which Darling runtime starts this prefix: {error.strerror}")
    finally:
        for held_lock in (records, lock):
            if held_lock is not None:
                os.close(held_lock)
