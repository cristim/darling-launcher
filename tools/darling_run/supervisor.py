# SPDX-License-Identifier: GPL-3.0-or-later
"""Starts a run in a detached session: waits for the floors and the gate, which then runs the job."""
import fcntl
import os
import signal
import subprocess
import sys
import threading
import time

from . import config as configuration, gates, job, outcome, request, rundir

POLL_S = 1.0
GATE_GRACE_S = 30  # past max_wait_s, for a gate that ignores {wait}
STATUS_TIMEOUT_S = 10
KILL_AFTER_S = 10  # from TERM to KILL, for a gate with no job in it
TOOLS = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
BOOT = "import sys; sys.path.insert(0, sys.argv.pop(1)); from darling_run import {0}; sys.exit({0}.main(sys.argv[1:]))"


def _python(module, *args):
    return [sys.executable, "-I", "-B", "-c", BOOT.format(module), TOOLS, *args]


def start(config, environ, raw):
    """Validates raw and returns the run id at once. Raises request.RequestError or configuration.ConfigError."""
    if config.gate_argv is None:
        raise configuration.ConfigError("no gate is configured, so nothing may be started")
    run, fd = rundir.create(config.data_dir, request.validate(raw, config))
    try:
        high = fcntl.fcntl(fd, fcntl.F_DUPFD, 100)  # gate scripts use the low descriptors themselves
    finally:
        os.close(fd)
    try:
        with open(os.path.join(run.path, "supervisor.log"), "wb") as log:
            process = subprocess.Popen(_python("supervisor", run.path, str(high)), env=job.host_env(environ), cwd="/",
                                       stdin=subprocess.DEVNULL, stdout=log, stderr=log, pass_fds=(high,), start_new_session=True)
    finally:
        os.close(high)
    # Reaps the child in a long-lived caller such as the MCP server; the run itself does not depend on it.
    threading.Thread(target=process.wait, daemon=True).start()
    return run.id


def _substitute(argv, slot, wait):
    return [{"{slot}": slot, "{wait}": str(wait)}.get(element, element) for element in argv]


def waiting_reason(config, gate_log, slot, wait, env):
    """The gate's own words first, then its status command, then what can be observed from here."""
    with open(gate_log, "rb") as handle:
        handle.seek(max(0, os.fstat(handle.fileno()).st_size - 65536))
        lines = handle.read().decode("utf-8", "replace").splitlines()
    said = [line for line in lines if line.startswith("gate-wait:")]
    if said:
        return said[-1][:500]
    if config.gate_status_argv:
        try:
            done = subprocess.run(_substitute(config.gate_status_argv, slot, wait), env=env, stdin=subprocess.DEVNULL,
                                  capture_output=True, timeout=STATUS_TIMEOUT_S)
        except (OSError, subprocess.TimeoutExpired):
            done = None
        if done and done.returncode == 0 and done.stdout.strip():
            return "gate status: " + " ".join(done.stdout.decode("utf-8", "replace").split())[:500]
    with open("/proc/meminfo", encoding="ascii") as handle:
        values = {line.split(":")[0]: int(line.split()[1]) for line in handle}
    swap = 100 * (values["SwapTotal"] - values["SwapFree"]) // values["SwapTotal"] if values["SwapTotal"] else 0
    return f"observed (the gate gave no reason): MemAvailable {values['MemAvailable'] // 1024} MB, swap used {swap}%"


def _finish(run, req, state, reason):
    """Writes the final state of a run whose job is gone, keeping every result it recorded."""
    with run.job_lock():
        current = run.read_state()
        if current["state"] in rundir.TERMINAL_STATES:
            return
        arms = current.get("arms") or outcome.blank_arms(req, "never started")
        apps = [app for arm in arms for app in arm["apps"]]
        for app in apps:
            if app.get("invalid_reason") == "never started":
                app["invalid_reason"] = reason
        if state == "failed" and any("rc" in app for app in apps):
            state = "partial"
        run.write_state({**current, "state": state, "error": reason, "arms": arms})


def _group_alive(pgid):
    try:
        os.killpg(pgid, 0)
    except ProcessLookupError:
        return False
    return True


def _stop_gate(run, gate):
    """TERM the gate's process group and return once the gate is gone. A job inside it gets TERM to tear down and
    is never killed here."""
    kill_at = time.monotonic() + KILL_AFTER_S
    if _group_alive(gate.pid):
        os.killpg(gate.pid, signal.SIGTERM)
    while gate.poll() is None or run.job_alive() or _group_alive(gate.pid):
        if time.monotonic() > kill_at and not run.job_alive() and _group_alive(gate.pid):
            os.killpg(gate.pid, signal.SIGKILL)
        time.sleep(0.05)


def _wait_for_floors(config, run, req, since, deadline):
    """False when the run ended before the gate could be started."""
    while True:
        if run.cancelled():
            _finish(run, req, "cancelled", "cancelled")
            return False
        breach = gates.floor_reason(config, [req["slot"], config.data_dir])
        if not breach:
            return True
        if time.monotonic() >= deadline:
            _finish(run, req, "failed", f"gate timeout: {breach}")
            return False
        run.write_waiting(breach, since)
        time.sleep(POLL_S)


def supervise(config, run, lock_fd, environ):
    req, env = run.read_request(), job.host_env(environ)
    since, deadline = int(time.time()), time.monotonic() + req["max_wait_s"]
    gate, gave_up = None, False
    try:
        if not _wait_for_floors(config, run, req, since, deadline):
            return
        wait = max(0, int(deadline - time.monotonic()))
        gate_log = os.path.join(run.path, "gate.log")
        argv = _substitute(config.gate_argv, req["slot"], wait) + _python("job", run.path, str(lock_fd), str(os.getpid()))
        with open(gate_log, "wb") as log:
            gate = subprocess.Popen(argv, env=env, cwd="/", stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                                    pass_fds=(lock_fd,), start_new_session=True)
        while gate.poll() is None:
            if run.read_state()["state"] == "waiting":
                if run.cancelled() or time.monotonic() > deadline + GATE_GRACE_S:
                    gave_up = True
                    _stop_gate(run, gate)
                    break
                run.write_waiting(waiting_reason(config, gate_log, req["slot"], wait, env), since)
            time.sleep(POLL_S)
    except BaseException as error:
        # The gate must be gone before the run is called over, or it starts a guest later.
        if gate:
            _stop_gate(run, gate)
        _finish(run, req, "failed", f"{type(error).__name__}: {error}")
        raise
    # _finish waits for the job lock, so a gate that died under a running job does not end the run.
    waiting = run.read_state()["state"] == "waiting"
    if waiting and run.cancelled():
        _finish(run, req, "cancelled", "cancelled")
    elif waiting and (gave_up or gate.returncode == 75):
        _finish(run, req, "failed", "gate timeout")
    elif waiting:
        _finish(run, req, "failed", f"the gate exited with {gate.returncode} without starting the job")
    else:
        _finish(run, req, "failed", f"the job ended without a final state (gate exit {gate.returncode}); its darling "
                "session may still be up, and nothing was torn down outside the gate")


def main(argv):
    """argv: run directory, inherited lock fd."""
    run = rundir.RunDir(argv[0])
    for signum in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(signum, lambda *_: run.request_cancel())
    supervise(configuration.load(os.environ), run, int(argv[1]), os.environ)
    return 0
