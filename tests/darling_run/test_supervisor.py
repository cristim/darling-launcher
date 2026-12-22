# SPDX-License-Identifier: GPL-3.0-or-later
"""supervisor.py with a fake gate and fake_darling.py; the runs are real detached processes."""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import threading
import time
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
sys.path.insert(0, str(HERE))
from darling_run import config, request, rundir, supervisor  # noqa: E402
import test_job  # noqa: E402

# Behaves as told by the file "mode" beside it: run the job, refuse with 75, fail, or wait.
GATE = r'''
here=$(dirname "$0"); echo "$@" > "$here/args"; env > "$here/env"
while [ "$1" != -- ]; do shift; done; shift
case $(cat "$here/mode") in
  run) exec "$@" ;;
  timeout) exit 75 ;;
  wait) echo "gate-wait: swap 91% > 80"; sleep 60 ;;
  crash) exit 4 ;;
  late) sleep 3; touch "$here/late"; exec "$@" ;;
  leave) "$@" & sleep 5; exit 9 ;;
  killed) "$@" & sleep 5; kill -9 $$ ;;
  nested) sh -c '"$@"; true' sh "$@" & sleep 5; kill -9 $$ ;;
esac
'''


def configure(fixture):
    """Writes the fake gate and the run configuration naming it; returns the caller's environment."""
    gate = fixture.script("gate", GATE)
    settings = Path(fixture.top, ".config/cristim/darling-launcher-run.json")
    settings.parent.mkdir(parents=True, mode=0o700)
    settings.parent.chmod(0o700)
    settings.write_text(json.dumps({
        "gate": {"argv": [gate, "-p", "{slot}", "-w", "{wait}", "--"]}, "slot_roots": [fixture.top + "/slots"],
        "install_roots": [fixture.top + "/install"], "app_roots": [fixture.top + "/apps"]}))
    settings.chmod(0o600)
    return {"HOME": fixture.top, "PATH": "/usr/bin:/bin", "DARLING_LAUNCHER_DATA_DIR": fixture.top + "/data",
            "XDG_RUNTIME_DIR": fixture.top}


class SupervisorTest(test_job.Fixture):
    def setUp(self):
        super().setUp()
        self.environ = {**configure(self), "GUEST_SLOTS": "9", "DYLD_X": "1"}
        self.config = config.load(self.environ)

    def start(self, mode, **more):
        Path(self.top, "mode").write_text(mode)
        run_id = supervisor.start(self.config, self.environ, self.raw([("a", "echo hi", {})], **more))
        return rundir.open_run(self.config.data_dir, run_id)

    def until(self, run, condition):
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            state = run.state()
            if condition(state):
                return state
            time.sleep(0.1)
        self.fail(f"timed out in {run.state()}")

    def ended(self, run):
        state = self.until(run, lambda s: s["state"] in rundir.TERMINAL_STATES)
        self.until(run, lambda _: not run.alive())  # nothing of the run outlives the fixture
        return state

    def test_runs_the_job_through_the_gate(self):
        state = self.ended(self.start("run", max_wait_s=100))
        self.assertEqual((state["state"], state["arms"][0]["apps"][0]["status"]), ("done", "exited"), state)
        self.assertRegex(Path(self.top, "args").read_text(), f"^-p {self.top}/slots/one -w (99|100) -- ")
        env = Path(self.top, "env").read_text()
        self.assertNotIn("GUEST_", env)
        self.assertNotIn("DYLD_X", env)

    def test_the_job_and_all_it_starts_cannot_dump_core(self):
        seen = Path(self.top, "core")
        darling = Path(self.top, "install/bin/darling")
        darling.write_text(darling.read_text().replace("\nFAKE", f'\necho "$(ulimit -Sc) $(ulimit -Hc)" >>"{seen}"\nFAKE'))
        self.ended(self.start("run"))
        self.assertEqual(set(seen.read_text().splitlines()), {"0 0"})

    def test_gate_timeout_and_gate_failure(self):
        for mode, reason in (("timeout", "gate timeout"), ("crash", "exited with 4")):
            state = self.ended(self.start(mode))
            self.assertEqual(state["state"], "failed")
            self.assertIn(reason, state["arms"][0]["apps"][0]["invalid_reason"])

    def test_waiting_names_the_gate_and_cancel_ends_it(self):
        run = self.start("wait")
        state = self.until(run, lambda s: s.get("waiting", {}).get("reason", "").startswith("gate-wait"))
        self.assertEqual(state["waiting"]["reason"], "gate-wait: swap 91% > 80")
        run.request_cancel()
        self.assertEqual(self.ended(run)["state"], "cancelled")

    def test_floor_waits_without_starting_the_gate(self):
        run, fd = rundir.create(self.config.data_dir, {"slot": self.top, "max_wait_s": 0, "apps": [], "arms": []})
        self.addCleanup(os.close, fd)
        with patch.object(supervisor.gates, "floor_reason", return_value="disk low"):
            supervisor.supervise(self.config, run, fd, self.environ)
        self.assertEqual((run.state()["state"], run.state()["error"]), ("failed", "gate timeout: disk low"))
        self.assertFalse(Path(self.top, "args").exists())

    def test_reason_falls_back_to_status_then_observation(self):
        log = Path(self.top, "gate.log")
        log.write_text("noise\n")
        observed = supervisor.waiting_reason(self.config, log, "s", 1, {})
        self.assertRegex(observed, r"^observed .*MemAvailable \d+ MB, swap used \d+%")
        status = self.script("status", 'echo "slots busy for $1"')
        with_status = config.RunConfig(**{**vars(self.config), "gate_status_argv": (status, "{slot}")})
        self.assertEqual(supervisor.waiting_reason(with_status, log, "s", 1, {}), "gate status: slots busy for s")

    def direct(self, apps=None, **more):
        """A run that supervise() is called on in this process."""
        raw = self.raw(apps or [("a", "true", {})], **more)
        run, fd = rundir.create(self.config.data_dir, request.validate(raw, self.config))
        self.addCleanup(os.close, fd)
        return run, fd

    def test_an_error_while_waiting_stops_the_gate_before_the_run_is_over(self):
        Path(self.top, "mode").write_text("late")
        run, fd = self.direct()
        with patch.object(run, "write_waiting", side_effect=OSError(28, "No space left")), self.assertRaises(OSError):
            supervisor.supervise(self.config, run, fd, self.environ)
        self.assertEqual(run.read_state()["state"], "failed")
        time.sleep(3.5)
        self.assertFalse(Path(self.top, "late").exists())  # the gate is gone, not merely reported so
        self.assertFalse(self.calls.exists())

    def test_cancel_before_the_gate_and_a_gate_that_ignores_its_wait(self):
        Path(self.top, "mode").write_text("run")
        run, fd = self.direct()
        run.request_cancel()
        with patch.object(supervisor.subprocess, "Popen", side_effect=AssertionError("the gate was started")):
            supervisor.supervise(self.config, run, fd, self.environ)
        self.assertEqual(run.read_state()["state"], "cancelled")
        self.assertFalse(Path(self.top, "args").exists())
        Path(self.top, "mode").write_text("wait")
        run, fd = self.direct(max_wait_s=1)
        with patch.object(supervisor, "GATE_GRACE_S", 0):
            started = time.monotonic()
            supervisor.supervise(self.config, run, fd, self.environ)
        self.assertLess(time.monotonic() - started, 20)
        self.assertEqual((run.read_state()["state"], run.read_state()["error"]), ("failed", "gate timeout"))

    def test_a_killed_job_keeps_finished_arms_and_reports_the_session(self):
        die = ('if [ "$DARLING_OSLOG_STDERR" = die ]; then job=$(ps -o ppid= -p $PPID | tr -d " "); '
               'grep -qa darling_run /proc/$job/cmdline && kill -9 $job; fi')
        Path(self.top, "mode").write_text("run")
        run_id = supervisor.start(self.config, self.environ, self.raw(
            [("a", die, {})], arms=[{"name": "one"}, {"name": "two", "env": {"DARLING_OSLOG_STDERR": "die"}}]))
        state = self.ended(rundir.open_run(self.config.data_dir, run_id))
        self.assertEqual(state["state"], "partial", state)
        self.assertEqual(state["arms"][0]["apps"][0]["status"], "exited")
        self.assertIn("may still be up", state["arms"][1]["apps"][0]["invalid_reason"])
        time.sleep(1)  # the orphaned fake guest ends by itself, but the fake darlingserver would stay for a minute
        os.kill(self.server_pid(), signal.SIGKILL)

    def test_a_gate_that_goes_away_takes_the_job_down_with_it(self):
        for mode in ("leave", "killed", "nested"):
            with self.subTest(mode):
                Path(self.top, "mode").write_text(mode)
                run = rundir.open_run(self.config.data_dir, supervisor.start(
                    self.config, self.environ, self.raw([("done", "true", {}), ("a", "sleep 20", {}), ("b", "true", {})],
                                                        arms=[{"name": "x", "session": "per_app"}])))
                state = self.ended(run)
                self.assertEqual(state["state"], "failed", state)
                self.assertIn("gate is gone", state["error"])
                finished, a, b = state["arms"][0]["apps"]
                self.assertEqual(finished["status"], "exited")
                self.assertIn("gate is gone", a["invalid_reason"])
                self.assertIn("gate is gone", b["invalid_reason"])
                self.assertEqual(len(state["teardown"]), 2)

    def test_no_final_state_is_written_while_the_job_lock_is_held(self):
        run, _ = self.direct()
        writer = threading.Thread(target=supervisor._finish, args=(run, run.read_request(), "failed", "gone"))
        with run.job_lock():
            writer.start()
            time.sleep(0.3)
            self.assertEqual(run.read_state(), {"state": "waiting"})
        writer.join(10)
        self.assertEqual(run.read_state()["state"], "failed")

    def test_the_lock_descriptor_is_out_of_the_way_of_gate_scripts(self):
        with patch.object(supervisor.subprocess, "Popen") as popen:
            supervisor.start(self.config, self.environ, self.raw([("a", "true", {})]))
        self.assertGreaterEqual(popen.call_args.kwargs["pass_fds"][0], 100)

    def server_pid(self):
        return int(Path(self.top, "slots/one/dprefix/.fake-server.pid").read_text())

    def test_our_server_is_shut_down_although_its_launcher_is_gone(self):
        state = self.ended(self.start("run"))
        entry = state["teardown"][0]
        self.assertEqual((entry["shutdown_rc"], entry["shutdown_skipped"]), (0, None), entry)
        self.assertFalse(Path(f"/proc/{self.server_pid()}").exists())

    def test_a_newcomer_on_the_slot_is_left_alone(self):
        marker = Path(self.top, "started")
        Path(self.top, "mode").write_text("run")
        run = rundir.open_run(self.config.data_dir, supervisor.start(
            self.config, self.environ, self.raw([("a", f"touch {marker}; sleep 4", {})])))
        self.until(run, lambda _: marker.exists())
        os.kill(self.server_pid(), signal.SIGKILL)  # ours, started by this run
        # Not below the run's job: somebody else's server on the same slot.
        newcomer = subprocess.Popen(["darlingserver", "-c", "import time; print(flush=True); time.sleep(60)"],
                                    executable=sys.executable, stdout=subprocess.PIPE,
                                    env=dict(os.environ, DPREFIX=self.top + "/slots/one/dprefix"))
        self.addCleanup(newcomer.stdout.close)
        self.addCleanup(newcomer.wait)
        self.addCleanup(newcomer.kill)
        newcomer.stdout.readline()
        state = self.ended(run)
        self.assertIsNone(newcomer.poll(), state["teardown"])
        self.assertNotIn("shutdown", self.calls.read_text())
        self.assertIn("another run's darlingserver", state["teardown"][0]["shutdown_skipped"])

    def test_no_gate_means_nothing_starts(self):
        bare = config.RunConfig(**{**vars(self.config), "gate_argv": None})
        with self.assertRaisesRegex(config.ConfigError, "no gate"):
            supervisor.start(bare, self.environ, {})


if __name__ == "__main__":
    unittest.main()
