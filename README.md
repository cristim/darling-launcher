# Darling Launcher

A Linux host Qt launcher for user-owned Darling prefixes. It never runs inside a prefix. The mounted macOS source volume, prefix, and Darling executable are selected in the GUI and remembered locally. No Apple app, library, symbol dump, or prefix data belongs in this repository.

Licensed under the GNU General Public License, version 3 or any later version (`GPL-3.0-or-later`). See [LICENSE](LICENSE). The license applies to this launcher's source; imported Apple payloads remain private user data with their existing licenses.

## Build and run

Requires CMake, a C++17 compiler, Qt 6 Core/Widgets/Concurrent/Network/Test, Qt image format plugins (ICNS), and `libplist-2.0`.

The executable also accepts `--help` and `--headless` without loading a
Qt display plugin or creating launcher settings or logs. With no command it opens
the GUI when an advertised XCB or Wayland display accepts a connection; otherwise
it prints safe help. A display can disappear between that check and GUI startup.
`DARLING_LAUNCHER_HEADLESS=1` forces CLI mode on a desktop, while `0` keeps automatic
selection. Other values are rejected. `--mount-all` remains a GUI option and never
mounts anything implicitly in headless mode. Arguments other than the commands below
and `--help` go to the GUI, including Qt options such as `-style`. A platform named
with `-platform` or `QT_QPA_PLATFORM` other than XCB or Wayland (for example
`offscreen`) is used as given, without the display check.

Help is text. For `apps list` and top-level CLI dispatch, unsupported commands,
invalid options, lossy `argv`, and invalid `DARLING_LAUNCHER_HEADLESS` values return
JSON on stdout with exit code 2, operational source-enumeration failures return JSON
on stdout with exit code 3. When the command itself succeeded, output that cannot
be written exits 4. Signals keep their default behavior: SIGINT, SIGTERM and a closed
pipe (SIGPIPE) terminate the launcher.
Display-probe reasons also go to stderr. The `nightly`, `libs`, `langid-import`, `frameworks-import`, `system-resources-import`,
`dyld-cache`, `deps` and `prefix` subcommands (also callable
after a leading `--headless`) use their own documented command outputs and exit codes;
pass `--help` after the subcommand name for details.
The read-only app listing requires an explicitly named macOS-layout source directory:

```sh
darling-launcher apps list --volume /path/to/mounted-macos-volume
```

Use `--headless` or `DARLING_LAUNCHER_HEADLESS=1` to force this command through the
CLI even when a desktop is available. It only lists discovered `.app` bundle paths;
it does not mount the source or import, launch, or modify bundles.

```sh
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
./build/darling-launcher
```

The core tests use synthetic app bundles, libraries, and Brewfiles. Mount tests cover partition discovery, fixed read-only arguments, and fake pkexec success/cancellation/denial. Prefix-builder tests cover default-branch-only inputs, lock preservation and integration failure. The offscreen GUI tests decode a synthetic ICNS icon, exercise keyboard and mouse selection in list/grid views, drag an app into the import area before a fake Darling diagnosis/import/retry sequence, and verify that a built prefix selects its own runtime image.

Choose a mounted macOS volume and a separate prefix. **Detect mounted macOS volumes** lists current mounts with a macOS directory layout. **Create prefix** opens the isolated VibeDarling build workflow described below. **Initialize selected prefix** initializes a directory with the already configured Darling runtime. **Scan volume** automatically lists `.app` bundles in subdirectories of `Applications` and `System/Applications`; select any set to copy into the prefix. Imports reject source escapes, unsafe symlinks, and existing targets. Bundle metadata is read with libplist; executable bytes are copied privately and never inspected.

**Import language data** copies `/usr/share/langid` (for example `langid.inv` and `langid_base.inv`) from the selected mounted macOS volume to the same path in the selected prefix. Frameworks served from the dyld shared cache, such as Calculator's text stack, assert that these files exist. The data is Apple's and comes only from your own Mac at run time; it is never committed or bundled. The source is read-only, symlinks that leave the directory are rejected, an identical existing copy is reported as already present, a different existing copy is left unchanged, and a source without the directory (older or newer macOS) reports that nothing was copied. The same import runs headless as `darling-launcher langid-import --volume DIR --prefix DIR`.

**Import framework resources** copies the on-disk resource parts of the system framework bundles whose code lives in the dyld shared cache. A cached framework that looks up its own bundle (for example CoreEmoji, whose "framework bundle could not be found" assertion can stop Stocks) fails because the bundle folder does not exist; the cache holds only code. For every `System/Library/Frameworks/*.framework` and `System/Library/PrivateFrameworks/*.framework` on the selected volume (and framework bundles nested in `Versions/<v>/Frameworks`) it copies `Info.plist`, `version.plist` and the `Resources/` tree to the same path in the prefix, keeping the `Versions/Current` layout and symlinks. The data is Apple's and comes only from your own Mac at run time.

- **No code is copied.** The framework binary, any file that starts with a Mach-O or fat magic (checked by bytes, not names), `#!` scripts, compiled Metal libraries (`MTLB`) and compiled AppleScript (`FasdUAS`) by magic, `*.dylib`, `*.so`, `*.a`, `*.o`, `*.metallib`, `*.scpt` by name, and the directories `XPCServices`, `PlugIns`, `Helpers`, `MacOS`, `*.app`, `*.xpc`, `*.appex`, `*.kext` and nested `*.framework` inside `Resources` are skipped, and the counts are shown and logged. Symlinks that are absolute, dangling or leave their framework are refused and listed; a link to code is dropped.
- **Nothing the prefix already has is replaced.** A framework Darling ships keeps its binary and its files; only missing resource files are added. An existing file that differs is listed as a conflict and left unchanged, an identical one is reported as present.
- **Size first, then confirm.** The button measures the volume without writing, then asks with the total (decimal units), the counts and the free space of the prefix. The total is an estimate of what the files take on disk (4 KiB blocks per file, directory and symlink); the import refuses when it plus a 512 MiB reserve does not fit, or when the free space cannot be read. Code is checked again at the moment each file is copied. Files are cloned (reflink) when the source and the prefix are on one filesystem that supports it, then copied in the kernel, then with read and write; hardlinks are not used because they would alias files on your Mac volume.
- **Resumable.** Each file is written under a `.dlpart-<hash>` name, flushed and renamed into place without replacing, so an interrupted run leaves no half file under a real name and running it again continues.

**Imports need a stopped prefix.** Every import (apps, libraries, language data, framework and system resources) holds the prefix lock and refuses a prefix that may be running. The window lists what runs in it where it can, says that stopping ends everything there, and asks; the command line and MCP refuse and name the reason.

**A prefix being changed is not started.** A start holds the prefix lock until the prefix's server is up or the started command ends, so an import tried meanwhile says that an app is being started in this prefix. In the other direction, the window, prefix initialization, Verify and Repair start nothing while the lock is held for a change, or while `.darling-launcher/updates/*/journal.json` in the prefix names an update that is not finished or cannot be read, or `updates` is a link. The message starts with "Nothing was started" and names the lock or the journal file. For a lock held by a change, wait for it to finish; for a lock that cannot be used, the message gives the system's reason. An unfinished journal means the prefix's system files may be half old and half new; this version cannot finish or undo an update. Stopping the prefix still works. The MCP server does not check this yet, and nothing stops a `darling` you run yourself from a terminal or a script.

**The runtime is never shadowed.** A copy in the prefix hides the runtime's own file, so imports skip per file what the runtime has, an app or language-data import the runtime ships is refused, and a library import refuses pinned libraries and any framework the runtime ships (as a whole, even for a binary it lacks). The runtime is `--runtime-root DIR`, else `DARLING_INSTALL_PREFIX`, else the launcher settings; when none is a Darling runtime nothing is imported, and the command line prints which one it used. A file the prefix already holds although the runtime ships it is reported and left unchanged. If an earlier import put it there, it hides the runtime's file until you move it away; in a prefix made by copying the runtime it is Darling's own, so keep it.

Headless: `darling-launcher frameworks-import --volume DIR --prefix DIR --dry-run` prints the plan and the size estimate and copies nothing; add `--yes` instead of `--dry-run` to copy. Without either, the plan is printed, nothing is copied and the exit code is 2. `--only NAME[,NAME...]` limits the import to the named framework bundles (base names such as `CoreEmoji`, matched in `Frameworks` and `PrivateFrameworks`; frameworks nested in a named one come along); every other rule is unchanged, and a name that matches no bundle is listed and fails the run with exit 1. The GUI button always imports every framework.

**Import system resources** copies single macOS system resource paths that are data into the same path in the prefix. The paths are the table in `src/systemresources.cpp` (name, source below the macOS root, destination below the prefix root, required); adding a resource is one line. The built-in entries are `System/Library/CoreServices/SystemAppearance.bundle`, a resource folder with a compiled asset catalog (`Contents/Resources/SystemAppearance.car`), and `CoreGlyphs` and `CoreGlyphsPrivate`. On macOS `/System/Library/CoreServices/CoreGlyphs*.bundle` are symlinks into the SFSymbols framework, so these two entries use the real path `System/Library/PrivateFrameworks/SFSymbols.framework/Versions/A/Resources/<name>.bundle` as source and destination, and create the framework's `Versions/Current -> A` and `Resources -> Versions/Current/Resources` links next to them. An entry may declare such links: they must be relative, their target must stay inside the folder that holds the link, they are created once per plan, and a different existing link or file is a conflict that is never replaced. The bytes come only from your own Mac at run time and are copied unchanged: file content, directories and symlinks, never parsed or modified.

- It uses the framework import's planner and copy: size first and confirm, free-space check, reflink, and files written under a `.dlpart-<hash>` name and renamed into place. A run cut short is not resumed mid-file: running it again deletes the partial file and copies that file again from the start.
- Modes: a file gets the source mode masked with `0644` (so execute, setuid, setgid, sticky and group or other write bits are never copied: a resource is data, and an executable text file would still run; a result of 0 falls back to `0644`), directories get `0755`.
- Nothing the prefix has is replaced. A different existing file is a conflict and is left alone. For a required entry that is a failure: the CLI prints `Conflict: <path> exists and differs; not replaced` and exits 1, and the GUI shows the same text as an error (the exit is 1 even when other files were copied: the CLI prints `Imported ...` first, then the Conflict lines); "already present" is only said when every item is identical. For an optional entry it is a warning.
- These make the plan fail whether or not the entry is required, with the path named: a source or destination that is not a plain relative path, a symlink in the source path or in the prefix path, a destination parent that is a regular file, an unreadable source directory, a missing required source, and nesting that is too deep. Inside a resource these items are refused: an absolute symlink (even into the resource), a dangling one or one that leaves the resource, a special file such as a FIFO, and executable code (Mach-O, `#!`, compiled GPU code or AppleScript, by magic). A refusal fails a required entry; for an optional entry the item is listed and skipped, and a missing optional source is listed and skipped too.
- Free space: the copy refuses unless the prefix filesystem has the size of the import plus a 512 MiB reserve free. The tests copy fixtures into a temporary directory, so run them with `TMPDIR` on a filesystem that has more than 512 MiB free.

Headless: `darling-launcher system-resources-import --volume DIR --prefix DIR --dry-run` prints the plan and copies nothing; `--yes` copies; without either nothing is copied and the exit code is 2. `--only NAME[,NAME...]` limits it to table names such as `SystemAppearance` (an unknown name lists the valid ones); exit 1 on a refusal, a required conflict or a failure.

**More paths without recompiling.** Besides the table, the import takes extra macOS paths from three places, all with the same rules as the table (absolute path below `/System`, `/Library`, `/usr` or `/private`, at least three components, no `.` or `..` parts, symlinks followed only inside the source tree, executable code refused, imported from and to the same relative path, required):

- `--path /ABS/MACOS/PATH` (repeatable) for a one-off import, and `--link /ABS/PATH=TARGET` (repeatable, attached to the first `--path`) for a symlink next to it, for example `--link /System/Library/X.framework/Versions/Current=A`.
- The list file `<config dir>/darling-launcher/system-resources.txt` (normally `~/.config/darling-launcher/`; `--list-file FILE` uses another file): one macOS path per line, `#` starts a comment, blank lines are ignored, and a bad line fails the run with its line number. A missing file is an empty list.
- In the GUI, the **Import system resources** button opens a checklist of the table and the list file; **Add path...** validates a path and appends it to the list file.

`--list` prints what would be imported (name, path, required, links) and copies nothing; it needs no `--volume` or `--prefix`. `--only` takes the table names (`SystemAppearance`, `CoreGlyphs`, `CoreGlyphsPrivate`) or the full path of a listed or `--path` entry.

Example, importing the two glyph bundles and the appearance bundle (the three table entries, which is the default):

```
darling-launcher system-resources-import --volume /path/to/macos --prefix /path/to/prefix --dry-run
darling-launcher system-resources-import --volume /path/to/macos --prefix /path/to/prefix --yes
darling-launcher system-resources-import --volume /path/to/macos --prefix /path/to/prefix --yes --only CoreGlyphs,CoreGlyphsPrivate
```

**Planning a prefix update (dry run).** `darling-launcher prefix plan DIR --to nightly-... [--json]` says what moving the prefix to another installed nightly would move away (old copies of Darling's own files), keep, or be blocked by. It changes nothing and applying it is not built yet. `--from` names the nightly that last started the prefix, when that is not recorded. It refuses rather than guess: a running prefix, the same nightly as before and after, a nightly without a file manifest or with changed files, copy mode or fuse-overlayfs, files it cannot read. Exit codes: 0 planned, also when entries block; 2 usage; 3 refused; 4 output not written. Copy mode chosen earlier only through the environment (`DARLING_NOOVERLAYFS`) leaves no trace in the prefix, so such a prefix cannot be refused. A setuid Darling can hide directories with a marker only root can read, so an old copy below a directory is held back as blocking, unless the launcher recorded that the folder was absent or empty when a nightly, which runs rootless, first started it, and only nightlies have started it since.

**Checking a launch log.** `darling-launcher deps check --prefix DIR --app Applications/X.app --log FILE --json` reads what one run of one app printed and reports what was missing; it writes nothing and imports nothing. It reads three messages: `Library not loaded`, `<Name> framework bundle could not be found`, and the assertion about the language data in `/usr/share/langid`. The `Resource lookup` and `Couldn't locate catalog` lines described below are not read yet, so an empty report does not mean nothing is missing. `--runtime-root` is resolved as for the imports, and without `--volume` the one mounted macOS volume is used.

```
{"format":"darling-app-needs","version":1,"volume":{"available":true},
 "items":[{"kind":"library","name":"...","guest_path":"/...","status":"available","evidence":"<the log line>","detail":"..."}],
 "recognised":true,"unchecked_relative":0,"truncated":{"log":false,"items":false}}
```

`kind` is `library`, `framework-resources` or `data`. `status` is `available` (on the volume), `present` (already in the prefix), `runtime` (Darling's own in any letter case, never imported), `wrong_arch`, `load_failed` (dyld gave another reason, or none), `cache_only` (the volume's dyld cache list names it), `not_on_volume`, `volume_unavailable` `unmapped` (no name, or not one the launcher looks for), `conflict` (something else is in the way, named in `detail`) or `check_failed` (this item could not be checked). `recognised` is false when the log held nothing this check knows: exit 0 then says nothing about whether the app works. `unchecked_relative` is always 0 until the static check exists. At most 8 MiB from the end of the log and 64 items are read; `truncated` says when that cut something off. Exit codes: 0 every item is `present` and nothing was cut off, 3 otherwise, 2 usage, 1 the check failed, with `{"format":...,"version":1,"error":{"code","message"}}` and code `bad-prefix`, `missing-binary` (the app has no executable), `no-runtime`, `unreadable-log` or `check-failed`. The log is the app's own output and is not trusted: its text is shown without control characters, and no line in it can name a file outside the volume or offer something the runtime provides.

**Importing what an app needs.** `darling-launcher deps import --prefix DIR --app Applications/X.app --log FILE` lists what that run lacked and can be copied from your macOS volume, with its size, and copies nothing. It prints the command to agree: `--executable SHA256` and one `--agree KIND:NAME` per item, for example `--agree data:langid`. The agreement covers those names for that executable only; a new name or a changed executable asks again. It is stored under the user data folder (`darling-launcher/needs/`), not in the prefix. That is no security boundary: a guest can reach your home folder through `/Volumes/SystemRoot`. A library brings the resources of its framework with it. Without `--volume`, `import` uses the volume of the last agreement, else the one mounted. What Darling ships is never copied over, existing files are left unchanged, and a running prefix is refused. What cannot be copied yet (volume gone, disk full, running prefix) stays pending: run the command again without `--log`, `--agree` and `--executable`. One app gets at most 1 GiB and 16 frameworks unless you pass `--over-limit`. The imported files are Apple's and stay in your private prefix. AI clients have the same through the MCP tools `app_dependencies` (lists, copies nothing) and `import_app_dependencies` (opt-in; the client has to ask you about every name and size first).

**Finding what a guest app needs.** A guest app that cannot find a resource says so in the Darling log, with lines such as `Resource lookup ... Request : X type: bundle Result : None` or `Couldn't locate catalog at path ...`. Read the name or path in the line, find it on your macOS volume (a bundle that is a symlink there, such as one under `System/Library/CoreServices`, usually points into a framework `Resources` folder: import that real path, not the link), and add that absolute path with `--path`, the list file or **Add path...**. If the app looks the data up through a framework's `Resources` directory, add the framework's `Versions/Current` and `Resources` links with `--link`. Run again; repeat until the lookups succeed. Only data is imported: a path that is code is refused.

**Mount macOS source** lists APFS/HFS partitions detected by `lsblk`. Only partitions and unpartitioned disks on a hardware bus (the `SUBSYSTEMS` column names one beyond `block`, as for NVMe, SATA, USB or virtio) are offered or mounted, also when selected with `--device`: loop, nbd, zram, md, LVM and crypt devices and devices without that value are ignored. **Mount all** takes partitions only; select an unpartitioned disk to mount it. Choose a partition, a kernel driver or APFS FUSE, and an APFS volume index (required for the kernel driver). It runs the same root-owned helper as the batch mount (`tools/mount-macos.py --device ... --volume ... [--kernel]`) through `pkexec`, which mounts under `/run/darling-launcher/<uid>/` with read-only, nodev, nosuid and noexec options. The kernel path requires an installed filesystem module; APFS FUSE requires `apfs-fuse`. Authorization cancellation and denial stop the action. The source field is updated only after verifying the mount and macOS layout. You can explicitly unmount a source the helper mounted during this launcher session (only mount points under that root-owned directory are accepted); it is not unmounted on exit. Encrypted APFS unlocking is outside this workflow. Driver option references: [APFS FUSE](https://github.com/sgan81/apfs-fuse) and [Linux APFS](https://github.com/eafer/linux-apfs-rw).

The source browser reads bundle display names, `CFBundleIconFile` resources and total file sizes in the background. List view uses 32-pixel icons and shows sizes in decimal units; grid view uses 64-pixel icons. Ctrl+A, Ctrl-click and Shift-click select sets. Drag a set into the imported-apps area or use **Import selected apps**. Missing or unreadable icon resources use a generic icon; no executable code is read to obtain icons.

## Building a prefix from VibeDarling branches and PRs

The launcher includes a versioned GPL snapshot of `all-vibedarling-pr-prefix.py`.
No Darling installation or external builder path is required. On startup without a
usable runtime, **Set up Darling** offers to build and install a private runtime or
select an existing one. Everything the launcher creates lives in `~/.darling-launcher`
(sources, workspaces, runtime images, prefixes, mount points and AI workspaces); this
location is fixed and not configurable.

Setup clones VibeDarling into `<data>/sources/vibedarling`, builds in a fresh
`<data>/workspaces/...` and automatically selects the resulting runtime/prefix.
No macOS volume is required for this build. Git, Python, CMake, Ninja and the
Darling host build dependencies must be available; errors retain the workspace
and appear in build progress. Compilation and private installation hold the
heavy-build lock. The launcher cannot close during an active clone/build.

The heavy-build lock is `$XDG_RUNTIME_DIR/darling-launcher/darling-heavy-build.lock`,
in a directory created 0700. `DARLING_LAUNCHER_LOCK_DIR` replaces that directory for
both the launcher's own builds and the agent's `build.sh`. Either way the directory
must be owned by you and not writable by group or others, otherwise the build stops.
To share the lock with other tools of yours that use `/tmp/agent-locks`, set
`DARLING_LAUNCHER_LOCK_DIR=/tmp/agent-locks` after making sure that directory is yours.

Builds always use default branches only (prebuilt CI releases replace the old master-plus-open-PRs build). Choose a job count and optional CMake settings (one `-DNAME=VALUE` per line). The script resolves main/master where present and records exceptions for repositories with another default branch.

The launcher snapshots the selected script and checks its CLI. It runs `resolve`, `checkout` and `build`, including `resolve-nested` and `checkout-nested` when that interface is available. For branch-only builds it creates separate top-level and nested locks with empty PR lists; original discovery locks are preserved. Existing workspaces and workspaces inside the source checkout are refused. Conflicts and script failures stop the workflow and retain the workspace for inspection.

The output prefix is `<workspace>/prefix`, the executable is `<workspace>/build/src/startup/darling`, and the install root is `<workspace>/image/usr/local`. The GUI selects these together after successful verification and sets `DARLING_INSTALL_PREFIX` for guest launches. Script, lock and integration-manifest hashes are recorded under the private prefix's `.darling-launcher/build-provenance.json`. No existing source checkout or installed runtime is modified by this integration. Keep the GUI open while imports and builds are active.

The builder requires GitHub network access and a full Darling build environment. The launcher never passes the builder's `--include-prs`, so open PRs are neither queried nor locked, and it strips any PR list a lock carries. The builder keeps `GITHUB_TOKEN`/`GH_TOKEN` out of every process it starts.

**Launch selected** uses `DPREFIX=<selected prefix> <selected darling> exec <guest executable>`. Each launch has a separate host `QProcess`, and the progress/output area shows its activity and exit status. If dyld reports `Symbol not found`, `Referenced from`, and `Expected in`, or an absolute `Library not loaded` path with `Reason: image not found`, the GUI offers to copy the named system library or framework from the selected mounted volume and retry. Each accepted import is added to a private chain at `<prefix>/.darling-launcher/catalog.json`. Loader errors are diagnosed as output arrives, even if the host wrapper remains running. **Stop selected prefix processes** explicitly shuts down all apps in that prefix before a retry. Library imports run in the background and record the source path and destination prefix. If the source has framework resources but no standalone library file, import stops with an explanation; extracting libraries from a dyld shared cache is outside this workflow. The proposed issue is saved locally under that directory for review. Nothing is submitted automatically.

**Install Brewfile** stages a copy under the prefix and runs only `/opt/homebrew/bin/brew` as a guest executable. Native guest Homebrew must already be installed there. Brewfiles with MAS entries are refused because Apple ID interaction needs a separate workflow. The Brewfile is never executed on Linux.

The **Opt in: source fix workflow** action opens the troubleshooting dialog described below. Source fixes use published sources, headers, documentation and API observations; the launcher submits no source patch for now.

## Nightly builds

`darling-launcher nightly list [--json] [--limit N]` lists darlinghq's public binary nightlies, newest first (20 by default), without a login. It reads the listing of the bucket behind <https://downloads.darlinghq.org/#/nightly/> over HTTPS and refuses redirects. A build is `nightly-<date>-<sha10>` and is complete only when the macho archive, the host archive for this machine's architecture and SHA256SUMS all exist; others are shown as incomplete with the missing files, including a file whose listed size, date or MD5 value is malformed, or an archive over 2 GiB. Object names under `nightly/` that are not recognised are counted and noted on stderr, and the command fails if there are some and no build at all. `--json` uses the same envelope as `apps list`; exit codes are 0, 2 (usage), 3 (listing unavailable) and 4 (output not written). A build dated before 2026-12-18 is marked `too-old` (`tooOld` in JSON): it has no `darling status`, so the launcher neither installs nor runs it. Listing downloads, verifies and installs nothing. Nightlies are not signed, and SHA256SUMS comes from the same bucket as the archives, so checking it detects corruption, not tampering.

`darling-launcher nightly install <id> [--json]` downloads the nightly with that id from `nightly list` into `~/.darling-launcher/downloads`, checks it and installs it without root, then removes the downloaded files. An interrupted download resumes when you run the command again, as long as the file on the server is unchanged. A later download removes what other builds left there once it is 7 days old. `nightly install --macho FILE --host FILE --sums FILE [--json]` installs files you downloaded yourself. Nightlies are unsigned: SHA256SUMS comes from the same bucket as the archives, so it only shows download damage.

`darling-launcher nightly use <id> [--prefix DIR] [--json]` does what picking a nightly in the app does: it initializes the prefix (`prefixes/nightly` unless `--prefix` names another folder, such as a new, empty one) and then saves the nightly and the prefix as the launcher's choice. It refuses, changing no choice, when the selected or the target prefix is running or starting, or when the target prefix has an unfinished update, is locked by the launcher or was last started by another runtime, when the nightly is missing or damaged, when the folder is inside `runtimes/` or is not an empty or initialized prefix, and while another `nightly use` runs. A failed initialization exits 3 with the code `init-failed`. Ctrl-C cancels the initialization and shuts the prefix down. Close an open launcher window first: it writes its own choice when it closes. The prefix's server stays running afterwards. Before selecting again, stop it with the command `use` prints, which names the prefix and the nightly's own launcher: `DPREFIX='<prefix>' DARLING_ROOTLESS=1 '<data folder>/runtimes/<id>/opt/darling/bin/darling' shutdown`. A plain `darling shutdown` would act on `~/.darling`.

`darling-launcher nightly installed [--json]` lists the installed nightlies with their unpacked size as recorded at installation (`bytes`; the disk usage, which `remove` reports, is somewhat larger) and whether each is selected, recorded for a prefix or running. At most three can be installed. `darling-launcher nightly remove <id> --yes` deletes that runtime folder and nothing else: prefixes are kept, and a nightly that is selected, recorded for a prefix or running is refused. A record keeps holding when the prefix folder cannot be found, since it may have been renamed or be on a disk that is away; the refusal names the record file to delete if the prefix is gone for good.

## Component tree for rebuilding one library

`python3 -I tools/darling-component-tree.py <nightly-id>` makes, for one installed nightly, the source and build tree
from which `tools/darling-verify-build.py` rebuilds single libraries:
`~/.darling-launcher/component-trees/<nightly-id>/` with `source/` (pass as `--source`), `build/` (`--build`) and
`component-tree.json`, which holds the commit and, for each rebuildable repository, its pinned commit and its folder
below the tree. That file is written last. It needs `git`, `cmake` 3.24 or newer, `ninja`, `clang`, LLVM with `llvm-config`, the Vulkan headers and loader and
what Darling's own configure step requires; it starts with 9 GiB free, by default. A tree takes 3.0 GiB, and up to
3.6 GiB while it is made (measured with nightly-20261221; the script prints the size after each large step). Once the tree
is complete its git data is removed, so it is not a git checkout. Run the same command again to resume an interrupted run; a
repository whose download was cut off is downloaded again. With other settings (`-D`, or a newer version of the script) the
same command configures a complete tree again, without a download.

The nightly's record holds ten digits of its commit, so the script first looks up the full id in the history of
`darlinghq/darling`. Git fetches only from `https://github.com/darlinghq/`, without your git settings, credentials or hooks.
**Configuring and building run code from darlinghq at that commit with your user rights**, unconfined; the script says so
before it starts CMake. Run it only if you would build that nightly yourself.

It lists what it did not fetch: submodules of other owners, `WebKit`, `openjdk`, `perl`, `python`, `python_modules` and
`ruby`. Their libraries cannot be rebuilt, and code that includes their headers will not compile. Darling is configured
without its python, ruby and perl components and for the host's 64-bit architecture only.

No Swift toolchain of the host is used (`SWIFT_TOOLCHAIN=OFF`), so that hosts configure alike. Foundation, AppKit,
CoreGraphics, CoreText and Network still re-export their Swift overlays, as in the nightly; `swift-reexports.cmake` in
the tree folder does that for the first four. Not rebuildable yet: any library that contains Swift code, such as Speech,
WidgetKit, SwiftUI or Combine.

Darling does not configure without its Git LFS files (about 35 MB), so their content is downloaded from
`https://media.githubusercontent.com/media/darlinghq/` and checked against the hash that the commit records. `git-lfs` is
not needed, and the servers named in the repositories' `.lfsconfig` are not used. A file that GitHub does not hold, such as
ICU's data file, stays a pointer and is listed; a target that needs it cannot be built.

Options: `--reserve-gb` (GiB that stay free, default 4: the launcher itself keeps 3 GiB spare, and a rebuild adds its objects to the tree), `--jobs` (ninja jobs, default 2), `--data` (launcher data folder)
and `-D NAME=VALUE` (further CMake setting). Only the linker and the signing tool are built, so a library that needs
generated headers or sources does not compile yet.

## Current limits

App scanning includes subdirectories of `Applications` and `System/Applications`, including Utilities, and requires a usable `CFBundleExecutable` in `Info.plist`. It skips directory symlinks and does not scan inside app bundles. It does not configure native Homebrew or resolve failures for which the loader supplies no absolute `Expected in` path. Framework imports copy a whole framework bundle. A successful Darling exit proves the launcher invocation completed, not that the guest app's UI worked. Real import and launch verification needs a user-selected mounted macOS source and an appropriate Darling runtime.

### Guided path setup

On startup, a single usable mounted macOS source is selected automatically.
Multiple sources require a choice; no partition is mounted automatically.
Settings lists existing mounts even when they contain only recovery or firmware
data, with readability and app/library suitability shown separately. Discovery
reads the live mount table, including generic APFS FUSE mounts, and supports its
`root` wrapper directory. The list refreshes automatically and through **Detect
mounted macOS volumes**. In the mount dialog, selecting a partition lists all of
its existing volumes: **Use existing source** reuses a suitable mount without
authorization or another mount operation. Multiple usable volumes require an
explicit choice; mounted partitions cannot be mounted again through the individual
mount action.
**Detect paths** also finds an installed `darling` executable and reads runtime
paths from the selected prefix's launcher build provenance.

**Darling runtime** (Settings) lists the discovered runtimes, including installed darlinghq nightlies
(`runtimes/nightly-<date>-<commit>` under the data folder). A nightly runs rootless (`DARLING_ROOTLESS=1`,
set for nightlies only; `DARLING_NONROOT` from your environment is dropped). All nightlies share the
prefix `prefixes/nightly`. A nightly is selected after `darling status --json` passes and the prefix
initializes; a failed or cancelled attempt keeps the old selection and the prefix. A selected nightly
that is deleted or incomplete is an error, never replaced by another runtime. Nightlies are unsigned. A folder that is
not empty and not an initialized prefix is refused and left as it is. The launcher records under
`prefix-records/` which runtime last started each prefix, which also keeps `nightly remove` from deleting a
recorded nightly. When a nightly is involved and a different runtime is selected, the prefix is
reported as needing an update and is only ever stopped, not started (updating is not implemented yet).

**Create prefix** clones `https://github.com/VibeDarling/darling.git` into
`~/.darling-launcher/sources/vibedarling` when it is missing, streams Git progress and
builds in a new `~/.darling-launcher/workspaces/` folder. Existing checkouts are not
modified. Submodule integration remains the prefix builder's responsibility. The builder
script is the bundled snapshot until it is merged upstream. Clone failures retain
partial folders for inspection, and require an explicit retry.

### Apps, settings and contributions

The launcher opens directly to two matching app browsers. **Settings…** opens
configuration in a separate popup. The compact prefix selector shows where imports
and launches will run; its tooltip shows the full path. It lists previously used
prefixes and directories under the launcher's managed prefixes folder. Finish
imports and stop active prefix processes before switching with this selector.

Search each pane by app name. The available-app browser can filter to already
imported apps; the imported browser can filter to running or failed apps. Hidden
results are excluded from selection actions. Both panes support list/grid views,
Ctrl+A, Ctrl-click and Shift-click, and name or size sorting. The source volume,
prefix, runtime, view, sort, window geometry and pane sizes are remembered locally.
Empty panes explain how to choose a mounted source and import the first app.

Double-click an imported app or use **Launch selected**. Activity badges and text
show queued/importing, launching, running and failed states. Import progress counts
completed apps; it does not estimate byte-copy progress. Running means the host
launch process is alive, not proof that the guest window is usable. Drag imported
apps onto the trash icon to move their private copies into that prefix's
`.darling-launcher/trash` directory. Running apps cannot be trashed. **Undo** restores
session trash moves without overwriting an existing app; copies remain recoverable
on disk after closing the launcher. The macOS source is never deleted.

Before launching an app, choose recovery actions for missing dependencies: private
macOS library imports or an issue draft, or a sandboxed background fix. Recovery
preferences appear again for every failed launch unless remembered,
including process startup errors and failures without a diagnosed dependency.
Library retries within that attempt reuse its accepted choices.
The confirmation can remember your choices; change them in
**Settings → Launch recovery preferences…**.
The macOS import option appears only when the selected source matches a readable,
usable mounted volume. Otherwise **Mount or select macOS source…** opens the existing
explicit mount chooser and cancels the pending launch. If successful partition
discovery finds no APFS/HFS partition and no usable macOS mount is present, library
import stays visible but disabled with an explanation. Discovery errors retain the
mount chooser rather than claiming that macOS is absent. No partition is guessed.

A missing library or symbol opens an app-specific recovery popup. **Show details**
reveals loader output and provenance there; the main window keeps only app status
and progress. Import copies the exact standalone dependency into the selected
private prefix, records its source and retries with the original launch choices.
A dependency chain uses one set of choices. Libraries are resolved in loader order
as retries reveal them, and the issue draft gathers the whole chain. Draft updates preserve
user edits and require an explicit refresh before approving a stale draft.
A stalled launch requires explicit prefix shutdown before importing. Copied-library
outcomes and contribution explanations remain in the popup.

Report prepares a completed editable issue draft targeting **darlinghq/darling**
for central triage. The target is fixed. The authenticated GitHub account
is used only after **Approve completed issue and submit**. Saving or selecting a
report option alone never submits it.

**Background fixes run in a sandbox** (claude, codex or agy; opencode is refused, its
database holds every provider's credentials). You confirm the `darlinghq` repository,
existing issues and PRs are searched, and the agent then works in a new folder under
`source-fixes/` with a copy of the launcher's own clone. It can write only there and
reach only its model service. A run that was cancelled, timed out or ran out of memory
says so and yields no patch. For an app on an installed nightly with a component tree
(`~/.darling-launcher/component-trees/<nightly id>/component-tree.json`), the copy starts
at the commit the nightly was built from; otherwise it starts at the newest commit. When the
app also failed on a missing symbol, the agent is told to change existing files only, so that
the patch can be verified. In all other cases the confirmation says why it cannot be. The patch
is taken without running git in that folder, saved under `fixes/` and shown with what was left
out or needs a look. Where bubblewrap cannot sandbox, the choices are disabled and say why.

**Verify in this prefix** checks a patch for a missing symbol, for an app on an installed nightly
with a component tree (below). The app is started as it is and has to fail as reported. The library
is then built without and with the patch, in a sandbox. After you agree, the app starts three times
with each, alternating; the libraries are handed to that one process and nothing is installed. The
patch counts as verified only if every run without it fails as reported and every run with it exits
normally or is still running when its time is up. An app that hangs also passes, so look at it
yourself. The patched library is not sandboxed: it runs with your rights.

**Draft PR…** is offered only for a verified patch. The first button makes the commit in a private
clone, searches existing issues and PRs again and shows everything that would be sent, including your
git name and address. Only the second button pushes one new branch to your own fork and opens a
**draft** PR that says an AI agent wrote the patch and what was tested. The launcher never creates a
fork, marks a PR ready or merges one.

Limits of verified fixes: only a missing symbol is verified, not a missing library or a crash. The
loader names one missing symbol at a time, so a patch that adds only that one can fail at the next.
The app is started without arguments and has to be an app bundle. "Verified" means that the
app exited normally or was still running when its time was up, in the tested prefix. It says nothing
about what the added code does, so read the patch.

**Start an agent yourself:** the popup detects installed Claude, Codex and OpenCode CLIs;
after you approve the displayed data, **Start selected agent** creates an independent
workspace, saves diagnostic JSON and clean-room instructions, and opens the CLI in a
terminal. No Apple payloads are attached. Tools keep their configured authentication and
permission boundaries. Source work uses independent clones, private prefixes and the
heavy-build lock. No push or issue/PR submission is authorized by starting an agent.

Before an agent is started, and before an issue is created, open and closed issues and PRs of any
author are searched for the file and symbol, and only the repository, file names and symbol are
sent. You can open what was found instead; a failed search is reported as failed.

### Machine defaults and a private source build

With no saved prefix, the launcher proposes its own `prefixes/default` location
under Qt's application data directory. It does not select another tab's test
prefix. A verified installed launcher/runtime pair is populated automatically;
**Detected runtimes** offers other complete discovered build/image pairs. Saved
paths remain editable, and a prefix's build provenance takes priority when
recovering its runtime paths.

**Build and deploy Darling…** defaults a bundled builder script, a clean VibeDarling
main/master source clone (or a visible proposed clone path), and a fresh workspace.
First-run setup proposes its own home-managed independent source clone.
Building from a missing source path clones upstream first, then invokes the
separate builder to integrate root and nested repositories, build, deploy a
private image and initialize its prefix. Choose default branches or include open
PRs. Successful completion selects all three resulting paths automatically.
This does not install over the system runtime or change other checkouts.

### Mount every detected macOS volume

**Settings → Mount macOS source… → Mount all detected volumes read-only** scans
APFS/HFS partitions on a hardware bus, detected by `lsblk`. For APFS it uses `apfsutil` metadata to
obtain actual volume indices, then mounts each unencrypted volume with APFS FUSE.
It does not guess indices or unlock FileVault. The complete batch uses one `pkexec` authorization request and
`ro,nodev,nosuid,noexec`; cancelling or denying authorization stops the batch.

After mounting, a single macOS applications source is selected automatically;
multiple matches require a choice. Verified mounts are listed in the dialog's
session mount selector for explicit unmounting. They remain mounted on exit.
A working desktop polkit authentication agent is required. The launcher does not
install kernel drivers or attempt an alternate privilege route after denial.

For an explicitly requested desktop batch mount, start the launcher with
`--mount-all`. It opens Settings and begins the batch after partition discovery.
Launch it from your desktop session so `pkexec` can reach that session's existing
polkit agent; setting display variables alone does not create a login-session
association. Ordinary startup never mounts partitions automatically.

### One authorization for the whole mount batch

The GUI uses `tools/mount-macos.py`, which requests authorization exactly once,
then enumerates and mounts every detected unencrypted APFS/HFS volume in that
privileged helper. Python runs in isolated mode. The helper accepts only detected
block devices, obtains APFS volume indices from filesystem metadata, mounts under
`/run/darling-launcher/<uid>/<device>-volume-<n>` (created by root, root-owned, so
nothing but root can re-point a mount point), and verifies device, target and
read-only flags afterwards; if that fails, only the helper's own mount point is
unmounted (lazily when busy). `/run/darling-launcher/<uid>` is root-owned, mode
0700, with a POSIX ACL that lets only your uid traverse it, so other users cannot
reach the mounted contents. This is one policy for the batch helper and the
cryptex script (`restrict_to_caller` in `tools/mount-macos.py`): where `/run` has no
ACL support both refuse to mount, because the mounts carry your primary group, which
may be shared, and Preboot is mounted with `allow_other`.
APFS FUSE runs with `default_permissions`, so the kernel enforces the `uid=`/`gid=`
ownership. Errors name the failing step, not file paths or tool output.
Progress and discovered application sources are emitted as JSON lines. Individual
driver failures are reported and the remaining detected volumes are attempted;
there is no authorization retry or alternate privilege mechanism.

Everything that runs as root must be a file only root can change: `pkexec`,
`mount` and `umount` are fixed under `/usr/bin`, Python is `/usr/bin/python3`,
`apfs-fuse` and `apfsutil` are taken only from `/usr/bin` or `/usr/local/bin`
(never from settings or arguments), and they and the script itself must be
root-owned and not group/other writable along their whole resolved path. A copy in a source or build
tree is refused, so install the helper where the launcher was configured to find
it (`LAUNCHER_MOUNT_SCRIPT`, by default `<prefix>/libexec/darling-launcher/mount-macos.py`):

```sh
sudo cmake --install build   # or:
sudo install -D -o root -g root -m 0755 tools/mount-macos.py /usr/local/libexec/darling-launcher/mount-macos.py
```

The installed script can also be run from your desktop terminal:

```sh
/usr/bin/python3 -I /usr/local/libexec/darling-launcher/mount-macos.py
```

The script uses the calling user's identity supplied by `pkexec` for file access
ownership. It never writes filesystem data to the macOS device or unlocks encrypted
volumes. Mounts remain present until explicitly unmounted. Apple payloads and
filesystem metadata are private local data and are not uploaded.

### Mount the cryptex OS image (dyld shared cache)

**Settings → Mount macOS source… → Mount cryptex OS (Preboot + os.dmg)** runs
`tools/mount-cryptex.py`, which automates two read-only mounts.

**Install first.** The scripts need Python 3.8 or newer, and root runs them with an interpreter that the launcher
picks when CMake configures it. There are three outcomes:

1. *Found.* The first of `/usr/bin/python3`, the interpreter `find_package(Python3)` found, `/usr/local/bin/python3`,
   then `/usr/bin/python3.8` to `/usr/bin/python3.20` that is root-owned along its whole path (a symlink needs root
   ownership and a trusted target), not group- or world-writable, runs, and reports 3.8 or newer is baked in.
   PATH and home-directory interpreters are never used.
2. *Explicit override.* `-DLAUNCHER_PYTHON=<path>` uses only that path under the same rule; if it fails, configuration
   stops with the reason (you asked for it).
3. *None found.* Without an override, configuration succeeds with a CMake warning that lists every candidate and why
   it was rejected, and bakes no interpreter. The launcher builds and runs, but the cryptex and Preboot buttons are
   disabled and the other mount buttons (mount all, mount selected) refuse when clicked, with the message "No trusted Python 3.8+ was
   found when the launcher was configured"; none of them reaches `pkexec`. Install a system Python (or pass `-DLAUNCHER_PYTHON`) and reconfigure. The script tests then run with
   the Python that `find_package` found, unprivileged.

The dialog and the script re-check the interpreter at run time. Root runs the script, so the launcher only uses a copy that only root
can change. `sudo cmake --install <build directory>` puts `mount-cryptex.py` and its helper
`mount-macos.py` (only those) into `<libexecdir>/darling-launcher` (default
`/usr/local/libexec/darling-launcher`; `-DLAUNCHER_MOUNT_CRYPTEX_SCRIPT=<path>` moves it).
Before any `pkexec` request, and again when it starts as root, the script checks that both
files and every parent directory (after resolving symlinks) are owned by root and not group-
or world-writable; the helper is compiled from that verified source instead of imported, so a
planted `__pycache__` is never used. Run from a source or build tree the action is disabled
and the dialog prints the install commands. `apfs-fuse` and `apfsutil` must also be installed
as root in `/usr/local/bin` or `/usr/bin` (same ownership rules); a copy in your home is used
only for step 2.

1. One `pkexec` request mounts the macOS Preboot volume. The privileged step takes no path
   from the launcher. Preboot is mounted at `/run/darling-launcher/<uid>/macos-preboot`, a
   chain created by root: `/run/darling-launcher` is 0755 and `<uid>` is `root:root` 0700 with
   a POSIX ACL entry that lets only your uid traverse it (the mount uses `allow_other` and
   holds FileVault user records, so other local users must not reach it). If the ACL cannot be
   set the action stops and mounts nothing. The command is
   `apfs-fuse -o allow_other,uid=<you>,gid=<you> -v <index> <partition> /run/darling-launcher/<uid>/macos-preboot`.
   The partition and volume index are found by running `apfsutil` on APFS partitions
   of real disks that no other driver has mounted (volumes of the same container that
   apfs-fuse already mounted, for example by the batch action, are fine) (only partitions on a hardware bus are examined, so never a loop
   or device-mapper device, even when selected) and selecting the volume named `Preboot`. Select a partition to restrict the
   search to it. A Preboot mount whose apfs-fuse daemon has died is unmounted and replaced in
   the same request.
2. As you, without privileges, it mounts
   `<preboot>/root/<UUID>/cryptex1/current/os.dmg` with
   `apfs-fuse -o uid=<you>,gid=<you> -v 0 <os.dmg> <root>/macos-cryptex-os`, where
   `<root>` is the mount root: a directory below your home (a symlinked home prefix such
   as `/home -> /var/home` is resolved; symlinks below it are refused) or
   `/run/user/<uid>`. The `<UUID>` directory is found by listing; this mount has no
   `allow_other`.

When `<cryptex-os>/root/System/Library/dyld/` exists, its path is reported in the
dialog output. A missing tool, no Preboot volume, several Preboot volumes or images,
or an image path that resolves outside the Preboot mount stops the action with an
error; nothing is guessed. If Preboot is already mounted and responding, it is reused and no authorization is
requested.

`apfs-fuse` can use several GB of memory while it reads the cryptex image. Use
**Unmount cryptex OS** (no authorization needed), then **Unmount Preboot** (one `pkexec`
request; it unmounts only your `/run/darling-launcher/<uid>/macos-preboot` with the
root-owned `/usr/bin/umount`). The same script runs from a desktop terminal once installed:
`python3 -I /usr/local/libexec/darling-launcher/mount-cryptex.py --mount-root DIR --apfs-fuse PATH [--device /dev/...]`
(`--unmount` for Preboot). A polkit action pinned to the installed script is not provided; the
generic `pkexec` prompt names the Python interpreter.
The real mount and the `pkexec` prompt are not covered by the automated tests, which
use fixtures and fake commands.
## More documentation

- [MCP server for AI clients](docs/mcp.md): lets an AI client such as Claude Code inspect the launcher's state and, if you opt in, start and stop apps
- [Running apps through a gate](docs/gated-runs.md): runs a list of apps on a Darling slot and records what happened
- [Diagnostic log](docs/diagnostic-log.md): where the launcher's log is and what it holds
