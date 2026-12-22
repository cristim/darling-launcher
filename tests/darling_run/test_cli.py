# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/darling-run.py as a user runs it, with a fake gate and a fake darling."""
import json
from pathlib import Path
import subprocess
import sys
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
sys.path.insert(0, str(HERE))
import test_job  # noqa: E402
import test_supervisor  # noqa: E402

CLI = HERE.parents[1] / "tools/darling-run.py"


class CliTest(test_job.Fixture):
    def setUp(self):
        super().setUp()
        self.environ = {**test_supervisor.configure(self), "DARLING_LAUNCHER_MCP_ALLOW_ACTIONS": "1"}
        Path(self.top, "mode").write_text("run")

    def cli(self, *args, stdin="", **environ):
        return subprocess.run([sys.executable, "-I", str(CLI), *args], input=stdin, env={**self.environ, **environ},
                              capture_output=True, text=True, timeout=60)

    def test_start_wait_status_list_and_cancel(self):
        done = self.cli("start", "-", "--confirm", "--wait", stdin=json.dumps(self.raw([("a", "true", {})])))
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        run_id = done.stdout.split()[0]
        self.assertIn("default/a: exited", done.stdout)
        self.assertEqual(json.loads(self.cli("status", run_id, "--json").stdout)["state"], "done")
        self.assertIn(f"{run_id} done", self.cli("status", run_id).stdout)
        self.assertEqual(self.cli("list").stdout, f"{run_id} done\n")
        self.assertEqual(self.cli("cancel", run_id).returncode, 0)

    def test_refusals(self):
        path = Path(self.top, "request.json")
        path.write_text(json.dumps(self.raw([("a", "true", {})])))
        for result, fragment in ((self.cli("start", str(path)), "needs DARLING"),
                                 (self.cli("start", str(path), "--confirm", DARLING_LAUNCHER_MCP_ALLOW_ACTIONS="0"), "needs DARLING"),
                                 (self.cli("start", "-", "--confirm", stdin="{"), "not JSON"),
                                 (self.cli("start", "-", "--confirm", stdin="{}"), "missing slot"),
                                 (self.cli("start", self.top + "/none", "--confirm"), "No such file"),
                                 (self.cli("missing-diff", "x", "y", "a"), "invalid run id"),
                                 (self.cli("status", "x"), "invalid run id")):
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn(fragment, result.stderr)
        self.assertFalse(Path(self.top, "args").exists())


if __name__ == "__main__":
    unittest.main()
