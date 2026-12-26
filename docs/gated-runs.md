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
(`[{name, path}]` or `[{name, source: "cache"}]`, per app and per arm), `session` (`shared`, the default, or `per_app`) and
`display` (`{"mode": "headless" | "none", "size": "1280x720", "screenshots": true}`; headless
needs `sway`, `swaymsg` and `grim`). An app may also name its own `display` and a `screenshot_on` text (see [X11 apps](#x11-apps)
and [Screenshots and windows](#screenshots-and-windows)).

An app may carry `env` and `prepend` of its own, so that apps of one session differ. The variables are those of the
top level and an arm, checked the same way, and the most specific wins: top level, then arm, then app. `null` as a
value in an arm's or an app's `env` leaves out what an outer level set; it cannot remove what the engine sets, such
as `DARLING_CRASH_REPORT`. `DARLING_LAUNCHD_STDERR` belongs to the session and is refused per app. An app's
`prepend` directories come before the arm's, and as for an arm, an app with any `prepend` and no `expect_loaded`
path is `unverified`. An app with a `prepend` of its own also needs one such path to be its own: a loaded file
belongs to the deepest `prepend` entry, the app's or the arm's, that contains it, and an entry in both counts as the
app's. One own path is enough: an app whose own `library` copy loaded passes even if its own `insert` never did,
unless both are expected. The arm's copies need not be seen then: an app that loaded only its own still passes. A
dangling link under an app's framework directory makes only that app `INVALID`. So does an app's own `library`
directory or `insert` file that is gone before its session. Each app gets its environment in a subshell of the guest
script, so none reaches the next app; what an app writes to the prefix, such as user defaults, does stay. The same
holds for host files: in a shared session an earlier app can overwrite a later app's prepended library, so pin it
with `files` or use `session: per_app`. Where an app differs from its arm, its result has `env`, `overrides` and
`policy` like an arm's.

```json
"apps": [{"id": "scaffold", "exe": "/home/me/mnt/probe", "bound_s": 60,
          "env": {"DYLD_SHARED_CACHE_SPLIT_POLICY": "/home/me/work/stage/calculate.txt"},
          "prepend": {"framework": ["/home/me/work/stage/Frameworks"]},
          "expect_loaded": [{"name": "Foo", "path": "/home/me/work/stage/Frameworks/Foo.framework/Versions/A/Foo"}]},
         {"id": "plain", "exe": "/home/me/mnt/probe", "bound_s": 60, "env": {"DYLD_SHARED_CACHE_SPLIT_DIR": null}}]
```

`mode` chooses the container mode, for start, shell and shutdown alike:

| `mode` | Set for `darling` | Use |
| --- | --- | --- |
| `rootless` (default) | `DARLING_ROOTLESS=1` | A user namespace of your own. |
| `nonroot` | `DARLING_NONROOT=1` | No namespaces; the prefix is a plain copy. |
| `default` | neither | A setuid root install, or a script that sets no mode variable. |

A setuid root install runs as root whatever `mode` says. With the current source, a Linux install that is not setuid
root selects no mode under `default` and `darling` exits 1; only an Android build, or an older or changed one, has a
default there. A nightly takes `rootless` only.

The non-root mode copies the whole system image into the prefix. A prefix records no container mode, so for an install
that is not setuid root, `nonroot` and `default` are refused when the prefix was used as an overlay: its
`.darling-fsmode` says `overlayfs` or `fuse-overlayfs`, or it has `.darling-image-mirror` and records no `copy`. Older
builds write neither file: for a prefix they used, the caller must know that it is a copy before asking for either
mode. A copy prefix holds the system files itself, and its `proc` is a link to `/Volumes/SystemRoot/proc`.

The result has the requested `mode`, and each teardown entry has `mode_used` (`root`, `rootless`, `nonroot` or `null` when it
cannot be told), read from the server's `/proc` entry before the shutdown.

`bound_s` only limits an app that is still running: the next one starts, or the session ends, a few seconds after an app
has ended, also when children of it are still running.

An app's stdout and stderr share one log. With `"separate_stderr": true` on the app, stderr goes to
a second file, `stderr`, beside it, so that output which is compared byte for byte is not interleaved
with dyld's messages. `expect` then reads stdout only (`context` too); crash, missing-library and
loaded-image evidence reads both files, and `log_truncated` says that either was cut.

`{"name": "/System/Library/Frameworks/Accelerate.framework/Versions/A/Frameworks/vImage.framework/Versions/A/vImage",
"source": "cache"}` in `expect_loaded` requires that dyld took a library from the shared cache.
`name` is the full install path; nothing else is accepted. The run sets `DARLING_DYLD_POLICY_LOG=1`
and `DYLD_PRINT_LIBRARIES=1` itself (a request may also set the former without such an entry).
The app is `unverified` unless all of these hold: there is a line `cache load source <name>:
policy=cache ...`, none for `<name>` with another policy and no `cache image <name>: ... -> disk`
line; the path is in dyld's list of loaded images and no other image of that file name is; the
output has no `symbol not found`, `library not loaded`, `image not found` or `no suitable image
found` (any case, anywhere in a line); and nothing was cut, neither a log nor a line longer than
4096 characters (`log_clipped`). Because such errors need not name the library, any of them counts
against every cache entry, so a failed optional `dlopen` of something unrelated also gives
`unverified`. A runtime whose dyld knows only `DYLD_PRINT_CACHE_POLICY` prints no policy lines,
so the result there is `unverified` unless the request sets that variable; the run never does.
A run that loaded 4000 or more different images counts as cut, too.

This is necessary evidence only: it shows which source dyld chose and that no load error was
reported, not that a given call was served from the cache, and the exit code, a crash and `expect`
still decide the result. It does not show that a `prepend` override was loaded. The app writes
the same output and can forge every such line, so this guards against mistakes, not against a
hostile app.

`expect` passes when the last line matching `regex` gives `want` (its first group, or the whole match) and the exit
code is `rc`. `require` adds up to 8 patterns that must all hold as well: `{"regex": ...}` needs some line to match,
`{"regex": ..., "count": n}` exactly `n` matching lines, `0` for none. For a probe that must fail in one known way:

```json
"expect": {"regex": "^[1-9][0-9]* (FAILED)$", "want": "FAILED",
           "require": [{"regex": "^FAIL: the known check$", "count": 1}, {"regex": "FAIL:", "count": 1},
                       {"regex": "ERROR", "count": 0}]}
```

Anchor the line that must be there, not the lines that must not: the log is read with control characters such as ESC and
CR removed and the rest of a colour code or progress line kept, so a second failure can read `[31mFAIL: other` or
`50%FAIL: other`, which `^FAIL:` would not count. Like `expect`, `require` reads stdout only with `separate_stderr`.

The app's `reason` names what did not hold: `regex` or a `require` entry. A count cannot be told from output that was cut (a log over 1 MiB, a
line over 2048 characters), so an app that would otherwise pass is then `unverified`. All patterns of one app share
the 5 s limit.

`"sha256"` on an app (64 hex digits) is the hash its `exe` must have. A request whose file differs
is refused. All apps are checked again right before each session starts, since the run may have
waited at the gate: on a difference nothing more is started and the apps not yet run are `INVALID`
with the reason. An app whose file differs after its session is `INVALID` too.

An `exe` inside an app that the catalog of its prefix marks as `blocked` (see [App Store](app-store.md)) is
refused, and so is one whose catalog is there but cannot be read.

`"files": [{"path": ..., "sha256": ...}]` pins up to 16 more files of an app, such as a test binary that `exe` only
starts or a staged library. `path` must be an existing file under `app_roots`, `override_roots`, `install_roots`, the
mounts or the slot's prefix, when the request is made; its hash is not looked at then. It is checked right before each
session and again after it. Unlike `sha256`, which concerns `exe` and refuses the request or stops the run, a
difference here makes only that app `INVALID`, with the path in the reason: before the session it is not started, the
other apps run, and the run ends `invalid`. A file that an app replaces and restores between the two checks is not
noticed.

The install is identified by the path and SHA-256 of its `bin/darling`, and for an installed nightly by the
`version` (its id) and `commit` of its receipt. The run never asks the binary: anything but `status` sets up or
changes `DPREFIX`, or `~/.darling` without one, and older builds do not know `status`.

A nightly's files under `libexec/darling` and `bin` are compared with what was recorded at its installation before each
guest session, and nothing of the nightly is run before the first comparison. `install.runtime_files` is `checked`, or
`no_manifest` for a nightly installed before there were manifests, `changed` after a session was refused, and
`not_checked` when the run ended before any comparison was made. It is absent for an install that is no nightly. When
something differs, or cannot be compared, nothing more is started: the apps not yet run are `INVALID` with the
difference and the way out. A cancel ends the comparison.

`crashed` and `crash` are about the started program, by the process id in Darling's crash report (a report that names
none counts as its own). Crashes of other processes, forked children included, leave the status alone and are in
`child_crashes` (`count`, `first`); `"fail_on_child_crash": true` on an app makes any of them `crashed`, which an `exe`
that only wraps the program under test needs. Darling reports a crash only when the signal kills the process: a
program that handles it and exits is judged by its exit code and output.
A nightly may write no crash reports at all. An app that would be `exited` but has the exit code of a fatal signal (139 is
SIGSEGV, 134 SIGABRT) is then `crashed`, with `crash` `null` and the exit code in `reason`. A wrapper that passes on the
exit code of its crashed child cannot be told apart in that case. With `expect`, the exit code is compared as usual.

Results:

- Run state: `waiting` (with the reason), `running`, `done`, `invalid` (finished,
  but at least one arm or app is `INVALID`), `partial` (some apps were not reached), `failed`,
  `cancelled` (also a cancelled run that died before it started anything) or `lost` (its process
  died).
- App status: `passed` or `unmet` (with `expect`), `exited`, `crashed`, `load_failed` (a symbol
  or library was missing, or another image with the file name of an `expect_loaded` entry's
  `name` or `path` was loaded, so set `name` to the file name of the library being replaced),
  `unverified` (an expected library was not seen loaded or not shown to come from the cache, or an arm with
  `prepend` has no `expect_loaded` path) or `INVALID` (with `invalid_reason`: never ran, or nothing can be concluded).
  `passed` needs the wanted verdict and the wanted exit code; `expectation_met` is `null` for
  any status other than `passed` and `unmet`.
- A failed app that the prefix's catalog marked as from the App Store when the run was requested also has a `note`, with
  the same words as `launch_app` (see [App Store apps](app-store.md)); its status stays what it is.
- Per app: exit code, times, `verdict` and `context`, crash, `child_crashes` and `raises`, missing-symbol
  counts, `loaded`, `display`, windows, `windows_late`, screenshots, `screenshot_on_seen`, leftover processes, log path (and `stderr` path with `separate_stderr`) and SHA-256. Per arm:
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

A run is one batch: its apps run in turn under one hold of the gate, with core dumps off; a shared session pauses
2 s between apps. A
request whose `bound_s` values, summed over all apps and arms, exceed `limits.max_run_s`
(default 5400) is refused; split it into several requests. Setup time and pauses between apps
are not counted. The tool knows nothing about queues: a site that has one points `gate.argv`
at a wrapper that waits for its turn and then runs the gate script itself.

The gate must run the job as its own descendant (not through `systemd-run` or `setsid -f`).
It holds the slot's locks, so when any process of it goes away while the job runs, the job
stops, tears down its own session and ends `failed`.

Limits: 128 apps and 8 arms, and 256 KiB for the whole request (with many settings per app, that is reached
first: 128 apps with 8 `files` each fit with paths of about 94 characters, with 12 each they do not); `bound_s` 10 to 3600; `max_wait_s` at least 1; a session may take the sum of `bound_s` + 5 s plus 300 s,
after which the whole run ends `partial`; an `expect` pattern is at
most 200 characters and is stopped after 5 s. `run_apps_status` returns as many apps as fit
(follow `next_offset`) and shortens long strings and lists; the run directory has everything.
The MCP server is not installed by CMake: register the checkout's `tools/launcher-mcp.py`,
which needs `tools/darling_run/` beside it.

## X11 apps

An app with `"display": "x11"` runs on Darling's X11 backend; `"wayland"` is the default. It needs `display.mode`
`headless`, and also `Xvfb`, `xwininfo`, `xprop` and `import` (ImageMagick): a missing one fails the run before any
guest starts. A private Xvfb of `display.size` is started for a session that has such an app to run, on the first
free display from `:200`, beside sway, so one session may mix both. The app gets `DARLING_APPKIT_BACKEND=x11`,
`DISPLAY` and `XAUTHORITY`, and neither `WAYLAND_DISPLAY` nor `XDG_RUNTIME_DIR`. An `env` that sets
`DARLING_APPKIT_BACKEND` to something else than the app's `display` is refused while the display is headless.

The server accepts only clients that hold its cookie: a fresh one for each server, in a file that only you can read
and that is removed with the server. A job that is killed outright leaves its Xvfb running; its display number is
then skipped.

No window manager runs on that server, so `windows` and `first_window` list the viewable children of the root window
that are larger than 1x1, menus included, with `_NET_WM_NAME`, or without it `WM_NAME`, as `title` and the class of
`WM_CLASS` as `app_id`. One look at the server has 5 s: over that, or when one query fails (an app that grabs the
server does that), the look reports nothing and takes no screenshot; the next one tries again. A look asks at most
256 windows, those not asked before first. X
gives a later app the window ids of an earlier one; the window list is polled between apps for that reason, but an
app that opens a window with a reused id between two polls (0.5 s or less) is missed. A window opened while no app
runs (by a process an earlier app left behind) belongs to no later app; one it opens while another app runs, or so
shortly before the next app that no poll fell between, is counted as that next app's.

```json
{"slot": "/home/me/work/prefixes/lane/slot", "install": "/home/me/darling-installs/current",
 "apps": [{"id": "menus", "exe": "/home/me/mnt/Menus", "bound_s": 60, "display": "x11",
           "screenshot_on": "menu is open"}]}
```

## Screenshots and windows

Each app may get three screenshots: `first` when its first window appears, `late` 5 s before its `bound_s` if it is
still running, and `marker` the first time its log (or its separate stderr) contains the app's `screenshot_on`, a
text of 1 to 200 characters on one line, which needs `display.screenshots`. The log is looked at once per poll, so
the screenshot comes up to 0.5 s after the text, and later still when the app buffers its output.
`windows` and `windows_late` hold at most 64 entries. `failed_looks` counts the looks at the display that failed
while the app ran (normally 0, `null` with `display.mode` `none`): when it is not 0, a missing window or screenshot
may be the display's doing and not the app's.
A screenshot has 5 s; one that failed is tried again at the next poll while the app runs, 3 times in all, so a `null`
screenshot can also mean that all tries failed, or that the app ended before a try succeeded.
`screenshot_on_seen` says whether the text is in the log after the app ended: `true` with a `null` `marker` means it
was said but no screenshot could be taken, or too late for one. At most 64 MiB of each of the two files are read for it;
when the text is not found by then, `screenshot_on_seen` is `null` (not known). `windows_late` lists all windows open when the `late`
screenshot was due, those of earlier apps too; it is `null` when the app had ended by then or the query failed. Each
app's result also names its `display`, `null` with `display.mode` `none`.
