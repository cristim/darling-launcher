# SPDX-License-Identifier: GPL-3.0-or-later
"""job.py with a display, against fake sway, swaymsg and grim."""
import os
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
sys.path.insert(0, str(HERE))
from darling_run import job, request, rundir  # noqa: E402
import test_display  # noqa: E402
import test_job  # noqa: E402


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
        self.assertEqual([Path(app["screenshots"][k]).name for k in ("first", "late")], ["screen.first.png", "screen.late.png"])
        self.assertTrue(all(Path(p).is_file() for p in app["screenshots"].values()))
        self.assertEqual(Path(app["log"]).read_text(), "wayland-1 wayland\n")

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


if __name__ == "__main__":
    unittest.main()
