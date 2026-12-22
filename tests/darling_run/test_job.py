# SPDX-License-Identifier: GPL-3.0-or-later
"""job.py against fake_darling.py: guest.sh runs on the host, no guest."""
import ctypes
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
from darling_run import config, job, paths, request, rundir, teardown  # noqa: E402


class Fixture(unittest.TestCase):
    """A slot, an install whose darling is the fake, and apps written as shell scripts."""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.addCleanup(self.stop_adopting)
        self.top = os.path.realpath(temporary.name)
        for name in ("slots/one", "install/bin", "apps", "over/lib", "over/fw"):
            os.makedirs(f"{self.top}/{name}")
        self.calls = Path(self.top, "calls")
        self.script("install/bin/darling", f"# {paths.SCOPED_SHUTDOWN_MARKERS[1].decode()}\n"
                    f'FAKE_DARLING_LOG="{self.calls}" exec "{sys.executable}" "{HERE}/fake_darling.py" "$@"')
        Path(self.top, "over/lib/a.dylib").write_text("x")
        self.config = config.RunConfig(
            data_dir=self.top + "/data", gate_argv=None, gate_status_argv=None, slot_roots=(self.top + "/slots",),
            install_roots=(self.top + "/install",), app_roots=(self.top + "/apps",), override_roots=(self.top + "/over",),
            extra_env_names=("MY_VAR",), disk_floor_mb=None, btrfs_metadata_max_pct=None, max_run_s=5400)

    @staticmethod
    def stop_adopting():
        """A Job run in this process made it a subreaper: later tests' detached runs must not leave zombies here."""
        ctypes.CDLL(None).prctl(teardown.PR_SET_CHILD_SUBREAPER, 0, 0, 0, 0)
        teardown.reap_orphans()

    def script(self, name, body):
        path = Path(self.top, name)
        path.write_text(f"#!/bin/bash\n{body}\n")
        path.chmod(0o755)
        return str(path)

    def raw(self, apps, **more):
        listed = [{"id": name, "exe": self.script("apps/" + name, body), "bound_s": 10, **extra} for name, body, extra in apps]
        return {"slot": self.top + "/slots/one", "install": self.top + "/install", "apps": listed,
                "display": {"mode": "none"}, **more}


class JobTest(Fixture):
    def job(self, apps, **more):
        run, fd = rundir.create(self.config.data_dir, request.validate(self.raw(apps, **more), self.config))
        self.addCleanup(os.close, fd)
        return job.Job(self.config, run, os.environ)

    def apps_of(self, state, arm=0):
        return {app["id"]: app for app in state["arms"][arm]["apps"]}

    def test_arms_env_verdicts_and_shared_session(self):
        lib = self.top + "/over/lib"
        expect = {"regex": r"RESULT (\w+)", "want": "PASS"}
        running = self.job(
            [("say", 'echo "$MY_VAR|$DYLD_INSERT_LIBRARIES|$DARLING_CRASH_REPORT"; echo RESULT PASS', {"expect": expect}),
             ("slow", "echo " + "a" * 64 + "!", {"expect": {"regex": "(a+)+$", "want": "x"}})],
            arms=[{"name": "base", "env": {"MY_VAR": "1"}},
                  {"name": "new", "prepend": {"insert": [lib + "/a.dylib"]}, "expect": {"say": {**expect, "want": "FAIL"}},
                   "expect_loaded": {"say": [{"name": "a", "path": lib + "/a.dylib"}]}}])
        with patch.object(job.outcome.verdict, "TIME_LIMIT_S", 0.2):
            state = running.run()
        self.assertEqual(state["state"], "invalid", state)  # one app's pattern is too slow
        base, new = self.apps_of(state), self.apps_of(state, 1)
        self.assertEqual((base["say"]["status"], base["say"]["rc"], base["say"]["verdict"]), ("passed", 0, "PASS"))
        self.assertEqual(Path(base["say"]["log"]).read_text(), "1||1\nRESULT PASS\n")
        sent = (Path(new["say"]["log"]).parents[2] / "sessions/0.spec").read_bytes()  # the fake darling runs a stripped copy
        self.assertIn(f"DYLD_INSERT_LIBRARIES=/Volumes/SystemRoot{lib}/a.dylib\0".encode(), sent)
        self.assertIn(b"DYLD_PRINT_LIBRARIES=1\0", sent)
        self.assertEqual((new["say"]["status"], base["slow"]["invalid_reason"]), ("unverified", "expect pattern too slow"))
        self.assertEqual(state["arms"][1]["overrides"][0]["path"], lib + "/a.dylib")
        self.assertEqual(len(state["teardown"]), 2)  # one shared session per arm

    def test_per_app_sessions_and_invalid_arm(self):
        os.symlink("gone", self.top + "/over/fw/dangling")
        state = self.job([("a", "true", {}), ("b", "exit 3", {})], arms=[
            {"name": "bad", "prepend": {"framework": [self.top + "/over/fw"]}}, {"name": "ok", "session": "per_app"}]).run()
        self.assertEqual(state["state"], "invalid", state)
        self.assertIn("dangling", self.apps_of(state)["a"]["invalid_reason"])
        self.assertEqual([app["rc"] for app in state["arms"][1]["apps"]], [0, 3])
        self.assertEqual(self.calls.read_text().count("shutdown\n"), 2)

    def test_overall_timeout_is_partial_and_the_rest_is_not_reached(self):
        running = self.job([("hang", "sleep 8", {}), ("next", "true", {})], arms=[{"name": "x"}, {"name": "y"}])
        with patch.object(job, "SETUP_S", -18), patch.object(job, "SLACK_S", 0):
            state = running.run()
        self.assertEqual(state["state"], "partial")
        self.assertIn("overall timeout", self.apps_of(state)["next"]["invalid_reason"])
        self.assertEqual(self.apps_of(state, 1)["hang"]["invalid_reason"], "not reached: overall timeout")
        self.assertIn("shutdown", self.calls.read_text())

    def test_cancel_and_signal_tear_down(self):
        for stop in ("cancel", "signal"):
            running = self.job([("hang", "sleep 3", {})])
            action = running.run_dir.request_cancel if stop == "cancel" else lambda: running.on_signal(15, None)
            popen = job.subprocess.Popen

            def started_then_stopped(argv, *args, **kwargs):
                process = popen(argv, *args, **kwargs)
                if "shell" in argv:
                    action()
                return process

            with patch.object(job.subprocess, "Popen", started_then_stopped):
                state = running.run()
            self.assertEqual(state["state"], "cancelled")
            self.assertEqual(len(state["teardown"]), 1)

    def test_foreign_server_is_left_alone(self):
        running = self.job([("a", "true", {})])
        with patch.object(job.teardown, "find_servers", return_value=[teardown.Proc(42, 1, "darlingserver", ())]):
            state = running.run()
        self.assertEqual((state["state"], state["teardown"]), ("failed", []))
        self.assertIn("prefix busy: darlingserver pid 42", self.apps_of(state)["a"]["invalid_reason"])
        self.assertNotIn("shutdown", self.calls.read_text())

    def test_floor_before_start_and_before_a_later_arm(self):
        for readings, expected in ((["disk low"], "failed"), ([None, "disk low"], "partial")):
            running = self.job([("a", "true", {})], arms=[{"name": "x"}, {"name": "y"}])
            with patch.object(job.gates, "floor_reason", side_effect=readings):
                state = running.run()
            self.assertEqual((state["state"], self.apps_of(state, 1)["a"]["invalid_reason"]), (expected, "disk low"))

    def test_load_failure_is_a_result(self):
        state = self.job([("a", 'echo "dyld[1]: Symbol not found: _x"; exit 134', {})]).run()
        self.assertEqual(self.apps_of(state)["a"]["status"], "load_failed")
        self.assertIn("_x", self.apps_of(state)["a"]["reason"])


if __name__ == "__main__":
    unittest.main()
