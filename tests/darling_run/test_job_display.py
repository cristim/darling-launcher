# SPDX-License-Identifier: GPL-3.0-or-later
"""job.py with a display, against fake sway, swaymsg and grim."""
import json
import os
from pathlib import Path
import shutil
import sys
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
sys.path.insert(0, str(HERE))
from darling_run import display, job, request, rundir  # noqa: E402
import test_display  # noqa: E402
import test_job  # noqa: E402
import test_xvfb  # noqa: E402


class JobDisplayTest(test_job.Fixture):
    def setUp(self):
        super().setUp()
        for name, body in (("sway", test_display.SWAY), ("swaymsg", test_display.SWAYMSG), ("grim", test_display.GRIM)):
            Path(self.top, name).write_text(body)
            Path(self.top, name).chmod(0o755)
        Path(self.top, "tree.json").write_text(test_display.tree((1, "Calc")))
        env = patch.dict(os.environ, {"PATH": f"{self.top}:{os.environ['PATH']}", "FAKE_TREE": self.top + "/tree.json",
                                      "XDG_RUNTIME_DIR": self.top})
        env.start()
        self.addCleanup(env.stop)

    def job(self, body):
        raw = self.raw([("a", body, {})], display={"mode": "headless"})
        run, fd = rundir.create(self.config.data_dir, request.validate(raw, self.config))
        self.addCleanup(os.close, fd)
        return job.Job(self.config, run, os.environ)

    def test_first_window_and_both_screenshots(self):
        running = self.job('echo "$WAYLAND_DISPLAY $DARLING_APPKIT_BACKEND"; sleep 3')
        running.req["apps"][0]["bound_s"] = 6  # the late screenshot is due 5 s before the bound
        state = running.run()
        app = state["arms"][0]["apps"][0]
        self.assertEqual((state["state"], app["status"]), ("done", "exited"), state)
        self.assertEqual(app["first_window"]["title"], "Calc")
        shots = [app["screenshots"][k] for k in ("first", "late")]
        self.assertEqual([Path(p).name for p in shots], ["screen.first.png", "screen.late.png"])
        self.assertTrue(all(Path(p).is_file() for p in shots))
        self.assertEqual((app["screenshots"]["marker"], app["windows_late"][0]["title"], app["display"]), (None, "Calc", "wayland"))
        self.assertEqual((app["failed_looks"], Path(app["log"]).read_text()), (0, "wayland-1 wayland\n"))

    def test_compositor_that_does_not_start_or_dies_is_invalid(self):
        with patch.dict(os.environ, {"FAKE_SWAY_FAIL": "1"}):
            state = self.job("true").run()
        self.assertEqual((state["state"], state["arms"][0]["apps"][0]["status"]), ("failed", "INVALID"))
        self.assertIn("headless sway did not start", state["arms"][0]["apps"][0]["invalid_reason"])
        state = self.job('touch "$XDG_RUNTIME_DIR/exit"; sleep 8').run()
        app = state["arms"][0]["apps"][0]
        self.assertEqual((state["state"], app["status"], app["invalid_reason"]),
                         ("partial", "INVALID", "not finished: headless compositor died"))
        self.assertEqual(len(state["teardown"]), 1)


    def test_a_stored_request_without_a_display_name_runs_as_wayland(self):
        running = self.job('echo "$DARLING_APPKIT_BACKEND"; sleep 2')
        stored = running.run_dir.read_request()
        del stored["apps"][0]["display"]  # as a version before X11 apps queued it
        with patch.object(running.run_dir, "read_request", lambda: stored):
            old = job.Job(self.config, running.run_dir, os.environ)
        app = old.run()["arms"][0]["apps"][0]
        self.assertEqual((app["status"], app["display"], Path(app["log"]).read_text()), ("exited", "wayland", "wayland\n"))


    def test_without_a_display_the_result_names_none(self):
        raw = self.raw([("a", "true", {})])  # display.mode none
        run, fd = rundir.create(self.config.data_dir, request.validate(raw, self.config))
        self.addCleanup(os.close, fd)
        app = job.Job(self.config, run, os.environ).run()["arms"][0]["apps"][0]
        self.assertEqual((app["status"], app["display"], app["failed_looks"]), ("exited", None, None))


class JobX11Test(test_job.Fixture):
    SHOW = ('echo "${DARLING_APPKIT_BACKEND-unset}|${DISPLAY-unset}|${XAUTHORITY-unset}|${WAYLAND_DISPLAY-unset}|'
            '${XDG_RUNTIME_DIR-unset}"')

    def setUp(self):
        super().setUp()
        self.x = Path(self.top, "x")
        (self.x / ".X11-unix").mkdir(parents=True)
        (self.x / "windows").write_text("{}")
        for name, body in (("sway", test_display.SWAY), ("swaymsg", test_display.SWAYMSG), ("grim", test_display.GRIM),
                           *test_xvfb.Stands.TOOLS.items()):
            Path(self.top, name).write_text(body)
            Path(self.top, name).chmod(0o755)
        Path(self.top, "tree.json").write_text(test_display.tree())
        for patch_ in (patch.dict(os.environ, {"PATH": f"{self.top}:{os.environ['PATH']}", "XDG_RUNTIME_DIR": self.top,
                                               "FAKE_TREE": self.top + "/tree.json", "FAKE_X_TMP": str(self.x)}),
                       patch.object(display, "X_TMP", str(self.x))):
            patch_.start()
            self.addCleanup(patch_.stop)

    def job(self, apps, **more):
        raw = self.raw(apps, display={"mode": "headless"}, **more)
        run, fd = rundir.create(self.config.data_dir, request.validate(raw, self.config))
        self.addCleanup(os.close, fd)
        return job.Job(self.config, run, os.environ)

    def run_job(self, apps, **more):
        state = self.job(apps, **more).run()
        return state, {app["id"]: app for app in state["arms"][0]["apps"]}

    def x_started(self):
        return (self.x / "argv").read_text().count("\n") if (self.x / "argv").exists() else 0

    def assert_x_stopped(self):
        self.assertFalse(os.path.exists(f"/proc/{(self.x / 'pid').read_text()}"))
        self.assertEqual(list(Path(self.top).glob("dr-*")), [])

    def test_each_app_gets_only_the_names_of_its_own_display(self):
        state, apps = self.run_job([("x", self.SHOW, {"display": "x11"}), ("way", self.SHOW, {}),
                                    ("x2", self.SHOW, {"display": "x11", "env": {"DARLING_APPKIT_BACKEND": "x11"}})])
        self.assertEqual((state["state"], [a["display"] for a in apps.values()]), ("done", ["x11", "wayland", "x11"]), state)
        said = {k: Path(v["log"]).read_text().strip().split("|") for k, v in apps.items()}
        for name in ("x", "x2"):
            self.assertEqual((said[name][:2], said[name][3:]), (["x11", ":200"], ["unset", "unset"]))
            self.assertTrue(said[name][2].endswith("/Xauthority"))
        # guest.sh unsets the wayland names for an X11 app; the engine must not hand them over in the first place.
        spec = next(Path(self.config.data_dir).rglob("0.spec")).read_bytes().split(b"\0")
        self.assertEqual(sum(token.startswith(b"WAYLAND_DISPLAY=") for token in spec), 1)
        self.assertEqual(said["way"][:4], ["wayland", "unset", "unset", "wayland-1"])
        self.assertNotEqual(said["way"][4], "unset")
        self.assertEqual(self.x_started(), 1)
        self.assert_x_stopped()

    def test_no_x_server_without_an_x11_app_that_runs(self):
        other = Path(self.top, "apps/other")
        other.write_text("x")
        changed = {"display": "x11", "files": [{"path": str(other), "sha256": "0" * 64}]}
        state, apps = self.run_job([("x", "true", changed), ("way", self.SHOW, {})])
        self.assertEqual((apps["x"]["status"], apps["way"]["status"]), ("INVALID", "exited"), state)
        self.assertEqual(self.x_started(), 0)

    def test_the_x_server_is_stopped_after_a_death_a_cancel_and_a_timeout(self):
        state, apps = self.run_job([("x", f"kill $(cat {self.x}/pid); sleep 8", {"display": "x11"})])
        self.assertEqual((state["state"], apps["x"]["invalid_reason"]), ("partial", "not finished: private X server died"))
        running = self.job([("x", f"touch {self.top}/cancel-now; sleep 30", {"display": "x11"})])
        stopped = lambda: os.path.exists(self.top + "/cancel-now")
        with patch.object(running.run_dir, "cancelled", stopped):
            self.assertEqual(running.run()["state"], "cancelled")
        self.assert_x_stopped()
        with patch.object(job, "SETUP_S", -15):
            state, _ = self.run_job([("x", "sleep 30", {"display": "x11"})])
        self.assertEqual(state["state"], "partial")
        self.assert_x_stopped()

    def test_a_reused_id_is_new_again_because_the_list_is_polled_while_no_x11_app_runs(self):
        windows, one = f"{self.x}/windows", json.dumps({"0x10": ["IsViewable", 5, 5, "one"]})
        state, apps = self.run_job([
            ("first", f"echo '{one}' > {windows}; sleep 2", {"display": "x11"}),
            ("between", f"echo '{{}}' > {windows}; sleep 2", {}),
            ("later", f"echo '{one}' > {windows}; sleep 2", {"display": "x11"})])
        self.assertEqual([apps[k]["first_window"] and apps[k]["first_window"]["title"] for k in ("first", "later")],
                         ["one", "one"], state)

    def test_screenshots_switched_off_are_off_on_both_displays(self):
        window = json.dumps({"0x10": ["IsViewable", 5, 5, "one"]})
        running = self.job([("x", f"echo '{window}' > {self.x}/windows; sleep 6", {"display": "x11"}),
                            ("way", "sleep 6", {})])
        running.req["display"]["screenshots"] = False
        apps = running.run()["arms"][0]["apps"]
        self.assertEqual(apps[0]["first_window"]["title"], "one")
        self.assertEqual([set(app["screenshots"].values()) for app in apps], [{None}, {None}])
        self.assertFalse((self.x / "imports").exists())

    def test_a_text_not_found_within_the_read_limit_is_not_known(self):
        say = {"screenshot_on": "now then", "display": "x11"}
        with patch.object(display, "MAX_READ", 16):
            state, apps = self.run_job([
                ("far", "printf '%040d now then' 0; sleep 2", say),
                ("quick", "printf '%040d now then' 0", say),
                ("near", "echo 'now then'; sleep 2", say)])
        self.assertEqual([apps[k]["screenshot_on_seen"] for k in ("far", "quick", "near")], [None, None, True], state)
        self.assertIsNone(apps["far"]["screenshots"]["marker"])

    def test_a_window_a_left_behind_process_opens_between_two_apps_is_not_the_next_apps(self):
        windows, one = f"{self.x}/windows", json.dumps({"0x10": ["IsViewable", 5, 5, "left behind"]})
        # The first app is over within 2 s and the guest script then waits 2 s: the child opens its window in that gap.
        state, apps = self.run_job([
            ("first", f"(sleep 2.6; echo '{one}' > {windows}) > /dev/null 2>&1 & sleep 1.5", {"display": "x11"}),
            ("later", "sleep 2", {"display": "x11"})])
        self.assertEqual((state["state"], apps["later"]["first_window"], apps["later"]["windows"]), ("done", None, []),
                         state)
        self.assertEqual((apps["first"]["first_window"], Path(windows).read_text().strip()), (None, one))

    def test_the_text_of_one_app_takes_no_screenshot_for_another(self):
        say = {"screenshot_on": "now then"}
        state, apps = self.run_job([
            ("says", 'echo "now then"; sleep 3', {**say, "display": "x11"}),
            ("silent", "sleep 3", say),
            ("apart", 'echo "now then" >&2; sleep 3', {**say, "separate_stderr": True}),
            ("quick", 'echo "now then"', say),
            ("plain", 'echo "now then"; sleep 2', {})])
        self.assertEqual(state["state"], "done", state)
        self.assertEqual({k: v.get("screenshot_on_seen") for k, v in apps.items()},
                         {"says": True, "silent": False, "apart": True, "quick": True, "plain": None})
        shots = {k: v["screenshots"]["marker"] and Path(v["screenshots"]["marker"]).name for k, v in apps.items()}
        self.assertEqual({k: shots[k] for k in ("says", "silent", "apart", "plain")},
                         {"says": "screen.marker.png", "silent": None, "apart": "screen.marker.png", "plain": None})
        self.assertNotIn("screenshot_on_seen", apps["plain"])
        self.assertIsNone(apps["quick"]["windows_late"])  # ended long before the late screenshot was due

    def test_a_missing_tool_stops_the_run_before_any_guest(self):
        which = shutil.which
        with patch.object(display.shutil, "which", lambda name: None if name == "xprop" else which(name)):
            state, apps = self.run_job([("way", "true", {}), ("x", "true", {"display": "x11"})],
                                       arms=[{"name": "a", "session": "per_app"}])
        self.assertEqual(state["state"], "failed")
        self.assertIn("missing tool: xprop", apps["way"]["invalid_reason"])
        self.assertEqual(self.called(), "")


if __name__ == "__main__":
    unittest.main()
