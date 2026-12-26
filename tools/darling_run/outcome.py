# SPDX-License-Identifier: GPL-3.0-or-later
"""Turns what an arm and its apps left behind into result records. Nothing here may call a doubtful run a pass."""
import dataclasses
import os

from . import display, evidence, paths, request, verdict

MAX_HASHED_LIBRARIES = 64
# Darwin's numbers of the signals a program dies of by its own fault
FATAL_SIGNALS = {4: "SIGILL", 5: "SIGTRAP", 6: "SIGABRT", 8: "SIGFPE", 10: "SIGBUS", 11: "SIGSEGV", 12: "SIGSYS"}
# A Mac app's conventional exit status for "no App Store receipt" (see kNoReceiptStatus in src/core.h; same text).
NO_RECEIPT_STATUS = 173
NO_RECEIPT_TEXT = ("{name} probably quit because it found no App Store receipt. Apple adds one when an app is installed on a Mac; "
                   "ipatool does not deliver it, and the launcher does not work around the check.")
# Said with every failure of an app from the App Store, as an agent reads it (see kStoreAppRule in src/core.h; same text).
STORE_APP_RULE = ("This app comes from the App Store: never add, forge or fake a receipt, and never bypass, patch out or stub a receipt "
                  "or licence check. If the failure comes from such a check, report that and stop.")


def store_note(name, rc):
    """What to say with a failure of an app from the App Store."""
    return (NO_RECEIPT_TEXT.format(name=name) + " " if rc == NO_RECEIPT_STATUS else "") + STORE_APP_RULE


def blank_arms(req, reason):
    return [{"name": arm["name"], "apps": [{"id": app["id"], "status": "INVALID", "invalid_reason": reason}
                                           for app in req["apps"]]} for arm in req["arms"]]


def hashed(path):
    return {"path": path, "sha256": evidence.sha256_file(path)}


def guest_value(name, value):
    return paths.host_and_guest(value, name in paths.FALLBACK_NAMES)["guest"] if name in request.PATH_ENV_NAMES else value


def describe_arm(arm):
    env = {name: {"host": value, "guest": guest_value(name, value)} if name in request.PATH_ENV_NAMES else value
           for name, value in arm["env"].items()}
    overrides = []
    for framework in arm["overrides"]:
        binary = os.path.join(framework["path"], os.path.basename(framework["path"]).removesuffix(".framework"))
        overrides.append({**framework, "sha256": evidence.sha256_file(binary) if os.path.isfile(binary) else None})
    libraries = [entry.path for directory in arm["prepend"]["library"] for entry in os.scandir(directory)
                 if entry.name.endswith(".dylib") and entry.is_file()]
    overrides += [hashed(path) for path in sorted(libraries)[:MAX_HASHED_LIBRARIES] + arm["prepend"]["insert"]]
    policy = arm["env"].get(request.SPLIT_POLICY)
    return {"env": env, "overrides": overrides, "policy": hashed(policy) if policy and os.path.isfile(policy) else None,
            "session": arm["session"]}


def effective(arm, app):
    """arm as this app gets it: the app's env on top, its directories in front."""
    if "env" not in app and "prepend" not in app:
        return arm
    env = {name: value for name, value in {**arm["env"], **app.get("env", {})}.items() if value is not None}
    own = app.get("prepend", {})
    return {**arm, "env": env, "prepend": {key: own.get(key, []) + value for key, value in arm["prepend"].items()},
            "overrides": app.get("overrides", []) + arm["overrides"]}


def describe_app(arm, app):
    """What a result adds for an app that does not run as its arm does."""
    own = effective(arm, app)
    if (own["env"], own["prepend"]) == (arm["env"], arm["prepend"]):
        return {}
    described = describe_arm(own)
    del described["session"]
    return described


def blocked(app):
    """Why this app alone must not run now, or None."""
    found = (paths.inspect_frameworks(d)[1] for d in app.get("prepend", {}).get("framework", []))
    return app.get("invalid_reason") or next(filter(None, found), None)


def changed_files(app, roots):
    """Why one of the app's files is not the pinned one, or None."""
    for item in app.get("files", ()):
        real = paths.resolve_within(item["path"], roots)
        changed = (evidence.changed_file(real, item["sha256"]) if real
                   else f"{item['path']} is gone or leads outside the allowed roots")
        if changed:
            return f"files: {changed}"
    return None


def _resolved(prepend):
    return {os.path.realpath(path) for entries in prepend.values() for path in entries}


def _holder(path, entries):
    """The deepest of the prepend entries that is path or contains it: the one the file belongs to. None outside all."""
    return max((entry for entry in entries if paths.resolve_within(path, [entry])), key=len, default=None)


def app_result(arm, app, record, directory, watch, collect_missing, changed=None):
    """record is the guest's END line; directory holds this app's log; changed is changed_files() after the session."""
    log = f"{directory}/log"
    stderr = f"{directory}/stderr" if app["separate_stderr"] else None
    expect = arm["expect"].get(app["id"])
    result = {"display": app["display"], "sha256": evidence.sha256_file(app["exe"]), "rc": record.rc, "timed_out": record.timed_out,
              "start": record.start, "end": record.end, "leftovers": list(record.leftovers), "log": log,
              "first_window": watch and watch.first_window, "windows": watch.windows if watch else [],
              "windows_late": watch and watch.windows_late, "failed_looks": watch.failed_looks if watch else 0,
              "screenshots": watch.screenshots if watch else {"first": None, "late": None, "marker": None}}
    if stderr:
        result["stderr"] = stderr
    if "screenshot_on" in app:
        # Read once more now that the app has ended, so that "not said" differs from "said too late for a screenshot".
        # The watch's readers go on where they were, so that the read limit counts everything.
        logs = watch.logs if watch else [display.LogText(path, app["screenshot_on"]) for path in (log, stderr) if path]
        found = [True] if watch and watch.marker_seen else [reader.search() for reader in logs]
        result["screenshot_on_seen"] = True if True in found else None if None in found else False

    found = None

    def outcome(status, reason=None):
        # Only a run that reached a verdict can have met or missed an expectation.
        if expect and status not in ("passed", "unmet"):
            result["expectation_met"] = None
        # A note changes no verdict. It names the app by the request's id: nothing the guest can write goes into it.
        failed = status in ("crashed", "unmet", "load_failed") or (
            status != "passed" and (record.rc not in (0, None) and not record.timed_out or bool(found and found.load_failures)))
        if app.get("origin") == "app-store" and failed:
            result["note"] = store_note(app["id"], record.rc)
        return {**result, "status": status, "invalid_reason": reason if status == "INVALID" else None, "reason": reason}

    if app["sha256"] not in (None, result["sha256"]):
        return outcome("INVALID", "the exe changed while the run used it")
    if changed:
        return outcome("INVALID", f"after the session, {changed}")
    if record.noexec:
        return outcome("INVALID", "not executable in the guest")
    expected_loaded = arm["expect_loaded"][app["id"]]
    try:
        found = evidence.parse_log(log, expect, stderr, [e["name"] for e in expected_loaded if "source" in e], record.pid)
        missing = evidence.parse_collect(f"{directory}/missing") if collect_missing else None
    except (OSError, verdict.PatternTooSlow) as error:
        return outcome("INVALID", str(error))
    result.update(crash=found.crash and dataclasses.asdict(found.crash),
                  child_crashes=found.child_crashes and dataclasses.asdict(found.child_crashes),
                  raises=[dataclasses.asdict(r) for r in found.raises],
                  loaded=found.loaded, log_truncated=found.truncated, log_clipped=found.clipped, missing=missing and dataclasses.asdict(missing),
                  **(found.verdict or {}))
    status, reason = evidence.classify(found, expected_loaded)
    if status:
        return outcome(status, reason)
    if found.crash:
        return outcome("crashed")
    if app.get("fail_on_child_crash") and found.child_crashes:
        return outcome("crashed", f"{found.child_crashes.count} child process(es) crashed")
    if any(arm["prepend"].values()) and not any("path" in entry for entry in expected_loaded):
        return outcome("unverified", "prepend without an expect_loaded path: nothing shows the override was loaded")
    # classify() saw every expected path loaded; one of them has to be the app's own, or the arm's copy may stand in.
    own = _resolved(app.get("prepend", {}))
    if own and not any(_holder(e["path"], _resolved(arm["prepend"])) in own for e in expected_loaded if "path" in e):
        return outcome("unverified", "the app's own prepend: no loaded expect_loaded path lies in it")
    if not expect:
        # Not every Darling writes crash reports; then the exit code is all there is. A report about a child shows that
        # this one does, and a wrapper passes its child's exit code on.
        signal = FATAL_SIGNALS.get(record.rc - 128)
        if signal and not record.timed_out and not found.child_crashes:
            return outcome("crashed", f"exit code {record.rc}, as after {signal}; there is no crash report")
        return outcome("exited")
    if found.verdict.get("require_undecided"):
        return outcome("unverified", found.verdict["require_undecided"])
    if not found.verdict["expectation_met"]:
        got, regex, want = found.verdict["verdict"], expect["regex"], expect["want"]
        if got == want:
            return outcome("unmet", found.verdict.get("require_failed"))
        return outcome("unmet", f"no line matches {regex!r}" if got is None else f"{regex!r} gave {got!r}, wanted {want!r}")
    if record.rc != expect["rc"]:
        result["expectation_met"] = False
        return outcome("unmet", f"exit code {record.rc}, expected {expect['rc']}")
    return outcome("passed")
