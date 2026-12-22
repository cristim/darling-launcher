"""A private headless sway, and for X11 apps a private Xvfb, for one run: window list and screenshots."""
import contextlib
import json
import os
import shutil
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


class DisplayError(Exception):
    pass


def require_tools(tools):
    missing = [t for t in tools if not shutil.which(t)]
    if missing:
        raise DisplayError(f"missing tool: {', '.join(missing)}")


def _call(argv, env):
    try:
        return subprocess.run(argv, env=env, capture_output=True, timeout=CALL_TIMEOUT)
    except subprocess.TimeoutExpired:
        return None


def _end(proc, *steps):
    """Takes each step and gives proc 2 s to end; True when it took the last one."""
    for step in steps:
        step()
        try:
            proc.wait(2)
            return step == steps[-1]
        except subprocess.TimeoutExpired:
            pass
    return True


class _Display:
    """What a watched display has in common. size is "WxH"; the server's files go to log_dir."""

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

    def watch_app(self, shot_prefix, late_after):
        """Call when an app starts; windows seen for earlier apps are not its own."""
        return AppWatch(self, str(shot_prefix), late_after, set(self._seen))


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

    def _run(self, argv):
        return _call(argv, dict(os.environ, XDG_RUNTIME_DIR=self.runtime_dir, WAYLAND_DISPLAY=self.wayland_display))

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
        done = self._run(["grim", str(path)])
        return str(path) if done is not None and done.returncode == 0 else None

    def stop(self):
        if self._proc:
            ask = lambda: self._sock and self._proc.poll() is None and self._run(["swaymsg", "-s", self._sock, "exit"])
            _end(self._proc, ask, self._proc.terminate, self._proc.kill)
            self._proc = self._sock = None
        if self.runtime_dir:
            shutil.rmtree(self.runtime_dir, ignore_errors=True)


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
    """Context manager for a private Xvfb on the first free display from :200. It takes no cookie, so any user of
    this computer can connect."""

    def __init__(self, log_dir, size):
        super().__init__(log_dir, size)
        self.display = self._number = None

    def __enter__(self):
        log_path = self.log_dir / "xvfb.log"
        try:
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
        self._proc = subprocess.Popen(["Xvfb", f":{number}", "-screen", "0", f"{self.size}x24", "-nolisten", "tcp"],
                                      stdin=subprocess.DEVNULL, stdout=log, stderr=log)
        lock, socket, _ = _x_files(number)
        deadline = time.monotonic() + START_TIMEOUT
        while self._proc.poll() is None:
            if _owner(lock) == self._proc.pid and os.path.exists(socket):
                self.display = f":{number}"
                return True
            if time.monotonic() > deadline:
                raise DisplayError(f"Xvfb :{number} did not get ready, see {self.log_dir / 'xvfb.log'}")
            time.sleep(0.05)
        return False

    def stop(self):
        proc, self._proc = self._proc, None
        # A killed server leaves its files behind. They are ours only while the lock still names our reaped process.
        if proc and _end(proc, proc.terminate, proc.kill) and proc.returncode is not None:
            lock, socket, _ = _x_files(self._number)
            if _owner(lock) == proc.pid:
                for path in (socket, lock):
                    with contextlib.suppress(FileNotFoundError):
                        os.unlink(path)


class AppWatch:
    def __init__(self, display, shot_prefix, late_after, earlier):
        self._display, self._prefix = display, shot_prefix
        self._late_at = time.monotonic() + late_after
        self._earlier = earlier
        self.first_window = None
        self.windows = []
        self.screenshots = {"first": None, "late": None}
        self._tried_late = False

    def tick(self):
        current = self._display.windows()
        for key, window in (current or {}).items():
            if key in self._earlier:
                continue
            self._display._seen.add(key)
            if window not in self.windows and len(self.windows) < 64:
                self.windows.append(window)
            if self.first_window is None:
                self.first_window = {"epoch": int(time.time()), **window}
                self.screenshots["first"] = self._display.screenshot(self._prefix + ".first.png")
        if not self._tried_late and time.monotonic() >= self._late_at:
            self._tried_late = True
            self.screenshots["late"] = self._display.screenshot(self._prefix + ".late.png")
