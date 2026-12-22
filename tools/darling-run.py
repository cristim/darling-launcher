#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Command line for the gated run engine: darling-run.py start|status|cancel|list|missing-diff. Runs under python3 -I."""
import argparse
import json
import os
import sys
import time

sys.path.append(os.path.dirname(os.path.realpath(__file__)))
from darling_run import config as configuration, mcp_tools, missingdiff, request, rundir, supervisor  # noqa: E402

POLL_S = 1.0
ALLOW = "DARLING_LAUNCHER_MCP_ALLOW_ACTIONS"


def read_request(source):
    stream = sys.stdin.buffer if source == "-" else open(source, "rb")
    with stream:
        raw = stream.read(request.MAX_REQUEST_BYTES + 1)
    if len(raw) > request.MAX_REQUEST_BYTES:
        raise request.RequestError(f"the request is larger than {request.MAX_REQUEST_BYTES} bytes")
    try:
        return json.loads(raw)
    except (ValueError, RecursionError) as error:
        raise request.RequestError(f"the request is not JSON: {error}")


def show(run_id, state):
    view = mcp_tools.overview(run_id, state)
    print(f"{run_id} {view['state']}")
    if "waiting" in view:
        print(f"  waiting: {view['waiting']['reason']}")
    if "error" in view:
        print(f"  {view['error']}")
    for arm, app in mcp_tools.apps_of(state):
        print(f"  {arm}/{app['id']}: {app['status']} {app.get('invalid_reason') or app.get('reason') or ''}".rstrip())


def main(argv):
    parser = argparse.ArgumentParser(prog="darling-run.py")
    commands = parser.add_subparsers(dest="command", required=True)
    start = commands.add_parser("start", help=f"start a run; needs {ALLOW}=1 and --confirm")
    start.add_argument("request", help="request file, or - for stdin")
    start.add_argument("--confirm", action="store_true")
    start.add_argument("--wait", action="store_true", help="wait for the run to end; exit 0 only when it is done")
    status = commands.add_parser("status")
    status.add_argument("id")
    status.add_argument("--json", action="store_true")
    commands.add_parser("cancel").add_argument("id")
    commands.add_parser("list")
    diff = commands.add_parser("missing-diff", help="missing imports of one app that differ between two runs")
    diff.add_argument("before", help="RUN or RUN/ARM")
    diff.add_argument("after", help="RUN or RUN/ARM")
    diff.add_argument("app")
    args = parser.parse_args(argv)
    try:
        config = configuration.load(os.environ)
        if args.command == "list":
            for run in rundir.list_runs(config.data_dir):
                print(run.id, run.state()["state"])
        elif args.command == "cancel":
            rundir.open_run(config.data_dir, args.id).request_cancel()
        elif args.command == "missing-diff":
            print(json.dumps(missingdiff.compare(config.data_dir, args.before, args.after, args.app, None), indent=2))
        elif args.command == "status":
            state = rundir.open_run(config.data_dir, args.id).state()
            if args.json:
                print(json.dumps({"run_id": args.id, **state}, indent=2))
            else:
                show(args.id, state)
        else:
            if os.environ.get(ALLOW) != "1" or not args.confirm:
                print(f"darling-run: starting apps needs {ALLOW}=1 and --confirm", file=sys.stderr)
                return 2
            run_id = supervisor.start(config, os.environ, read_request(args.request))
            print(run_id, flush=True)
            if args.wait:
                run = rundir.open_run(config.data_dir, run_id)
                while (state := run.state())["state"] not in rundir.TERMINAL_STATES:
                    time.sleep(POLL_S)
                show(run_id, state)
                return 0 if state["state"] == "done" else 1
    except mcp_tools.ERRORS as error:
        print(f"darling-run: {error}", file=sys.stderr)
        return 2
    except KeyboardInterrupt:
        print("darling-run: stopped waiting; the run continues (use cancel to stop it)", file=sys.stderr)
        return 130
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
