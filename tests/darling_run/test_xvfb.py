"""XvfbDisplay against stand-in tools; test_xvfb_real.py has the real ones."""
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run import display  # noqa: E402

# FAKE_XVFB: "exit:N,..." numbers it exits at, "stubborn" ignores TERM, "mute" never gets ready.
XVFB = """#!/usr/bin/env python3
import os, signal, sys, time
top, mode, number = os.environ["FAKE_X_TMP"], os.environ.get("FAKE_XVFB", ""), sys.argv[1][1:]
open(top + "/argv", "a").write(" ".join(sys.argv[1:]) + "\\n")
open(top + "/pid", "w").write(str(os.getpid()))
if mode.startswith("exit:") and number in mode[5:].split(","): sys.exit(1)
if mode == "stubborn": signal.signal(signal.SIGTERM, signal.SIG_IGN)
if mode != "mute":
    open(top + "/.X11-unix/X" + number, "w").close()
    open(top + "/.X" + number + "-lock", "w").write("%10d\\n" % os.getpid())
def end(*_):
    for name in ("/.X11-unix/X" + number, "/.X" + number + "-lock"):
        os.unlink(top + name)
    sys.exit(0)
if mode != "stubborn": signal.signal(signal.SIGTERM, end)
time.sleep(60)
"""


class Stands(unittest.TestCase):
    TOOLS = {"Xvfb": XVFB}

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
                                                   "FAKE_X_TMP": str(self.x)}),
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
        self.assertEqual((self.x / "argv").read_text(), ":200 -screen 0 800x600x24 -nolisten tcp\n")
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

    def test_a_killed_server_has_its_files_removed_only_while_the_lock_names_it(self):
        with mock.patch.dict(os.environ, {"FAKE_XVFB": "stubborn"}):
            with self.server() as server:
                proc = server._proc
            self.assertEqual((proc.returncode, self.files()), (-9, []))
            with self.server():
                (self.x / ".X200-lock").write_text("%10d\n" % os.getpid())  # another server's by now
        self.assertEqual(self.files(), [".X11-unix/X200", ".X200-lock"])

    def test_an_error_in_the_block_stops_the_server(self):
        with self.assertRaises(KeyboardInterrupt), self.server() as server:
            proc = server._proc
            raise KeyboardInterrupt
        self.assertIsNotNone(proc.returncode)


if __name__ == "__main__":
    unittest.main()
