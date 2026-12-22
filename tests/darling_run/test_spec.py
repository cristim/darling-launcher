import os
import shlex
import subprocess
import sys
import tempfile
import time
import unittest
from dataclasses import replace
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
from darling_run.paths import guest_path  # noqa: E402
from darling_run.spec import GuestApp, read_records, write_spec  # noqa: E402

GUEST_SH = HERE.parents[1] / "tools/darling_run/guest.sh"


class SpecTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name) / "run dir $(x)"
        self.dir.mkdir()

    def script(self, name, body):
        path = self.dir / name
        path.write_text("#!/bin/bash\n" + body)
        path.chmod(0o755)
        return str(path)

    def app(self, ident, exe, args=(), env=None, bound=20):
        return GuestApp(ident, guest_path(exe), tuple(args), env or {}, bound,
                        guest_path(self.dir / f"{ident}.log"))

    def run_guest(self, apps, script=GUEST_SH, wrap=()):
        spec = self.dir / "spec"
        write_spec(spec, apps)
        out = self.dir / "guest.out"
        with open(out, "wb") as f:
            subprocess.run([*wrap, HERE / "fake_darling.py", "shell", "/bin/bash", guest_path(script),
                            guest_path(spec)], stdout=f, stderr=subprocess.DEVNULL, check=True, timeout=60)
        return read_records(out, [a.id for a in apps])

    def test_values_stay_literal_and_apps_run_in_turn(self):
        show = self.script("show app", 'printf "[%s]\\n" "$@" "$DARLING_X" "${DISPLAY-unset}"; '
                                       'echo err >&2; ulimit -c; exit 3\n')
        hostile = ["a b", "$(touch pwned)", "'\"", "", "line1\nline2", "*", "-n"]
        records = self.run_guest([
            self.app("one", show, hostile, {"DARLING_X": "`id` ;$HOME"}),
            self.app("two", str(self.dir / "absent")),
            self.app("three", self.script("ok", 'echo "${DARLING_X-clean}"\n'))])
        self.assertEqual((self.dir / "one.log").read_text(),
                         "".join(f"[{v}]\n" for v in hostile + ["`id` ;$HOME", "unset"]) + "err\n0\n")
        self.assertEqual((records["one"].rc, records["one"].timed_out), (3, False))
        self.assertLessEqual(records["one"].start, records["one"].end)
        self.assertTrue(records["two"].noexec)
        self.assertIsNone(records["two"].rc)
        self.assertEqual((self.dir / "three.log").read_text(), "clean\n")
        self.assertFalse(list(Path.cwd().glob("pwned")))

    def test_timeout_kills_children_and_leftovers_are_listed(self):
        pids = self.dir / "pids"
        hang = self.script("hang", f'sleep 30 & echo $! > {shlex.quote(str(pids))}\nwait\n')
        # A double fork escapes the process tree, so it must show up as a leftover.
        orphan = self.script("orphan", f'( sleep 6 >/dev/null 2>&1 & echo $! > {shlex.quote(f"{pids}.orphan")} )\n')
        records = self.run_guest([self.app("hang", hang, bound=1), self.app("orphan", orphan)])
        self.assertTrue(records["hang"].timed_out)
        self.assertEqual(records["hang"].rc, 137)
        time.sleep(0.2)
        child = Path(f"/proc/{pids.read_text().strip()}/stat")
        self.assertTrue(not child.exists() or child.read_text().split(") ")[1][0] == "Z")
        left = Path(f"{pids}.orphan").read_text().strip()
        self.assertIn(left, [x.split()[0] for x in records["orphan"].leftovers])
        self.assertFalse(records["orphan"].timed_out)

    def test_the_leftovers_are_the_apps_and_never_the_scripts_own_processes(self):
        # A pid namespace of its own: any process of this computer would count otherwise. The outer sh is pid 1, so
        # that an orphan does not become a child of guest.sh.
        private = ("unshare", "-Urpf", "--mount-proc", "sh", "-c", '"$@"; exit $?', "sh")
        if subprocess.run([*private, "true"], capture_output=True).returncode:
            self.skipTest("no private pid namespace here")
        pid = self.dir / "orphan.pid"
        orphan = f'( sleep 6 >/dev/null 2>&1 & echo $! > {shlex.quote(str(pid))} )\n'
        records = self.run_guest([self.app("quiet", self.script("quiet", "true\n")),
                                  self.app("orphan", self.script("orphan", orphan))], wrap=private)
        self.assertEqual(records["quiet"].leftovers, ())
        self.assertEqual(records["orphan"].leftovers, (f"{pid.read_text().strip()} sleep",))

    def test_a_finished_app_leaves_no_watchdog_sleep_behind(self):
        bound = 100000 + os.getpid()  # names this run's watchdog sleep and no other
        self.run_guest([self.app("quick", self.script("quick", "true\n"), bound=bound)])
        time.sleep(0.2)
        left = [p for p in Path("/proc").glob("[0-9]*/cmdline") if self.read(p) == f"sleep\0{bound}\0".encode()]
        for p in left:
            os.kill(int(p.parent.name), 9)  # ours: nobody else sleeps for this long
        self.assertEqual(left, [])

    def test_an_expiry_counts_even_when_the_app_is_reaped_before_the_watchdog_exits(self):
        # The sleep holds the watchdog between the kill and its exit, where the parent's TERM arrives.
        slow = self.dir / "slow.sh"
        source = GUEST_SH.read_text()
        kill = 'kill -9 $(tree "$pid") 2>/dev/null\n'
        self.assertEqual(source.count(kill), 1)
        slow.write_text(source.replace(kill, kill + "sleep 1\n"))
        records = self.run_guest([self.app("hang", self.script("hang", "exec sleep 30\n"), bound=1)], script=slow)
        self.assertEqual((records["hang"].rc, records["hang"].timed_out), (137, True))

    @staticmethod
    def read(path):
        try:
            return path.read_bytes()
        except OSError:
            return b""

    def test_rejects_bad_values(self):
        good = self.app("a", "/bin/true")
        for apps in ([good, good], [self.app("..", "/bin/true")], [self.app("a b", "/bin/true")],
                     [self.app("a", "/bin/true", env={"A B": "1"})], [self.app("a", "/bin/true", ["\0"])],
                     [self.app("a", "/bin/true", bound=0)], [replace(good, errlog="rel")], [replace(good, errlog=good.log)]):
            with self.assertRaises(ValueError):
                write_spec(self.dir / "bad", apps)
        self.assertFalse((self.dir / "bad").exists())
        with self.assertRaises(ValueError):
            guest_path("relative")

    def test_records_ignore_unknown_and_malformed_lines(self):
        out = self.dir / "out"
        out.write_text("START x 1\nSTART a nope\nEND a rc=1\nEND a rc=0 timeout=0 5\n")
        records = read_records(out, ["a"])
        self.assertEqual((records["a"].start, records["a"].rc, records["a"].end), (None, 0, 5))


if __name__ == "__main__":
    unittest.main()
