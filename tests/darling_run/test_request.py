# SPDX-License-Identifier: GPL-3.0-or-later
import copy
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from darling_run import config, paths, request  # noqa: E402


class RequestTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.top = os.path.realpath(temporary.name)
        for name in ("slots/one", "install/bin", "apps", "over/fw/X.framework/Versions/A/Resources", "over/lib", "out",
                     "data/mounts"):
            os.makedirs(f"{self.top}/{name}")
        Path(self.top, "install/bin/darling").write_bytes(b"x" + paths.SCOPED_SHUTDOWN_MARKERS[1])
        os.chmod(self.top + "/install/bin/darling", 0o755)
        for name in ("apps/tool", "out/tool", "over/lib/a.dylib", "over/lib/b.dylib", "data/mounts/tool"):
            self.file(name, 0o755)
        self.file("apps/plain", 0o644)
        self.config = config.RunConfig(
            data_dir=self.top + "/data", gate_argv=None, gate_status_argv=None, slot_roots=(self.top + "/slots",),
            install_roots=(self.top + "/install",), app_roots=(self.top + "/apps",), override_roots=(self.top + "/over",),
            extra_env_names=("MY_VAR", "DPREFIX", "GUEST_SLOTS"), disk_floor_mb=None, btrfs_metadata_max_pct=None, max_run_s=5400)
        self.base = {"slot": self.top + "/slots/one", "install": self.top + "/install",
                     "apps": [{"id": "a", "exe": self.top + "/apps/tool", "bound_s": 60}]}

    def file(self, name, mode):
        path = Path(self.top, name)
        path.write_text("x")
        path.chmod(mode)

    def check(self, app=None, arm=None, **changes):
        raw = copy.deepcopy(self.base)
        raw.update(changes)
        if app is not None:
            raw["apps"][0].update(app)
        if arm is not None:
            raw["arms"] = [{"name": "x", **arm}]
        return request.validate(raw, self.config)

    def refused(self, pattern, **changes):
        with self.subTest(changes=str(changes)[:100]), self.assertRaisesRegex(request.RequestError, pattern):
            self.check(**changes)

    def test_an_executable_in_a_blocked_bundle_is_refused(self):
        prefix = self.top + "/apps/prefix"
        bundle, catalog = prefix + "/Applications/S.app", Path(prefix, ".darling-launcher/catalog.json")
        os.makedirs(bundle)
        os.makedirs(catalog.parent)
        self.file("apps/prefix/Applications/S.app/run", 0o755)
        self.file("apps/prefix/free", 0o755)
        os.symlink(bundle + "/run", self.top + "/apps/link")
        os.symlink(bundle, self.top + "/apps/S2.app")
        os.symlink(prefix, self.top + "/apps/p2")

        def write(*records):
            catalog.write_text(json.dumps({"apps": list(records)}))

        record = {"bundle": "Applications/S.app", "blocked": "why not", "origin": "app-store"}  # as every iPad app
        write(record)
        for exe in (bundle + "/run", self.top + "/apps/link", self.top + "/apps/S2.app/run",
                    self.top + "/apps/p2/Applications/S.app/run"):
            self.refused("never starts: why not", app={"exe": exe})
        self.check(app={"exe": prefix + "/free"})
        write({"bundle": "Applications/S.app"})
        self.check(app={"exe": bundle + "/run"})
        write({"bundle": "Applications/S.app", "blocked": None})
        self.refused("never starts", app={"exe": bundle + "/run"})
        for text in ("{broken", "[]", '{"apps": {}}', '{"apps": [1]}', '{"apps": [{"blocked": "x"}]}', " " * (4 << 20) + '{"apps": []}'):
            catalog.write_text(text)
            self.refused("cannot tell", app={"exe": bundle + "/run"})
        catalog.unlink()
        self.check(app={"exe": bundle + "/run"})
        os.symlink("gone", catalog)
        self.refused("cannot tell", app={"exe": bundle + "/run"})

    def test_the_display_of_an_app(self):
        self.assertEqual(self.check()["apps"][0]["display"], "wayland")
        self.assertEqual(self.check(app={"display": "x11"})["apps"][0]["display"], "x11")
        self.refused("display must be one of wayland, x11", app={"display": "xorg"})
        self.refused("x11 needs display.mode headless", app={"display": "x11"}, display={"mode": "none"})
        both = "DARLING_APPKIT_BACKEND is '{}' but its display is '{}'"
        x11, wayland = {"DARLING_APPKIT_BACKEND": "x11"}, {"DARLING_APPKIT_BACKEND": "wayland"}
        for changes in ({"env": x11}, {"arm": {"env": x11}}, {"app": {"env": x11}}):
            self.refused(both.format("x11", "wayland"), **changes)
        self.refused(both.format("wayland", "x11"), env=wayland, app={"display": "x11"})
        # The merged value counts: the more specific level wins, and null sets nothing.
        for changes in ({"env": wayland}, {"env": x11, "arm": {"env": wayland}}, {"env": x11, "app": {"env": wayland}},
                        {"env": x11, "app": {"env": {"DARLING_APPKIT_BACKEND": None}}},
                        {"env": wayland, "app": {"display": "x11", "env": x11}}, {"env": x11, "display": {"mode": "none"}}):
            self.check(**changes)

    def test_screenshot_on_is_one_short_line_and_needs_screenshots(self):
        self.assertNotIn("screenshot_on", self.check()["apps"][0])
        self.assertEqual(self.check(app={"screenshot_on": "é" * 200})["apps"][0]["screenshot_on"], "é" * 200)
        for value in ("", "x" * 201, "a\nb", "a\x7f", 5):
            self.refused("screenshot_on must be a string of 1 to 200", app={"screenshot_on": value})
        for more in ({"mode": "none"}, {"screenshots": False}):
            self.refused("screenshot_on needs display.screenshots", app={"screenshot_on": "x"}, display=more)

    def test_per_app_env_and_prepend_are_checked_like_an_arms(self):
        for name in ("DPREFIX", "DARLING_DYLD_COLLECT_MISSING", "GUEST_X", "DYLD_LIBRARY_PATH", "NOT_ALLOWED",
                     "DARLING_LAUNCHD_STDERR"):
            for value in ("1", None):
                self.refused(name, app={"env": {name: value}})
        self.refused("belongs to the session", app={"env": {"DARLING_LAUNCHD_STDERR": "1"}})
        self.refused("must be an existing", app={"env": {"DYLD_SHARED_CACHE_SPLIT_DIR": self.top + "/out"}})
        self.refused("must be an existing", app={"prepend": {"framework": [self.top + "/out"]}})
        self.refused("unknown key", app={"prepend": {"frameworks": []}})
        self.refused("null only leaves out", env={"MY_VAR": None})
        self.assertNotIn("MY_VAR", self.check(env={"MY_VAR": "1"}, arm={"env": {"MY_VAR": None}})["arms"][0]["env"])
        self.assertEqual({"env", "prepend", "overrides"} & set(self.check()["apps"][0]), set())

    def test_files_are_checked_for_form_and_place_only(self):
        item = {"path": self.top + "/over/lib/a.dylib", "sha256": "A" * 64}
        self.assertEqual(self.check(app={"files": [item] * 16})["apps"][0]["files"][0], {**item, "sha256": "a" * 64})
        self.refused("0 to 16", app={"files": [item] * 17})
        self.refused("64 hex", app={"files": [{**item, "sha256": "a" * 63}]})
        self.refused("missing sha256", app={"files": [{"path": item["path"]}]})
        for path in (self.top + "/out/tool", self.top + "/over/lib/absent", self.top + "/over/lib", "relative"):
            self.refused("files.path must be an existing file", app={"files": [{**item, "path": path}]})

    def test_128_apps_with_settings_fit_in_one_request(self):
        item = {"path": self.top + "/over/lib/a.dylib", "sha256": "a" * 64}
        settings = {"env": {"MY_VAR": "v" * 200}, "prepend": {"framework": [self.top + "/over/fw"]}, "files": [item] * 3,
                    "expect_loaded": [{"name": "a.dylib", "path": item["path"]}], "expect": {"regex": "RESULT (\\w+)", "want": "PASS"}}
        apps = [{"id": f"app{n}", "exe": self.top + "/apps/tool", "bound_s": 40, **settings} for n in range(128)]
        self.assertEqual(len(self.check(apps=apps)["apps"]), 128)
        self.refused("1 to 128", apps=apps + [{**apps[0], "id": "one-more"}])

    def test_a_file_may_be_under_any_root_of_the_run(self):
        os.makedirs(self.top + "/slots/one/dprefix")
        for name in ("apps", "over", "install", "data/mounts", "slots/one/dprefix"):
            self.file(name + "/pinned", 0o644)
            with self.subTest(name):
                self.check(app={"files": [{"path": f"{self.top}/{name}/pinned", "sha256": "a" * 64}]})
        for name in ("out", "slots/one"):
            self.file(name + "/pinned", 0o644)
            self.refused("files.path must be", app={"files": [{"path": f"{self.top}/{name}/pinned", "sha256": "a" * 64}]})

    def test_defaults(self):
        result = self.check()
        self.assertEqual((result["dprefix"], result["max_wait_s"], result["collect_missing"]),
                         (self.top + "/slots/one/dprefix", 7200, False))
        self.assertEqual(result["display"], {"mode": "headless", "size": "1280x720", "screenshots": True})
        arm = result["arms"][0]
        self.assertEqual((arm["name"], arm["session"], arm["env"], arm["expect"], arm["invalid_reason"]),
                         ("default", "shared", {}, {}, None))
        self.assertEqual(arm["expect_loaded"], {"a": []})
        self.assertFalse(self.check(display={"mode": "none"})["display"]["screenshots"])

    def test_separate_stderr_is_a_flag_per_app(self):
        self.assertFalse(self.check()["apps"][0]["separate_stderr"])
        self.assertTrue(self.check(app={"separate_stderr": True})["apps"][0]["separate_stderr"])
        self.refused("separate_stderr must be true or false", app={"separate_stderr": "yes"})

    def test_cache_expectations_name_a_full_install_path(self):
        entry = {"name": "/usr/lib/libv.dylib", "source": "cache"}
        got = self.check(app={"expect_loaded": [entry]}, env={"DARLING_DYLD_POLICY_LOG": "1"})["arms"][0]
        self.assertEqual((got["expect_loaded"]["a"], got["env"]), ([entry], {"DARLING_DYLD_POLICY_LOG": "1"}))
        for pattern, item in (("absolute install path", {**entry, "name": "libv.dylib"}),
                              ("absolute install path", {**entry, "name": "/usr/lib/../lib/libv.dylib"}),
                              ("source must be one of", {**entry, "source": "disk"}),
                              ("either path or source", {**entry, "path": "/a"}),
                              ("either path or source", {"name": "a"})):
            self.refused(pattern, app={"expect_loaded": [item]})

    def test_required_lines_are_checked_and_kept(self):
        expect = {"regex": "x", "want": "x", "require": [{"regex": "a"}, {"regex": "b", "count": 0}]}
        got = self.check(app={"expect": expect})["arms"][0]["expect"]["a"]
        self.assertEqual(got, {**expect, "rc": 0})
        for require, pattern in (([{"count": 1}], "regex"), ([{"regex": "("}], "compile"), ([{"regex": "a" * 201}], "regex"),
                                 ([{"regex": "a", "count": -1}], "count"), ([{"regex": "a", "min": 1}], "require"),
                                 ([{"regex": "a"}] * 9, "require"), ({"regex": "a"}, "require")):
            with self.subTest(pattern, require=require):
                self.refused(pattern, app={"expect": {**expect, "require": require}})

    def test_an_expected_hash_is_checked_at_submission(self):
        digest = hashlib.sha256(b"x").hexdigest()  # what self.file writes
        self.assertIsNone(self.check()["apps"][0]["sha256"])
        self.assertEqual(self.check(app={"sha256": digest.upper()})["apps"][0]["sha256"], digest)
        self.refused("not the expected", app={"sha256": "0" * 64})
        for bad in ("0" * 63, "g" * 64, 5, None):
            self.refused("64 hex digits", app={"sha256": bad})

    def test_env_expect_prepend_per_arm(self):
        lib, over = self.top + "/over/lib", self.top + "/over"
        regex = r"RESULT (\w+)"
        result = self.check(
            app={"expect": {"regex": regex, "want": "PASS"}, "expect_loaded": [{"name": "a", "path": lib + "/a.dylib"}]},
            env={request.SPLIT_DIR: lib, "MY_VAR": "1"},
            arms=[{"name": "before", "expect": {"a": {"regex": regex, "want": "FAIL"}}, "expect_loaded": {"a": []}},
                  {"name": "after", "session": "per_app", "env": {"MY_VAR": "2", "DYLD_FALLBACK_FRAMEWORK_PATH": f"{lib}:{over}"},
                   "prepend": {"framework": [over + "/fw"], "insert": [lib + "/b.dylib", lib + "/a.dylib"]}}])
        before, after = result["arms"]
        self.assertEqual((before["expect"]["a"]["want"], after["expect"]["a"]["want"]), ("FAIL", "PASS"))
        self.assertEqual((before["env"]["MY_VAR"], after["env"]["MY_VAR"], after["env"][request.SPLIT_DIR]), ("1", "2", lib))
        self.assertEqual((before["expect_loaded"]["a"], after["expect_loaded"]["a"][0]["name"]), ([], "a"))
        self.assertEqual(after["prepend"]["insert"], [lib + "/b.dylib", lib + "/a.dylib"])
        self.assertEqual(after["overrides"], [{"path": over + "/fw/X.framework", "resources": True}])
        self.assertEqual(paths.host_and_guest(f"{lib}:{over}")["guest"], f"/Volumes/SystemRoot{lib}:/Volumes/SystemRoot{over}")

    def test_dangling_symlink_invalidates_only_that_arm(self):
        os.symlink("gone", self.top + "/over/fw/X.framework/Headers")
        result = self.check(arms=[{"name": "base"}, {"name": "new", "prepend": {"framework": [self.top + "/over/fw"]}}])
        self.assertIsNone(result["arms"][0]["invalid_reason"])
        self.assertIn("dangling symlink", result["arms"][1]["invalid_reason"])

    def test_exe_roots(self):
        os.makedirs(self.top + "/slots/one/dprefix")
        self.file("slots/one/dprefix/tool", 0o755)
        for name in ("data/mounts/tool", "slots/one/dprefix/tool"):
            self.assertEqual(self.check(app={"exe": f"{self.top}/{name}"})["apps"][0]["exe"], f"{self.top}/{name}")
        os.symlink(self.top + "/out/tool", self.top + "/apps/escape")
        for exe in (self.top + "/apps/escape", self.top + "/out/tool", self.top + "/apps/../out/tool", "tool",
                    self.top + "/apps/missing", self.top + "/apps"):
            self.refused("exe must be", app={"exe": exe})
        self.refused("not executable", app={"exe": self.top + "/apps/plain"})

    def test_slot_and_install(self):
        self.refused("slot must be", slot=self.top + "/out")
        self.refused("slot must be", slot=self.top + "/slots/new")
        self.assertFalse(os.path.exists(self.top + "/slots/new"))
        self.refused("install must be", install=self.top + "/out")
        os.chmod(self.top + "/install/bin/darling", 0o644)
        self.refused("bin/darling")
        os.symlink(self.top, self.top + "/slots/one/dprefix")
        self.refused("symlinked dprefix")

    def test_env_refusals(self):
        for name in request.ENGINE_OWNED + ("GUEST_SLOTS", "GUEST_X"):
            self.refused("set by the engine", env={name: "1"})
        for name in request.PREPEND_ONLY:
            self.refused("only be set through", env={name: self.top + "/over/lib"})
            self.refused("only be set through", arm={"env": {name: "x"}})
        for name in ("LD_PRELOAD", "PATH"):
            self.refused("not an allowed", env={name: "1"})
        self.refused("set by the engine", arm={"env": {"DPREFIX": "/x"}})
        self.refused("control characters", env={"MY_VAR": "a\nb"})
        self.refused("must be an existing", env={"DYLD_FALLBACK_LIBRARY_PATH": self.top + "/out"})
        self.refused("1 to 4096", env={"DYLD_FALLBACK_LIBRARY_PATH": f"{self.top}/over/lib:"})
        self.refused("at most", env={f"V{i}": "" for i in range(65)})

    def test_fallback_paths_may_name_guest_system_directories(self):
        lib = self.top + "/over/lib"
        value = f"/System/Library/Frameworks:{lib}"
        arm = self.check(env={"DYLD_FALLBACK_FRAMEWORK_PATH": value})["arms"][0]
        self.assertEqual(arm["env"]["DYLD_FALLBACK_FRAMEWORK_PATH"], value)
        self.assertEqual(paths.host_and_guest(value, guest_ok=True)["guest"],
                         f"/System/Library/Frameworks:/Volumes/SystemRoot{lib}")
        self.refused("must be an existing", env={request.SPLIT_DIR: "/System/Library/Frameworks"})
        for bad in ("/System/Library/../..", "/etc", "/System"):
            self.refused("must be an existing", env={"DYLD_FALLBACK_FRAMEWORK_PATH": bad})

    def test_resolved_paths_with_a_colon_and_unscoped_installs_are_refused(self):
        os.makedirs(self.top + "/over/a:b")
        os.symlink(self.top + "/over/a:b", self.top + "/over/link")
        self.refused("':'", arm={"prepend": {"library": [self.top + "/over/link"]}})
        self.refused("':'", env={"DYLD_FALLBACK_LIBRARY_PATH": self.top + "/over/link"})
        for marker in paths.SCOPED_SHUTDOWN_MARKERS:
            Path(self.top, "install/bin/darling").write_bytes(b"x\0" + marker + b"\0")
            self.check()
        Path(self.top, "install/bin/darling").write_bytes(b"killDarlingDaemons Darling container shut down successfully.")
        self.refused("may signal every darlingserver")
        Path(self.top, "install/bin/darling").write_bytes(b"")
        self.refused("may signal every darlingserver")

    def test_the_bounds_of_all_arms_must_fit_the_longest_allowed_run(self):
        app = {"id": "a", "exe": self.top + "/apps/tool", "bound_s": 2700}
        raw = {"slot": self.top + "/slots/one", "install": self.top + "/install", "apps": [app],
               "arms": [{"name": "x"}, {"name": "y"}]}
        request.validate(raw, self.config)
        raw["apps"] = [{**app, "bound_s": 2701}]
        with self.assertRaisesRegex(request.RequestError, "5402 s.*split"):
            request.validate(raw, self.config)

    def test_dyld_cache_names_match_the_launcher(self):
        source = (ROOT / "src/launchenv.cpp").read_text()
        for constant, name in (("kSplitDirVar", request.SPLIT_DIR), ("kPolicyVar", request.SPLIT_POLICY)):
            self.assertEqual(re.search(constant + r' = "([^"]+)"', source).group(1), name)
            self.assertIn(name, request.PATH_ENV_NAMES)

    def test_shape_refusals(self):
        app, good = self.base["apps"][0], {"regex": "x", "want": "PASS"}
        for pattern, changes in (
                ("unknown key", {"extra": 1}), ("unknown key", {"app": {"x": 1}}), ("unknown key", {"arm": {"x": 1}}),
                ("unknown key", {"arm": {"prepend": {"x": []}}}), ("unknown key", {"display": {"x": 1}}),
                ("unknown key", {"app": {"expect": {**good, "x": 1}}}), ("missing want", {"app": {"expect": {"regex": "x"}}}),
                ("does not compile", {"app": {"expect": {"regex": "(", "want": "P"}}}),
                ("1 to 200", {"app": {"expect": {"regex": "x" * 201, "want": "P"}}}),
                ("keyed by app id", {"arm": {"expect": {"zz": good}}}),
                ("keyed by app id", {"arm": {"expect_loaded": {"zz": []}}}),
                ("must be an object", {"display": []}), ("display.mode", {"display": {"mode": "x"}}),
                ("display.size", {"display": {"size": "1x1"}}), ("headless", {"display": {"mode": "none", "screenshots": True}}),
                ("session", {"arm": {"session": "x"}}), ("list of 1", {"apps": []}), ("list of 1", {"apps": [app] * 129}),
                ("unique name", {"apps": [app, app]}), ("unique name", {"app": {"id": "a..b"}}),
                ("unique name", {"arms": [{"name": "x"}, {"name": "x"}]}), ("list of 1", {"arms": []}),
                ("list of 1", {"arms": [{"name": str(i)} for i in range(9)]}),
                ("list of 0", {"app": {"args": ["a"] * 65}}), ("control", {"app": {"args": ["\0"]}}),
                ("bound_s", {"app": {"bound_s": 9}}), ("bound_s", {"app": {"bound_s": 3601}}),
                ("max_wait_s", {"max_wait_s": 0}),
                ("expect.rc", {"app": {"expect": {**good, "rc": 256}}}), ("max_wait_s", {"max_wait_s": True}),
                ("true or false", {"collect_missing": 1}), ("over the limit", {"env": {"MY_VAR": "x" * 300000}}),
                ("plain JSON", {"env": {"MY_VAR": object()}}),
                ("list of 0", {"app": {"expect_loaded": [{}] * 17}}),
                ("absolute host path", {"app": {"expect_loaded": [{"name": "a", "path": "a"}]}}),
                ("existing file", {"arm": {"prepend": {"insert": [self.top + "/apps/tool"]}}}),
                ("existing directory", {"arm": {"prepend": {"library": [self.top + "/over/lib/a.dylib"]}}}),
                ("list of 0", {"arm": {"prepend": {"framework": [self.top + "/over"] * 17}}})):
            self.refused(pattern, **changes)
        with self.assertRaisesRegex(request.RequestError, "missing slot"):
            request.validate({}, self.config)


if __name__ == "__main__":
    unittest.main()
