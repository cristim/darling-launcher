# SPDX-License-Identifier: GPL-3.0-or-later
"""On-disk run state under <data_dir>/runs/<id>/, so it survives the process that started the run."""
import contextlib
import fcntl
import json
import os
import re
import secrets
import tempfile
import time

TERMINAL_STATES = ("done", "invalid", "partial", "failed", "cancelled", "lost")
STATES = ("waiting", "running") + TERMINAL_STATES
ID_RE = re.compile(r"\d{8}T\d{6}-[0-9a-f]{16}")


class RunError(Exception):
    pass


def _runs_root(data_dir):
    os.makedirs(data_dir, exist_ok=True)
    root = os.path.join(data_dir, "runs")
    try:
        os.mkdir(root, 0o700)
    except FileExistsError:
        pass
    info = os.lstat(root)
    if os.path.islink(root) or not os.path.isdir(root) or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise RunError(f"{root} must be a directory of yours with mode 0700")
    return root


def _write_json(path, value):
    fd, temporary = tempfile.mkstemp(prefix=".tmp-", dir=os.path.dirname(path))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            json.dump(value, handle)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def _read_json(path):
    with open(path, "r", encoding="utf-8") as handle:
        return json.load(handle)


class RunDir:
    def __init__(self, path):
        self.path = path
        self.id = os.path.basename(path)

    def read_request(self):
        return _read_json(os.path.join(self.path, "request.json"))

    def write_state(self, state):
        if state.get("state") not in STATES:
            raise RunError(f"unknown run state {state.get('state')!r}")
        _write_json(os.path.join(self.path, "state.json"), state)

    def write_waiting(self, reason, since):
        # Its own file: the supervisor writes it while the job may already be writing state.json.
        _write_json(os.path.join(self.path, "waiting.json"), {"reason": reason, "since": since})

    def alive(self):
        """True while some process holds the run's lock."""
        return self._held("lock")

    def job_alive(self):
        return self._held("job.lock")

    @contextlib.contextmanager
    def job_lock(self):
        """Held by the job while it runs, and by whoever writes a final state for a job that is gone."""
        with open(os.path.join(self.path, "job.lock"), "a") as handle:
            fcntl.flock(handle, fcntl.LOCK_EX)
            yield

    def _held(self, name):
        try:
            handle = open(os.path.join(self.path, name), "rb")
        except FileNotFoundError:
            return False
        with handle:
            try:
                fcntl.flock(handle, fcntl.LOCK_SH | fcntl.LOCK_NB)
            except BlockingIOError:
                return True
            return False

    def read_state(self):
        """The state as last written, whether or not anyone is still running."""
        try:
            return _read_json(os.path.join(self.path, "state.json"))
        except FileNotFoundError:
            return {"state": "waiting"}

    def state(self):
        # Lock first, then state: a job that finishes in between has already written its final state.
        alive = self.alive()
        state = self.read_state()
        if not alive and state["state"] not in TERMINAL_STATES:
            # The job writes `running` before it starts anything, so a cancelled `waiting` run never had a guest.
            state["state"] = "cancelled" if state["state"] == "waiting" and self.cancelled() else "lost"
        if state["state"] == "waiting" and os.path.exists(os.path.join(self.path, "waiting.json")):
            state["waiting"] = _read_json(os.path.join(self.path, "waiting.json"))
        return state

    def request_cancel(self):
        with open(os.path.join(self.path, "cancel"), "a"):
            pass

    def cancelled(self):
        return os.path.exists(os.path.join(self.path, "cancel"))


def create(data_dir, request):
    """Returns (RunDir, lock_fd). Hand lock_fd to the job (pass_fds): the run reads as lost once no process holds it."""
    name = time.strftime("%Y%m%dT%H%M%S-") + secrets.token_hex(8)
    root = _runs_root(data_dir)
    # Built under a name no listing matches and renamed once locked, so it can never be read as lost.
    building = os.path.join(root, ".new-" + name)
    os.mkdir(building, 0o700)
    fd = os.open(os.path.join(building, "lock"), os.O_RDWR | os.O_CREAT, 0o600)
    fcntl.flock(fd, fcntl.LOCK_EX)
    run = RunDir(building)
    _write_json(os.path.join(building, "request.json"), request)
    run.write_state({"state": "waiting"})
    path = os.path.join(root, name)
    os.rename(building, path)
    return RunDir(path), fd


def open_run(data_dir, run_id):
    if not isinstance(run_id, str) or not ID_RE.fullmatch(run_id):
        raise RunError("invalid run id")
    path = os.path.join(_runs_root(data_dir), run_id)
    if not os.path.exists(os.path.join(path, "lock")):
        raise RunError(f"no run {run_id}")
    return RunDir(path)


def list_runs(data_dir):
    """Newest first."""
    root = _runs_root(data_dir)
    names = sorted((n for n in os.listdir(root) if ID_RE.fullmatch(n)), reverse=True)
    return [RunDir(os.path.join(root, n)) for n in names if os.path.exists(os.path.join(root, n, "lock"))]
