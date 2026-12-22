# SPDX-License-Identifier: GPL-3.0-or-later
"""Which missing imports of one app a change removed or added, from two runs with collect_missing."""
from . import evidence, rundir

STAGE = ("status", "rc", "timed_out", "window", "signal")
MAX_LIST = 8 << 20  # bytes of one list; real ones are under 1 MB, and reading takes many times the size in memory


def _result(data_dir, reference, app_id):
    """reference is RUN or RUN/ARM; the arm may be left out when the run has one."""
    run_id, _, arm_name = reference.partition("/")
    run = rundir.open_run(data_dir, run_id)
    state = run.state()
    if state["state"] not in rundir.TERMINAL_STATES:
        raise rundir.RunError(f"run {run_id} is still {state['state']}")
    arms = [arm for arm in state.get("arms", ()) if arm_name in ("", arm["name"])]
    if len(arms) != 1:
        raise rundir.RunError(f"run {run_id} has {len(arms)} matching arms; name one as {run_id}/ARM")
    for app in arms[0]["apps"]:
        if app["id"] == app_id:
            break
    else:
        raise rundir.RunError(f"{reference} has no app {app_id}")
    if app["status"] == "INVALID":
        raise rundir.RunError(f"{reference}: {app_id} gave no result: {app.get('invalid_reason')}")
    if not run.read_request().get("collect_missing"):
        raise rundir.RunError(f"{reference}: the run was made without collect_missing")
    return app


def _stage(app):
    crash = app.get("crash")
    return dict(zip(STAGE, (app["status"], app["rc"], app["timed_out"], app["first_window"] is not None, crash and crash["signal"])))


def _imports(reference, app):
    if not app.get("missing"):  # dyld creates the file at the first missing import
        return {}
    found = evidence.collect_rows(app["missing"]["path"], MAX_LIST)
    if found is None or found[1]:
        raise rundir.RunError(f"{reference}: the list of missing imports is {'too long' if found else 'gone'}")
    return found[0]


def _side(rows, limit):
    return {"count": len(rows), "rows": [{"importer": i, "symbol": s, "provider": p, "kind": "strong" if rows[i, s, p] else "weak"}
                                         for i, s, p in sorted(rows)[:limit]]}


def compare(data_dir, before, after, app_id, limit):
    """Refused unless both runs show the same program and got equally far: a run that stopped earlier also
    reports fewer missing imports. Equally far means the same status, exit code, time-out, first window and
    signal."""
    first, second = _result(data_dir, before, app_id), _result(data_dir, after, app_id)
    if first["sha256"] != second["sha256"]:
        raise rundir.RunError(f"{app_id} is not the same program in both runs")
    stages = _stage(first), _stage(second)
    if stages[0] != stages[1]:
        differ = ", ".join(f"{key} {stages[0][key]} and {stages[1][key]}" for key in STAGE if stages[0][key] != stages[1][key])
        raise rundir.RunError(f"the runs did not get equally far, so their lists cannot be compared: {differ}")
    old, new = _imports(before, first), _imports(after, second)
    if not old and not new:
        raise rundir.RunError(f"neither run reported a missing import of {app_id}; an install that cannot collect them looks the same")
    absent = [name for name, app in (("before", first), ("after", second)) if not app.get("missing")]
    return {"app": app_id, "stage": stages[0],
            "warning": f"the {absent[0]} run wrote no list: nothing was missing, or its install cannot collect" if absent else None,
            "removed": _side({row: strong for row, strong in old.items() if row not in new}, limit),
            "added": _side({row: strong for row, strong in new.items() if row not in old}, limit),
            "kind_changed": sum(old[row] != new[row] for row in old.keys() & new.keys()), "in_both": len(old.keys() & new.keys())}
