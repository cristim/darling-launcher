# SPDX-License-Identifier: GPL-3.0-or-later
"""The run_apps_* MCP tools and the run views the CLI shares. The caller redacts every result."""
import json
import os

from . import config as configuration, missingdiff, request, rundir, supervisor

ERRORS = (configuration.ConfigError, request.RequestError, rundir.RunError, OSError)
MAX_PAGE_CHARS = 50_000  # as indented JSON; the server cuts results at 100 000
MAX_ITEMS, MAX_TEXT = 8, 300
MAX_ROWS = 100  # of missing imports, for each of removed and added


def _trim(value):
    if isinstance(value, str):
        return value[:MAX_TEXT]
    if isinstance(value, list):
        return [_trim(v) for v in value[:MAX_ITEMS]]
    if isinstance(value, dict):
        return {k: _trim(v) for k, v in value.items()}
    return value


def _app_view(arm, app):
    view = {"arm": arm, **app}
    if view.get("loaded") is not None:
        view["loaded_count"] = len(view.pop("loaded"))
    if "context" in view:
        view["context"] = view["context"][-MAX_ITEMS:]
    # The note is the engine's own text and longer than MAX_TEXT: half of a rule would not do.
    return {**_trim(view), **({"note": view["note"][:2 * MAX_TEXT + 200]} if "note" in view else {})}


def apps_of(state):
    return [(arm["name"], app) for arm in state.get("arms", ()) for app in arm["apps"]]


def overview(run_id, state):
    counts = {}
    for _, app in apps_of(state):
        counts[app["status"]] = counts.get(app["status"], 0) + 1
    arms = [_trim({k: v for k, v in arm.items() if k != "apps"}) for arm in state.get("arms", ())]
    if len(json.dumps(arms, indent=2)) > MAX_PAGE_CHARS // 2:
        arms = [{"name": arm["name"], "details": "omitted, too large"} for arm in arms]
    summary = {"run_id": run_id, "state": state["state"], "total_apps": len(apps_of(state)), "statuses": counts}
    for key in ("waiting", "error", "install", "mode", "teardown"):
        if state.get(key):
            summary[key] = _trim(state[key])
    return {**summary, "arms": arms}


def page(run_id, state, offset, limit):
    """The overview and as many apps from offset as fit; next_offset is None after the last one."""
    result, everything = {**overview(run_id, state), "offset": offset, "apps": []}, apps_of(state)
    for arm, app in everything[offset:offset + limit]:
        result["apps"].append(_app_view(arm, app))
        if len(result["apps"]) > 1 and len(json.dumps(result, indent=2)) > MAX_PAGE_CHARS:
            result["apps"].pop()
            break
    end = offset + len(result["apps"])
    result["next_offset"] = end if end < len(everything) else None
    return result


def refuse_if_gated(error_type, instead="use run_apps_start (it shuts its slot down itself; run_apps_cancel stops a run)"):
    """launch_app and stop_prefix must not go around a configured gate. An unreadable configuration refuses too."""
    try:
        gated = configuration.load(os.environ).gate_argv is not None
    except configuration.ConfigError as error:
        raise error_type(f"cannot tell whether a run gate is configured: {error}")
    if gated:
        raise error_type(f"a run gate is configured, so nothing is started or stopped here: {instead}")


def tools(tool_type, error_type, require_actions, confirm_property, read_only_note, disabled_note):
    def call(function):
        try:
            return function(configuration.load(os.environ))
        except ERRORS as error:
            raise error_type(str(error))

    def start(args):
        require_actions(args)
        run_id = call(lambda config: supervisor.start(config, os.environ, args["request"]))
        return {"run_id": run_id, "state": "waiting"}, f"Run {run_id} was started; poll run_apps_status."

    def status(args):
        run_id = args["run_id"]
        state = call(lambda config: rundir.open_run(config.data_dir, run_id).state())
        data = page(run_id, state, args.get("offset", 0), args.get("limit", 20))
        return data, f"Run {run_id}: {data['state']}, {data['total_apps']} app result(s)."

    def cancel(args):
        require_actions(args)
        call(lambda config: rundir.open_run(config.data_dir, args["run_id"]).request_cancel())
        return {"run_id": args["run_id"]}, f"Cancel requested for run {args['run_id']}; poll run_apps_status."

    def missing_diff(args):
        data = call(lambda config: missingdiff.compare(config.data_dir, args["before"], args["after"], args["app"], MAX_ROWS))
        for side in (data["removed"], data["added"]):
            side["rows"] = [_trim(row) for row in side["rows"]]
        while len(json.dumps(data, indent=2)) > MAX_PAGE_CHARS:
            for side in (data["removed"], data["added"]):
                side["rows"] = side["rows"][:len(side["rows"]) // 2]
        return data, f"{data['app']}: {data['removed']['count']} missing import(s) removed, {data['added']['count']} added." \
            + (f" Warning: {data['warning']}." if data["warning"] else "")

    run_id = {"type": "string", "minLength": 1, "maxLength": 64, "description": "The id run_apps_start returned."}
    return [
        tool_type("run_apps_start", "Run apps under Darling",
                  disabled_note + "Starts apps on an existing slot through the user's gate command and returns a run id at once. request: "
                  "{slot, install, apps:[{id, exe, bound_s, args?, expect?:{regex,want,rc?,require?:[{regex,count?}]} (every require entry must match some line, or exactly count lines, 0 for none), expect_loaded?:[{name, path}|{name, source:'cache'}], separate_stderr?, fail_on_child_crash?, sha256?, env?, prepend?, files?:[{path, sha256}], display?:'wayland'(default)|'x11', screenshot_on?}] (a wrong hash in files skips that app only and the run ends invalid; an app's env wins over the arm's, its prepend comes first; null as an env value leaves the variable out), arms?:[{name, env?, prepend?, "
                  "expect?, expect_loaded?, session?}], env?, max_wait_s?, collect_missing?, display?, mode?:'rootless'(default)|'nonroot'|'default'}; mode_used in teardown is the mode the server really ran in. The result names the install by sha256, and a nightly by version and commit too; see docs/gated-runs.md in the launcher's repository.",
                  {"request": {"type": "object", "description": "The run request. Paths are host paths."}, "confirm": confirm_property},
                  ["request", "confirm"], start, False, {"run_id": {"type": "string"}, "state": {"type": "string"}}),
        tool_type("run_apps_status", "Run status",
                  read_only_note + "State of a run: waiting (with the gate's reason), running, done, invalid, partial, failed, cancelled or "
                  "lost; then per-app results, paged with offset and limit (next_offset).",
                  {"run_id": run_id, "offset": {"type": "integer", "minimum": 0, "maximum": request.MAX_APPS * request.MAX_ARMS - 1},
                   "limit": {"type": "integer", "minimum": 1, "maximum": 50}},
                  ["run_id"], status, True, {"run_id": {"type": "string"}, "state": {"type": "string"}, "apps": {"type": "array"}}),
        tool_type("run_apps_cancel", "Cancel a run",
                  disabled_note + "Asks a run to stop. It tears its own slot down; nothing else is touched.",
                  {"run_id": run_id, "confirm": confirm_property}, ["run_id", "confirm"], cancel, False,
                  {"run_id": {"type": "string"}}, destructive=True),
        tool_type("run_apps_missing_diff", "Compare missing imports",
                  read_only_note + f"Missing imports of one app that a change removed or added, from two finished runs with collect_missing "
                  f"(or two arms of one run). At most {MAX_ROWS} rows per side; count is the full number. Refused when the runs did not get equally far.",
                  {side: {"type": "string", "minLength": 1, "maxLength": 200, "description": "Run id, or run id/arm name."} for side in ("before", "after")}
                  | {"app": {"type": "string", "minLength": 1, "maxLength": 200, "description": "The app's id in both runs."}},
                  ["before", "after", "app"], missing_diff, True, {"app": {"type": "string"}, "removed": {"type": "object"}, "added": {"type": "object"}}),
    ]
