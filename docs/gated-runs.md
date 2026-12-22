# Running apps through a gate

A run starts a list of apps on an existing Darling slot, one or more times (arms, for
before/after comparisons), and records what happened. It is started by `run_apps_start` or
`tools/darling-run.py`, lives in `<data dir>/runs/<id>/`, and outlives the client that
started it. Every guest start goes through your own gate command. Nothing can be started
until one is configured, and once it is, `launch_app` and `stop_prefix` refuse.

This is a safety gate against accidents (two jobs on one machine or slot, a full disk). It
is not a security boundary: anyone with a shell, or an app the run starts, can go around it,
and the launcher GUI does not use it.

`~/.config/cristim/darling-launcher-run.json` (or under `XDG_CONFIG_HOME`), owned by you and
writable only by you, as must be its directory:

```json
{
  "gate": {"argv": ["/home/me/bin/guest-run.sh", "-p", "{slot}", "-w", "{wait}", "--"]},
  "slot_roots": ["/home/me/work/prefixes"],
  "install_roots": ["/home/me/darling-installs"],
  "app_roots": ["/home/me/mnt"],
  "override_roots": ["/home/me/work/stage"],
  "disk_floor_mb": 6000,
  "limits": {"max_run_s": 5400},
  "btrfs_metadata_max_pct": 88
}
```

`{slot}` and `{wait}` are replaced only as whole arguments. The job's command line is appended
to `gate.argv`, so for `guest-run.sh` it must end with `--`. `gate.status_argv` (optional) is
asked why a run is waiting when the gate prints no `gate-wait: ...` line on stderr
(`guest-run.sh` prints one itself); with neither, the reason is a memory reading. Without a
`gate` the settings still load, but starting a run is refused. `extra_env_names` adds environment
variables a request may set. Without the two root lists for slots and installs, only
`<data dir>/prefixes` and `<data dir>/runtimes` are accepted. The job and the gate get a fixed
environment (`PATH`, `HOME`, `USER`, `LOGNAME`, `LANG`, `XDG_RUNTIME_DIR`, `XDG_CONFIG_HOME`,
`DARLING_LAUNCHER_DATA_DIR`), so `GUEST_*` settings from your shell are not passed on; set
them in a wrapper script if the gate needs them.

A request (paths are host paths):

```json
{
  "slot": "/home/me/work/prefixes/lane/slot",
  "install": "/home/me/darling-installs/current",
  "max_wait_s": 3600,
  "collect_missing": true,
  "apps": [{"id": "probe", "exe": "/home/me/mnt/probe", "bound_s": 60,
            "expect": {"regex": "RESULT (\\w+)", "want": "PASS"}}],
  "arms": [
    {"name": "before", "expect": {"probe": {"regex": "RESULT (\\w+)", "want": "FAIL"}}},
    {"name": "after", "prepend": {"framework": ["/home/me/work/stage/Frameworks"]},
     "expect_loaded": {"probe": [{"name": "Foo",
                                  "path": "/home/me/work/stage/Frameworks/Foo.framework/Versions/A/Foo"}]}}
  ]
}
```

```sh
DARLING_LAUNCHER_MCP_ALLOW_ACTIONS=1 python3 -I tools/darling-run.py start request.json --confirm --wait
python3 -I tools/darling-run.py status <id> --json    # also: cancel <id>, list
python3 -I tools/darling-run.py missing-diff <before> <after> <app>
```

Also accepted: `env` (top level and per arm: the split-cache directory and policy, the
`DYLD_FALLBACK_*` paths and a few `DARLING_*` switches; `DYLD_FRAMEWORK_PATH`,
`DYLD_LIBRARY_PATH` and inserted libraries only through `prepend`; the fallback paths may also
name guest directories such as `/System/Library/Frameworks`), `expect.rc` (the exit code that
counts, default 0), `expect_loaded`
(`[{name, path}]`, per app and per arm), `session` (`shared`, the default, or `per_app`) and
`display` (`{"mode": "headless" | "none", "size": "1280x720", "screenshots": true}`; headless
needs `sway`, `swaymsg` and `grim`).

An app's stdout and stderr share one log. With `"separate_stderr": true` on the app, stderr goes to
a second file, `stderr`, beside it, so that output which is compared byte for byte is not interleaved
with dyld's messages. `expect` then reads stdout only (`context` too); crash, missing-library and
loaded-image evidence reads both files, and `log_truncated` says that either was cut.

Results:

- Run state: `waiting` (with the reason), `running`, `done`, `invalid` (finished,
  but at least one arm or app is `INVALID`), `partial` (some apps were not reached), `failed`,
  `cancelled` (also a cancelled run that died before it started anything) or `lost` (its process
  died).
- App status: `passed` or `unmet` (with `expect`), `exited`, `crashed`, `load_failed` (a symbol
  or library was missing, or another image with the file name of an `expect_loaded` entry's
  `name` or `path` was loaded, so set `name` to the file name of the library being replaced),
  `unverified` (an expected library was not seen loaded, or an arm with `prepend` has no
  `expect_loaded`) or `INVALID` (with `invalid_reason`: never ran, or nothing can be concluded).
  `passed` needs the wanted verdict and the wanted exit code; `expectation_met` is `null` for
  any status other than `passed` and `unmet`.
- Per app: exit code, times, `verdict` and `context`, crash and `raises`, missing-symbol
  counts, `loaded`, windows, screenshots, leftover processes, log path (and `stderr` path with `separate_stderr`) and SHA-256. Per arm:
  effective environment in host and guest form, override and policy hashes. Teardown signals
  only processes this run started (the job is a child subreaper, so they stay below it when
  orphaned); a `DPREFIX` or working directory in the slot proves nothing, and such processes are
  listed as `unclear`. `darling shutdown` is requested only when every `darlingserver` on the slot
  is this run's. If another one is there, only this run's processes are stopped and
  `shutdown_skipped` says why. A run is refused while a
  `darlingserver` uses the slot or a prefix inside it.

A run also refuses a slot that is being changed or has an unfinished update, with the codes and
the start lock of `launch_app` (see [MCP server](mcp.md)).

`missing-diff` lists the missing imports of one app (importer, symbol, expected provider, strong or
weak) that are in only one of two runs with `collect_missing`. `<before>` and `<after>` are run ids, or
`<id>/<arm>` to compare arms. A run in which nothing was missing writes no
list, and neither does an install that cannot collect; `warning` then names that run. A run that
stops earlier also reports fewer imports, so the comparison is
refused unless the program is the same and both runs had the same status, exit code, time-out, signal and
either both or neither a window. That is a coarse check: two runs that pass it may still have gone different ways.

The install's `darling shutdown` must be scoped to one container; older ones may stop every
`darlingserver` of your user and are refused, both at submission and again before a start. It is
recognised by a message of one of the two VibeDarling implementations (28d50dc08, c93bbd47b).

A run is one batch: its apps run in turn under one hold of the gate, with core dumps off. A
request whose `bound_s` values, summed over all apps and arms, exceed `limits.max_run_s`
(default 5400) is refused; split it into several requests. Setup time and pauses between apps
are not counted. The tool knows nothing about queues: a site that has one points `gate.argv`
at a wrapper that waits for its turn and then runs the gate script itself.

The gate must run the job as its own descendant (not through `systemd-run` or `setsid -f`).
It holds the slot's locks, so when any process of it goes away while the job runs, the job
stops, tears down its own session and ends `failed`.

Limits: 64 apps and 8 arms; `bound_s` 10 to 3600; `max_wait_s` at least 1; a session may take the sum of
`bound_s` + 5 s plus 300 s, after which the whole run ends `partial`; an `expect` pattern is at
most 200 characters and is stopped after 5 s. `run_apps_status` returns as many apps as fit
(follow `next_offset`) and shortens long strings and lists; the run directory has everything.
The MCP server is not installed by CMake: register the checkout's `tools/launcher-mcp.py`,
which needs `tools/darling_run/` beside it.
