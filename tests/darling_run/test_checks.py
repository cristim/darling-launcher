# SPDX-License-Identifier: GPL-3.0-or-later
"""verdict, gates and the override inspection."""
import os
from pathlib import Path
import signal
import sys
import tempfile
import types
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run import gates, paths, verdict  # noqa: E402


class VerdictTest(unittest.TestCase):
    def test_last_match_group_and_context(self):
        log = "\n".join([f"l{i}" for i in range(40)] + ["RESULT FAIL", "RESULT PASS", "after"])
        result = verdict.evaluate({"regex": r"RESULT (\w+)", "want": "PASS"}, log)
        self.assertEqual((result["verdict"], result["expectation_met"]), ("PASS", True))
        self.assertEqual((len(result["context"]), result["context"][-1]), (verdict.CONTEXT_LINES, "RESULT PASS"))
        self.assertEqual(verdict.evaluate({"regex": "FAIL", "want": "PASS"}, log)["verdict"], "FAIL")

    def test_no_match_and_bounds(self):
        probe = {"regex": r"^[1-9][0-9]* (FAILED)$", "want": "FAILED",
                 "require": [{"regex": "^FAIL: known$", "count": 1}, {"regex": "FAIL:", "count": 1},
                             {"regex": "ERROR", "count": 0}]}
        for log, met in (("FAIL: known\n1 FAILED", True), ("FAIL: known\nFAIL: other\n2 FAILED", False),
                         ("FAIL: other\n1 FAILED", False), ("FAIL: known\nFAIL: known\n2 FAILED", False),
                         ("FAIL: known\n0 FAILED", False), ("ALL PASSED", False), ("FAIL: known", False),
                         # A second failure behind what is left of a colour code or of a progress line.
                         ("FAIL: known\n[31mFAIL: other\n2 FAILED", False), ("FAIL: known\n50%FAIL: other\n2 FAILED", False),
                         ("FAIL: known\nan ERROR\n1 FAILED", False)):
            with self.subTest(log):
                self.assertIs(verdict.evaluate(probe, log)["expectation_met"], met)
        none = {"regex": "DONE", "want": "DONE", "require": [{"regex": "BAD", "count": 0}]}
        self.assertIn("1 line(s) match 'BAD', required 0", verdict.evaluate(none, "BAD\nDONE")["require_failed"])
        some = {"regex": "DONE", "want": "DONE", "require": [{"regex": "seen"}]}
        self.assertEqual(verdict.evaluate(some, "seen\nseen\nDONE")["expectation_met"], True)
        self.assertIn("at least one", verdict.evaluate(some, "DONE")["require_failed"])
        # What was cut may hold a counted line; a line that was found is still found.
        for head, cut in (("x\n" * verdict.MAX_LOG_CHARS, False), ("y" * (verdict.MAX_LINE_CHARS + 1) + "\n", False), ("", True)):
            log = head + "DONE"
            with self.subTest(len(log), cut=cut):
                got = verdict.evaluate(none, log, cut)
                self.assertEqual((got["expectation_met"], "cut" in got.get("require_undecided", "")), (False, True))
                self.assertNotIn("require_undecided", verdict.evaluate(some, head + "seen\nDONE", cut))
        result = verdict.evaluate({"regex": "MARK", "want": "MARK"}, "MARK\n" + "x" * verdict.MAX_LOG_CHARS)
        self.assertEqual((result["verdict"], result["expectation_met"]), (None, False))
        self.assertEqual([len(line) for line in result["context"]], [verdict.MAX_LINE_CHARS])


    def test_time_limit(self):
        before = signal.getsignal(signal.SIGALRM)
        with patch.object(verdict, "TIME_LIMIT_S", 0.2), self.assertRaisesRegex(verdict.PatternTooSlow, "expect pattern too slow"):
            verdict.evaluate({"regex": "(a+)+$", "want": "x"}, "a" * 64 + "!")
        self.assertEqual((signal.getitimer(signal.ITIMER_REAL), signal.getsignal(signal.SIGALRM)), ((0.0, 0.0), before))


class GatesTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.top = Path(os.path.realpath(temporary.name))
        metadata = self.top / "sys/uuid/allocation/metadata"
        metadata.mkdir(parents=True)
        (self.top / "sys/uuid/devices/dev0").mkdir(parents=True)
        (metadata / "bytes_used").write_text("90\n")
        (metadata / "total_bytes").write_text("100\n")
        self.mounts(f"1 1 0:1 / / rw - ext4 /dev/x rw\n2 1 0:2 / {self.top} rw shared:1 - btrfs /nowhere/dev0 rw\n")
        for name, value in (("BTRFS_SYSFS", str(self.top / "sys")), ("MOUNTINFO", str(self.top / "mountinfo"))):
            patcher = patch.object(gates, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def mounts(self, text):
        (self.top / "mountinfo").write_text(text)

    def reason(self, disk=None, btrfs=None):
        limits = types.SimpleNamespace(disk_floor_mb=disk, btrfs_metadata_max_pct=btrfs)
        return gates.floor_reason(limits, [str(self.top)])

    def test_floors(self):
        self.assertIsNone(self.reason(disk=0, btrfs=90))
        self.assertRegex(self.reason(disk=10**9), r"disk .* \d+ MB free < 1000000000 MB")
        self.assertRegex(self.reason(btrfs=88), r"btrfs metadata .* 90\.0% > 88%")

    def test_unreadable_usage_is_a_reason_and_other_filesystems_are_skipped(self):
        (self.top / "sys/uuid/allocation/metadata/total_bytes").write_text("0")
        self.assertIn("unreadable", self.reason(btrfs=88))
        self.mounts("1 1 0:1 / / rw - ext4 /dev/x rw\n")
        self.assertIsNone(self.reason(btrfs=1))


class OverrideTest(unittest.TestCase):
    def test_resources_absent_and_entry_bound(self):
        with tempfile.TemporaryDirectory() as top:
            os.makedirs(top + "/Y.framework/Versions/C")
            self.assertEqual(paths.inspect_frameworks(top), ([{"path": top + "/Y.framework", "resources": False}], None))
            with patch.object(paths, "MAX_OVERRIDE_ENTRIES", 1):
                self.assertIn("too many", paths.inspect_frameworks(top)[1])
            self.assertIn("cannot inspect", paths.inspect_frameworks(top + "/missing")[1])


if __name__ == "__main__":
    unittest.main()
