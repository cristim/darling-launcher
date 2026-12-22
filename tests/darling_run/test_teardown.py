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
# Stands for one run's job: starts "name prefix" children (orphan: one whose own parent exits), then reaps on request.
HOLDER = r"""
import os, subprocess, sys
sys.path.insert(0, sys.argv[1])
from darling_run import teardown
quiet = dict(stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
child = "import time; time.sleep(60)"
for kind, prefix in zip(sys.argv[2::2], sys.argv[3::2]):
    env = dict(os.environ, DPREFIX=prefix)
    if kind == "orphan":
        teardown.adopt_orphans()
        launcher = ("import subprocess, sys; print(subprocess.Popen(['mldr', '-c', sys.argv[1]], executable=sys.executable,"
                    " stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).pid)")
        print(int(subprocess.run([sys.executable, "-c", launcher, child], env=env, capture_output=True).stdout))
    else:
        print(subprocess.Popen([kind, "-c", child], executable=sys.executable, env=env, **quiet).pid)
print(flush=True)
for line in sys.stdin:
    teardown.reap_orphans()
    print("reaped", flush=True)
"""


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
            if p.stdin:
                p.stdin.close()

    def start(self, name, *args, code=SLEEP, **kwargs):
        p = subprocess.Popen([name, "-c", code, *map(str, args)], executable=sys.executable,
                             stdout=subprocess.PIPE, **kwargs)
        self.procs.append(p)
        p.stdout.readline()
        return p

    def pids(self, procs):
        return sorted(p.pid for p in procs)

    def hold(self, *kids):
        """(job, child pids) for children given as (name, prefix)."""
        job = subprocess.Popen([sys.executable, "-c", HOLDER, str(HERE.parents[1] / "tools"), *map(str, sum(kids, ()))],
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.procs.append(job)
        children = []
        while line := job.stdout.readline().strip():
            children.append(int(line))
            self.addCleanup(self.kill_child, int(line))
        return job, children

    def kill_child(self, pid):
        if teardown._argv(pid)[:1] in (("mldr",), ("darlingserver",)):
            os.kill(pid, 9)

    def fake(self, job=None, server=None):
        """The environment of the fake darling, its call log, and the pid its shutdown kills."""
        log = self.root / "calls"
        log.write_text("")
        if server:
            (self.slot / ".fake-server.pid").write_text(str(server))
        return dict(os.environ, DPREFIX=str(self.slot), FAKE_DARLING_LOG=str(log)), log

    def teardown(self, env, job):
        return teardown.teardown(str(HERE / "fake_darling.py"), env, job.pid, grace=1.0)

    def test_server_match_is_exact_or_nested(self):
        by_argv = self.start("darlingserver", env=dict(os.environ, DPREFIX=str(self.slot)))
        nested = self.start("darlingserver", env=dict(os.environ, DPREFIX=f"{self.slot}/sub"))
        self.start("darlingserver", env=dict(os.environ, DPREFIX=str(self.other)))
        self.start("not-a-server", env=dict(os.environ, DPREFIX=str(self.slot)))
        self.assertEqual(self.pids(teardown.find_servers(self.slot)), sorted([by_argv.pid, nested.pid]))
        os.symlink(self.slot, self.root / "link")
        self.assertEqual(len(teardown.find_servers(self.root / "link")), 2)
        self.assertEqual(teardown._server_prefix(by_argv.pid, ("darlingserver", str(self.other))), str(self.other))

    def test_only_what_the_job_started_is_owned_whatever_it_claims(self):
        job, mine = self.hold(("darlingserver", self.slot), ("mldr", self.other), ("orphan", self.other))
        claims = self.start("mldr", env=dict(os.environ, DPREFIX=str(self.slot)))
        inside = self.start("mldr", cwd=self.slot)
        self.start("mldr", env=dict(os.environ, DPREFIX=str(self.other)))
        self.start("bash", cwd=self.slot)
        owned, unclear = teardown.find_processes(self.slot, job.pid)
        self.assertEqual(self.pids(owned), sorted(mine))
        self.assertEqual(self.pids(unclear), sorted([claims.pid, inside.pid]))
        with mock.patch("builtins.open", side_effect=PermissionError):  # an environment we may not read
            self.assertIsNone(teardown._env_prefix(claims.pid))

    def test_an_adopted_zombie_is_reaped(self):
        job, (orphan,) = self.hold(("orphan", self.slot))
        self.assertEqual(teardown.parent_of(orphan), job.pid)
        os.kill(orphan, 9)
        time.sleep(0.2)
        job.stdin.write(b"\n")
        job.stdin.flush()
        self.assertEqual(job.stdout.readline(), b"reaped\n")
        self.assertFalse(Path(f"/proc/{orphan}").exists())

    def test_a_link_that_changes_while_climbing_is_not_ours(self):
        job, (child,) = self.hold(("mldr", self.slot))
        self.assertTrue(teardown.descends(child, job.pid))
        real, answers = teardown.parent_of, iter([job.pid, 1])
        with mock.patch.object(teardown, "parent_of", lambda pid: next(answers) if pid == child else real(pid)):
            self.assertFalse(teardown.descends(child, job.pid))
        self.assertFalse(teardown.descends(job.pid, child))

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

    def test_stop_escalates_and_rechecks_identity(self):
        job = self.start(sys.executable)
        job_pid = os.getpid()
        stubborn = self.start("mldr", code="import signal, time; "
                              "signal.signal(signal.SIGTERM, signal.SIG_IGN); print(flush=True); time.sleep(60)")
        polite = self.start("mldr")
        found = [teardown.Proc(p.pid, teardown._start_time(p.pid), "mldr", ()) for p in (stubborn, polite)]
        stale = [teardown.Proc(p.pid, p.start - 1, p.program, p.argv) for p in found]
        self.assertEqual(teardown.stop_processes(stale, job_pid, grace=0.2), [])
        teardown.stop_processes(found, job.pid, grace=0.2)  # not below that job
        time.sleep(0.2)
        self.assertEqual((stubborn.poll(), polite.poll()), (None, None))
        self.assertEqual(teardown.stop_processes(found, job_pid, grace=0.5), [])
        self.assertEqual((stubborn.wait(5), polite.wait(5)), (-9, -15))

    def test_teardown_shuts_down_our_server_then_stops_leftovers(self):
        job, (server, child) = self.hold(("darlingserver", self.slot), ("mldr", self.slot))
        neighbour = self.start("mldr", env=dict(os.environ, DPREFIX=str(self.other)))
        env, log = self.fake(server=server)
        got = self.teardown(env, job)
        self.assertEqual(log.read_text(), f"{self.slot}\tshutdown\n")
        self.assertEqual((got["shutdown_rc"], got["shutdown_skipped"], got["survivors"], got["unclear"]), (0, None, [], []))
        self.assertIn(child, got["leftovers"])
        self.assertIsNone(neighbour.poll())

    def test_a_foreign_server_rules_out_the_shutdown_but_not_stopping_our_own(self):
        for prefix in (self.slot, self.slot / "sub"):
            with self.subTest(prefix=prefix.name):
                job, (server, child) = self.hold(("darlingserver", self.slot), ("mldr", self.slot))
                newcomer = self.start("darlingserver", env=dict(os.environ, DPREFIX=str(prefix)))
                env, log = self.fake(server=server)
                got = self.teardown(env, job)
                self.assertEqual((log.read_text(), got["shutdown_rc"], got["survivors"]), ("", None, []))
                self.assertIn(f"pid {newcomer.pid}", got["shutdown_skipped"])
                self.assertEqual((teardown._start_time(server), teardown._start_time(child)), (None, None))
                self.assertIsNone(newcomer.poll())
                newcomer.kill()
                newcomer.wait()

    def test_without_any_server_no_shutdown_is_asked(self):
        job, (mine,) = self.hold(("mldr", self.slot))
        env, log = self.fake()
        got = self.teardown(env, job)
        self.assertEqual((log.read_text(), got["shutdown_skipped"], got["leftovers"], got["survivors"]), ("", None, [mine], []))

    def test_shutdown_timeout(self):
        slow = self.root / "slow"
        slow.write_text("#!/bin/sh\nexec sleep 30\n")
        slow.chmod(0o755)
        self.assertEqual(teardown.shutdown(str(slow), dict(os.environ), timeout=0.2), (None, "timed out"))


if __name__ == "__main__":
    unittest.main()
