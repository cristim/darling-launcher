# SPDX-License-Identifier: GPL-3.0-or-later
"""job.py against fake_darling.py: guest.sh runs on the host, no guest."""
import ctypes
import fcntl
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
from darling_run import config, job, paths, prefixgate, request, rundir, teardown  # noqa: E402


class Fixture(unittest.TestCase):
    """A slot, an install whose darling is the fake, and apps written as shell scripts."""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.addCleanup(self.stop_adopting)
        self.top = os.path.realpath(temporary.name)
        # A run also looks for nightlies under HOME: never the user's own.
        home = patch.dict(os.environ, {"HOME": self.top})
        home.start()
        self.addCleanup(home.stop)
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

    def called(self):
        """The fake darling's calls; none yet is an empty list."""
        return self.calls.read_text() if self.calls.exists() else ""

    def script(self, name, body):
        path = Path(self.top, name)
        path.write_text(f"#!/bin/bash\n{body}\n")
        path.chmod(0o755)
        return str(path)

    def raw(self, apps, **more):
        listed = [{"id": name, "exe": self.script("apps/" + name, body), "bound_s": 10, **extra} for name, body, extra in apps]
        return {"slot": self.top + "/slots/one", "install": self.top + "/install", "apps": listed,
                "display": {"mode": "none"}, **more}


class NightlyRunTest(Fixture):
    def nightly(self, name, marker=True):
        data = Path(self.top, "data")
        root = data / "runtimes" / name / "opt/darling"
        (root / "libexec/darling/private/etc").mkdir(parents=True)
        (root / "bin").mkdir()
        (root / "bin/darlingserver").write_text("x")
        (root / "bin/darlingserver").chmod(0o755)
        body = self.script("install/bin/darling.copy", Path(self.top, "install/bin/darling").read_text().partition("\n")[2])
        (root / "bin/darling").write_text(Path(body).read_text() + ("# userns_allowed\n" if marker else ""))
        (root / "bin/darling").chmod(0o755)
        return str(root)

    def run_on(self, install):
        config_ = config.RunConfig(**{**self.config.__dict__, "install_roots": (self.top + "/data/runtimes",)})
        run, fd = rundir.create(config_.data_dir, request.validate({**self.raw([("say", "true", {})]), "install": install}, config_))
        self.addCleanup(os.close, fd)
        return job.Job(config_, run, os.environ).run()

    def records(self):
        return sorted(Path(self.top, "data/prefix-records").glob("*.json"))

    def test_a_nightly_run_is_recorded_and_refused_during_a_removal(self):
        install = self.nightly("nightly-20261221-0123456789")
        with open(self.top + "/data/runtimes/.archive.lock", "w") as removal:
            fcntl.flock(removal, fcntl.LOCK_EX)
            state = self.run_on(install)
        self.assertIn("being removed", state["arms"][0]["apps"][0]["invalid_reason"])
        self.assertEqual(self.records(), [])
        self.assertEqual(self.run_on(install)["state"], "done")
        self.assertEqual(json.loads(self.records()[0].read_text())["launcher"], install + "/bin/darling")
        # The slot is initialized and recorded: another nightly does not start it.
        os.makedirs(json.loads(self.records()[0].read_text())["prefix"] + "/private/etc", exist_ok=True)
        state = self.run_on(self.nightly("nightly-20261222-abcdefabcd"))
        self.assertIn("prefix_needs_update", state["arms"][0]["apps"][0]["invalid_reason"])

    def test_an_older_nightly_is_refused_before_anything_runs_it(self):
        install = self.nightly("nightly-20261221-0123456789", marker=False)
        with self.assertRaisesRegex(request.RequestError, "too old"):
            self.run_on(install)
        self.assertFalse(self.calls.exists())


    def test_the_install_is_identified_by_its_receipt(self):
        install = self.nightly("nightly-20261221-0123456789")
        receipt = Path(install).parents[1] / "nightly-receipt.json"
        receipt.write_text(json.dumps({"date": "20261221", "commit": "0123456789"}))
        said = self.run_on(install)["install"]
        self.assertEqual((said["version"], said["commit"]), ("nightly-20261221-0123456789", "0123456789"))
        receipt.write_text(json.dumps({"date": "20261221", "commit": "ffffffffff"}))  # not this folder's
        self.assertNotIn("version", self.run_on(install)["install"])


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

    def test_the_install_is_never_run_without_the_slot(self):
        """Any other call of a real launcher sets up or changes DPREFIX, or ~/.darling without one."""
        state = self.job([("a", "true", {})], arms=[{"name": "x"}, {"name": "y", "session": "per_app"}]).run()
        self.assertEqual(state["state"], "done", state)
        calls = [line.split("\t") for line in self.calls.read_text().splitlines()]
        self.assertEqual({prefix for prefix, _ in calls}, {self.top + "/slots/one/dprefix"}, calls)
        self.assertEqual({argv.split()[0] for _, argv in calls}, {"shell", "shutdown"}, calls)
        self.assertNotIn("version", state["install"])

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
        self.assertNotIn("shutdown", self.called())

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


    def test_separate_stderr_keeps_stdout_clean_and_both_files_are_evidence(self):
        expect = {"regex": r"RESULT (\w+)", "want": "PASS"}
        body = 'echo RESULT PASS; echo RESULT FAIL >&2; echo tail'
        apps = [("apart", body, {"expect": expect, "separate_stderr": True}), ("mixed", body, {"expect": expect}),
                ("broke", 'echo "dyld[1]: Symbol not found: _x" >&2; exit 134', {"separate_stderr": True}),
                ("said", 'echo "dyld[1]: Symbol not found: _y"; exit 134', {"separate_stderr": True})]
        got = self.apps_of(self.job(apps).run())
        self.assertEqual((got["apart"]["status"], got["apart"]["context"]), ("passed", ["RESULT PASS"]))
        self.assertEqual(Path(got["apart"]["log"]).read_text(), "RESULT PASS\ntail\n")
        self.assertEqual(Path(got["apart"]["stderr"]).read_text(), "RESULT FAIL\n")
        self.assertEqual(Path(got["apart"]["stderr"]).parent, Path(got["apart"]["log"]).parent)
        self.assertEqual((got["mixed"]["status"], "stderr" in got["mixed"]), ("unmet", False))
        self.assertEqual(Path(got["mixed"]["log"]).read_text(), "RESULT PASS\nRESULT FAIL\ntail\n")
        self.assertEqual([got[name]["status"] for name in ("broke", "said")], ["load_failed"] * 2)


    def test_a_run_queued_by_an_older_version_still_runs(self):
        queued = self.job([("a", "true", {})])
        request_file = Path(queued.run_dir.path, "request.json")
        stored = json.loads(request_file.read_text())
        for key in ("separate_stderr", "sha256"):
            del stored["apps"][0][key]
        request_file.write_text(json.dumps(stored))
        state = job.Job(self.config, queued.run_dir, os.environ).run()
        self.assertEqual(self.apps_of(state)["a"]["status"], "exited", state)

    def test_a_cache_source_is_necessary_evidence_and_never_a_pass_of_its_own(self):
        lib = "/usr/lib/libv.dylib"
        expect = {"regex": r"RESULT (\w+)", "want": "PASS"}
        proof = f'echo "cache load source {lib}: policy=cache allow_list=hit" >&2; echo "dyld: loaded: {lib}" >&2; '
        extra = {"expect": expect, "separate_stderr": True, "expect_loaded": [{"name": lib, "source": "cache"}]}
        state = self.job([
            ("good", proof + 'echo "RESULT PASS|$DARLING_DYLD_POLICY_LOG|$DYLD_PRINT_LIBRARIES" >&2; echo RESULT PASS', extra),
            ("code", proof + "echo RESULT PASS; exit 3", extra),
            ("wrong", proof + "echo RESULT FAIL", extra),
            ("crash", proof + "echo '=== darling crash report v1 ===' >&2; echo RESULT PASS", extra),
            ("none", "echo RESULT PASS", extra)]).run()
        got = self.apps_of(state)
        self.assertEqual({name: app["status"] for name, app in got.items()},
                         {"good": "passed", "code": "unmet", "wrong": "unmet", "crash": "crashed", "none": "unverified"})
        self.assertIn("RESULT PASS|1|1", Path(got["good"]["stderr"]).read_text())
        self.assertIn("no loaded images", got["none"]["reason"])

    def test_a_cache_source_does_not_show_that_a_prepend_was_loaded(self):
        lib = self.top + "/over/lib/a.dylib"
        cached = "/usr/lib/libv.dylib"
        body = f'echo "cache load source {cached}: policy=cache"; echo "dyld: loaded: {cached}"'
        state = self.job([("a", body, {"expect_loaded": [{"name": cached, "source": "cache"}]})],
                         arms=[{"name": "x", "prepend": {"insert": [lib]}}]).run()
        self.assertEqual(self.apps_of(state)["a"]["status"], "unverified")
        self.assertIn("prepend", self.apps_of(state)["a"]["reason"])


    def test_a_changed_exe_starts_nothing(self):
        def pinned(name, body):
            digest = hashlib.sha256(f"#!/bin/bash\n{body}\n".encode()).hexdigest()
            return name, body, {"sha256": digest}

        state = self.job([pinned("a", "true"), pinned("b", "exit 0")]).run()
        self.assertEqual([app["status"] for app in state["arms"][0]["apps"]], ["exited", "exited"])
        self.calls.unlink(missing_ok=True)
        running = self.job([pinned("a", "true"), pinned("b", "exit 0")], arms=[{"name": "x", "session": "per_app"}])
        self.script("apps/b", "exit 1")  # changed between submission and start
        state = running.run()
        self.assertEqual((state["state"], state["teardown"]), ("failed", []))
        for app in state["arms"][0]["apps"]:
            self.assertIn("b: ", app["invalid_reason"])
        self.assertNotIn("\tshell", self.called())

    def test_a_cancel_that_arrives_while_the_exes_are_hashed_starts_nothing(self):
        running = self.job([("a", "true", {"sha256": hashlib.sha256(b"#!/bin/bash\ntrue\n").hexdigest()})])
        with patch.object(job.evidence, "changed_file", lambda *_: running.run_dir.request_cancel()):
            state = running.run()
        self.assertEqual((state["state"], state["teardown"]), ("cancelled", []))
        self.assertNotIn("\tshell", self.called())

    def test_an_exe_that_changes_under_a_session_gives_no_result(self):
        later = "true"
        digest = hashlib.sha256(f"#!/bin/bash\n{later}\n".encode()).hexdigest()
        swap = f'echo "#" >> "{self.top}/apps/late"'
        apps = [("first", swap, {}), ("late", later, {"sha256": digest})]
        got = self.apps_of(self.job(apps).run())
        self.assertEqual((got["first"]["status"], got["late"]["status"]), ("exited", "INVALID"))
        self.assertIn("changed", got["late"]["invalid_reason"])
        running = self.job(apps, arms=[{"name": "x", "session": "per_app"}])
        got = self.apps_of(running.run())
        self.assertEqual(got["first"]["status"], "exited")
        self.assertIn("not the expected", got["late"]["invalid_reason"])
        self.assertNotIn("rc", got["late"])


class PrefixGateRunTest(Fixture):
    """Gated runs keep the same start lock as launch_app and the launcher."""

    def slot(self):
        os.makedirs(self.top + "/slots/one/dprefix/private/etc")
        return Path(self.top, "slots/one/dprefix")

    def run_one(self, body="true"):
        run, fd = rundir.create(self.config.data_dir, request.validate(self.raw([("say", body, {})]), self.config))
        self.addCleanup(os.close, fd)
        return job.Job(self.config, run, os.environ).run()

    def probe(self):
        """An app that records whether a writer could take the slot: 1 while the start holds it."""
        return f'flock -n -x "{self.top}/slots/one/dprefix/.darling-launcher/lock" true; echo $? > "{self.top}/probe"'

    def test_an_open_journal_starts_nothing_on_the_slot(self):
        journal = self.slot() / ".darling-launcher/updates/1/journal.json"
        journal.parent.mkdir(parents=True)
        journal.write_text('{"state":"applying"}')
        state = self.run_one()
        self.assertEqual(state["state"], "failed")
        self.assertIn("prefix_update_unfinished", state["arms"][0]["apps"][0]["invalid_reason"])
        self.assertNotIn("\tshell", self.called())

    def test_the_lock_is_held_while_the_guest_starts_and_dropped_after(self):
        slot = self.slot()
        self.assertEqual(self.run_one(self.probe())["state"], "done")
        self.assertEqual(Path(self.top, "probe").read_text(), "1\n")
        with open(slot / ".darling-launcher/lock") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)

    def test_the_lock_is_dropped_once_the_server_is_seen(self):
        self.slot()
        proc = Path(self.top, "proc")
        (proc / "4242").mkdir(parents=True)
        (proc / "4242/comm").write_text("darlingserver\n")
        body = f'echo 4242 > "{self.top}/slots/one/dprefix/.init.pid"; sleep 1; ' + self.probe()
        with patch.object(prefixgate, "PROC", str(proc)):
            self.assertEqual(self.run_one(body)["state"], "done")
        self.assertEqual(Path(self.top, "probe").read_text(), "0\n")

    def test_an_empty_slot_gets_no_lock_file(self):
        self.assertEqual(self.run_one()["state"], "done")
        self.assertFalse(Path(self.top, "slots/one/dprefix/.darling-launcher").exists())


if __name__ == "__main__":
    unittest.main()
