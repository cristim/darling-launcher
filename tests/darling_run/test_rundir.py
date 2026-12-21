# SPDX-License-Identifier: GPL-3.0-or-later
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run import rundir  # noqa: E402


class RunDirTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.data = temporary.name + "/data"

    def create(self):
        run, fd = rundir.create(self.data, {"a": 1})
        self.addCleanup(os.close, fd)
        return run

    def test_create_is_private_and_listed(self):
        first, second = self.create(), self.create()
        self.assertNotEqual(first.id, second.id)
        self.assertEqual(stat.S_IMODE(os.stat(first.path).st_mode), 0o700)
        self.assertEqual(first.read_request(), {"a": 1})
        self.assertEqual(rundir.open_run(self.data, first.id).state(), {"state": "waiting"})
        self.assertEqual({r.id for r in rundir.list_runs(self.data)}, {first.id, second.id})

    def test_state_is_written_atomically_and_checked(self):
        run = self.create()
        run.write_state({"state": "running", "n": 1})
        with self.assertRaisesRegex(rundir.RunError, "unknown run state"):
            run.write_state({"state": "lots"})
        with self.assertRaises(TypeError):
            run.write_state({"state": "done", "bad": object()})
        self.assertEqual(run.state(), {"state": "running", "n": 1})
        self.assertEqual(sorted(os.listdir(run.path)), ["lock", "request.json", "state.json"])

    def test_lost_only_without_a_holder_and_not_terminal(self):
        run, fd = rundir.create(self.data, {})
        job = subprocess.Popen([sys.executable, "-c", "import sys; sys.stdin.read()"], stdin=subprocess.PIPE, pass_fds=(fd,))
        os.close(fd)
        self.assertEqual(run.state()["state"], "waiting")
        job.communicate()
        self.assertEqual(run.state()["state"], "lost")
        for state in rundir.TERMINAL_STATES:
            run.write_state({"state": state})
            self.assertEqual(run.state()["state"], state)

    def test_waiting_reason_shows_only_while_waiting(self):
        run = self.create()
        run.write_waiting("gate-wait: mem", 5)
        self.assertEqual(run.state()["waiting"], {"reason": "gate-wait: mem", "since": 5})
        run.write_state({"state": "running"})
        self.assertNotIn("waiting", run.state())

    def test_a_run_being_created_is_never_listed_as_lost(self):
        seen, flock = [], rundir.fcntl.flock

        def looking(*args):
            seen.extend(r.state()["state"] for r in rundir.list_runs(self.data))
            flock(*args)

        with mock.patch.object(rundir.fcntl, "flock", looking):
            run = self.create()
        self.assertNotIn("lost", seen)
        self.assertEqual([r.id for r in rundir.list_runs(self.data)], [run.id])

    def test_a_cancelled_run_nobody_holds_is_cancelled_only_if_no_job_started(self):
        for written, expected in (("waiting", "cancelled"), ("running", "lost")):
            run, fd = rundir.create(self.data, {})
            run.write_state({"state": written})
            run.request_cancel()
            self.assertEqual(run.state()["state"], written)  # still held: it has not ended
            os.close(fd)
            self.assertEqual(run.state()["state"], expected)

    def test_job_lock_is_separate_from_the_starter_lock(self):
        run = self.create()
        self.assertFalse(run.job_alive())
        with run.job_lock():
            self.assertTrue(run.job_alive())
        self.assertFalse(run.job_alive())

    def test_cancel(self):
        run = self.create()
        self.assertFalse(run.cancelled())
        run.request_cancel()
        run.request_cancel()
        self.assertTrue(rundir.open_run(self.data, run.id).cancelled())

    def test_refusals(self):
        for run_id in ("../x", "", None, "20260101T000000-0000000000000000"):
            with self.subTest(run_id=run_id), self.assertRaises(rundir.RunError):
                rundir.open_run(self.data, run_id)
        os.chmod(self.data + "/runs", 0o755)
        with self.assertRaisesRegex(rundir.RunError, "0700"):
            rundir.list_runs(self.data)
        os.rmdir(self.data + "/runs")
        os.symlink(self.data, self.data + "/runs")
        with self.assertRaisesRegex(rundir.RunError, "0700"):
            rundir.create(self.data, {})


if __name__ == "__main__":
    unittest.main()
