import os
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run.display import DisplayError, HeadlessDisplay, LogText  # noqa: E402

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
[ -z "$FAKE_GRIM_HANG" ] || exec sleep 20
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

    def test_one_screenshot_for_the_text_also_when_it_is_split_over_two_looks(self):
        log, errors, shots = self.dir / "log", self.dir / "stderr", []
        with HeadlessDisplay(self.dir, "8x8") as display, mock.patch.object(sys.modules[HeadlessDisplay.__module__], "MAX_LOOK", 8):
            display.screenshot = lambda path: shots.append(Path(path).name) or path
            watch = display.watch_app(self.dir / "a", 60, "néedle", [str(log), str(errors)])
            watch.tick()  # neither file is there yet
            log.write_bytes("12345né".encode()[:7])  # cut inside the two bytes of é
            watch.tick()
            self.assertEqual((watch.marker_seen, shots), (False, []))
            with open(log, "ab") as f:
                f.write("12345né".encode()[7:] + b"edle and more\n")
            for _ in range(2):
                watch.tick()
            self.assertEqual((watch.marker_seen, shots), (True, ["a.marker.png"]))
            self.assertEqual(watch.screenshots["marker"], str(self.dir / "a.marker.png"))
            with open(log, "a") as f:
                f.write("néedle\n")
            watch.tick()
            self.assertEqual(shots, ["a.marker.png"])
            errors.write_text("néedle")
            other = display.watch_app(self.dir / "b", 60, "néedle", [str(self.dir / "log2"), str(errors)])
            other.tick()
            self.assertEqual(shots, ["a.marker.png", "b.marker.png"])

    def test_the_text_is_looked_for_in_what_was_added_to_a_regular_file(self):
        log = self.dir / "log"
        text = LogText(str(log), "néedle")
        log.write_text("x" * 40)
        self.assertFalse(text.look())
        with open(log, "r+") as f:
            f.write("néedle")  # behind the offset: not read again
        self.assertFalse(text.look())
        log.write_text("néedle")  # shorter than what was read
        self.assertTrue(text.look())
        for make in (lambda p: p.symlink_to(log), os.mkfifo, Path.mkdir):
            path = self.dir / f"odd{len(list(self.dir.iterdir()))}"
            make(path)
            self.assertFalse(LogText(str(path), "néedle").look())
            self.assertFalse(LogText(str(path), "néedle").search())
        log.write_text("x" * 100 + "néedle")
        with mock.patch.object(sys.modules[LogText.__module__], "MAX_LOOK", 8):
            self.assertFalse(LogText(str(log), "néedle").look())
            self.assertTrue(LogText(str(log), "néedle").search())

    def test_at_most_64_mib_of_a_log_are_read_over_all_looks_and_the_last_read(self):
        log = self.dir / "log"
        log.write_bytes(b"")
        os.truncate(log, 1 << 30)  # sparse
        with open(log, "r+b") as f:
            f.seek((64 << 20) - 6)
            f.write(b"inside")
            f.write(b"beyond")
        inside, beyond = LogText(str(log), "inside"), LogText(str(log), "beyond")
        for text in (inside, beyond):
            self.assertFalse(text.look())  # a look reads 1 MiB
        self.assertIs(inside.search(), True)
        self.assertIsNone(beyond.search())
        self.assertEqual((beyond._read, beyond._offset), (64 << 20, 64 << 20))
        self.assertIsNone(beyond.search())
        self.assertFalse(beyond.look())
        os.truncate(log, 64 << 20)  # all of it read: known again
        self.assertIs(beyond.search(), False)

    def test_windows_late_are_the_ones_open_then(self):
        with HeadlessDisplay(self.dir, "8x8") as display:
            self.tree.write_text(tree((10, "old")))
            display.watch_app(self.dir / "a", 60).tick()
            watch = display.watch_app(self.dir / "b", 0)
            self.tree.write_text(tree((10, "old"), (11, "new")))
            watch.tick()
            self.tree.write_text(tree((10, "old"), (11, "new"), (12, "later")))
            watch.tick()  # the list is the one of when the screenshot was first due
            self.assertEqual(sorted(w["title"] for w in watch.windows_late), ["new", "old"])
            self.tree.write_text("not json")
            failed = display.watch_app(self.dir / "c", 0)
            with mock.patch.object(display, "windows", lambda: None):
                failed.tick()
            self.assertEqual((failed.windows_late, failed.screenshots["late"]), (None, str(self.dir / "c.late.png")))
            self.assertEqual((failed.failed_looks, watch.failed_looks), (1, 0))
            self.assertIsNone(display.watch_app(self.dir / "d", 60).windows_late)

    def test_a_screenshot_that_failed_is_tried_again_at_most_three_times(self):
        log, calls, failures = self.dir / "log", [], {"first": 2, "late": 9, "marker": 1}
        log.write_text("text")
        self.tree.write_text(tree((10, "w")))

        def shoot(path):
            kind = Path(path).name.split(".")[1]
            calls.append(kind)
            failures[kind] -= 1
            return path if failures[kind] < 0 else None

        with HeadlessDisplay(self.dir, "8x8") as display:
            display.screenshot = shoot
            watch = display.watch_app(self.dir / "a", 0, "text", [str(log)])
            for _ in range(10):
                watch.tick()
        # A failed one ends the tick's screenshots.
        self.assertEqual(calls, ["first", "first", "first", "late", "late", "late", "marker", "marker"])
        self.assertEqual({k: v and Path(v).name for k, v in watch.screenshots.items()},
                         {"first": "a.first.png", "late": None, "marker": "a.marker.png"})

    def test_a_screenshot_has_a_time_limit_of_its_own(self):
        module = sys.modules[HeadlessDisplay.__module__]
        with HeadlessDisplay(self.dir, "8x8") as display, mock.patch.object(module, "SHOT_TIMEOUT", 1.0), \
                mock.patch.dict(os.environ, {"FAKE_GRIM_HANG": "1"}):
            began = time.monotonic()
            self.assertIsNone(display.screenshot(self.dir / "s.png"))
            self.assertLess(time.monotonic() - began, 5)

    def test_the_window_lists_hold_64(self):
        many = {n: {"title": str(n), "app_id": "x"} for n in range(300)}
        with HeadlessDisplay(self.dir, "8x8") as display, mock.patch.object(display, "windows", lambda: many):
            watch = display.watch_app(self.dir / "a", 0)
            watch.tick()
        self.assertEqual((len(watch.windows), len(watch.windows_late)), (64, 64))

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
