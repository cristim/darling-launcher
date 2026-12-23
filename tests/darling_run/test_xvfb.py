"""XvfbDisplay against stand-in tools; test_xvfb_real.py has the real ones."""
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run import display  # noqa: E402

# FAKE_XVFB: "exit:N,..." numbers it exits at, "stubborn" ignores TERM, "mute" never gets ready, "crash" leaves its
# files and dies at number 200, "foreign" writes a lock that names another pid.
XVFB = """#!/usr/bin/env python3
import os, signal, sys, time
top, mode, number = os.environ["FAKE_X_TMP"], os.environ.get("FAKE_XVFB", ""), sys.argv[1][1:]
open(top + "/argv", "a").write(" ".join(sys.argv[1:]) + "\\n")
open(top + "/pid", "w").write(str(os.getpid()))
if mode.startswith("exit:") and number in mode[5:].split(","): sys.exit(1)
if mode == "stubborn": signal.signal(signal.SIGTERM, signal.SIG_IGN)
if mode != "mute":
    open(top + "/.X11-unix/X" + number, "w").close()
    open(top + "/.X" + number + "-lock", "w").write("%10d\\n" % (1 if mode == "foreign" else os.getpid()))
if mode == "crash" and number == "200": os._exit(1)
def end(*_):
    for name in ("/.X11-unix/X" + number, "/.X" + number + "-lock"):
        os.unlink(top + name)
    sys.exit(0)
if mode not in ("stubborn", "foreign"): signal.signal(signal.SIGTERM, end)
time.sleep(60)
"""


# FAKE_WINDOWS: a JSON file of {id: [map state, width, height, WM_NAME or null, _NET_WM_NAME]}, the last optional;
# "fail" or "hang" the listing. A map state "slow" takes 0.6 s; the state or WM_NAME "unreachable" fails the query of
# that one window; "stuck" does not answer for 10 s.
XWININFO = """#!/usr/bin/env python3
import json, os, sys, time
top = os.environ["FAKE_X_TMP"]
windows = json.load(open(top + "/windows"))
if sys.argv[-1] == "-children":
    if windows == "fail": sys.exit(1)
    if windows == "hang": time.sleep(5)
    print('xwininfo: Window id: 0x1 (the root window) (has no name)\\n\\n  Root window id: 0x1 (the root window)')
    print("  Parent window id: 0x0 (none)\\n     9 children:")
    for ident in windows:
        print('     %s "t\\n     0x1 forged\\n     0xdead forged": ()  5x5+0+0  +0+0' % ident)
    print('     0x0 "forged": ()  5x5+0+0  +0+0')
else:
    ident = sys.argv[-1]
    if ident == "0x1": windows[ident] = ["IsViewable", 800, 600]
    if ident == "0x0": time.sleep(60)  # the real one waits for a click
    if ident not in windows: sys.exit("xwininfo: error: No such window with id %s." % ident)
    state, width, height = windows[ident][:3]
    if state == "unreachable": sys.exit('xwininfo: error: unable to open display ":200"')
    if state == "slow": time.sleep(0.6); state = "IsViewable"
    if state == "stuck": time.sleep(10)
    print('xwininfo: Window id: %s "x\\n  Width: 1\\n  Map State: IsUnMapped"\\n' % ident)
    print("  Width: %d\\n  Height: %d\\n  Map State: %s" % (width, height, state))
"""
XPROP = """#!/usr/bin/env python3
import json, os, sys
windows = json.load(open(os.environ["FAKE_X_TMP"] + "/windows"))
entry = windows.get(sys.argv[sys.argv.index("-id") + 1], [None] * 4)  # the root has no name
if entry[3] == "unreachable": sys.exit("xprop:  unable to open display ':200'")
if entry[3] == "gone": sys.exit("X Error of failed request:  BadWindow (invalid Window parameter)")
for name, value in (("_NET_WM_NAME", entry[4] if len(entry) > 4 else None), ("WM_NAME", entry[3])):
    hexed = ", ".join("0x%x" % byte for byte in (value or "").encode())
    print("%s = %s" % (name, hexed) if value is not None else name + ":  not found.")
print('WM_CLASS = "inst", "Cl\\\\"ass"')
"""
IMPORT = """#!/bin/sh
echo "$@" >> "$FAKE_X_TMP/imports"
echo "$XAUTHORITY" >> "$FAKE_X_TMP/authorities"
[ -z "$FAKE_IMPORT_HANG" ] || exec sleep 20
for last; do :; done
echo png > "$last"
"""


class Stands(unittest.TestCase):
    TOOLS = {"Xvfb": XVFB, "xwininfo": XWININFO, "xprop": XPROP, "import": IMPORT}

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.dir = Path(temporary.name)
        self.x = self.dir / "x"
        (self.x / ".X11-unix").mkdir(parents=True)
        (self.dir / "bin").mkdir()
        for name, body in self.TOOLS.items():
            (self.dir / "bin" / name).write_text(body)
            (self.dir / "bin" / name).chmod(0o755)
        for patch in (mock.patch.dict(os.environ, {"PATH": f"{self.dir}/bin:{os.environ['PATH']}",
                                                   "FAKE_X_TMP": str(self.x),
                                                   "XDG_RUNTIME_DIR": str(self.dir)}),
                      mock.patch.object(display, "X_TMP", str(self.x))):
            patch.start()
            self.addCleanup(patch.stop)

    def server(self):
        return display.XvfbDisplay(self.dir, "800x600")

    def files(self):
        return sorted(str(p.relative_to(self.x)) for p in self.x.rglob("*X*") if p.name != ".X11-unix")


class ServerTest(Stands):
    def test_a_fixed_number_and_no_tcp(self):
        with self.server() as server:
            proc = server._proc
            self.assertEqual((server.display, server.alive()), (":200", True))
        self.assertEqual((self.x / "argv").read_text(),
                         f":200 -screen 0 800x600x24 -noreset -nolisten tcp -auth {server.authority}\n")
        self.assertFalse(os.path.exists(os.path.dirname(server.authority)))
        self.assertEqual((proc.returncode, self.files()), (0, []))

    def test_a_taken_number_is_skipped_and_nothing_of_another_server_removed(self):
        os.symlink("nowhere", self.x / ".X200-lock")
        (self.x / ".X11-unix/X201").write_text("theirs")
        (self.x / ".X11-unix/X202_").write_text("")
        with mock.patch.dict(os.environ, {"FAKE_XVFB": "exit:203"}), self.server() as server:
            self.assertEqual(server.display, ":204")
        self.assertEqual((self.x / "argv").read_text().split("\n")[0].split()[0], ":203")
        self.assertEqual(self.files(), [".X11-unix/X201", ".X11-unix/X202_", ".X200-lock"])

    def test_no_number_left(self):
        with mock.patch.object(display, "NUMBERS", 2), mock.patch.dict(os.environ, {"FAKE_XVFB": "exit:200,201"}):
            with self.assertRaisesRegex(display.DisplayError, "no private X server started, see .*xvfb.log"):
                self.server().__enter__()
        self.assertEqual(len((self.x / "argv").read_text().splitlines()), 2)

    def test_a_server_that_never_gets_ready_is_stopped(self):
        with mock.patch.object(display, "START_TIMEOUT", 1.0), mock.patch.dict(os.environ, {"FAKE_XVFB": "mute"}):
            with self.assertRaisesRegex(display.DisplayError, "Xvfb :200 did not get ready"):
                self.server().__enter__()
        self.assertFalse(os.path.exists(f"/proc/{(self.x / 'pid').read_text()}"))

    def test_a_lock_that_names_another_process_is_not_ready(self):
        with mock.patch.object(display, "START_TIMEOUT", 1.0), mock.patch.dict(os.environ, {"FAKE_XVFB": "foreign"}):
            with self.assertRaisesRegex(display.DisplayError, "Xvfb :200 did not get ready"):
                self.server().__enter__()
        self.assertEqual(self.files(), [".X11-unix/X200", ".X200-lock"])

    def test_each_server_has_a_cookie_of_its_own_gone_after_a_failed_start_too(self):
        files = []
        for _ in range(2):
            with self.server() as server:
                self.assertEqual(os.stat(server.authority).st_mode & 0o777, 0o600)
                self.assertEqual(os.stat(os.path.dirname(server.authority)).st_mode & 0o777, 0o700)
                data = Path(server.authority).read_bytes()
                self.assertEqual(data[:-16], b"\xff\xff\0\0\0\0\0\x12MIT-MAGIC-COOKIE-1\0\x10")
                files.append(data[-16:])
        self.assertNotEqual(*files)
        failed = self.server()
        with mock.patch.object(display, "NUMBERS", 1), mock.patch.dict(os.environ, {"FAKE_XVFB": "exit:200"}):
            with self.assertRaises(display.DisplayError):
                failed.__enter__()
        self.assertFalse(os.path.exists(os.path.dirname(failed.authority)))
        self.assertNotIn(files[0].hex(), (self.dir / "xvfb.log").read_text())

    def test_a_killed_server_has_its_files_removed_only_while_the_lock_names_it(self):
        with mock.patch.dict(os.environ, {"FAKE_XVFB": "stubborn"}):
            with self.server() as server:
                proc = server._proc
            self.assertEqual((proc.returncode, self.files()), (-9, []))
            with self.server():
                (self.x / ".X200-lock").write_text("%10d\n" % os.getpid())  # another server's by now
        self.assertEqual(self.files(), [".X11-unix/X200", ".X200-lock"])

    def test_a_server_that_died_by_itself_leaves_nothing_but_another_ones_files_stay(self):
        for sig in (signal.SIGKILL, signal.SIGSEGV):
            with self.server() as server:
                server._proc.send_signal(sig)
                server._proc.wait(5)
            self.assertEqual(self.files(), [], sig)
        with self.server() as server:
            server._proc.kill()
            server._proc.wait(5)
            (self.x / ".X200-lock").write_text("%10d\n" % os.getpid())
        self.assertEqual(self.files(), [".X11-unix/X200", ".X200-lock"])

    def test_the_files_of_a_server_that_could_not_be_reaped_stay(self):
        with mock.patch.object(display, "_end"):  # as when even SIGKILL does not end it in time
            with self.server() as server:
                proc = server._proc
        self.addCleanup(proc.wait)
        self.addCleanup(proc.kill)
        self.assertEqual(self.files(), [".X11-unix/X200", ".X200-lock"])

    def test_a_server_that_dies_while_it_starts_leaves_nothing(self):
        with mock.patch.dict(os.environ, {"FAKE_XVFB": "crash"}), self.server() as server:
            self.assertEqual((server.display, self.files()), (":201", [".X11-unix/X201", ".X201-lock"]))

    def test_an_error_in_the_block_stops_the_server(self):
        with self.assertRaises(KeyboardInterrupt), self.server() as server:
            proc = server._proc
            raise KeyboardInterrupt
        self.assertIsNotNone(proc.returncode)


class WindowTest(Stands):
    def show(self, windows):
        (self.x / "windows").write_text(json.dumps(windows))

    def test_only_viewable_windows_larger_than_a_point_each_asked_by_itself(self):
        self.show({"0x10": ["IsViewable", 5, 5, 'a "q" \\101 b\nc é'], "0x11": ["IsUnMapped", 5, 5, "hidden"],
                   "0x12": ["IsViewable", 1, 1, "dot"], "0x13": ["IsViewable", 1, 9, None]})
        with self.server() as server:
            self.assertEqual(server.windows(), {"0x10": {"title": 'a "q" \\101 bc é', "app_id": 'Cl"ass'},
                                                "0x13": {"title": "", "app_id": 'Cl"ass'}})
            shot = server.screenshot(self.dir / "s.png")
        self.assertEqual(shot, str(self.dir / "s.png"))
        self.assertEqual((self.x / "imports").read_text(), f"-display :200 -window root {shot}\n")
        self.assertEqual((self.x / "authorities").read_text(), f"{server.authority}\n")

    def test_what_opens_while_no_app_runs_belongs_to_no_later_app(self):
        one, two = ["IsViewable", 5, 5, "one"], ["IsViewable", 5, 5, "two"]
        with self.server() as server:
            self.show({"0x10": one})
            first = server.watch_app(self.dir / "a", late_after=60)
            first.tick()
            self.show({"0x20": two})  # left behind by the first app; its own window is gone
            server.look_between(lambda: True)
            second = server.watch_app(self.dir / "b", late_after=60)
            second.tick()
            self.assertIsNone(second.first_window)
            # Opened before the second app's first look, one of them with the first app's id.
            self.show({"0x10": one, "0x20": two, "0x30": two})
            second.tick()
            self.assertEqual([w["title"] for w in second.windows], ["one", "two"])
            # An app started during the look: nothing of it is counted as earlier.
            self.show({"0x40": one})
            server.look_between(lambda: False)
            third = server.watch_app(self.dir / "c", late_after=60)
            third.tick()
            self.assertEqual(third.first_window["title"], "one")

    def test_only_an_answer_that_the_window_is_not_there_means_gone(self):
        self.show({"0x10": ["IsViewable", 5, 5, "gone"], "0x11": ["IsViewable", 5, 5, "here"]})
        with self.server() as server:
            server._seen.update(("0x10", "0x11"))
            self.assertEqual(list(server.windows()), ["0x11"])
            self.assertEqual(server._seen, {"0x11"})

    def test_the_queries_of_one_look_share_its_time(self):
        # Two that answer in 0.6 s each, then one that does not: it gets what is left, not the whole time again.
        self.show({"0x10": ["slow", 5, 5, "s"], "0x11": ["slow", 5, 5, "s"], "0x12": ["stuck", 5, 5, "s"]})
        with self.server() as server, mock.patch.object(display, "LOOK_TIMEOUT", 2.0):
            server._seen.add("0x99")
            began = time.monotonic()
            self.assertIsNone(server.windows())
            self.assertLess(time.monotonic() - began, 2.8)
            self.assertEqual(server._seen, {"0x99"})

    def listing(self, server, ids, windows):
        """server answers from ids, the list as xwininfo gives it, and windows, the ids that are windows."""
        def answer(tool, *args):
            if args[0] == "-root":
                out = "".join(f"     {i} (has no name)\n" for i in ids)
            elif args[1] not in windows:
                return subprocess.CompletedProcess([], 1, b"", b"No such window")
            else:
                out = "Width: 5\n Height: 5\n Map State: IsViewable\n" if tool == "xwininfo" else ""
            return subprocess.CompletedProcess([], 0, out.encode(), b"")

        patch = mock.patch.object(server, "_x", answer)
        patch.start()
        self.addCleanup(patch.stop)

    def test_of_more_than_256_ids_the_newest_are_asked_first_and_the_rest_are_not_gone(self):
        ids = [hex(n) for n in range(0x100, 0x100 + 300)]
        server = self.server()
        self.listing(server, ids, set(ids))
        server._seen.update((ids[-1], "0x99"))
        self.assertEqual(list(server.windows()), ids[:256])
        self.assertEqual(server._seen, {ids[-1]})
        self.assertEqual(list(server.windows()), ids[:212] + ids[256:])

    def test_forged_rows_hide_no_window(self):
        forged = [hex(n) for n in range(0x1000, 0x1000 + 260)]
        ids, windows = ["0xf0"] + forged, {"0xf0"}  # 0xf0: the window whose title forges them
        server = self.server()
        self.listing(server, ids, windows)
        watch = server.watch_app(self.dir / "a", 60)
        watch._display.screenshot = lambda path: path
        ids.append("0xa0")  # listed behind every forged row
        windows.add("0xa0")
        watch.tick()
        self.assertIsNotNone(watch.first_window)
        for _ in range(3):
            self.assertEqual(list(server.windows()), ["0xf0", "0xa0"])

    def test_a_row_forged_many_times_counts_once(self):
        server = self.server()
        self.listing(server, ["0xdead"] * 300 + ["0xa0"], {"0xa0"})
        self.assertEqual(list(server.windows()), ["0xa0"])

    def test_a_failed_look_takes_no_screenshot_and_the_next_one_does(self):
        self.show("fail")
        with self.server() as server:
            watch = server.watch_app(self.dir / "a", 0, "text", [str(self.dir / "log")])
            (self.dir / "log").write_text("text")
            watch.tick()  # skipped: the look of watch_app failed
            watch.tick()
            self.assertEqual((set(watch.screenshots.values()), watch.windows_late, watch.marker_seen),
                             ({None}, None, False))
            self.assertFalse((self.x / "imports").exists())
            self.show({"0x10": ["IsViewable", 5, 5, "one"]})
            self.assertEqual(watch.failed_looks, 2)  # that of watch_app and one tick
            watch.tick()
            self.assertEqual(watch.failed_looks, 2)
            self.assertNotIn(None, watch.screenshots.values())
            self.assertEqual(watch.windows_late[0]["title"], "one")

    def test_a_server_that_does_not_answer_holds_an_app_start_up_for_one_look(self):
        self.show("hang")
        with self.server() as server, mock.patch.object(display, "LOOK_TIMEOUT", 1.0):
            began = time.monotonic()
            server.watch_app(self.dir / "a", 0).tick()
            self.assertLess(time.monotonic() - began, 1.8)

    def test_net_wm_name_comes_first_and_wm_name_only_without_it(self):
        self.show({"0x10": ["IsViewable", 5, 5, "old", "new é"], "0x11": ["IsViewable", 5, 5, "old", ""],
                   "0x12": ["IsViewable", 5, 5, "é"]})
        with self.server() as server:
            self.assertEqual([w["title"] for w in server.windows().values()], ["new é", "", "é"])

    def test_a_screenshot_has_its_own_time_apart_from_the_looks(self):
        self.show({})
        with self.server() as server:
            server.windows()
            server._deadline = 0  # the look used all of its time
            self.assertIsNotNone(server.screenshot(self.dir / "s.png"))
            with mock.patch.object(display, "SHOT_TIMEOUT", 1.0), mock.patch.dict(os.environ, {"FAKE_IMPORT_HANG": "1"}):
                began = time.monotonic()
                self.assertIsNone(server.screenshot(self.dir / "t.png"))
                self.assertLess(time.monotonic() - began, 5)

    def test_an_id_that_is_gone_is_new_again_but_a_failed_query_drops_nothing(self):
        one, two = ["IsViewable", 5, 5, "one"], ["IsViewable", 5, 5, "two"]
        self.show({})
        with self.server() as server:
            first = server.watch_app(self.dir / "a", late_after=60)
            self.show({"0x10": one})
            first.tick()
            for failure in ("fail", "hang", {"0x10": ["unreachable", 5, 5]},
                            {"0x10": ["IsViewable", 5, 5, "unreachable"]}):
                self.show(failure)
                with mock.patch.object(display, "LOOK_TIMEOUT", 1.0):
                    self.assertIsNone(server.windows(), failure)
            # 0x10 stayed known: it is not the next app's.
            self.show({"0x10": one})
            second = server.watch_app(self.dir / "b", late_after=60)
            second.tick()
            self.assertIsNone(second.first_window)
            # Gone and back while an app runs: a new window.
            self.show({})
            second.tick()
            self.show({"0x10": two})
            second.tick()
            self.assertEqual(second.first_window["title"], "two")
            # Gone between two apps, and back before the next tick.
            self.show({})
            third = server.watch_app(self.dir / "c", late_after=60)
            self.show({"0x10": one})
            third.tick()
            self.assertEqual(third.first_window["title"], "one")
            # Gone after the last poll of one app, seen only by the next app's watch_app.
            self.show({})
            fourth = server.watch_app(self.dir / "d", late_after=60)
            self.show({"0x10": two})
            fourth.tick()
            self.assertEqual(fourth.first_window["title"], "two")


if __name__ == "__main__":
    unittest.main()
