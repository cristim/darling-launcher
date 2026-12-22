# SPDX-License-Identifier: GPL-3.0-or-later
"""missingdiff on run directories written by hand; nothing is started."""
import os
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run import missingdiff, rundir  # noqa: E402

ROWS = [("/a", "_one", "/p", "strong"), ("/a", "_two", "/p", "weak"), ("/b", "_one", "/p", "strong")]


class MissingDiffTest(unittest.TestCase):
    def setUp(self):
        top = tempfile.TemporaryDirectory()
        self.addCleanup(top.cleanup)
        self.data = top.name

    def app(self, rows=ROWS, name="app", **changes):
        path = Path(tempfile.mkdtemp(dir=self.data), "missing")
        path.write_text("# header\n" + "".join(f"{i}\t{s}\t{p}\t1\t{k}\tnonlazy\n" for i, s, p, k in rows))
        return {"id": name, "status": "exited", "rc": 0, "sha256": "x", "timed_out": False, "first_window": 12.5, "crash": None,
                "missing": {"path": str(path)}, **changes}

    def run_of(self, *apps, state="done", collect=True):
        run, lock = rundir.create(self.data, {"collect_missing": collect})
        if state == "running":
            self.addCleanup(os.close, lock)
        else:
            os.close(lock)
        run.write_state({"state": state, "arms": [{"name": f"arm{n}", "apps": [app]} for n, app in enumerate(apps)]})
        return run.id

    def compare(self, before, after, limit=None):
        return missingdiff.compare(self.data, before, after, "app", limit)

    def refused(self, message, before, after):
        with self.assertRaisesRegex(rundir.RunError, message):
            self.compare(before, after)

    def test_lists_what_only_one_run_misses(self):
        after = self.app(ROWS[1:] + [("/a", "_new", "/q", "weak"), ("/a", "_new", "/q", "strong")], first_window=30.0)
        got = self.compare(self.run_of(self.app()), self.run_of(after))
        self.assertEqual(got["removed"], {"count": 1, "rows": [{"importer": "/a", "symbol": "_one", "provider": "/p", "kind": "strong"}]})
        self.assertEqual(got["added"], {"count": 1, "rows": [{"importer": "/a", "symbol": "_new", "provider": "/q", "kind": "strong"}]})
        self.assertEqual((got["in_both"], got["kind_changed"], got["stage"]["window"]), (2, 0, True))

    def test_a_run_that_misses_nothing_wrote_no_file(self):
        whole, clean = self.run_of(self.app()), self.run_of(self.app(missing=None))
        got = self.compare(whole, clean)
        self.assertEqual(got["removed"]["count"], 3)
        self.assertIn("the after run wrote no list", got["warning"])
        got = self.compare(clean, whole)
        self.assertEqual(got["added"]["count"], 3)
        self.assertIn("the before run wrote no list", got["warning"])
        self.assertIsNone(self.compare(whole, whole)["warning"])
        self.refused("neither run", clean, clean)
        self.refused("without collect_missing", whole, self.run_of(self.app(missing=None), collect=False))

    def test_weak_and_strong(self):
        both = [("/a", "_x", "/p", "strong"), ("/a", "_x", "/p", "weak"), ("/a", "_a", "/p", "weak")]
        got = self.compare(self.run_of(self.app(both)), self.run_of(self.app([("/a", "_x", "/p", "weak")])))
        self.assertEqual((got["removed"]["count"], got["in_both"], got["kind_changed"]), (1, 1, 1))
        got = self.compare(self.run_of(self.app(both)), self.run_of(self.app([])))
        self.assertEqual([(r["symbol"], r["kind"]) for r in got["removed"]["rows"]], [("_a", "weak"), ("_x", "strong")])

    def test_the_count_is_kept_when_rows_are_cut(self):
        got = self.compare(self.run_of(self.app()), self.run_of(self.app([])), limit=2)
        self.assertEqual((got["removed"]["count"], len(got["removed"]["rows"]), got["added"]["count"]), (3, 2, 0))

    def test_arms_of_one_run(self):
        run = self.run_of(self.app(), self.app(ROWS[:1]))
        self.assertEqual(self.compare(f"{run}/arm0", f"{run}/arm1")["removed"]["count"], 2)
        self.refused("2 matching arms", run, f"{run}/arm1")
        self.refused("0 matching arms", f"{run}/arm0", f"{run}/none")

    def test_runs_that_got_unequally_far_are_refused(self):
        whole = self.run_of(self.app())
        for changes, message in (({"status": "crashed"}, "status exited and crashed"), ({"rc": 1}, "rc 0 and 1"), ({"timed_out": True}, "timed_out False and True"),
                                 ({"first_window": None}, "window True and False"), ({"crash": {"signal": "SIGSEGV"}}, "signal None and SIGSEGV")):
            with self.subTest(message):
                self.refused("equally far.*" + message, whole, self.run_of(self.app(**changes)))

    def test_runs_without_a_usable_list_are_refused(self):
        whole, gone, long = self.run_of(self.app()), self.app(), self.app()
        Path(gone["missing"]["path"]).unlink()
        with open(long["missing"]["path"], "wb") as stream:
            stream.truncate((8 << 20) + 1)
        for app, message in ((self.app(status="INVALID", invalid_reason="never ran"), "never ran"), 
                             (gone, "is gone"), (long, "is too long"), (self.app(sha256="y"), "not the same program"),
                             (self.app(name="other"), "has no app app")):
            with self.subTest(message):
                self.refused(message, whole, self.run_of(app))
        self.refused("is still running", whole, self.run_of(self.app(), state="running"))


if __name__ == "__main__":
    unittest.main()
