# SPDX-License-Identifier: GPL-3.0-or-later
"""The status rules, on a written log and a made-up END record."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run import outcome, spec  # noqa: E402

CRASH = "=== darling crash report v1 ===\nsignal: SIGSEGV (11)\n=== end darling crash report ===\n"


class OutcomeTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.dir = Path(temporary.name)

    def result(self, log, rc=0, want="PASS", code=0, prepend=False, loaded=(), noexec=False, expect=True):
        (self.dir / "log").write_text(log)
        arm = {"expect": {"a": {"regex": r"RESULT (\w+)", "want": want, "rc": code}} if expect else {},
               "expect_loaded": {"a": list(loaded)},
               "prepend": {"framework": [], "library": [], "insert": ["/x"] if prepend else []}}
        record = spec.AppRecord(start=1, end=2, rc=rc, noexec=noexec)
        return outcome.app_result(arm, {"id": "a", "exe": str(self.dir / "log"), "separate_stderr": False, "sha256": None, "display": "wayland"}, record, str(self.dir), None, False)

    def check(self, result, status, met):
        self.assertEqual((result["status"], result["expectation_met"]), (status, met), result)

    def test_a_marker_followed_by_a_bad_exit_is_not_a_pass(self):
        self.check(self.result("RESULT PASS\n"), "passed", True)
        for rc in (1, 139):
            self.check(self.result("RESULT PASS\n", rc=rc), "unmet", False)
        self.check(self.result("RESULT PASS\n", rc=139, code=139), "passed", True)

    def test_wrong_verdict_and_crash(self):
        self.check(self.result("RESULT PASS\n", want="FAIL"), "unmet", False)
        self.check(self.result("RESULT PASS\n" + CRASH, rc=139, code=139), "crashed", None)
        self.assertEqual(self.result(CRASH, expect=False)["status"], "crashed")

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
