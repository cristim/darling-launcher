import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
from darling_run import teardown  # noqa: E402

SLEEP = "import sys, time; print(flush=True); time.sleep(60)"


class TeardownTest(unittest.TestCase):
    """Every process signalled here is one of self.procs."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.slot = self.root / "slot"
        self.other = self.root / "slot2"
        (self.slot / "sub").mkdir(parents=True)
        self.other.mkdir()
        self.procs = []
        self.addCleanup(self.reap)

    def reap(self):
        for p in self.procs:
            p.kill()
            p.wait()
            p.stdout.close()

    def start(self, name, *args, code=SLEEP, **kwargs):
        p = subprocess.Popen([name, "-c", code, *map(str, args)], executable=sys.executable,
                             stdout=subprocess.PIPE, **kwargs)
        self.procs.append(p)
        p.stdout.readline()
        return p

    def pids(self, procs):
        return sorted(p.pid for p in procs)

    def family(self, server_prefix, child_cwd, claims):
        """A fake darlingserver on server_prefix with one mldr child working in child_cwd whose DPREFIX says claims."""
        parent = ("import os, subprocess, sys, time; "
                  "os.environ.pop('DPREFIX', None); sys.argv[3] != 'None' and os.environ.update(DPREFIX=sys.argv[3]); "
                  "c = subprocess.Popen(['mldr', '-c', 'import time; print(1, flush=True); time.sleep(60)'], "
                  f"executable={sys.executable!r}, cwd=sys.argv[2], stdout=subprocess.PIPE); c.stdout.readline(); "
                  "print(c.pid, flush=True); time.sleep(60)")
        server = subprocess.Popen(["darlingserver", "-c", parent, "unused", str(child_cwd), str(claims)], executable=sys.executable,
                                  stdout=subprocess.PIPE, env=dict(os.environ, DPREFIX=str(server_prefix)))
        self.procs.append(server)
        child = int(server.stdout.readline())
        self.addCleanup(self.kill_child, child)
        return server, child

    def kill_child(self, pid):
        if str(self.root) in teardown._link(pid, "cwd"):
            os.kill(pid, 9)

    def test_server_match_is_exact_or_nested(self):
        by_argv = self.start("darlingserver", env=dict(os.environ, DPREFIX=str(self.slot)))
        nested = self.start("darlingserver", env=dict(os.environ, DPREFIX=f"{self.slot}/sub"))
        self.start("darlingserver", env=dict(os.environ, DPREFIX=str(self.other)))
        self.start("not-a-server", env=dict(os.environ, DPREFIX=str(self.slot)))
        self.assertEqual(self.pids(teardown.find_servers(self.slot)), sorted([by_argv.pid, nested.pid]))
        os.symlink(self.slot, self.root / "link")
        self.assertEqual(len(teardown.find_servers(self.root / "link")), 2)
        self.assertEqual(teardown._server_prefix(by_argv.pid, ("darlingserver", str(self.other))), str(self.other))

    def test_ownership_comes_from_the_server_then_dprefix_then_paths(self):
        # The server a process descends from outweighs what its environment claims.
        _, theirs = self.family(self.other, self.slot, claims=self.slot)
        _, nested = self.family(self.slot / "sub", self.slot / "sub", claims=self.slot)
        _, mine = self.family(self.slot, self.other, claims=self.other)
        self.start("mldr", cwd=self.slot, env=dict(os.environ, DPREFIX=str(self.other)))
        self.start("bash", cwd=self.slot)
        claimed = self.start("mldr", env=dict(os.environ, DPREFIX=str(self.slot)))
        orphan = self.start("mldr", cwd=self.slot)  # nothing says whose it is
        owned, unclear = teardown.find_processes(self.slot)
        self.assertEqual({p.pid for p in owned if p.program == "mldr"}, {mine, claimed.pid})
        self.assertEqual(self.pids(unclear), [orphan.pid])
        seen = {(p.pid, p.start) for p in unclear}
        self.assertIn(orphan.pid, self.pids(teardown.find_processes(self.slot, seen)[0]))
        with mock.patch.object(teardown, "_env_prefix", return_value=None):  # an environment we may not read
            owned, unclear = teardown.find_processes(self.slot)
        self.assertEqual(owned, [])
        self.assertIn(orphan.pid, self.pids(unclear))

    def test_a_lost_or_changed_ancestor_is_never_owned(self):
        server, child = self.family(self.other, self.slot, claims=self.slot)
        real = teardown.parent_of
        with mock.patch.object(teardown, "parent_of", lambda pid: None if pid == server.pid else real(pid)):
            owned, unclear = teardown.find_processes(self.slot)
        self.assertEqual((owned, self.pids(unclear)), ([], [child]))
        answers = iter([server.pid, 1])  # adopted by init between the climb and the check
        _, mine = self.family(self.slot, self.slot, claims=self.slot)
        adopted = lambda pid: next(answers, 1) if pid == mine else real(pid)
        with mock.patch.object(teardown, "parent_of", adopted):
            self.assertIsNone(teardown._owner(mine))

    def test_teardown_keeps_what_it_proved_before_the_server_went(self):
        server, child = self.family(self.slot, self.other, claims=None)
        darling = self.root / "darling"
        darling.write_text(f"#!/bin/sh\nkill -9 {server.pid}\nsleep 0.3\n")
        darling.chmod(0o755)
        got = teardown.teardown(str(darling), dict(os.environ, DPREFIX=str(self.slot)), grace=1.0)
        self.assertEqual((got["leftovers"], got["survivors"]), ([child], []))

    def test_own_ancestors_are_never_listed(self):
        look = ("import subprocess, sys; print(flush=True); "
                f"sys.exit(subprocess.run([{sys.executable!r}, '-c', 'import os, sys; sys.path.insert(0, sys.argv[1]); "
                "from darling_run import teardown; print(len(teardown.find_servers(sys.argv[2])), flush=True)', "
                "*sys.argv[1:]]).returncode)")
        server = subprocess.Popen(["darlingserver", "-c", look, str(HERE.parents[1] / "tools"), str(self.slot)],
                                  executable=sys.executable, stdout=subprocess.PIPE,
                                  env=dict(os.environ, DPREFIX=str(self.slot)))
        self.procs.append(server)
        server.stdout.readline()
        self.assertEqual(server.stdout.readline(), b"0\n")

    def test_stop_escalates_and_rechecks_start_time(self):
        env = dict(os.environ, DPREFIX=str(self.slot))
        stubborn = self.start("mldr", env=env, code="import signal, time; "
                              "signal.signal(signal.SIGTERM, signal.SIG_IGN); print(flush=True); time.sleep(60)")
        polite = self.start("mldr", env=env)
        found = teardown.find_processes(self.slot)[0]
        stale = [teardown.Proc(p.pid, p.start - 1, p.program, p.argv) for p in found]
        self.assertEqual(teardown.stop_processes(stale, grace=0.2), [])
        time.sleep(0.2)
        self.assertEqual((stubborn.poll(), polite.poll()), (None, None))
        self.assertEqual(teardown.stop_processes(found, grace=0.5), [])
        self.assertEqual((stubborn.wait(5), polite.wait(5)), (-9, -15))

    def test_teardown_shuts_down_then_stops_leftovers(self):
        mine = self.start("mldr", env=dict(os.environ, DPREFIX=str(self.slot)))
        neighbour = self.start("mldr", env=dict(os.environ, DPREFIX=str(self.other)))
        log = self.root / "calls"
        env = dict(os.environ, DPREFIX=str(self.slot), FAKE_DARLING_LOG=str(log))
        got = teardown.teardown(str(HERE / "fake_darling.py"), env, grace=1.0)
        self.assertEqual(log.read_text(), "shutdown\n")
        self.assertEqual(got, {"shutdown_rc": 0, "shutdown_output": "", "leftovers": [mine.pid], "survivors": [], "unclear": []})
        self.assertIsNotNone(mine.wait(5))
        self.assertIsNone(neighbour.poll())

    def test_shutdown_timeout(self):
        slow = self.root / "slow"
        slow.write_text("#!/bin/sh\nexec sleep 30\n")
        slow.chmod(0o755)
        self.assertEqual(teardown.shutdown(str(slow), dict(os.environ), timeout=0.2), (None, "timed out"))


if __name__ == "__main__":
    unittest.main()
