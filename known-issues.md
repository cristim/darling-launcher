# Known issues

## Missing-symbol pipeline (src/pipeline*.cpp, src/handoff*.cpp)

- Isolation is same-user: directory modes keep out honest mistakes and chmod-and-restore is detected through
  ctime, but an agent that ignores its brief can read anything the user can read. Between stages, while the
  launcher checks and copies files, no folder is locked.
- Codex and OpenCode keep session transcripts in the user's home folder; only Claude gets a no-persistence
  flag. Research-stage content can therefore persist outside the run folder.
- The trace stays where the tracer wrote it; the pipeline works on a copy in research/trace.
- The audit chain is unkeyed. Deleting the final record together with its file, or rewriting the whole chain
  consistently, is caught only against a `records=... last_hash=...` line recorded elsewhere (the launcher
  keeps it in memory for the life of a run only).
- impl->spec questions are allowed by the store but not routed by the state machine.
- The implementation stage gets only its own folder; giving it a Darling worktree and build tools is stage 3.
- BackgroundFix (the existing source-fix agent) does not run under the stage supervisor; migrate it.
- The trace allow-list in PipelineWorkspace::importTrace guesses the tracer's JSONL keys until the tracer's
  schema is merged; a key outside it refuses every trace. `regs`/`words` values cannot be told apart from
  stack words: that depends on the tracer following the ruling (no stack capture in v1).
- A process left in a run folder without the agent marker (or one started through systemd or a terminal
  multiplexer) is not killed; the run stops and names it.
- A mode-0 OUTPUT.md on the normal path taints as unreadable, but its rule hits are not reported. Calling
  `openForReport` there is unsafe: a mode-0 stage folder would become 0100 and the "cannot be read" taint
  would disappear.
- An agent that sets the run folders' base folder to mode 0 ends the run as Failed without a compliance
  signal or a TAINT record.
- Any symlink or socket left in a stage folder taints the stage, its `.tmp` included, so an agent CLI that keeps
  one there gets every run of that stage discarded.
- A launcher that stops after unlocking a run but during the output check leaves it at 0700 with nothing locked,
  so the next start records no INTERRUPTED event for it.
- A research folder tree 64 levels deep or more cannot be listed completely, which stops the run at the impl stage.
- Recovery lists the base folder and reaches each run by path, so a link swapped into the base path between the
  checks and the listing would be followed.
- Identical text or cache files that an agent CLI writes into .tmp in both research and a later stage now taint
  the run; to be checked on the first real run.
- The handoff checker accepts two evasions: `asm_weight` splits on `;` and `|` inside brackets, so three lines
  like `ldr x0, [x1|x2]` pass; and R6 matches only the collapsed path, so `/Volumes/./System/foo` passes.
  Fixing either changes the oracle, so it needs the C++ mirror, a new review and a new pin.

## Run engine (tools/darling_run)

- A job killed with SIGKILL (or by the OOM killer) cannot tear down: its darling processes and
  `darlingserver` stay on the slot. The supervisor keeps the finished arms, reports the run as
  partial or failed and does not tear down outside the gate, and the next run refuses that dprefix until `darling shutdown` has been
  run for it.
- An app's time bound is counted with bash's SECONDS, which follows the clock of the computer: setting the clock
  while an app runs makes its bound shorter or longer. The limit of the whole session is not affected.
- An `expect` time limit uses SIGALRM, so `verdict.evaluate` works only in a main thread.
- A server another run starts between teardown's check and `darling shutdown` acting on the prefix
  would be shut down. The gap is under 0.1 s and needs a lost gate or a user outside the gate. Next
  step, to be tried on a real guest first: stop our own server by pidfd instead of `darling shutdown`.
- The same applies to a server that appears between the job's last check and `darling shell` looking
  at the prefix: the shell would join it.

## Writing into a running prefix

- Imports and starts by the window, the MCP server and the run engine exclude each other through the lock
  `<prefix>/.darling-launcher/lock` (src/prefixgate.h). A `darling` command typed in a terminal does not know that
  lock: the launcher checks that the prefix is stopped before each imported file, but a guest started that way can
  still come in between. The first start of a prefix that is not initialized yet takes no lock either, because
  Darling refuses to initialize a folder that holds a file.
- Not checked at all: saving the app catalog (`.darling-launcher/catalog.json`; refusing it could lose the record
  of files already copied) and the `deploy.sh` helper handed to a source-fix agent.
- Repair prefix asks before stopping apps the window launched, but does not warn about guests started elsewhere.
- A launcher that is a wrapper script, with no runtime root set, gives no way to find the runtime: app imports are refused
  until a runtime root is set.

## Prefix update plan (src/prefixplan.cpp)

- Copy mode chosen earlier only through the environment (`DARLING_NOOVERLAYFS`) leaves no trace in the prefix, so
  such a prefix cannot be refused.
- The record of a prefix that never ran a setuid Darling is kept by path and knows only the launcher's starts: a
  setuid `darling` typed in a terminal, or another folder moved to that path, goes unnoticed.
- Once another runtime was recorded for a path, a prefix made again there stays held back.
- The window knows the records in a data folder of the Python tools only when it has their
  `DARLING_LAUNCHER_DATA_DIR` in its own environment.
- What a start writes over shipped files is listed as kept and never blocking: everything below `private/var/run`,
  `certsIndex.data`, `certsTable.data`, `SystemVersion.plist` and `SystemVersionCompat.plist` (also removed) when they
  differ from the old nightly's, and a `cert.pem` that begins with the certificate import's marker line. An edit by
  hand to any of them but `cert.pem` is therefore not told apart, and with the guest's `ImportHostCertificates`
  preference off a changed certificate file stays and hides the new nightly's.
- A plan has only run on test fixtures and, in CI, on a new prefix after three starts with no app. No real update has
  been applied.
- Removing an app drops its catalog record and with it the list of libraries imported for it, so a plan no longer
  knows those as imports. Where the new nightly has a link or file, such a folder that the old nightly did not ship
  then blocks the update.

## Installed nightlies (src/nightlyruntime.cpp, src/manifest.cpp)

- Before a start the launcher compares a nightly's `opt/darling/libexec/darling` with its manifest, and the files in
  `opt/darling/bin` with the hashes in its receipt. `lib/binfmt.d` and `share/` are not compared. The receipt lies
  beside what it describes, so this finds damage and mistakes, not an attacker.
- The run engine compares the files before each guest session, not between the apps of a shared one, so a change made
  by an app is not seen until the next session.
- A cancel is noticed while the files are compared, not while the manifest itself is read.
- A nightly installed before the manifest or the program hashes existed lacks them, so changes to those files are not
  noticed.
- The mode of that top folder itself is not recorded, so a change to it is not noticed.
- Quitting during the `darling status` call before a start can take over 10 seconds: that call is not cancelled.

## Agent folders and clones (src/troubleshooting.cpp, src/window.cpp)

- A clone that a background agent worked with earlier (`~/.darling-launcher/sources/vibedarling`) may hold git
  settings it planted, which run at the launcher's `git pull`. Move that folder aside and let the launcher clone
  it again.
- The clean-room pipeline (`src/pipeline.cpp`) still starts agents, after your consent and without a shell, and it
  is no sandbox: Codex runs in its own sandbox, Claude and OpenCode are limited only by their CLI's permissions.
  Claude may write in the stage folder, but your own Claude allow rules still apply, and it can read other files.
- An agent started in a terminal is not sandboxed either: it has your rights, so the same applies to what you
  let it run.
- Agent work could set `.darling-launcher/build-provenance.json` in the imported prefix, which names the Darling
  launcher that is run.

## Agent harvest (src/agentharvest.cpp)

- Agent patches are not scanned for secrets: the user's review of the diff is the only guard.

## Sandboxed agent runs (src/agentrun.cpp, tools/agent-proxy.py)

- An agent can upload anything it can read to the hosts listed for it. `www.googleapis.com` (agy) serves many
  Google APIs, Drive among them, and the agy binary names its `drive/v3`, `oauth2/v2/userinfo` and `tokeninfo`
  paths. Google's networking page lists the host as required; whether agy works without it is untested.
- The proxy checks the TLS server name, not what is sent inside TLS (an HTTP Host header naming another site
  on the same server, or an encrypted ClientHello).
- Nothing is written back to the user's files. claude and codex get no refresh token, so a run is refused when
  the login ends within the run limit (the caller's; 30 minutes by default, 4 hours at most) and 5 minutes; a
  CLI may not renew a login that has not ended yet, so the user may have to sign in again. codex with only an API key is refused (no expiry to read).
- Untested with the real CLIs, although background fixes now use this: whether claude and codex accept a
  credential without a refresh token (codex may also try to refresh an old `last_refresh`).
- agy gets its refresh token, which the agent can read and send; if Google rotated it during a run, the user's
  copy would be stale.
- A SIGKILLed proxy leaves its credential copy until the next run sweeps it (or a reboot, on XDG_RUNTIME_DIR).
- The host lists come from vendor documentation and have not been tried with the real agents.
- The memory limit needs a systemd user manager with the memory controller. Without one the run starts with
  no limit, and the status of the fix says so.

## Sandboxed fixes (src/backgroundfix.cpp, src/fixrun.cpp)

- Only a fix for a missing symbol can be verified, and only with the source and build tree of the installed nightly
  in place (src/componenttree.h). Nothing in this repository makes that tree yet. Every other patch is saved and
  shown, and no PR is offered.
- The whole way from a crash to a draft PR has been tested with stand-ins only, not with a real agent and app.
- The repository proposed for a missing library is a short table with `darlinghq/darling` as the default; the
  user has to check it. Submodules of that repository are not cloned.
- The agent may run commands in its sandbox, where its own copy of the login is readable; it can reach only the
  hosts of its model service.
- Clean clones, fix workspaces and saved patches under `~/.darling-launcher` are never removed.
- The terminal agent still gets the shared `sources/vibedarling` clone and the prefix scripts, unsandboxed.

## App Store (src/appstoredialog.cpp, src/storesession.cpp, src/ipatool.cpp)

- Tested with a fake ipatool and synthetic apps. For real, only the search and the account check without an account
  have been tried, not the sign-in, a purchase, a download or the desktop keyring.
- ipatool keeps session cookies in `~/.ipatool/cookies`, and its sign-out leaves them there.
- iPhone and iPad apps are never started, and no Mac app from the App Store has been started yet; see docs/app-store.md.
- A Mac search finds the Mac version of an app for iPad and Mac by a device name in Apple's public reply. Apple does not
  document that sign; a wrong guess ends in an error after the app was added to the account.
- Whether a Mac package is encrypted, or made for another system than the Mac, is read from its main executable only,
  not from its helper programs or frameworks.
- ipatool's errors are free text. The launcher recognizes a few; any other shows ipatool's own message and still
  offers to sign in.
- When the size of an app is unknown, free space is checked while it downloads; only the 6 GB
  reserve is checked before.
- The download and unpack folders of a crashed launcher are removed at a later start, only once they are 24 hours old, and only beside
  the prefixes the launcher knows. Until then they may hold a package with the account's e-mail address.
- Whether the question about stopping a running prefix shows in front of the App Store window depends on the window
  manager and has not been seen on a real desktop.
