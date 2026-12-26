# SPDX-License-Identifier: GPL-3.0-or-later
"""The status rules, on a written log and a made-up END record."""
from pathlib import Path
import sys
import tempfile
import types
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run import display, outcome, spec  # noqa: E402

CRASH = "=== darling crash report v1 ===\nsignal: SIGSEGV (11)\n=== end darling crash report ===\n"


class OutcomeTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.dir = Path(temporary.name)

    def result(self, log, rc=0, want="PASS", code=0, prepend=False, loaded=(), noexec=False, expect=True, timed_out=False, pid=None, origin="app-store"):
        (self.dir / "log").write_text(log)
        arm = {"expect": {"a": {"regex": r"RESULT (\w+)", "want": want, "rc": code}} if expect else {},
               "expect_loaded": {"a": list(loaded)},
               "prepend": {"framework": [], "library": [], "insert": ["/x"] if prepend else []}}
        record = spec.AppRecord(start=1, end=2, rc=rc, noexec=noexec, timed_out=timed_out, pid=pid)
        return outcome.app_result(arm, {"id": "a", "exe": str(self.dir / "log"), "separate_stderr": False, "sha256": None, "display": "wayland", "origin": origin}, record, str(self.dir), None, False)

    def check(self, result, status, met):
        self.assertEqual((result["status"], result["expectation_met"]), (status, met), result)

    def test_the_last_read_of_a_log_goes_on_with_the_watchs_read_limit(self):
        log = self.dir / "log"
        log.write_text("x" * 40)
        with mock.patch.object(display, "MAX_READ", 16):
            reader = display.LogText(str(log), "now")
            reader.look()
            log.write_text("now")  # a fresh reader would find it
            watch = types.SimpleNamespace(logs=[reader], marker_seen=False, first_window=None, windows=[],
                                          windows_late=None, screenshots={}, failed_looks=3)
            app = {"id": "a", "exe": str(log), "separate_stderr": False, "sha256": None, "display": "x11",
                   "screenshot_on": "now"}
            arm = {"expect": {}, "expect_loaded": {"a": []}, "prepend": {"framework": [], "library": [], "insert": []}}
            record = spec.AppRecord(start=1, end=2, rc=0)
            result = outcome.app_result(arm, app, record, str(self.dir), watch, False)
        self.assertEqual((result["screenshot_on_seen"], result["failed_looks"]), (None, 3))

    def test_a_marker_followed_by_a_bad_exit_is_not_a_pass(self):
        self.check(self.result("RESULT PASS\n"), "passed", True)
        for rc in (1, 139):
            self.check(self.result("RESULT PASS\n", rc=rc), "unmet", False)
        self.check(self.result("RESULT PASS\n", rc=139, code=139), "passed", True)

    def test_which_results_of_a_store_app_count_as_failed(self):
        for noted, options in ((True, {"want": "FAIL"}), (True, {"log": CRASH, "expect": False}),
                               (True, {"log": "dyld: Library not loaded: /x\n", "expect": False}),
                               (True, {"log": "dyld: Library not loaded: /x\n"}),  # INVALID, for want of a verdict
                               (True, {"log": "dyld: Library not loaded: /x\n", "rc": 124, "timed_out": True}),
                               (False, {"loaded": [{"name": "x", "path": "/x"}]}),  # unverified, and the app did not fail
                               (False, {"rc": 124, "timed_out": True, "expect": False})):
            result = self.result(options.pop("log", "RESULT PASS\n"), **options)
            self.assertEqual("note" in result, noted, result)

    def test_wrong_verdict_and_crash(self):
        self.check(self.result("RESULT PASS\n", want="FAIL"), "unmet", False)
        self.check(self.result("RESULT PASS\n" + CRASH, rc=139, code=139), "crashed", None)
        self.assertEqual(self.result(CRASH, expect=False)["status"], "crashed")

    def test_an_exit_code_of_a_fatal_signal_is_a_crash_even_without_a_report(self):
        for rc in (132, 133, 134, 136, 138, 139, 140):
            result = self.result("", rc=rc, expect=False)
            self.assertEqual((result["status"], result["crash"]), ("crashed", None))
            self.assertIn(f"exit code {rc}", result["reason"])
        for rc in (0, 3, 11, 128, 130, 137, 143, 255):
            self.assertEqual(self.result("", rc=rc, expect=False)["status"], "exited")
        self.assertEqual(self.result("", rc=139, expect=False, timed_out=True)["status"], "exited")
        self.assertIsNone(self.result(CRASH, rc=139, expect=False)["reason"])
        # a wrapper that passes on the exit code of its child, whose crash was reported
        child = self.result(CRASH.replace("signal", "process: pid 7 tid 7\nsignal"), rc=139, expect=False, pid=5)
        self.assertEqual((child["status"], child["child_crashes"]["count"]), ("exited", 1))

    def test_doubtful_results_never_say_the_expectation_was_met(self):
        self.check(self.result("RESULT PASS\ndyld: Library not loaded: /x\n"), "load_failed", None)
        self.check(self.result("RESULT PASS\n", loaded=[{"name": "x", "path": "/x"}]), "unverified", None)
        self.check(self.result("RESULT PASS\n", noexec=True), "INVALID", None)
        self.check(self.result("dyld: Library not loaded: /x\n"), "INVALID", None)

    def test_an_override_without_expect_loaded_is_unverified_at_best(self):
        self.check(self.result("RESULT PASS\n", prepend=True), "unverified", None)
        self.check(self.result("RESULT FAIL\n", prepend=True), "unverified", None)
        self.assertEqual(self.result("", prepend=True, expect=False)["status"], "unverified")


if __name__ == "__main__":
    unittest.main()
