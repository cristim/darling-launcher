"""A private headless sway, and for X11 apps a private Xvfb, for one run: window list and screenshots."""
import contextlib
import json
import os
import re
import secrets
import shutil
import struct
import subprocess
import tempfile
import time
from pathlib import Path

from .evidence import _open_guest, clean

TOOLS = ("sway", "swaymsg", "grim")
X11_TOOLS = ("Xvfb", "xwininfo", "xprop", "import")
X_TMP = "/tmp"  # where X servers keep their locks and sockets
FIRST_NUMBER, NUMBERS = 200, 50
START_TIMEOUT = 10.0
CALL_TIMEOUT = 15.0
LOOK_TIMEOUT = 5.0  # for all queries of one look at the X server
SHOT_TIMEOUT, SHOT_TRIES = 5.0, 3
MAX_IDS = 256  # asked in one look
MAX_LISTED = 64  # windows in an app's result
# What xwininfo and xprop say of a window that is not there (any more).
GONE = re.compile(rb"No such window|Bad ?Window|Bad ?Drawable")
MAX_LOOK = 1 << 20  # of a log, per look for an app's text
MAX_READ = 64 << 20  # of a log, over all looks for an app's text


class DisplayError(Exception):
    pass


def require_tools(tools):
    missing = [t for t in tools if not shutil.which(t)]
    if missing:
        raise DisplayError(f"missing tool: {', '.join(missing)}")


def _call(argv, env, timeout=None):
    try:
        return subprocess.run(argv, env=env, capture_output=True, timeout=timeout or CALL_TIMEOUT)
    except subprocess.TimeoutExpired:
        return None


def _end(proc, *steps):
    """Takes each step and gives proc 2 s to end."""
    for step in steps:
        step()
        try:
            proc.wait(2)
            return
        except subprocess.TimeoutExpired:
            pass


class _Display:
    """What a watched display has in common. size is "WxH"; the server's files go to log_dir."""

    shots_need_windows = False  # no screenshot after a look that failed

    def __init__(self, log_dir, size):
        width, _, height = size.partition("x")
        if not (width.isdigit() and height.isdigit()):
            raise DisplayError(f"bad display size: {size!r}")
        self.log_dir, self.size = Path(log_dir), size
        self._proc = None
        self._seen = set()

    def __exit__(self, *exc):
        self.stop()

    def alive(self):
        return self._proc is not None and self._proc.poll() is None

    def watch_app(self, shot_prefix, late_after, text=None, logs=()):
        """Call when an app starts; windows seen for earlier apps are not its own. text: what to take a screenshot
        for, once one of the logs holds it."""
        return AppWatch(self, str(shot_prefix), late_after, set(self._seen),
                        [LogText(path, text) for path in logs] if text else [])


class HeadlessDisplay(_Display):
    """Context manager for sway."""

    def __init__(self, log_dir, size):
        super().__init__(log_dir, size)
        self.runtime_dir = self.wayland_display = None
        self._sock = None

    def __enter__(self):
        require_tools(TOOLS)
        conf = self.log_dir / "sway.conf"
        conf.write_text(f"output HEADLESS-1 resolution {self.size}\n")
        # Short on purpose: unix socket paths are limited to about 100 bytes.
        self.runtime_dir = tempfile.mkdtemp(prefix="dr-", dir=os.environ.get("XDG_RUNTIME_DIR"))
        drop = ("WAYLAND_DISPLAY", "DISPLAY", "SWAYSOCK", "I3SOCK", "HYPRLAND_INSTANCE_SIGNATURE")
        env = {k: v for k, v in os.environ.items() if k not in drop}
        env.update(XDG_RUNTIME_DIR=self.runtime_dir, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
                   WLR_LIBINPUT_NO_DEVICES="1")
        try:
            with open(self.log_dir / "sway.log", "wb") as log:
                self._proc = subprocess.Popen(["sway", "-c", str(conf)], env=env, stdout=log, stderr=log)
            self._wait_for_sockets()
        except BaseException:
            self.stop()
            raise
        return self

    def _wait_for_sockets(self):
        deadline = time.monotonic() + START_TIMEOUT
        run = Path(self.runtime_dir)
        while time.monotonic() < deadline and self._proc.poll() is None:
            wayland = sorted(p.name for p in run.glob("wayland-[0-9]*") if not p.name.endswith(".lock"))
            socks = sorted(run.glob("sway-ipc.*.sock"))
            if wayland and socks:
                self.wayland_display, self._sock = wayland[0], str(socks[0])
                return
            time.sleep(0.1)
        raise DisplayError(f"headless sway did not start, see {self.log_dir / 'sway.log'}")

    def _run(self, argv, timeout=None):
        env = dict(os.environ, XDG_RUNTIME_DIR=self.runtime_dir, WAYLAND_DISPLAY=self.wayland_display)
        return _call(argv, env, timeout)

    def windows(self):
        """{sway id: {"title", "app_id"}}, or None when the query failed."""
        done = self._run(["swaymsg", "-s", self._sock, "-t", "get_tree"])
        if done is None or done.returncode:
            return None
        found, nodes = {}, [json.loads(done.stdout)]
        while nodes:
            node = nodes.pop()
            if node.get("pid") and node.get("type") in ("con", "floating_con"):
                found[node["id"]] = {"title": clean(node.get("name") or ""),
                                     "app_id": clean(node.get("app_id") or "")}
            nodes += node.get("nodes", []) + node.get("floating_nodes", [])
        return found

    def screenshot(self, path):
        done = self._run(["grim", str(path)], SHOT_TIMEOUT)
        return str(path) if done is not None and done.returncode == 0 else None

    def stop(self):
        if self._proc:
            ask = lambda: self._sock and self._proc.poll() is None and self._run(["swaymsg", "-s", self._sock, "exit"])
            _end(self._proc, ask, self._proc.terminate, self._proc.kill)
            self._proc = self._sock = None
        if self.runtime_dir:
            shutil.rmtree(self.runtime_dir, ignore_errors=True)


def _unescape(text):
    """xprop writes a class with control characters as octal, quotes and backslashes escaped."""
    return re.sub(r"\\([0-7]{3}|.)", lambda m: chr(int(m[1], 8)) if len(m[1]) == 3 else m[1], text)


def _title(said):
    """_NET_WM_NAME is UTF-8. WM_NAME counts only without it: Darling writes UTF-8 there too, others Latin-1. Both are
    read as bytes, because as text xprop converts them and writes a newline the same way as a literal \012."""
    for name, other in (("_NET_WM_NAME", None), ("WM_NAME", "latin-1")):
        found = re.search(rf"(?m)^{name} = (.*)$", said)
        if found:
            raw = bytes(int(byte, 16) for byte in found[1].split(", ") if byte)
            try:
                return raw.decode()
            except UnicodeDecodeError:
                return raw.decode(other or "utf-8", "replace")
    return ""


def _write_cookie(path):
    """An Xauthority file with a new cookie for any display of any host: family "wild", no address, no number."""
    fields = (b"", b"", b"MIT-MAGIC-COOKIE-1", secrets.token_bytes(16))
    with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as f:
        f.write(struct.pack(">H", 0xFFFF) + b"".join(struct.pack(">H", len(x)) + x for x in fields))


def _x_files(number):
    """The lock and socket of display :number, and the name a server may hold while making the socket."""
    socket = f"{X_TMP}/.X11-unix/X{number}"
    return f"{X_TMP}/.X{number}-lock", socket, socket + "_"


def _owner(lock):
    """The pid an X lock names, or None."""
    try:
        with _open_guest(lock) as f:
            return int(f.read(32))
    except (OSError, ValueError):
        return None


class XvfbDisplay(_Display):
    """Context manager for a private Xvfb on the first free display from :200. Clients need the cookie in the
    file authority, which only this user can read: other users of the computer can reach the socket."""

    # A client that grabs the server holds a screenshot up as long as a query.
    shots_need_windows = True

    def __init__(self, log_dir, size):
        super().__init__(log_dir, size)
        self.display = self.authority = self._number = self._auth_dir = None
        self._earlier = set()  # the running watch's
        self._deadline = 0  # of the last look
        self._answers = {}  # listed id: whether it was a window when last asked

    def __enter__(self):
        log_path = self.log_dir / "xvfb.log"
        try:
            self._auth_dir = tempfile.mkdtemp(prefix="dr-x-", dir=os.environ.get("XDG_RUNTIME_DIR"))
            self.authority = os.path.join(self._auth_dir, "Xauthority")
            _write_cookie(self.authority)
            with open(log_path, "wb") as log:
                for number in range(FIRST_NUMBER, FIRST_NUMBER + NUMBERS):
                    # Whatever is there may be another server's: it is left alone.
                    if not any(map(os.path.lexists, _x_files(number))) and self._start(number, log):
                        return self
            raise DisplayError(f"no private X server started, see {log_path}")
        except BaseException:
            self.stop()
            raise

    def _start(self, number, log):
        """False when Xvfb exited, so that the next number may be tried."""
        # Never -displayfd: with it Xvfb ignores a live lock and replaces the socket of a running server.
        self._number = number
        # Without -noreset the server resets when its last client leaves, and refuses whoever connects just then.
        argv = ["Xvfb", f":{number}", "-screen", "0", f"{self.size}x24", "-noreset", "-nolisten", "tcp",
                "-auth", self.authority]
        self._proc = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=log, stderr=log)
        lock, socket, _ = _x_files(number)
        deadline = time.monotonic() + START_TIMEOUT
        while self._proc.poll() is None:
            if _owner(lock) == self._proc.pid and os.path.exists(socket):
                self.display = f":{number}"
                return True
            if time.monotonic() > deadline:
                raise DisplayError(f"Xvfb :{number} did not get ready, see {self.log_dir / 'xvfb.log'}")
            time.sleep(0.05)
        self._remove_files()
        return False

    def _x(self, tool, *args):
        """None when the tool did not end within what is left of the look's time."""
        left = self._deadline - time.monotonic()
        return self._client(tool, args, left) if left > 0 else None

    def _client(self, tool, args, timeout):
        env = dict(os.environ, LC_ALL="C.UTF-8", XAUTHORITY=self.authority)
        return _call([tool, "-display", self.display, *args], env, timeout)

    def windows(self):
        """{X id: {"title", "app_id"}} of the root's viewable children, menus too. No window manager runs, so these
        are the apps' own windows. None when a query failed or the look took too long. Of more than MAX_IDS ids only
        that many are asked."""
        self._deadline = time.monotonic() + LOOK_TIMEOUT
        listed = self._x("xwininfo", "-root", "-children")
        if listed is None or listed.returncode:
            return None
        text = listed.stdout.decode("utf-8", "replace")
        root = re.search(r"Window id: (0x[0-9a-f]+)", text)
        found = {}
        # Only ids are taken from the list: a title may hold a newline and so forge a row.
        # A forged id 0 would make xwininfo wait for a click.
        ids = [i for i in dict.fromkeys(re.findall(r"(?m)^\s+(0x[0-9a-f]+) ", text))
               if int(i, 16) and not (root and i == root[1])]
        self._answers = {i: self._answers[i] for i in ids if i in self._answers}
        # The list is newest first, and a title can forge rows anywhere in it. So ids never asked go first, then the
        # windows, and last the ids that were no window.
        rank = {None: 0, True: 1, False: 2}
        asked = set(sorted(ids, key=lambda i: rank[self._answers.get(i)])[:MAX_IDS])
        for ident in ids:
            if ident not in asked:
                continue
            about = self._x("xwininfo", "-id", ident)
            if about is None or about.returncode:
                if about and GONE.search(about.stderr):
                    self._answers[ident] = False
                    continue
                return None
            self._answers[ident] = True
            # The title comes first in this output, so the last match is the server's own field.
            fields = dict(re.findall(r"(?m)^\s*(Width|Height|Map State): (\w+)", about.stdout.decode("utf-8", "replace")))
            if fields.get("Map State") != "IsViewable" or int(fields["Width"]) * int(fields["Height"]) <= 1:
                continue
            as_bytes = [arg for name in ("_NET_WM_NAME", "WM_NAME") for arg in ("-f", name, "8x", " = $0+\n")]
            named = self._x("xprop", "-id", ident, "-notype", *as_bytes, "_NET_WM_NAME", "WM_NAME", "WM_CLASS")
            if named is None or named.returncode:
                if named and GONE.search(named.stderr):
                    self._answers[ident] = False
                    continue
                return None
            said = named.stdout.decode("utf-8", "replace")
            kind = re.search(r'(?m)^WM_CLASS = "(?:\\.|[^"\\])*", "((?:\\.|[^"\\])*)"', said)
            found[ident] = {"title": clean(_title(said)), "app_id": clean(_unescape(kind[1])) if kind else ""}
        # X gives a later client the ids of an earlier one, so an id that is gone is nobody's. One not asked is not gone.
        there = {i for i in ids if i not in asked or self._answers[i]}
        self._seen &= there
        self._earlier &= there
        return found

    def look_between(self, still_idle):
        """A look while no X11 app is watched. What is open while no app runs at all is no later app's; still_idle()
        says after the look whether that was so, as an app may have started during it."""
        found = self.windows()
        if found and still_idle():
            self._seen.update(found)

    def screenshot(self, path):
        done = self._client("import", ["-window", "root", str(path)], SHOT_TIMEOUT)
        return str(path) if done is not None and done.returncode == 0 else None

    def watch_app(self, *args, **more):
        failed = self.windows() is None
        watch = super().watch_app(*args, **more)
        watch.skip_tick = failed  # one failed look has been waited out already
        watch.failed_looks = int(failed)
        self._earlier = watch._earlier
        return watch

    def _remove_files(self):
        """A server that was killed or crashed leaves its files behind. They are ours only while the lock still names
        our process, and that one is reaped."""
        lock, socket, _ = _x_files(self._number)
        if self._proc.returncode is not None and _owner(lock) == self._proc.pid:
            for path in (socket, lock):
                with contextlib.suppress(FileNotFoundError):
                    os.unlink(path)

    def stop(self):
        if self._proc:
            _end(self._proc, self._proc.terminate, self._proc.kill)
            self._remove_files()
            self._proc = None
        if self._auth_dir:
            shutil.rmtree(self._auth_dir, ignore_errors=True)


class LogText:
    """Looks for text in a log an app writes, reading only what was added since the last look. Like the evidence
    code it follows no symlink and reads regular files only."""

    def __init__(self, path, text):
        self._path, self._needle = path, text.encode("utf-8", "surrogatepass")
        self._offset, self._tail = 0, b""
        self._read = 0

    def look(self):
        try:
            with _open_guest(self._path) as f:
                if os.fstat(f.fileno()).st_size < self._offset:  # truncated or replaced: from the start again
                    self._offset, self._tail = 0, b""
                f.seek(self._offset)
                data = f.read(min(MAX_LOOK, MAX_READ - self._read))
        except OSError:
            return False
        self._offset += len(data)
        self._read += len(data)
        window = self._tail + data
        self._tail = window[max(len(window) - len(self._needle) + 1, 0):]  # the text may be split over two looks
        return self._needle in window

    def search(self):
        """Looks on to the end of the file as long as it is now. None: MAX_READ came first, so it is not known."""
        try:
            size = os.lstat(self._path).st_size
        except OSError:
            return False
        if any(self.look() for _ in range(min(size, MAX_READ) // MAX_LOOK + 1)):
            return True
        return None if self._read >= MAX_READ and self._offset < size else False


class AppWatch:
    def __init__(self, display, shot_prefix, late_after, earlier, logs):
        self._display, self._prefix = display, shot_prefix
        self._late_at = time.monotonic() + late_after
        self._earlier = earlier
        self.first_window = None
        self.windows = []
        self.windows_late = None  # all open when the late screenshot was due
        self.screenshots = {"first": None, "late": None, "marker": None}
        self.failed_looks = 0
        self.logs, self.marker_seen = logs, False
        self._late_due = self.skip_tick = False
        self._tries = dict.fromkeys(self.screenshots, 0)

    def tick(self):
        if self.skip_tick:
            self.skip_tick = False
            return
        current = self._display.windows()
        if current is None:
            self.failed_looks += 1
            if self._display.shots_need_windows:
                return
        for key, window in (current or {}).items():
            if key in self._earlier:
                continue
            self._display._seen.add(key)
            if window not in self.windows and len(self.windows) < MAX_LISTED:
                self.windows.append(window)
            if self.first_window is None:
                self.first_window = {"epoch": int(time.time()), **window}
        if not self._late_due and time.monotonic() >= self._late_at:
            self._late_due = True
            self.windows_late = None if current is None else list(current.values())[:MAX_LISTED]
        self.marker_seen = self.marker_seen or any(log.look() for log in self.logs)
        self._shoot(first=self.first_window, late=self._late_due, marker=self.marker_seen)

    def _shoot(self, **due):
        """Takes the screenshots that are due and missing; one that failed is tried again at a later tick."""
        for kind, wanted in due.items():
            if wanted and self.screenshots[kind] is None and self._tries[kind] < SHOT_TRIES:
                self._tries[kind] += 1
                self.screenshots[kind] = self._display.screenshot(f"{self._prefix}.{kind}.png")
                if self.screenshots[kind] is None:
                    break  # what holds one up would likely hold up the next one too
