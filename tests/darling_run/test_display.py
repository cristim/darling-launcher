import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run.display import DisplayError, HeadlessDisplay  # noqa: E402

SWAY = """#!/usr/bin/env python3
import os, sys, time
if os.environ.get("FAKE_SWAY_FAIL"): sys.exit(1)
assert "DISPLAY" not in os.environ
run = os.environ["XDG_RUNTIME_DIR"]
for name in ("wayland-1.lock", "wayland-1", "sway-ipc.1.2.sock"):
    open(os.path.join(run, name), "w").close()
while not os.path.exists(os.path.join(run, "exit")): time.sleep(0.02)
"""
SWAYMSG = """#!/usr/bin/env python3
import os, sys
run = os.environ["XDG_RUNTIME_DIR"]
if sys.argv[-1] == "exit": open(os.path.join(run, "exit"), "w").close()
else: print(open(os.environ["FAKE_TREE"]).read())
"""
GRIM = """#!/bin/sh
echo png > "$1"
"""


def tree(*windows):
    nodes = ", ".join('{"id": %d, "pid": 5, "type": "con", "name": "%s", "app_id": "x"}' % w for w in windows)
    return '{"type": "root", "nodes": [{"type": "output", "nodes": [%s]}]}' % nodes


class DisplayTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.bin = self.dir / "bin"
        self.bin.mkdir()
        for name, body in (("sway", SWAY), ("swaymsg", SWAYMSG), ("grim", GRIM)):
            (self.bin / name).write_text(body)
            (self.bin / name).chmod(0o755)
        self.tree = self.dir / "tree.json"
        self.tree.write_text(tree())
        env = {"PATH": f"{self.bin}:{os.environ['PATH']}", "FAKE_TREE": str(self.tree),
               "XDG_RUNTIME_DIR": str(self.dir), "DISPLAY": ":0"}
        patch = mock.patch.dict(os.environ, env)
        patch.start()
        self.addCleanup(patch.stop)

    def test_first_window_ignores_the_previous_apps_and_cleans_up(self):
        with HeadlessDisplay(self.dir, "800x600") as display:
            runtime, proc = Path(display.runtime_dir), display._proc
            self.assertEqual(display.wayland_display, "wayland-1")
            first = display.watch_app(self.dir / "a", late_after=0)
            first.tick()
            self.assertIsNone(first.first_window)
            self.assertIsNotNone(first.screenshots["late"])
            self.tree.write_text(tree((10, "old\\u001b")))
            first.tick()
            self.assertEqual(first.first_window["title"], "old")
            self.assertEqual(first.screenshots["first"], str(self.dir / "a.first.png"))
            second = display.watch_app(self.dir / "b", late_after=60)
            second.tick()
            self.assertEqual((second.first_window, second.windows), (None, []))
            self.tree.write_text(tree((10, "old"), (11, "new")))
            second.tick()
            self.assertEqual(second.first_window["title"], "new")
            self.assertEqual(second.windows, [{"title": "new", "app_id": "x"}])
            self.assertIsNone(second.screenshots["late"])
        self.assertIn("resolution 800x600", (self.dir / "sway.conf").read_text())
        self.assertIsNotNone(proc.returncode)
        self.assertFalse(runtime.exists())

    def test_clear_reasons(self):
        with mock.patch.dict(os.environ, {"PATH": str(self.dir)}):
            with self.assertRaisesRegex(DisplayError, "missing tool: sway, swaymsg, grim"):
                HeadlessDisplay(self.dir, "8x8").__enter__()
        with mock.patch.dict(os.environ, {"FAKE_SWAY_FAIL": "1"}):
            display = HeadlessDisplay(self.dir, "8x8")
            with self.assertRaisesRegex(DisplayError, "did not start"):
                display.__enter__()
            self.assertFalse(Path(display.runtime_dir).exists())
        with self.assertRaises(DisplayError):
            HeadlessDisplay(self.dir, "8x8\nexec x")


if __name__ == "__main__":
    unittest.main()
