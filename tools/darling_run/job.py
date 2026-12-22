# SPDX-License-Identifier: GPL-3.0-or-later
"""The job the gate runs: every arm of a validated request on its slot, one darling session per arm or per app."""
import contextlib
import os
import resource
import select
import signal
import subprocess
import time
import traceback

from . import config as configuration, evidence, gates, nightly, outcome, paths, prefixgate, request, rundir, spec, teardown
from .display import X11_TOOLS, HeadlessDisplay, XvfbDisplay, require_tools

POLL_S = 0.5
SETUP_S, SLACK_S = 300, 5  # a session may take the sum of bound_s + SLACK_S, plus SETUP_S
HOST_ENV_NAMES = ("PATH", "HOME", "USER", "LOGNAME", "LANG", "XDG_RUNTIME_DIR", "XDG_CONFIG_HOME", "DARLING_LAUNCHER_DATA_DIR")
GUEST_SH = os.path.join(os.path.dirname(os.path.realpath(__file__)), "guest.sh")


def host_env(environ):
    """A fixed allowlist: GUEST_*, DYLD_* and tokens in the caller's environment never reach a child."""
    env = {name: environ[name] for name in HOST_ENV_NAMES if name in environ}
    env.setdefault("PATH", "/usr/local/bin:/usr/bin:/bin")
    return env


def _gate_chain(supervisor):
    """The processes between the supervisor and this one; None when one is already gone."""
    chain, pid = [], os.getppid()
    while pid != supervisor:
        if not pid or pid <= 1 or pid in chain:
            return None
        chain.append(pid)
        pid = teardown.parent_of(pid)
    return chain


def _progress(records):
    """The apps that have started, and those of them that still run."""
    started = {name for name, record in records.items() if record.start}
    return started, {name for name in started if records[name].end is None}


class Gate:
    """The gate holds the slot's locks: once any process of it is gone, another job may take the slot. why is what to
    report then; a supervisor that died first breaks the chain too, and that is not the gate's doing."""

    def __init__(self, supervisor):
        chain = _gate_chain(supervisor)
        self.why = "the gate is gone and its locks with it"
        if chain is None and teardown.parent_of(supervisor) is None:
            self.why = "the supervisor died before the job started"
        self.lost, self.fds = chain is None, []
        for pid in chain or ():
            try:
                self.fds.append(os.pidfd_open(pid))
            except ProcessLookupError:
                self.lost = True
        self.lost = self.lost or chain != _gate_chain(supervisor)

    def gone(self):
        return self.lost or bool(select.select(self.fds, [], [], 0)[0])


class Job:
    def __init__(self, config, run, environ, gate=None):
        self.config, self.run_dir, self.env, self.gate = config, run, host_env(environ), gate
        self.req = run.read_request()
        for app in self.req["apps"]:  # a run queued by an older version lacks the newer keys
            app.setdefault("separate_stderr", False)
            app.setdefault("sha256", None)
            app.setdefault("display", "wayland")
        self.req.setdefault("mode", "rootless")
        self.darling = self.req["install"] + "/bin/darling"
        self.data_dirs = nightly.data_dirs(config.data_dir, self.env.get("HOME"))
        self.signal = None
        self.end = None  # worst outcome so far; None means done
        self.state = {"state": "running", "install": None, "mode": self.req["mode"], "teardown": [],
                      "arms": outcome.blank_arms(self.req, "never started")}

    def on_signal(self, signum, frame):
        self.signal = signum

    def _stop(self):
        """(reason, the state the run ends in), or None to go on."""
        if self.gate and self.gate.gone():
            return self.gate.why, "failed"
        if self.signal:
            return f"stopped by signal {self.signal}", "cancelled"
        return ("cancelled", "cancelled") if self.run_dir.cancelled() else None

    def _save(self):
        self.run_dir.write_state(self.state)

    def _abandon(self, arm_index, reason, end):
        """Everything from arm_index on that never ran gets reason."""
        self.end = end
        for arm in self.state["arms"][arm_index:]:
            for app in arm["apps"]:
                if app.get("invalid_reason") == "never started":
                    app["invalid_reason"] = reason

    def run(self):
        self._save()
        try:
            teardown.adopt_orphans()
            self._arms()
        except Exception as error:
            traceback.print_exc()
            self.state["error"] = f"{type(error).__name__}: {error}"
            self._abandon(0, self.state["error"], "failed")
        stop = self._stop()
        if stop:
            self._abandon(0, *stop)
            if stop[1] == "failed":
                self.state["error"] = stop[0]
        apps = [app for arm in self.state["arms"] for app in arm["apps"]]
        ran = any("rc" in app for app in apps)
        doubtful = any(app.get("status") == "INVALID" for app in apps)
        partial = self.end == "failed" and ran and not (stop and stop[1] == "failed")
        self.state["state"] = ("partial" if partial else self.end) or ("invalid" if doubtful else "done")
        self._save()
        return self.state

    def _files_unchanged(self, index):
        """False when nothing more may start: the nightly's files differ from its manifest, or the run was stopped while
        they were compared."""
        try:
            files = nightly.check_files(self.data_dirs, self.darling, self._stop)
        except nightly.Refused as error:
            if not self._stop():
                self.state["install"]["runtime_files"] = "changed"
                self._abandon(index, str(error), "failed")
            return False
        if files:
            self.state["install"]["runtime_files"] = files
        return True

    def _arms(self):
        nightly.check(self.data_dirs, self.darling)  # before anything runs it
        if any(app["display"] == "x11" for app in self.req["apps"]):
            require_tools(X11_TOOLS)  # before any session, also one that needs none of them
        # Never ask the launcher itself: anything but `status` works on DPREFIX, or ~/.darling without one, and an
        # older build would run even `status` in a guest.
        self.state["install"] = {**outcome.hashed(self.darling), "path": self.req["install"],
                                 **nightly.identity(self.data_dirs, self.darling)}
        if nightly.locate(self.data_dirs, self.darling)[0]:
            self.state["install"]["runtime_files"] = "not_checked"  # no session has come to the comparison yet
        for index, arm in enumerate(self.req["arms"]):
            if self._stop():
                return
            breach = gates.floor_reason(self.config, [self.req["slot"], self.config.data_dir])
            if breach:
                return self._abandon(index, breach, "partial" if index else "failed")
            result = self.state["arms"][index]
            # Checked again here: an earlier arm or another process may have changed the override directory.
            dangling = next(filter(None, (paths.inspect_frameworks(d)[1] for d in arm["prepend"]["framework"])), None)
            invalid = arm["invalid_reason"] or dangling
            if invalid:
                result["invalid_reason"] = invalid
                for app in result["apps"]:
                    app["invalid_reason"] = invalid
                continue
            result.update(outcome.describe_arm(arm))
            apps = self.req["apps"]
            for number, group in enumerate([apps] if arm["session"] == "shared" else [[app] for app in apps]):
                if self._stop() or not self._session(index, number, group):
                    return
                self._save()

    def _runnable(self, index, apps):
        """The apps that may start now; the others get their reason."""
        arm = self.req["arms"][index]
        results = {result["id"]: result for result in self.state["arms"][index]["apps"]}
        roots = request.file_roots(self.config, self.req["dprefix"])
        runnable = []
        for app in apps:
            reason = outcome.blocked(app) or outcome.changed_files(app, roots)
            if not reason:
                try:
                    results[app["id"]].update(outcome.describe_app(arm, app))
                except OSError as error:
                    outcome.describe_arm(arm)  # a missing override of the arm itself still fails the run
                    reason = f"cannot read {error.filename}: {error.strerror}"
            if reason:
                results[app["id"]]["invalid_reason"] = reason
            else:
                runnable.append(app)
        return runnable

    def _session(self, index, number, apps):
        """False when the rest of the run must not start."""
        # Looked at again right before a start: the install may have been rebuilt since the request was checked.
        if not paths.shutdown_is_scoped(self.darling):
            self._abandon(index, f"{self.darling} no longer has a scoped shutdown", "failed")
            return False
        os.makedirs(self.req["dprefix"], exist_ok=True)
        # Ids and arm names only ever name directories of their own, so none can collide with an engine file.
        directory = os.path.join(self.run_dir.path, "arms", self.req["arms"][index]["name"])
        for name in ["sessions", "display"] + [f"apps/{app['id']}" for app in apps]:
            os.makedirs(f"{directory}/{name}", exist_ok=True)
        # Before any display starts: which ones are needed depends on the apps that will really run.
        apps = self._runnable(index, apps)
        if not apps:
            return True
        if self.req["display"]["mode"] == "none":
            return self._guest(index, number, apps, directory, {})
        log_dir, size = directory + "/display", self.req["display"]["size"]
        private_x = any(app["display"] == "x11" for app in apps)
        with HeadlessDisplay(log_dir, size) as sway, \
                XvfbDisplay(log_dir, size) if private_x else contextlib.nullcontext() as xvfb:
            displays = {"wayland": sway, **({"x11": xvfb} if xvfb else {})}
            if not self.req["display"]["screenshots"]:
                for display in displays.values():
                    display.screenshot = lambda path: None
            return self._guest(index, number, apps, directory, displays)

    def _app_env(self, arm, app, directory, display):
        env = {"DARLING_CRASH_REPORT": "1"}
        env.update({name: outcome.guest_value(name, value) for name, value in arm["env"].items()})
        for key, name in (("framework", "DYLD_FRAMEWORK_PATH"), ("library", "DYLD_LIBRARY_PATH"), ("insert", "DYLD_INSERT_LIBRARIES")):
            if arm["prepend"][key]:
                env[name] = paths.host_and_guest(":".join(arm["prepend"][key]))["guest"]
        if arm["expect_loaded"][app["id"]] or any(arm["prepend"].values()):
            env["DYLD_PRINT_LIBRARIES"] = "1"
        if any("source" in entry for entry in arm["expect_loaded"][app["id"]]):
            env["DARLING_DYLD_POLICY_LOG"] = "1"
        if self.req["collect_missing"]:
            env["DARLING_DYLD_COLLECT_MISSING"] = paths.guest_path(f"{directory}/apps/{app['id']}/missing")
        if display and app["display"] == "x11":
            env.update(DARLING_APPKIT_BACKEND="x11", DISPLAY=display.display, XAUTHORITY=display.authority)
        elif display:
            env.update(DARLING_APPKIT_BACKEND="wayland", XDG_RUNTIME_DIR=display.runtime_dir, WAYLAND_DISPLAY=display.wayland_display)
        return env

    def _guest(self, index, number, apps, directory, displays):
        arm = self.req["arms"][index]
        spec_path, out, errors = (f"{directory}/sessions/{number}.{kind}" for kind in ("spec", "out", "err"))
        results = {result["id"]: result for result in self.state["arms"][index]["apps"]}
        roots = request.file_roots(self.config, self.req["dprefix"])
        spec.write_spec(spec_path, [spec.GuestApp(
            app["id"], paths.guest_path(app["exe"]), tuple(app["args"]),
            self._app_env(outcome.effective(arm, app), app, directory, displays.get(app["display"])), app["bound_s"],
            paths.guest_path(f"{directory}/apps/{app['id']}/log"),
            paths.guest_path(f"{directory}/apps/{app['id']}/stderr") if app["separate_stderr"] else "") for app in apps])
        # Start, shell and shutdown all get this. host_env holds no mode variable, so the request alone chooses.
        env = {**self.env, "DPREFIX": self.req["dprefix"], "DARLING_INSTALL_PREFIX": self.req["install"],
               **request.MODE_ENV[self.req["mode"]]}
        if "DARLING_LAUNCHD_STDERR" in arm["env"]:
            env["DARLING_LAUNCHD_STDERR"] = arm["env"]["DARLING_LAUNCHD_STDERR"]
        watches, timed_out, broken = {}, False, None
        sway, xvfb = displays.get("wayland"), displays.get("x11")
        # Every app, again: the run may have waited at the gate for hours, and an earlier session could write to the host.
        for app in self.req["apps"]:
            changed = app["sha256"] and evidence.changed_file(app["exe"], app["sha256"])
            if changed:
                self._abandon(index, f"{app['id']}: {changed}", "failed")
                return False
        # Before every session: an earlier one could write to the nightly, and the run may have waited at the gate for hours.
        if not self._files_unchanged(index):
            return False
        deadline = time.monotonic() + SETUP_S + sum(app["bound_s"] + SLACK_S for app in apps)
        # Looked at here, after everything slow (a display takes seconds to start, large exes to hash), right before the start.
        if self._stop():
            return False
        foreign = teardown.find_servers(env["DPREFIX"])
        if foreign:
            self._abandon(index, f"prefix busy: darlingserver pid {foreign[0].pid} already owns {env['DPREFIX']}", "failed")
            return False
        # Again: an earlier session, or another job before this one got the gate, may have used it since.
        conflict = paths.mode_conflict(env["DPREFIX"], self.req["mode"], self.darling)
        if conflict:
            self._abandon(index, conflict, "failed")
            return False
        # The start lock goes on to the guest. The store keeps a recorded nightly, and none is recorded while one is being
        # removed.
        try:
            with prefixgate.Start(env["DPREFIX"]) as start:
                nightly.start(self.data_dirs, self.darling, env["DPREFIX"])
                # stderr apart: launchd's messages must not mix into the records on stdout.
                with open(out, "wb") as sink, open(errors, "wb") as noise:
                    guest = subprocess.Popen([self.darling, "shell", "/bin/bash", paths.guest_path(GUEST_SH), paths.guest_path(spec_path)],
                                             env=env, stdin=subprocess.DEVNULL, stdout=sink, stderr=noise, start_new_session=True)
                start.follow(guest)
        except nightly.Refused as error:
            self._abandon(index, str(error), "failed")
            return False
        try:
            while guest.poll() is None and not self._stop():
                if time.monotonic() > deadline:
                    timed_out = True
                    break
                if sway and not sway.alive():
                    broken = "headless compositor died"
                    break
                if xvfb and not xvfb.alive():
                    broken = "private X server died"
                    break
                if displays:
                    records = spec.read_records(out, [app["id"] for app in apps])
                    x11_watched = False
                    for app in apps:
                        record = records[app["id"]]
                        if record.start and record.end is None:
                            if app["id"] not in watches:
                                own = f"{directory}/apps/{app['id']}"
                                watches[app["id"]] = displays[app["display"]].watch_app(
                                    f"{own}/screen", max(app["bound_s"] - 5, 1), app.get("screenshot_on"),
                                    [f"{own}/log"] + ([f"{own}/stderr"] if app["separate_stderr"] else []))
                            watches[app["id"]].tick()
                            x11_watched = x11_watched or app["display"] == "x11"
                    # Between X11 apps too: an id has to be seen gone before a later app can be given it again.
                    if xvfb and not x11_watched:
                        ran = _progress(records)
                        xvfb.look_between(
                            lambda: not ran[1] and _progress(spec.read_records(out, [app["id"] for app in apps])) == ran)
                time.sleep(POLL_S)
        finally:
            if guest.poll() is None:
                with contextlib.suppress(ProcessLookupError):  # it can end right here, and the teardown must still run
                    os.killpg(guest.pid, signal.SIGKILL)
            guest.wait()
            self.state["teardown"].append({"arm": arm["name"], **teardown.teardown(self.darling, env, os.getpid())})
            teardown.reap_orphans()
        records = spec.read_records(out, [app["id"] for app in apps])
        stop = self._stop()
        why = stop[0] if stop else ("overall timeout" if timed_out else broken or f"the guest session ended (rc={guest.returncode})")
        for app in apps:
            record, result = records[app["id"]], results[app["id"]]
            if record.end is None:
                result["invalid_reason"] = f"not finished: {why}"
                self.end = self.end or "partial"
            else:
                result.update(outcome.app_result(outcome.effective(arm, app), app, record, f"{directory}/apps/{app['id']}",
                                                 watches.get(app["id"]), self.req["collect_missing"],
                                                 outcome.changed_files(app, roots)))
                if not displays:
                    result["display"] = result["failed_looks"] = None  # display.mode none: the engine gave it none
        if timed_out:
            self._abandon(index, "not reached: overall timeout", "partial")
        return not timed_out


def main(argv):
    """argv: run directory, inherited lock fd, supervisor pid."""
    os.set_inheritable(int(argv[1]), False)  # a daemonized darlingserver must not keep the run alive
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))  # inherited by everything started here: crash loops fill disks
    run = rundir.RunDir(argv[0])
    with run.job_lock():
        # A gate that starts the job late, after the run was given up, must not start a guest.
        if run.read_state()["state"] in rundir.TERMINAL_STATES or run.cancelled():
            return 0
        job = Job(configuration.load(os.environ), run, os.environ, Gate(int(argv[2])))
        for signum in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            signal.signal(signum, job.on_signal)
        job.run()
    return 0
