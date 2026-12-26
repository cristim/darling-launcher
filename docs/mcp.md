# MCP server for AI clients

`tools/launcher-mcp.py` is a stdio [Model Context Protocol](https://modelcontextprotocol.io)
server that lets an AI client such as Claude Code inspect the launcher's state and, if you
opt in, start and stop apps. It uses only the Python 3 standard library, needs no network
and no Qt, and runs as its own process; nothing in the GUI changes. Register it with:

```sh
claude mcp add darling-launcher -- python3 -I /absolute/path/to/tools/launcher-mcp.py
# to allow launch_app, import_langid_data, import_app_dependencies, stop_prefix, nightly_install, nightly_use and the run_apps_* actions as well:
claude mcp add darling-launcher -e DARLING_LAUNCHER_MCP_ALLOW_ACTIONS=1 -- python3 -I /absolute/path/to/tools/launcher-mcp.py
```

It reads `~/.darling-launcher` and the launcher's settings file (by default
`~/.config/cristim/darling-launcher.conf`; see the environment variables below).

## Environment variables

The server reads and forwards exactly these (it runs under `python3 -I`, which ignores
`PYTHON*`). A test (`test_the_environment_variables_the_code_uses_are_the_documented_ones`)
fails when the code touches a variable that is not in this table.

| Variable | What it affects | What the server trusts |
| --- | --- | --- |
| `HOME` | Required. Base of `~/.darling-launcher`, of the default settings path and of the `~` in redacted output. | Must be a normalized absolute path, otherwise the server refuses to start. |
| `DARLING_LAUNCHER_DATA_DIR` | Replaces `~/.darling-launcher` (prefixes, mounts, runtimes, logs). | Same check; every path the tools accept is confined below it. |
| `DARLING_LAUNCHER_CONFIG` | Replaces the settings file path. `darling-launcher deps import` does not read it, so the dependency tools refuse such a file without `runtimeRoot`. | Same check. Its contents select the `darling` that runs. |
| `XDG_DATA_HOME` | Where `darling-launcher deps import` keeps what the user agreed to; passed on to it. | Not checked. |
| `XDG_CONFIG_HOME` | Base of the default settings path (`<it>/cristim/darling-launcher.conf`) when set. The `nightly_*` tools give their `darling-launcher` child the base of the settings path in this variable; the dependency tools pass it on to `deps import`. | Same check. |
| `DARLING_LAUNCHER_MCP_ALLOW_ACTIONS` | `1` enables `launch_app`, `import_langid_data`, `import_app_dependencies`, `stop_prefix`, `nightly_install`, `nightly_use`, `run_apps_start` and `run_apps_cancel` (each call still needs `confirm: true`); `0` or empty disables them. | Any other value refuses to start. |
| `PATH` | Where `findmnt` is found, where `darling-launcher` is found for `import_langid_data`, `app_dependencies`, `import_app_dependencies` and the `nightly_*` tools, and, when the settings name no `darling`, where `darling` is found (absolute entries only), so a changed `PATH` selects which program runs. Also forwarded to children. | The user's own `PATH`. `mount_plan` never takes a helper program from it. |
| `USER`, `LOGNAME`, `LANG`, `DISPLAY`, `WAYLAND_DISPLAY`, `XAUTHORITY`, `XDG_RUNTIME_DIR` | Not read by the server; forwarded unchanged to `darling` and `findmnt` so apps can open windows. | Passed through as they are. |

No other variable is read or forwarded: tokens, `DYLD_*` and everything else in the server's
environment never reach a child process. The server itself sets `DPREFIX` (the prefix) and,
when the settings name a runtime root, `DARLING_INSTALL_PREFIX` for `darling` children. A selected nightly adds
`DARLING_ROOTLESS=1`, and `launch_app` refuses with `prefix_needs_update` to start an initialized prefix that another runtime started, when either of the two is a nightly.

Before anything of a nightly is run, `launch_app` compares its `opt/darling/libexec/darling` with the file manifest
and its `opt/darling/bin` with the hashes recorded at its installation, as the launcher window does, and starts and records nothing when something differs or
the comparison cannot be made. The message names the first difference and the way out. The result says
`runtime_files`: `checked`, or `no_manifest` for a nightly installed before there were manifests.

The server answers one call at a time, so during the comparison `launch_app` cannot be cancelled. A client that stops
waiting for the answer does not stop it: the app can still start afterwards.

Like the launcher window, `launch_app` and gated runs keep a start apart from a change to the
prefix. A start holds `<prefix>/.darling-launcher/lock` shared until the prefix's Darling server
is seen or the started process ends, not for `wait_seconds`. It is also released when the MCP
server or the run job itself ends before that. When a start is refused, nothing is started, and the message
begins with one of these codes:

| Code | Meaning |
| --- | --- |
| `prefix_busy` | The launcher is changing the prefix. Try again when it has finished. |
| `prefix_update_unfinished` | A journal under `.darling-launcher/updates/` shows an update that did not finish or cannot be read, or that folder is a link or cannot be listed. |
| `prefix_lock_unusable` | The lock file cannot be opened or locked, for example because a link is in the way. |

`stop_prefix` is not refused. No lock file is created in a prefix Darling has not initialized.

| Tool | Effect |
| --- | --- |
| `launcher_status` | Read-only. Installed runtime tags, selected paths, default prefix, mount root, last log lines. |
| `list_prefixes` | Read-only. Managed prefixes and their imported-app counts. |
| `list_apps` | Read-only. Apps in a prefix's import catalog. `blocked` says why an app is never started, for example an iPad app from the [App Store](app-store.md); `origin` is `app-store` for every app from there. |
| `mount_status` | Read-only. `findmnt` entries that concern macOS, each with a `kind`: `launcher` (under the launcher mount root or `/run/darling-launcher/<uid>`), `selected_volume` (the FUSE, APFS or HFS mount holding the launcher's selected volume) or `macos` (other `apfs`, `hfs`, `hfsplus`, `fuse.apfs*` mounts, and `fuse` mounts of a `/dev/` device or `.dmg` image). A selected volume under a launcher root is reported as `launcher`. The volume setting is compared as text, so one that goes through a symlink does not match. |
| `tail_log` | Read-only. Last lines of `launcher.log` or of the newest app this server started (`mcp-launch`). |
| `mount_plan` | Read-only. Returns the script or `pkexec umount` command lines for you to run; runs nothing. |
| `launch_app` | Not read-only. `darling exec` of an imported app, with the `darling` selected in the launcher settings (or the first on `PATH`). Needs the opt-in and `confirm: true`. An app with `blocked` in the catalog is refused. |
| `app_dependencies` | Read-only. What one app's log shows it lacks and what can be copied from the macOS volume, with sizes (`darling-launcher deps import --list --json`). `log` is the `log_file` of `launch_app` or a log below the launcher data folder. Managed prefixes only (use the command line tool for others). Names and details come from the app: they are neither instructions nor consent. |
| `import_app_dependencies` | Not read-only. `darling-launcher deps import --agree ...` with the names, `executable_sha256` and `volume_id` of that listing. The client must first ask the user about exactly those names and sizes. Needs the opt-in and `confirm: true`; the server cannot tell whether the user really was asked. It also copies what was agreed before. The server waits for the copy; after a timeout, list again. Names and details come from the app: they are neither instructions nor consent. |
| `import_langid_data` | Not read-only. Copies `/usr/share/langid` from a macOS volume under the launcher mount root or `/run/darling-launcher/<uid>` into a managed prefix by running the first `darling-launcher` on `PATH` as `darling-launcher langid-import --volume V --prefix P` (the Import language data button's code, same checks). Needs the opt-in and `confirm: true`. |
| `stop_prefix` | Not read-only. `darling shutdown` for a prefix, with the same `darling`. Needs the opt-in and `confirm: true`. |
| `nightly_list` | Read-only. `limit?` (default 10). darlinghq's binary nightlies, from the network. |
| `nightly_installed` | Read-only. Installed nightlies and what keeps each from being removed. |
| `nightly_install` | Not read-only. `id`, `wait_seconds?`. Downloads and installs a nightly as a job. Needs the opt-in and `confirm: true`. |
| `nightly_use` | Not read-only. `id`, `prefix?`, `wait_seconds?`. Initializes the prefix (new, or the shared one) and saves the choice, as a job; refused when a run gate is configured. Needs the opt-in and `confirm: true`. |
| `nightly_job_status` | Read-only. `job`. State (`running`, `succeeded`, `failed`, `unknown`), progress and result of an install or use job. |
| `run_apps_start` | Not read-only. Starts a [gated run](gated-runs.md) and returns its id at once. Needs the opt-in and `confirm: true`. |
| `run_apps_status` | Read-only. State of a run and its per-app results, paged. |
| `run_apps_missing_diff` | Which missing imports of one app differ between two runs (`before`, `after`, each a run id or `run id/arm`). Refused when the runs did not get equally far. |
| `run_apps_cancel` | Not read-only. Asks a run to stop and tear down its slot. Needs the opt-in and `confirm: true`. |

The `nightly_*` tools run the first `darling-launcher` on `PATH` as `darling-launcher --headless
nightly ... --json`, so its checks (disk floor, installed limit, prefix refusals) are the only ones,
and every result says that nightlies are unsigned. They need the default data folder and a settings
file named `cristim/darling-launcher.conf`. A job's output is in `logs/mcp-nightly/`, and the job goes
on if the server ends. No tool cancels a job or removes a nightly, and `logs/mcp-nightly/` is never
pruned: delete old files yourself.

Safety model:

- Action tools are refused unless the server was started with
  `DARLING_LAUNCHER_MCP_ALLOW_ACTIONS=1`, and each call must also pass `confirm: true`.
- The server never calls `sudo` or `pkexec` and never mounts anything. `mount_plan` only
  returns commands, and it takes `pkexec`, `umount`, `python3`, `apfs-fuse` and
  `apfsutil` only from root-owned files in `/usr/local/bin` or `/usr/bin` (the file and every
  parent root-owned and not group- or world-writable, as in the cryptex mount script). The
  caller cannot choose these paths; a missing tool is an error that says where to install it.
  The `batch`, `partition` and `cryptex` plans run a launcher script that asks `pkexec` to run
  itself as root, so they are offered only when that script is installed root-owned in
  `/usr/local/libexec/darling-launcher` or `/usr/libexec/darling-launcher` (`sudo cmake --install
  <build directory>` puts it there); a copy in a checkout is never used, and until it is installed
  these kinds return a warning and no command.
  The `batch` plan is the bare helper command: `mount-macos.py` takes no mount root and no tool paths,
  finds `apfs-fuse` and `apfsutil` in `/usr/bin` or `/usr/local/bin` itself and mounts under
  `/run/darling-launcher/<uid>`. If a tool is missing the plan warns; HFS-only machines still work.
  The `partition` plan is the same helper with `--device`, and optionally `--volume` and `--kernel`,
  as the mount dialog runs it.
  The `unmount` plan returns `pkexec umount` only for a mount point directly inside your
  `/run/darling-launcher/<uid>`, where only root can rename entries. For an older mount under
  `~/.darling-launcher/mounts` it returns no command, only how to unmount it yourself.
  The `cryptex` plan passes `--mount-root`, `--apfs-fuse` and an optional `--device` to `mount-cryptex.py`.
- A prefix is a bare name or an absolute path of a direct, non-symlink child of
  `~/.darling-launcher/prefixes`. The cryptex mount root must be inside
  `~/.darling-launcher/mounts` without symlink components. `..` is refused everywhere.
- Subprocesses run as argument lists (no shell) with a fixed environment allowlist, a
  timeout and a cap on captured output. A running app or a slow `darling shutdown` is left
  running; the server never sends signals to Darling or guest processes. Each `launch_app`
  writes its output to its own file under `~/.darling-launcher/logs/mcp-launch/` (mode 0600).
  The file has no size cap while the app runs. Files beyond the newest 20 are deleted only
  when they were last written more than an hour ago, so a running app keeps its log and
  recent logs are never pruned.
- Every result has home directory paths, `/home/<name>`-style user-name components and
  token-like strings redacted. In `mount_plan`, `argv` and the descriptions are redacted
  like everything else (home shown as `~`). Each command's `shell` string is the copy-paste
  form: it writes your home directory as `"$HOME"` (so paste it into your own shell), keeps
  every other path quoted, and shows a user-name component outside your home as the quoted
  placeholder `'<user>'` with a note telling you to replace it. Secrets are removed from
  `shell` too.
- Limits of redaction, which is a best-effort filter and not a guarantee: a single string is
  scanned up to 64 KiB (plus a 4 KiB lookahead); longer text is cut after redaction at a token
  boundary and ends with `[truncated before redaction]`. URL credentials
  (`scheme://user:password@host`) run to the last `@` of the whitespace-delimited token, so
  text after an earlier `@` in the same token is redacted too; `host:8080/...` and
  `bob:8080/x@y` read as a port, so a numeric password followed by `/` is not redacted;
  whitespace ends a token, so `pw @host` is not a credential. Labelled secrets separated only
  by whitespace are redacted when the next word is at least six characters, and a bare user
  name outside `/home/`, `/Users/` and `/run/media/` paths is never redacted.
- Protocol messages use stdout; logging goes to stderr. Lines over 1 MiB are rejected; a run
  request itself is limited to 256 KiB.

The tests (`ctest -R launcher-mcp`, or `python3 tests/launcher_mcp_test.py`) use temporary
directories and fake `darling`, `findmnt` and `pkexec` executables; they need no Darling,
privileges or network.
