# SPDX-License-Identifier: GPL-3.0-or-later
"""The run_apps_* tools through a real launcher-mcp.py process, with a fake gate and a fake darling."""
import json
import os
from pathlib import Path
import sys
import time
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
from darling_run import rundir  # noqa: E402
from launcher_mcp_test import Session  # noqa: E402
import test_job  # noqa: E402
import test_supervisor  # noqa: E402


class ServerTest(test_job.Fixture):
    def setUp(self):
        super().setUp()
        self.environ = test_supervisor.configure(self)
        Path(self.top, "mode").write_text("run")

    def server(self, allow="1"):
        session = Session({**self.environ, "DARLING_LAUNCHER_MCP_ALLOW_ACTIONS": allow})
        self.addCleanup(session.close)
        session.handshake()
        return session

    def call(self, session, name, arguments):
        result = session.rpc("tools/call", {"name": name, "arguments": arguments})["result"]
        text = result["content"][0]["text"]
        self.assertLess(len(text), 100_000)
        self.assertNotIn(self.top, text)  # home paths are redacted
        return result["isError"], result.get("structuredContent", text)

    def ok(self, session, name, arguments):
        failed, data = self.call(session, name, arguments)
        self.assertFalse(failed, data)
        return data

    def until(self, session, run_id, condition):
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            data = self.ok(session, "run_apps_status", {"run_id": run_id})
            if condition(data):
                return data
            time.sleep(0.2)
        self.fail(f"timed out in {data}")

    def settle(self, run_id):
        run = rundir.open_run(self.top + "/data", run_id)
        deadline = time.monotonic() + 30
        while run.alive() and time.monotonic() < deadline:
            time.sleep(0.1)

    def test_start_restart_status_and_paging(self):
        session = self.server()
        apps = [(name, "yes x | head -n 200", {}) for name in ("a", "b", "c")]
        run_id = self.ok(session, "run_apps_start", {"request": self.raw(apps, arms=[{"name": "one"}, {"name": "two"}]),
                                                     "confirm": True})["run_id"]
        self.until(session, run_id, lambda d: d["state"] == "done")
        self.settle(run_id)
        again = self.server(allow="0")  # a new server process reads the same run, without the opt-in
        first = self.ok(again, "run_apps_status", {"run_id": run_id, "limit": 4})
        self.assertEqual((first["total_apps"], first["statuses"], first["next_offset"]), (6, {"exited": 6}, 4))
        self.assertEqual([f"{a['arm']}/{a['id']}" for a in first["apps"]], ["one/a", "one/b", "one/c", "two/a"])
        rest = self.ok(again, "run_apps_status", {"run_id": run_id, "offset": 4})
        self.assertEqual((len(rest["apps"]), rest["next_offset"]), (2, None))
        self.assertTrue(rest["apps"][0]["log"].startswith("~/data/runs/"))

    def test_waiting_survives_a_restart_and_cancel_ends_it(self):
        Path(self.top, "mode").write_text("wait")
        session = self.server()
        started = time.monotonic()
        run_id = self.ok(session, "run_apps_start", {"request": self.raw([("a", "true", {})]), "confirm": True})["run_id"]
        self.assertLess(time.monotonic() - started, 10)  # the gate is still waiting
        self.assertEqual(session.rpc("ping", request_id=9)["result"], {})
        session.proc.kill()  # an abrupt restart: the run must not depend on the server
        session.proc.wait()
        again = self.server()
        waiting = self.until(again, run_id, lambda d: d.get("waiting", {}).get("reason", "").startswith("gate-wait"))
        self.assertEqual(waiting["state"], "waiting")
        self.assertTrue(self.call(again, "run_apps_cancel", {"run_id": run_id, "confirm": False})[0])
        self.ok(again, "run_apps_cancel", {"run_id": run_id, "confirm": True})
        self.until(again, run_id, lambda d: d["state"] == "cancelled")
        self.settle(run_id)

    def test_missing_diff_is_read_only_and_bounded(self):
        rows = {}
        for side, count in (("before", 150), ("after", 151)):
            run, lock = rundir.create(self.top + "/data", {"collect_missing": True})
            path = Path(run.path, "missing")
            path.write_text("".join(f"{self.top}/{'y' * 400}\t_{side}{n:03}{'x' * 400}\t/p\t1\tstrong\n" for n in range(count)))
            run.write_state({"state": "done", "arms": [{"name": "default", "apps": [
                {"id": "a", "status": "exited", "rc": 0, "sha256": "x", "timed_out": False, "first_window": None, "missing": {"path": str(path)}}]}]})
            os.close(lock)
            rows[side] = run.id
        data = self.ok(self.server(allow="0"), "run_apps_missing_diff", {**rows, "app": "a"})
        self.assertEqual((data["removed"]["count"], data["added"]["count"]), (150, 151))
        self.assertTrue(10 < len(data["removed"]["rows"]) == len(data["added"]["rows"]) < 100)

    def test_every_result_of_the_largest_run_can_be_paged_to(self):
        run, lock = rundir.create(self.top + "/data", {})
        apps = [{"id": f"app{n}", "status": "exited", "context": ["x" * 2000] * 20, "env": {"MY_VAR": "y" * 500}} for n in range(128)]
        run.write_state({"state": "done", "arms": [{"name": f"arm{n}", "apps": apps} for n in range(8)]})
        os.close(lock)
        session, seen, offset = self.server(allow="0"), [], 0
        while offset is not None:
            data = self.ok(session, "run_apps_status", {"run_id": run.id, "offset": offset, "limit": 50})
            seen += [f"{app['arm']}/{app['id']}" for app in data["apps"]]
            offset = data["next_offset"]
        self.assertEqual((data["total_apps"], len(set(seen)), seen[-1]), (1024, 1024, "arm7/app127"))
        self.assertEqual(len(self.ok(session, "run_apps_status", {"run_id": run.id, "offset": 1023})["apps"]), 1)

    def test_an_oversized_request_is_refused_with_its_size(self):
        request = {**self.raw([("a", "true", {})]), "env": {"MY_VAR": "x" * 300_000}}
        failed, text = self.call(self.server(), "run_apps_start", {"request": request, "confirm": True})
        self.assertTrue(failed)
        self.assertRegex(text, r"the request is 3\d{5} bytes, over the limit of 262144")

    def test_refusals_start_nothing(self):
        request = self.raw([("a", "true", {})])
        locked, session = self.server(allow="0"), self.server()
        for server, name, arguments, fragment in (
                (locked, "run_apps_start", {"request": request, "confirm": True}, "actions are disabled"),
                (locked, "run_apps_cancel", {"run_id": "x", "confirm": True}, "actions are disabled"),
                (session, "run_apps_start", {"request": request, "confirm": False}, "confirm must be true"),
                (session, "run_apps_start", {"request": {**request, "nope": 1}, "confirm": True}, "unknown key"),
                (session, "run_apps_status", {"run_id": "../x"}, "invalid run id"),
                (session, "run_apps_missing_diff", {"before": "../x", "after": "../y", "app": "a"}, "invalid run id"),
                (session, "launch_app", {"prefix": "default", "app": "Calc", "confirm": True}, "use run_apps_start"),
                (session, "stop_prefix", {"prefix": "default", "confirm": True}, "use run_apps_start")):
            failed, text = self.call(server, name, arguments)
            self.assertTrue(failed, name)
            self.assertIn(fragment, text)
        Path(self.top, ".config/cristim/darling-launcher-run.json").write_text("{")
        failed, text = self.call(session, "launch_app", {"prefix": "default", "app": "Calc", "confirm": True})
        self.assertIn("cannot tell whether a run gate is configured", text)
        self.assertFalse(Path(self.top, "args").exists())


if __name__ == "__main__":
    unittest.main()
