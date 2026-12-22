# SPDX-License-Identifier: GPL-3.0-or-later
"""When the job must not start something, and where it puts its files."""
import os
from pathlib import Path
import signal
import subprocess
import sys
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
sys.path.insert(0, str(HERE))
from darling_run import job, request, rundir  # noqa: E402
import test_job  # noqa: E402


class JobRulesTest(test_job.Fixture):
    def create(self, apps, **more):
        run, fd = rundir.create(self.config.data_dir, request.validate(self.raw(apps, **more), self.config))
        self.addCleanup(os.close, fd)
        return run, fd

    def test_cancel_between_sessions_starts_no_further_session(self):
        run, _ = self.create([("a", "true", {}), ("b", "true", {})], arms=[{"name": "x", "session": "per_app"}])
        running = job.Job(self.config, run, os.environ)
        stop = job.teardown.teardown

        def then_cancel(*args):
            run.request_cancel()
            return stop(*args)

        with patch.object(job.teardown, "teardown", then_cancel):
            state = running.run()
        self.assertEqual((state["state"], len(state["teardown"])), ("cancelled", 1))

    def test_a_symlink_that_dangles_by_the_time_of_the_arm_invalidates_it(self):
        over = self.top + "/over/fw"
        run, _ = self.create([("a", "true", {})], arms=[{"name": "x", "prepend": {"framework": [over]}}])
        os.symlink("gone", over + "/late")
        state = job.Job(self.config, run, os.environ).run()
        self.assertEqual((state["state"], state["teardown"]), ("invalid", []))
        self.assertIn("dangling", state["arms"][0]["invalid_reason"])

    def test_an_install_that_lost_its_scoped_shutdown_is_not_started(self):
        run, _ = self.create([("a", "true", {})])
        Path(self.top, "install/bin/darling").write_text("#!/bin/sh\necho rebuilt\n")
        state = job.Job(self.config, run, os.environ).run()
        self.assertEqual((state["state"], state["teardown"]), ("failed", []))
        self.assertIn("scoped shutdown", state["arms"][0]["apps"][0]["invalid_reason"])

    def test_a_job_whose_gate_is_already_gone_starts_nothing(self):
        run, fd = self.create([("a", "true", {})])
        with patch.object(job.configuration, "load", return_value=self.config):
            job.main([run.path, str(fd), str(os.getpid())])  # alive, but no ancestor of ours: the chain broke
        state = run.read_state()
        self.assertEqual((state["state"], state["teardown"]), ("failed", []))
        self.assertIn("gate is gone", state["error"])
        self.assertFalse(job.Gate(os.getppid()).gone())

    def test_a_gate_chain_that_changes_while_being_pinned_is_lost(self):
        with patch.object(job, "_gate_chain", side_effect=[[os.getppid()], None]):
            self.assertTrue(job.Gate(os.getppid()).gone())

    def test_a_supervisor_that_died_first_is_not_blamed_on_the_gate(self):
        dead = subprocess.Popen(["true"])
        dead.wait()
        self.assertIn("supervisor died", job.Gate(dead.pid).why)
        self.assertIn("gate is gone", job.Gate(os.getpid()).why)

    def test_what_happens_while_the_display_starts_keeps_the_session_from_starting(self):
        newcomers, lost = [], []

        class SlowDisplay:
            runtime_dir, wayland_display = self.top, "wayland-1"

            def __init__(display, directory, size):
                pass

            def alive(display):
                return True

            def watch_app(display, prefix, late_after):
                return SimpleNamespace(tick=lambda: None, first_window=None, windows=[], screenshots={})

            def __enter__(display):
                time.sleep(0.2)
                what()
                return display

            def __exit__(display, *args):
                pass

        def newcomer():
            server = subprocess.Popen(["darlingserver", "-c", "import time; print(flush=True); time.sleep(60)"],
                                      executable=sys.executable, stdout=subprocess.PIPE,
                                      env=dict(os.environ, DPREFIX=self.top + "/slots/one/dprefix"))
            self.addCleanup(server.stdout.close)
            self.addCleanup(server.wait)
            self.addCleanup(server.kill)
            server.stdout.readline()
            newcomers.append(server)

        for what, why in ((newcomer, "prefix busy"), (lambda: lost.append(True), "gate is gone")):
            with self.subTest(why), patch.object(job, "HeadlessDisplay", SlowDisplay):
                run, _ = self.create([("a", "true", {})], display={"mode": "headless", "screenshots": True})
                gate = SimpleNamespace(gone=lambda: bool(lost), why="the gate is gone")
                state = job.Job(self.config, run, os.environ, gate).run()
                self.assertNotIn("shell", self.calls.read_text())
                self.assertEqual((state["state"], state["teardown"]), ("failed", []))
                self.assertIn(why, state["arms"][0]["apps"][0]["invalid_reason"])
                if newcomers:
                    self.assertIsNone(newcomers[0].poll())
                    newcomers[0].kill()
                    newcomers[0].wait()
                    newcomers.clear()

    def test_cancel_or_sigterm_before_the_start_starts_no_session(self):
        class Display:
            runtime_dir, wayland_display = self.top, "wayland-1"

            def __init__(display, directory, size):
                pass

            def __enter__(display):
                if when == "display":
                    stop()
                return display

            def __exit__(display, *args):
                pass

        write = job.spec.write_spec

        def write_then_stop(*args):
            write(*args)
            if when == "spec":
                stop()

        for when in ("display", "spec"):
            for how in ("cancel", "sigterm"):
                with self.subTest(when=when, how=how), patch.object(job, "HeadlessDisplay", Display), \
                        patch.object(job.spec, "write_spec", write_then_stop):
                    run, _ = self.create([("a", "true", {})], display={"mode": "headless", "screenshots": False})
                    running = job.Job(self.config, run, os.environ)
                    stop = run.request_cancel if how == "cancel" else lambda: running.on_signal(signal.SIGTERM, None)
                    state = running.run()
                    self.assertNotIn("shell", self.calls.read_text())
                    self.assertEqual((state["state"], state["teardown"]), ("cancelled", []))

    def test_an_adopted_server_is_reaped_after_the_session(self):
        run, _ = self.create([("a", "true", {})])
        self.assertEqual(job.Job(self.config, run, os.environ).run()["state"], "done")
        server = Path(self.top, "slots/one/dprefix/.fake-server.pid").read_text()
        self.assertFalse(Path("/proc", server).exists())  # not left as a zombie for the next session

    def test_names_cannot_collide_with_engine_files(self):
        run, _ = self.create([("state.json", "true", {}), ("sessions", "true", {})],
                             arms=[{"name": "request.json"}, {"name": "cancel"}])
        state = job.Job(self.config, run, os.environ).run()
        self.assertEqual(state["state"], "done", state)
        self.assertFalse(run.cancelled())
        self.assertEqual(run.read_request()["arms"][0]["name"], "request.json")

    def test_stderr_of_darling_stays_out_of_the_records(self):
        darling = Path(self.top, "install/bin/darling")
        darling.write_text(darling.read_text().replace("\nFAKE", "\necho launchd-noise >&2\nFAKE"))
        run, _ = self.create([("a", "true", {})])
        job.Job(self.config, run, os.environ).run()
        sessions = Path(run.path, "arms/default/sessions")
        self.assertNotIn("launchd-noise", (sessions / "0.out").read_text())
        self.assertIn("launchd-noise", (sessions / "0.err").read_text())

    def test_a_late_job_starts_nothing_and_keeps_the_lock_to_itself(self):
        for give_up in (lambda run: run.write_state({"state": "failed"}), lambda run: run.request_cancel()):
            run, fd = self.create([("a", "true", {})])
            give_up(run)
            before = run.read_state()
            os.set_inheritable(fd, True)
            with patch.object(job.configuration, "load", return_value=self.config):
                job.main([run.path, str(fd), str(os.getppid())])
            self.assertFalse(os.get_inheritable(fd))  # a daemonized darlingserver must not inherit it
            self.assertEqual(run.read_state(), before)
            self.assertFalse(self.calls.exists())


if __name__ == "__main__":
    unittest.main()
