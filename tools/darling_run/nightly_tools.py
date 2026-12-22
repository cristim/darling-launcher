# SPDX-License-Identifier: GPL-3.0-or-later
"""The nightly_* MCP tools. Each runs one of the launcher's own `darling-launcher nightly ... --json` commands, so every
check is the launcher's. The caller redacts every result."""
import json
import os
import re
import secrets
import subprocess
import time

from . import mcp_tools

# As UNSIGNED_NOTICE in src/nightliescli.h.
UNSIGNED = "Nightlies are not signed: SHA256SUMS comes from the same bucket as the archives and only shows download damage, not tampering."
ID_PATTERN = re.compile(r"nightly-\d{8}-[0-9a-f]{10}")
JOB_PATTERN = re.compile(r"(install|use)-\d{8}T\d{6}-[0-9a-f]{8}")
LOG_DIR = "mcp-nightly"
# The server answers one request at a time, so a query gets no longer than it needs: the listing is one network
# request with 30 s of its own, the installed list is local.
LIST_TIMEOUT = 40.0
INSTALLED_TIMEOUT = 20.0
# The launcher quotes a shell command to stop a prefix. Redaction would break it here, and stop_prefix does the same.
STOP_COMMAND = re.compile(r"DPREFIX='.*? shutdown")
MAX_OUTPUT = 1 << 20


def envelope(text):
    """The last `{"ok": ...}` line the command wrote, or None; progress lines go around it."""
    for line in reversed(text.splitlines()):
        if line.startswith("{"):
            try:
                value = json.loads(line)
            except ValueError:
                continue
            if isinstance(value, dict) and isinstance(value.get("ok"), bool):
                return value
    return None


def tools(server, tool_type, error_type, require_actions, confirm_property, read_only_note, disabled_note,
          run_capped, find_tool, child_env, resolve_prefix):
    config, jobs = server.config, {}

    def command(*args):
        # The launcher's commands take no other data or settings location.
        if config.data_dir != config.home / ".darling-launcher" or config.config_file.parts[-2:] != ("cristim", "darling-launcher.conf"):
            raise error_type("the nightly tools need the default data folder, ~/.darling-launcher, and a settings file named "
                             "cristim/darling-launcher.conf; unset DARLING_LAUNCHER_DATA_DIR and DARLING_LAUNCHER_CONFIG")
        binary = find_tool("darling-launcher")
        if not binary:
            raise error_type("no darling-launcher executable on PATH; the nightly tools run its nightly commands")
        return [binary, "--headless", "nightly", *args, "--json"], child_env({"XDG_CONFIG_HOME": str(config.config_file.parents[1])})

    def query(timeout, *args):
        argv, env = command(*args)
        code, output, _, _ = run_capped(argv, env, timeout, True, MAX_OUTPUT)
        if code is None:
            raise error_type(f"the launcher did not answer within {timeout:g} s; it was stopped")
        result = envelope(output)
        if result is None:
            raise error_type(f"darling-launcher gave no result (exit {code}): {output[:1000]}")
        if not result["ok"]:
            raise error_type(f"{result['error']['code']}: {result['error']['message']}")
        return result["data"]

    def nightly_list(args):
        data = query(LIST_TIMEOUT, "list", "--limit", str(args.get("limit", 10)))
        builds = [{key: value for key, value in build.items() if key != "files"} for build in data["builds"]]
        return {"builds": builds, "unrecognised": data["unrecognised"], "warning": UNSIGNED}, f"{len(builds)} nightly build(s). {UNSIGNED}"

    def nightly_installed(_args):
        found = query(INSTALLED_TIMEOUT, "installed")["nightlies"]
        return {"nightlies": found, "warning": UNSIGNED}, f"{len(found)} nightly(s) installed. {UNSIGNED}"

    def log_folder():
        folder = config.log_dir / LOG_DIR
        if os.path.islink(config.log_dir) or os.path.islink(folder):
            raise error_type(f"refusing symlink at {folder}")
        folder.mkdir(mode=0o700, parents=True, exist_ok=True)
        return folder

    def status(job):
        if not JOB_PATTERN.fullmatch(job):
            raise error_type("job must be the id nightly_install or nightly_use returned")
        proc = jobs.get(job)
        code = proc.poll() if proc else None  # before the read, so that an ended command's result is all there
        try:
            fd = os.open(log_folder() / f"{job}.log", os.O_RDONLY | os.O_NOFOLLOW)
        except FileNotFoundError:
            raise error_type(f"no such job: {job}")
        try:
            text = os.pread(fd, MAX_OUTPUT, max(0, os.fstat(fd).st_size - MAX_OUTPUT)).decode("utf-8", "replace")
        finally:
            os.close(fd)
        result, error = envelope(text), None
        if result:
            state = "succeeded" if result["ok"] else "failed"
            error = result.get("error")
        elif proc is None:
            state = "unknown"
            error = {"code": "not-tracked", "message": "no result is written and the server that started the job has restarted; see nightly_installed"}
        elif code is None:
            state = "running"
        else:
            state = "failed"
            error = {"code": "no-result", "message": f"darling-launcher ended (exit {code}) without a result"}
        if error and "message" in error:
            error = {**error, "message": STOP_COMMAND.sub("call stop_prefix for that prefix", error["message"])}
        value = result.get("data") if result else None
        if value:
            value = {key: item for key, item in value.items() if key != "stop"}
        progress = [line for line in text.splitlines() if not line.startswith("{")][-10:]
        data = {"job": job, "state": state, "result": value, "error": error,
                "progress": progress, "warning": UNSIGNED}
        summary = f"{job}: {state}." + (f" {error['message']}" if error else "") \
            + (" Ask again with nightly_job_status." if state == "running" else "") + f" {UNSIGNED}"
        return data, summary

    def start(action, args, *cli):
        argv, env = command(*cli)
        job = f"{action}-{time.strftime('%Y%m%dT%H%M%S', time.gmtime())}-{secrets.token_hex(4)}"
        fd = os.open(log_folder() / f"{job}.log", os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
        try:
            # Its own session: an install goes on when this server ends.
            jobs[job] = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=fd, stderr=subprocess.STDOUT, env=env, cwd="/",
                                         start_new_session=True, close_fds=True)
        except OSError as error:
            raise error_type(f"could not start darling-launcher: {error.strerror}")
        finally:
            os.close(fd)
        server.track(jobs[job])
        deadline = time.monotonic() + args.get("wait_seconds", 5)
        while jobs[job].poll() is None and time.monotonic() < deadline:
            time.sleep(0.02)
        return status(job)

    def checked_id(args):
        if not ID_PATTERN.fullmatch(args["id"]):
            raise error_type("id must be a nightly id such as nightly-20261221-0123456789; see nightly_list")
        return args["id"]

    def nightly_install(args):
        require_actions(args)
        return start("install", args, "install", checked_id(args))

    def nightly_use(args):
        require_actions(args)
        # It starts Darling.
        mcp_tools.refuse_if_gated(error_type, "use the launcher window or `darling-launcher nightly use`")
        extra = ["--prefix", str(resolve_prefix(config, args["prefix"], must_exist=False))] if "prefix" in args else []
        return start("use", args, "use", checked_id(args), *extra)

    id_property = {"type": "string", "minLength": 1, "maxLength": 64, "description": "Nightly id, nightly-<date>-<sha10>."}
    wait_property = {"type": "integer", "minimum": 0, "maximum": 60, "description": "How long to wait for the result before returning, default 5."}
    job_output = {"job": {"type": "string"}, "state": {"type": "string"}, "progress": {"type": "array"}, "warning": {"type": "string"}}
    ask = " Returns a job id and its state; while the state is 'running', ask for the result with nightly_job_status."
    return [
        tool_type("nightly_list", "List available nightlies",
                  read_only_note + "Lists darlinghq's public binary nightlies, newest first, from the network. " + UNSIGNED,
                  {"limit": {"type": "integer", "minimum": 1, "maximum": 100, "description": "Newest builds to list, default 10."}},
                  [], nightly_list, True, {"builds": {"type": "array"}, "warning": {"type": "string"}}, open_world=True),
        tool_type("nightly_installed", "List installed nightlies",
                  read_only_note + "Lists the installed nightlies with their size and whether each is selected, recorded for a prefix or running.",
                  {}, [], nightly_installed, True, {"nightlies": {"type": "array"}, "warning": {"type": "string"}}),
        tool_type("nightly_install", "Install a nightly",
                  disabled_note + "Downloads and installs one nightly, which takes minutes. Refused below the disk floor." + ask + " " + UNSIGNED,
                  {"id": id_property, "confirm": confirm_property, "wait_seconds": wait_property},
                  ["id", "confirm"], nightly_install, False, job_output, open_world=True),
        tool_type("nightly_use", "Use a nightly",
                  disabled_note + "Initializes a prefix with an installed nightly and saves both as the launcher's choice (the launcher window "
                  "should be closed). Without prefix, the prefix all nightlies share. The prefix's server stays running; stop_prefix stops it." + ask,
                  {"id": id_property, "prefix": {"type": "string", "minLength": 1, "maxLength": 1024,
                                                 "description": "Name, or absolute path of a direct child of the prefix root; it may be new."},
                   "confirm": confirm_property, "wait_seconds": wait_property},
                  ["id", "confirm"], nightly_use, False, job_output),
        tool_type("nightly_job_status", "Nightly job status",
                  read_only_note + "State of a nightly_install or nightly_use job: running, succeeded, failed or unknown, with its last progress lines.",
                  {"job": {"type": "string", "minLength": 1, "maxLength": 64, "description": "The job id."}},
                  ["job"], lambda args: status(args["job"]), True, job_output),
    ]
