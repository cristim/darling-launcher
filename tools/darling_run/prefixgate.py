# SPDX-License-Identifier: GPL-3.0-or-later
"""What every start of a prefix holds: <prefix>/.darling-launcher/lock shared, and no unfinished update journal.
Python twin of src/prefixgate.cpp (and of serverPid in src/prefixstate.cpp); keep alike. Standard library only."""
import fcntl
import json
import os
import re
import stat
import threading
import time

from .nightly import Refused

PROC = "/proc"
LOCK = ".darling-launcher/lock"
FINISHED_STATES = ("committed", "rolled-back")
MAX_JOURNAL = 16 << 20
POLL_S = 0.05


def _open_below(root, parts, create=False):
    """A folder below root, no link followed below it. Raises OSError."""
    fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
    try:
        for part in parts:
            if create:
                try:
                    os.mkdir(part, 0o755, dir_fd=fd)
                except FileExistsError:
                    pass
            below = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=fd)
            os.close(fd)
            fd = below
    except OSError:
        os.close(fd)
        raise
    return fd


def _not_json(constant):
    raise ValueError(constant)


def _journal_state(folder):
    """The state the journal in the open folder records; None without a journal. Raises when that cannot be told."""
    try:
        fd = os.open("journal.json", os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=folder)
    except FileNotFoundError:
        return None
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_size > MAX_JOURNAL:
            raise ValueError("not a journal")
        with open(fd, "rb", closefd=False) as handle:
            data = handle.read(MAX_JOURNAL)
    finally:
        os.close(fd)
    # UTF-8 and plain JSON only, which is what the C++ parser takes.
    journal = json.loads(data.decode("utf-8-sig"), parse_constant=_not_json)
    return str(journal.get("state"))


def open_journal(prefix):
    """The first journal, relative to the prefix, that is unfinished or cannot be read, or the folder on the way to
    the journals that is a link or cannot be listed; None when there is none."""
    try:
        folder = os.open(prefix, os.O_RDONLY | os.O_DIRECTORY)
    except FileNotFoundError:
        return None
    except OSError:
        return "."
    updates = ""
    try:
        for part in (".darling-launcher", "updates"):
            updates = f"{updates}/{part}" if updates else part
            try:
                below = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=folder)
            except FileNotFoundError:
                return None
            os.close(folder)
            folder = below
        for name in os.listdir(folder):
            if stat.S_ISREG(os.stat(name, dir_fd=folder, follow_symlinks=False).st_mode):
                continue  # a stray file such as .DS_Store
            raw = os.fsencode(name)
            # The C++ launcher cannot spell these, so it refuses them.
            if raw.startswith(b"\xef\xbb\xbf") or raw.decode("utf-8", "replace").encode() != raw:
                return f"{updates}/" + "".join(chr(c) if 0x20 <= c < 0x7f else f"\\x{c:02x}" for c in raw)
            journal = f"{updates}/{raw.decode()}/journal.json"
            try:
                run = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=folder)
                try:
                    state = _journal_state(run)
                finally:
                    os.close(run)
            except (OSError, ValueError, AttributeError, RecursionError):
                return journal
            if state is not None and state not in FINISHED_STATES:  # written before anything is moved
                return journal
    except OSError:
        return updates
    finally:
        os.close(folder)
    return None


def _read_small(path, flags=0):
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | flags)
    try:
        return os.read(fd, 32).strip()
    finally:
        os.close(fd)


def server_seen(prefix):
    """Whether the darlingserver that <prefix>/.init.pid names is positively seen."""
    try:
        pid = _read_small(os.path.join(prefix, ".init.pid"), os.O_NOFOLLOW)  # guest-writable
        if not re.fullmatch(rb"\+?\d+", pid) or not int(pid):
            return False
        process = os.path.join(PROC, str(int(pid)))
        try:
            program = os.path.basename(os.readlink(process + "/exe"))
        except OSError:
            program = ""
        # A reused pid is not the server. exe may be unreadable for the real one, comm never is.
        return (program or os.fsdecode(_read_small(process + "/comm"))) == "darlingserver"
    except OSError:
        return False


class Start:
    """The hold of one start. Raises Refused when the prefix must not be started now. Leaving the block lets go,
    unless a process was followed. Nothing is created in an uninitialized prefix."""

    def __init__(self, prefix):
        self.prefix, self.fd, self.followed = str(prefix), None, False
        self.mutex = threading.Lock()
        path = os.path.join(self.prefix, LOCK)
        # Darling refuses to initialize a folder that holds anything.
        if os.path.isdir(os.path.join(self.prefix, "private/etc")) or os.path.lexists(path):
            self._lock(path)
        journal = open_journal(self.prefix)  # under the lock, so no writer can add one meanwhile
        if journal:
            self.unlock()
            raise Refused(f"prefix_update_unfinished: Nothing was started: {self.prefix}/{journal} shows an update of this "
                          "prefix that did not finish, or cannot be read, so its system files may be half old and half new. "
                          "This version of the launcher cannot finish or undo an update.")

    def _lock(self, path):
        parts = LOCK.split("/")
        try:
            folder = _open_below(self.prefix, parts[:-1], create=True)
            try:
                self.fd = os.open(parts[-1], os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600, dir_fd=folder)
            finally:
                os.close(folder)
            if not stat.S_ISREG(os.fstat(self.fd).st_mode):
                raise OSError(0, "not a regular file")
            fcntl.flock(self.fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        except BlockingIOError:
            self.unlock()
            raise Refused("prefix_busy: Nothing was started, because the launcher is changing this prefix: another launcher "
                          f"process holds {LOCK}. Try again when it has finished.")
        except OSError as error:
            self.unlock()
            raise Refused(f"prefix_lock_unusable: Nothing was started: the lock {path} cannot be used. {error.strerror}")

    def unlock(self):
        with self.mutex:
            if self.fd is not None:
                os.close(self.fd)
                self.fd = None

    def follow(self, process):
        """Keeps the lock until the prefix's server is seen or process, a Popen, ends; the caller need not wait."""
        self.followed = True

        def watch():
            while self.fd is not None and process.poll() is None and not server_seen(self.prefix):
                time.sleep(POLL_S)
            self.unlock()

        if self.fd is not None:
            threading.Thread(target=watch, daemon=True).start()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if not self.followed:
            self.unlock()
