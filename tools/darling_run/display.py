"""A private headless sway for one run: window list and screenshots."""
import json
import os
import shutil
import subprocess
import tempfile
import time
from pathlib import Path

from .evidence import clean

TOOLS = ("sway", "swaymsg", "grim")
START_TIMEOUT = 10.0
CALL_TIMEOUT = 15.0


class DisplayError(Exception):
    pass


class HeadlessDisplay:
    """Context manager. size is "WxH"; sway's config and log go to log_dir."""

    def __init__(self, log_dir, size):
        width, _, height = size.partition("x")
        if not (width.isdigit() and height.isdigit()):
            raise DisplayError(f"bad display size: {size!r}")
        self.log_dir, self.size = Path(log_dir), size
        self.runtime_dir = self.wayland_display = None
        self._sock = self._proc = None
        self._seen = set()

    def __enter__(self):
        missing = [t for t in TOOLS if not shutil.which(t)]
        if missing:
            raise DisplayError(f"missing tool: {', '.join(missing)}")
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

    def __exit__(self, *exc):
        self.stop()

    def alive(self):
        return self._proc is not None and self._proc.poll() is None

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
        env = dict(os.environ, XDG_RUNTIME_DIR=self.runtime_dir, WAYLAND_DISPLAY=self.wayland_display)
        try:
            return subprocess.run(argv, env=env, capture_output=True, timeout=CALL_TIMEOUT)
        except subprocess.TimeoutExpired:
            return None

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

    def watch_app(self, shot_prefix, late_after):
        """Call when an app starts; windows seen for earlier apps are not its own."""
        return AppWatch(self, str(shot_prefix), late_after, set(self._seen))

    def stop(self):
        if self._proc:
            if self._sock and self._proc.poll() is None:
                self._run(["swaymsg", "-s", self._sock, "exit"])
            for end in (lambda: None, self._proc.terminate, self._proc.kill):
                end()
                try:
                    self._proc.wait(2)
                    break
                except subprocess.TimeoutExpired:
                    pass
            self._proc = self._sock = None
        if self.runtime_dir:
            shutil.rmtree(self.runtime_dir, ignore_errors=True)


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
