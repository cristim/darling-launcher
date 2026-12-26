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
from types import SimpleNamespace
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
from darling_run import config, job, manifest, mcp_tools, outcome, paths, prefixgate, request, rundir, teardown  # noqa: E402
sys.path.insert(0, str(HERE))
import manifest_fixture  # noqa: E402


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

    def run_on(self, install, **more):
        config_ = config.RunConfig(**{**self.config.__dict__, "install_roots": (self.top + "/data/runtimes",)})
        run, fd = rundir.create(config_.data_dir, request.validate({**self.raw([("say", "true", {})]), "install": install, **more}, config_))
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
        for mode in ("nonroot", "default"):
            with self.subTest(mode), self.assertRaisesRegex(request.RequestError, "rootless only"):
                self.run_on(install, mode=mode)
        state = self.run_on(install)
        self.assertEqual((state["state"], state["install"]["runtime_files"]), ("done", "no_manifest"))
        self.assertEqual(json.loads(self.records()[0].read_text())["launcher"], install + "/bin/darling")
        self.assertIs(json.loads(self.records()[0].read_text())["never_setuid"], True)  # recorded before the first start
        # The slot is initialized and recorded: another nightly does not start it.
        os.makedirs(json.loads(self.records()[0].read_text())["prefix"] + "/private/etc", exist_ok=True)
        state = self.run_on(self.nightly("nightly-20261222-abcdefabcd"))
        self.assertIn("prefix_needs_update", state["arms"][0]["apps"][0]["invalid_reason"])

    def recorded_nightly(self):
        install = self.nightly("nightly-20261221-0123456789")
        system = Path(install, "libexec/darling/system")
        system.write_text("installed")
        manifest_fixture.record(self.top + "/data", "nightly-20261221-0123456789")
        return install, system

    def test_a_nightly_with_a_changed_file_is_not_started(self):
        install, system = self.recorded_nightly()
        state = self.run_on(install)
        self.assertEqual((state["state"], state["install"]["runtime_files"]), ("done", "checked"))
        record = self.records()[0]
        record.unlink()
        self.calls.unlink()
        system.write_text("changed!!")
        state = self.run_on(install)
        self.assertEqual((state["state"], state["install"]["runtime_files"]), ("failed", "changed"))
        self.assertIn("system was changed", state["arms"][0]["apps"][0]["invalid_reason"])
        self.assertEqual((self.called(), self.records()), ("", []))

    def test_the_files_are_compared_before_each_session(self):
        install, system = self.recorded_nightly()
        apps = self.raw([("grow", f"echo longer >> '{system}'", {}), ("next", "true", {})])["apps"]
        with patch.object(job.nightly, "check_files", wraps=job.nightly.check_files) as compared:
            state = self.run_on(install, apps=apps, arms=[{"name": "one", "session": "per_app"}])
        self.assertEqual(compared.call_count, 2)
        self.assertEqual((state["state"], state["install"]["runtime_files"]), ("partial", "changed"))
        first, second = state["arms"][0]["apps"]
        self.assertEqual((first["rc"], second["status"]), (0, "INVALID"))
        self.assertIn("system was changed", second["invalid_reason"])
        self.assertEqual(self.called().count("shell"), 1)

    def test_a_run_that_reaches_no_session_says_the_files_were_not_compared(self):
        install = self.recorded_nightly()[0]
        with patch.object(job.gates, "floor_reason", return_value="disk floor"):
            state = self.run_on(install)
        self.assertEqual(state["install"]["runtime_files"], "not_checked")

    def test_a_cancel_ends_the_comparison(self):
        install = self.recorded_nightly()[0]
        real = manifest._mount_id

        def cancel(fd, name):
            for run in Path(self.top, "data").rglob("state.json"):
                run.with_name("cancel").touch()
            return real(fd, name)

        with patch.object(manifest, "_mount_id", side_effect=cancel) as looked:
            state = self.run_on(install)
        self.assertEqual(state["state"], "cancelled")
        self.assertEqual(state["arms"][0]["apps"][0]["invalid_reason"], "cancelled")
        self.assertEqual(looked.call_count, 1)
        self.assertEqual((self.called(), self.records()), ("", []))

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


class PerAppTest(Fixture):
    SHOW = 'echo "${MY_VAR-unset}|${DARLING_OSLOG_STDERR-unset}|${DYLD_FRAMEWORK_PATH-unset}|${DYLD_SHARED_CACHE_SPLIT_POLICY-unset}"'

    def run_job(self, apps, **more):
        run, fd = rundir.create(self.config.data_dir, request.validate(self.raw(apps, **more), self.config))
        self.addCleanup(os.close, fd)
        state = job.Job(self.config, run, os.environ).run()
        return run, state, {app["id"]: app for app in state["arms"][0]["apps"]}

    def log(self, app):
        return Path(app["log"]).read_text().strip().replace(paths.GUEST_ROOT, "").replace(self.top, "")

    def test_each_app_of_a_session_has_its_own_settings(self):
        over = self.top + "/over/"
        for name in ("armfw", "appfw"):
            os.makedirs(over + name + "/X.framework")
        for name in ("one.txt", "two.txt"):
            Path(over + name).write_text(name)
        run, state, apps = self.run_job(
            [("one", self.SHOW, {"env": {"MY_VAR": "app", "DYLD_SHARED_CACHE_SPLIT_POLICY": over + "one.txt"},
                                 "prepend": {"framework": [over + "appfw"]}}),
             ("two", self.SHOW, {"env": {"MY_VAR": None, "DARLING_OSLOG_STDERR": None, "DARLING_CRASH_REPORT": None}}),
             ("three", self.SHOW + '; echo "$DARLING_CRASH_REPORT"', {})],
            env={"MY_VAR": "top", "DARLING_OSLOG_STDERR": "1"},
            arms=[{"name": "a", "env": {"MY_VAR": "arm", "DYLD_SHARED_CACHE_SPLIT_POLICY": over + "two.txt"},
                   "prepend": {"framework": [over + "armfw"]}}])
        self.assertEqual(self.log(apps["one"]), "app|1|/over/appfw:/over/armfw|/over/one.txt")
        self.assertEqual(self.log(apps["two"]), "unset|unset|/over/armfw|/over/two.txt")
        self.assertEqual(self.log(apps["three"]), "arm|1|/over/armfw|/over/two.txt\n1")
        self.assertEqual(len(state["teardown"]), 1)  # one session
        one = apps["one"]
        self.assertEqual((one["env"]["MY_VAR"], one["policy"]["path"]), ("app", over + "one.txt"))
        self.assertEqual([o["path"] for o in one["overrides"]], [over + "appfw/X.framework", over + "armfw/X.framework"])
        self.assertEqual(one["policy"]["sha256"], hashlib.sha256(b"one.txt").hexdigest())
        self.assertNotIn("MY_VAR", apps["two"]["env"])
        self.assertNotIn("env", apps["three"])

    def test_an_app_prepend_needs_an_expect_loaded_path_and_no_dangling_link(self):
        os.makedirs(self.top + "/over/bad")
        os.symlink("nowhere", self.top + "/over/bad/link")
        insert = {"prepend": {"insert": [self.top + "/over/lib/a.dylib"]}}
        _, state, apps = self.run_job([("plain", "true", {}), ("own", "true", insert),
                                       ("bad", "true", {"prepend": {"framework": [self.top + "/over/bad"]}})])
        self.assertEqual({k: v["status"] for k, v in apps.items()}, {"plain": "exited", "own": "unverified", "bad": "INVALID"})
        self.assertIn("dangling symlink", apps["bad"]["invalid_reason"])
        self.assertNotIn("rc", apps["bad"])
        self.assertEqual(state["state"], "invalid")

    def test_an_apps_own_prepend_needs_a_loaded_path_of_its_own(self):
        over = self.top + "/over/"
        # "stage2" starts with "stage" as a string only.
        for name in ("stage", "stage2"):
            os.makedirs(over + name)
            Path(over + name + "/Foo.dylib").write_text(name)
        os.symlink(over + "stage2/Foo.dylib", over + "stage/Link.dylib")

        def app(name, prepend, expected, loaded):
            return (name, f'echo "dyld: loaded: {paths.GUEST_ROOT}{loaded}"',
                    {"prepend": prepend, "expect_loaded": [{"name": os.path.basename(expected), "path": expected}]})

        mine, theirs = over + "stage/Foo.dylib", over + "stage2/Foo.dylib"
        own = {"library": [over + "stage"]}
        _, _, apps = self.run_job([app("arms", own, theirs, theirs), app("mine", own, mine, mine),
                                   app("insert", {"insert": [mine]}, mine, mine),
                                   app("link", own, over + "stage/Link.dylib", theirs)],
                                  arms=[{"name": "a", "prepend": {"library": [over + "stage2"]}}])
        self.assertEqual({k: v["status"] for k, v in apps.items()},
                         {"arms": "unverified", "mine": "exited", "insert": "exited", "link": "unverified"})
        self.assertIn("own prepend", apps["arms"]["reason"])

    def test_an_apps_missing_override_costs_only_that_app(self):
        for name in ("gone", "stays"):
            os.makedirs(f"{self.top}/over/{name}")
        Path(self.top, "over/gone.dylib").write_text("x")
        raw = self.raw([("dir", "true", {"prepend": {"library": [self.top + "/over/gone"]}}),
                        ("file", "true", {"prepend": {"insert": [self.top + "/over/gone.dylib"]}}),
                        ("fine", "true", {"prepend": {"library": [self.top + "/over/stays"]}})])
        run, fd = rundir.create(self.config.data_dir, request.validate(raw, self.config))
        self.addCleanup(os.close, fd)
        os.rmdir(self.top + "/over/gone")  # while the run waits
        os.unlink(self.top + "/over/gone.dylib")
        state = job.Job(self.config, run, os.environ).run()
        apps = state["arms"][0]["apps"]
        self.assertEqual((state["state"], [a["status"] for a in apps]), ("invalid", ["INVALID", "INVALID", "unverified"]))
        self.assertIn(self.top + "/over/gone", apps[0]["invalid_reason"])
        self.assertIn(self.top + "/over/gone.dylib", apps[1]["invalid_reason"])

    def test_an_unreadable_policy_is_named_by_its_path(self):
        policy = Path(self.top, "over/policy.txt")
        policy.write_text("x")
        raw = self.raw([("one", "true", {"env": {"DYLD_SHARED_CACHE_SPLIT_POLICY": str(policy)}})])
        run, fd = rundir.create(self.config.data_dir, request.validate(raw, self.config))
        self.addCleanup(os.close, fd)
        policy.chmod(0)
        app = job.Job(self.config, run, os.environ).run()["arms"][0]["apps"][0]
        self.assertEqual(app["invalid_reason"], f"cannot read {policy}: Permission denied")

    def test_an_arms_override_that_goes_away_still_fails_the_run(self):
        os.makedirs(self.top + "/over/armlib")
        _, state, apps = self.run_job([("first", f"rmdir {self.top}/over/armlib", {}), ("own", "true", {"env": {"MY_VAR": "1"}})],
                                      arms=[{"name": "a", "session": "per_app", "prepend": {"library": [self.top + "/over/armlib"]}}])
        self.assertIn(state["state"], ("failed", "partial"))
        self.assertIn("armlib", state["error"])

    def test_an_app_that_differs_by_prepend_alone_is_described(self):
        library = self.top + "/over/lib/a.dylib"
        _, _, apps = self.run_job([("one", "true", {"prepend": {"insert": [library]}})], env={"MY_VAR": "1"})
        one = apps["one"]
        self.assertEqual((one["env"], one["overrides"], one["policy"]),
                         ({"MY_VAR": "1"}, [{"path": library, "sha256": hashlib.sha256(b"x").hexdigest()}], None))
        self.assertNotIn("session", one)

    def test_a_link_that_dangled_at_the_request_still_blocks_the_app(self):
        os.makedirs(self.top + "/over/fw/d")
        link = self.top + "/over/fw/d/link"
        os.symlink("nowhere", link)
        raw = self.raw([("one", "true", {"prepend": {"framework": [self.top + "/over/fw"]}})])
        run, fd = rundir.create(self.config.data_dir, request.validate(raw, self.config))
        self.addCleanup(os.close, fd)
        os.unlink(link)  # repaired while the run waits
        app = job.Job(self.config, run, os.environ).run()["arms"][0]["apps"][0]
        self.assertEqual(app["status"], "INVALID")
        self.assertIn("dangling symlink", app["invalid_reason"])

    def test_a_loaded_file_belongs_to_the_deepest_prepend_entry(self):
        outer, inner = self.top + "/over/own", self.top + "/over/own/sub"
        os.makedirs(inner)
        for directory in (outer, inner):
            Path(directory, "Foo.dylib").write_text("x")

        def status(own, arms, loaded):
            path = loaded + "/Foo.dylib"
            _, _, apps = self.run_job([("one", f'echo "dyld: loaded: {paths.GUEST_ROOT}{path}"',
                                        {"prepend": {"library": [own]}, "expect_loaded": [{"name": "Foo.dylib", "path": path}]})],
                                      arms=[{"name": "a", "prepend": {"library": [arms]}}])
            return apps["one"]["status"]

        self.assertEqual(status(outer, inner, inner), "unverified")
        self.assertEqual(status(inner, outer, inner), "exited")
        self.assertEqual(status(outer, outer, inner), "exited")

    def test_a_session_with_no_app_left_is_not_started(self):
        os.makedirs(self.top + "/over/fw/d")
        raw = self.raw([("gone", "true", {"prepend": {"framework": [self.top + "/over/fw"]}}), ("ok", "true", {})],
                       arms=[{"name": "a", "session": "per_app"}])
        run, fd = rundir.create(self.config.data_dir, request.validate(raw, self.config))
        self.addCleanup(os.close, fd)
        os.symlink("nowhere", self.top + "/over/fw/d/link")  # appears while the run waits
        state = job.Job(self.config, run, os.environ).run()
        self.assertEqual([a["status"] for a in state["arms"][0]["apps"]], ["INVALID", "exited"])
        self.assertEqual(self.called().count(" shell ") + self.called().count("\tshell "), 1)

    def pin(self, name, content="x", sha256=None):
        path = Path(self.top, "over", name)
        path.write_text(content)
        return {"path": str(path), "sha256": sha256 or hashlib.sha256(content.encode()).hexdigest()}

    def test_a_wrong_file_hash_costs_only_that_app(self):
        _, state, apps = self.run_job([("one", "true", {"files": [self.pin("a")]}),
                                       ("two", "true", {"files": [self.pin("b"), self.pin("c", sha256="0" * 64)]}),
                                       ("three", "true", {"files": []})])
        self.assertEqual([a["status"] for a in apps.values()], ["exited", "INVALID", "exited"])
        self.assertRegex(apps["two"]["invalid_reason"], f"^files: {self.top}/over/c has sha256 ")
        self.assertNotIn("rc", apps["two"])
        self.assertEqual(state["state"], "invalid")

    def test_a_file_that_changes_during_the_session_invalidates_its_app(self):
        pinned = self.pin("staged")
        _, state, apps = self.run_job([("writer", f"echo y > {pinned['path']}", {"expect": {"regex": "x", "want": "x"}}),
                                       ("user", "true", {"files": [pinned]})])
        self.assertEqual((apps["writer"]["status"], apps["user"]["status"], state["state"]), ("unmet", "INVALID", "invalid"))
        self.assertRegex(apps["user"]["invalid_reason"], "^after the session, files: .* has sha256 ")
        self.assertEqual(apps["user"]["rc"], 0)

    def test_a_pinned_link_that_leaves_the_roots_is_refused(self):
        link = Path(self.top, "over/link")
        link.symlink_to(self.pin("target")["path"])
        raw = self.raw([("say", "true", {"files": [{"path": str(link), "sha256": hashlib.sha256(b"x").hexdigest()}]})])
        run, fd = rundir.create(self.config.data_dir, request.validate(raw, self.config))
        self.addCleanup(os.close, fd)
        Path(self.top, "outside").write_text("x")  # the same content
        link.unlink()
        link.symlink_to(self.top + "/outside")
        app = job.Job(self.config, run, os.environ).run()["arms"][0]["apps"][0]
        self.assertIn("leads outside the allowed roots", app["invalid_reason"])

    def test_a_request_without_per_app_settings_writes_the_same_spec(self):
        run, _, _ = self.run_job([("say", "true", {"args": ["x"]})], env={"MY_VAR": "1", "DARLING_OSLOG_STDERR": "1"})
        guest = lambda name: paths.GUEST_ROOT + run.path + "/arms/default/apps/say/" + name
        tokens = ["DRSPEC1", "app", "say", paths.GUEST_ROOT + self.top + "/apps/say", "10", guest("log"), "", "3",
                  "DARLING_CRASH_REPORT=1", "MY_VAR=1", "DARLING_OSLOG_STDERR=1", "1", "x", "end"]
        self.assertEqual(Path(run.path, "arms/default/sessions/0.spec").read_bytes(),
                         "".join(t + "\0" for t in tokens).encode())


class JobTest(Fixture):
    def job(self, apps, **more):
        run, fd = rundir.create(self.config.data_dir, request.validate(self.raw(apps, **more), self.config))
        self.addCleanup(os.close, fd)
        return job.Job(self.config, run, os.environ)

    def apps_of(self, state, arm=0):
        return {app["id"]: app for app in state["arms"][arm]["apps"]}

    def test_a_failed_app_from_the_store_gets_a_note(self):
        os.makedirs(self.top + "/apps/.darling-launcher")
        catalog = Path(self.top, "apps/.darling-launcher/catalog.json")
        bundles = ("gone", "fail", "fine", "wanted", "other")
        for name in bundles:
            os.makedirs(f"{self.top}/apps/{name}.app")
        catalog.write_text(json.dumps({"apps": [
            {"bundle": f"{name}.app", "name": "GUEST TEXT", "origin": "App-Store" if name == "other" else "app-store"}
            for name in bundles] + [{"bundle": 7, "origin": "app-store"}]}))
        wanted = {"expect": {"regex": r"RESULT (\w+)", "want": "PASS", "rc": 173}}
        apps = [(name, body, {"exe": self.script(f"apps/{name}.app/run", body), **extra}) for name, body, extra in (
            ("gone", "exit 173", {}), ("fail", "exit 3", {}), ("fine", "true", {}),
            ("wanted", "echo RESULT PASS; exit 173", wanted), ("other", "exit 173", {}))]
        running = self.job(apps)
        catalog.write_text("{}")  # what the request saw counts
        running.run()
        state = running.run_dir.state()  # as saved
        results = self.apps_of(state)
        self.assertEqual({k: v["status"] for k, v in results.items()},
                         {"gone": "exited", "fail": "exited", "fine": "exited", "wanted": "passed", "other": "exited"})
        self.assertEqual({k: v["note"] for k, v in results.items() if "note" in v},
                         {"gone": outcome.NO_RECEIPT_TEXT.format(name="gone") + " " + outcome.STORE_APP_RULE,
                          "fail": outcome.STORE_APP_RULE})
        views = {app["id"]: app for app in mcp_tools.page("r", state, 0, 20)["apps"]}
        self.assertEqual(views["gone"]["note"], results["gone"]["note"])  # not cut like the guest's texts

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

    def test_required_lines_decide_the_status_and_are_named(self):
        expect = {"regex": "(DONE)", "want": "DONE", "require": [{"regex": "^FAIL:", "count": 0}]}
        state = self.job([("good", "echo DONE", {"expect": expect}), ("bad", "echo 'FAIL: x'; echo DONE", {"expect": expect}),
                          ("cut", "echo DONE; printf 'a%.0s' {1..5000}; echo", {"expect": expect})]).run()
        got = {name: (app["status"], app["expectation_met"]) for name, app in self.apps_of(state).items()}
        self.assertEqual(got, {"good": ("passed", True), "bad": ("unmet", False), "cut": ("unverified", None)}, state)
        self.assertIn("required 0", self.apps_of(state)["bad"]["reason"])

    def test_a_mismatch_of_the_main_pattern_is_named(self):
        expect = {"regex": "RESULT (\\w+)", "want": "PASS", "require": [{"regex": "never"}]}
        state = self.job([("other", "echo RESULT FAIL", {"expect": expect}), ("silent", "true", {"expect": expect})]).run()
        got = {name: (app["status"], app["reason"]) for name, app in self.apps_of(state).items()}
        self.assertEqual(got, {"other": ("unmet", "'RESULT (\\\\w+)' gave 'FAIL', wanted 'PASS'"),
                               "silent": ("unmet", "no line matches 'RESULT (\\\\w+)'")}, state)

    def test_the_mode_reaches_start_and_shutdown(self):
        darling = Path(self.top, "install/bin/darling")
        first, comment, run = darling.read_text().split("\n", 2)
        darling.write_text(f'{first}\n{comment}\necho "$1 ${{DARLING_ROOTLESS-unset}} ${{DARLING_NONROOT-unset}}" >> "{self.top}/modes"\n{run}')
        for mode, want in ((None, "1 unset"), ("rootless", "1 unset"), ("nonroot", "unset 1"), ("default", "unset unset")):
            with self.subTest(mode), patch.dict(os.environ, {"DARLING_NONROOT": "1", "DARLING_ROOTLESS": "1"}):
                Path(self.top, "modes").write_text("")
                state = self.job([("a", "true", {})], **({"mode": mode} if mode else {})).run()
                self.assertEqual(state["state"], "done", state)
                self.assertEqual(Path(self.top, "modes").read_text(), f"shell {want}\nshutdown {want}\n")
                # The fake server has no namespace of its own.
                self.assertEqual((state["mode"], state["teardown"][0]["mode_used"]), (mode or "rootless", "nonroot"))

    def test_a_mode_that_would_copy_into_an_overlay_prefix_is_refused(self):
        os.makedirs(self.top + "/slots/one/dprefix")
        record, stamp = (Path(self.top, "slots/one/dprefix", name) for name in (".darling-fsmode", ".darling-image-mirror"))
        running = self.job([("a", "true", {})], mode="nonroot")

        def refused(mode):
            try:
                request.validate(self.raw([("a", "true", {})], mode=mode), self.config)
            except request.RequestError as error:
                self.assertIn("would copy the system image", str(error))
                return True
            return False

        for recorded, stamped, overlay in ((None, False, False), ("copy\n", True, False), ("overlayfs\n", False, True),
                                           ("fuse-overlayfs\r\n", False, True), (None, True, True), ("junk\n", True, True)):
            with self.subTest(recorded, stamped=stamped):
                record.unlink(missing_ok=True)
                stamp.unlink(missing_ok=True)
                if recorded:
                    record.write_text(recorded)
                if stamped:
                    stamp.write_text("1 2 3\n")
                self.assertEqual([refused(m) for m in ("nonroot", "default", "rootless")], [overlay, overlay, False])
                with patch.object(paths, "setuid_root", return_value=True):  # runs as root: nothing is copied
                    self.assertEqual([refused(m) for m in ("nonroot", "default")], [False, False])
        state = running.run()  # used as an overlay after the request was accepted
        self.assertIn("would copy", state["arms"][0]["apps"][0]["invalid_reason"])
        self.assertNotIn("\tshell", self.called())

    def test_an_unknown_mode_or_a_mode_variable_is_refused(self):
        for more, message in (({"mode": "root"}, "mode"), ({"env": {"DARLING_NONROOT": "1"}}, "set by the engine")):
            with self.subTest(more), self.assertRaisesRegex(request.RequestError, message):
                request.validate(self.raw([("a", "true", {})], **more), self.config)

    def test_setuid_root_needs_the_owner_the_bit_and_a_mount_that_honours_it(self):
        for uid, mode, flags, want in ((0, 0o104755, 0, True), (0, 0o104755, os.ST_NOSUID, False),
                                       (0, 0o104755, os.ST_RDONLY, True), (0, 0o100755, 0, False), (1, 0o104755, 0, False)):
            with self.subTest(uid=uid, mode=oct(mode), flags=flags), \
                    patch.object(paths.os, "stat", return_value=SimpleNamespace(st_uid=uid, st_mode=mode)), \
                    patch.object(paths.os, "statvfs", return_value=SimpleNamespace(f_flag=flags)):
                self.assertIs(paths.setuid_root("/x/bin/darling"), want)

    def test_the_container_mode_is_read_from_proc(self):
        me = str(os.getuid()).encode()
        same, other = b"0 0 4294967295", "mnt:[2]"
        for status, mapped, namespace, want in (
                (b"Uid:\t0\t0\t0\t0\n", b"", "", "root"), (b"Uid:\t1\t1\t1\t1\n", b"0 %s 1" % me, "", "rootless"),
                (b"", same, "mnt:[1]", "nonroot"), (b"", same, other, "root"),  # a setuid root server that dropped its ids
                (b"", same, "", None), (b"", b"0 7 1", "mnt:[1]", None), (b"", b"", "mnt:[1]", None)):
            files = {("7", "status"): status, ("7", "uid_map"): mapped, ("self", "uid_map"): same}
            links = {"7": namespace, "self": "mnt:[1]"}
            with self.subTest(mapped, namespace=namespace), patch.object(teardown, "_read", lambda pid, name: files[str(pid), name]), \
                    patch.object(teardown, "_link", lambda pid, name: links[str(pid)]):
                self.assertEqual(teardown.container_mode(7), want)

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

    def test_an_app_ends_its_place_without_any_signal_to_the_watchdog(self):
        # Under Darling a TERM did not end a waiting bash. Ignored from the start, which bash cannot undo, it
        # never does here either.
        darling = Path(self.top, "install/bin/darling")
        first, comment, run = darling.read_text().split("\n", 2)
        darling.write_text(f"{first}\n{comment}\ntrap '' TERM\n{run}")
        # The first app leaves a child behind that keeps its stdout and stderr open.
        body = 'echo out; echo err >&2; sleep 30 & sleep 1'
        got = self.apps_of(self.job([("done", body, {"separate_stderr": True}), ("hang", "sleep 30", {})]).run())
        done, hang = got["done"], got["hang"]
        self.assertLess(done["end"] - done["start"], 6, done)
        self.assertEqual((done["status"], done["rc"], done["timed_out"]), ("exited", 0, False))
        self.assertEqual((Path(done["log"]).read_text(), Path(done["stderr"]).read_text()), ("out\n", "err\n"))
        self.assertEqual((hang["rc"], hang["timed_out"]), (137, True))
        self.assertGreaterEqual(hang["end"] - hang["start"], 10)

    def test_only_the_started_program_s_crash_is_the_app_s_status(self):
        report = ("report() { printf '=== darling crash report v1 ===\\nprocess: pid %d tid %d\\nsignal: %s\\n"
                  "=== end darling crash report ===\\n' $1 $1 \"$2\" >&2; }; ")
        children = report + "(report $BASHPID 'SIGSEGV (11)'); (report $BASHPID 'SIGABRT (6)'); "
        passing = {"expect": {"regex": r"RESULT (\w+)", "want": "PASS"}}
        got = self.apps_of(self.job([
            ("children", children + "echo RESULT PASS", {**passing, "separate_stderr": True}),
            ("strict", children + "echo RESULT PASS", {**passing, "fail_on_child_crash": True}),
            # Its own report, also when it then exits 0 as a handler might make it.
            ("own", children + "report $$ 'SIGBUS (10)'; echo RESULT PASS", passing)]).run())
        self.assertEqual({name: app["status"] for name, app in got.items()},
                         {"children": "passed", "strict": "crashed", "own": "crashed"}, got)
        self.assertEqual({name: app["crash"] and app["crash"]["signal"] for name, app in got.items()},
                         {"children": None, "strict": None, "own": "SIGBUS"})
        for app in got.values():
            self.assertEqual((app["child_crashes"]["count"], app["child_crashes"]["first"]["signal"]), (2, "SIGSEGV"))
            self.assertNotEqual(app["child_crashes"]["first"]["pid"], None)
        self.assertIn("2 child", got["strict"]["reason"])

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
        for key in ("separate_stderr", "fail_on_child_crash", "sha256"):
            del stored["apps"][0][key]
        del stored["mode"]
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
