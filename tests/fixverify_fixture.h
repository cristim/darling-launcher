// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QByteArray>

// A guest whose library is a file holding the names it exports; the app needs _b. $DPREFIX.t steers a run:
// hook.<n> is sourced in the n-th start of the app.
inline const QByteArray kGuest = R"SH(T="$DPREFIX.t"
up() { echo 4242 > "$DPREFIX/.init.pid"; mkdir -p "$T/proc/4242"; }
hang() { echo $$ > "$T/app.pid"; echo $$ >> "$T/pids"; exec /bin/sleep 30; }
case "$1" in
shutdown) [ -e "$T/noshutdown" ] && exit 1
  rm -f "$DPREFIX/.init.pid"; rm -rf "$T/proc/4242"
  [ -f "$T/app.pid" ] && kill "$(cat "$T/app.pid")" && rm "$T/app.pid"
  exit 0;;
shell) up; [ -f "$T/hook.shell" ] && . "$T/hook.shell"; exit 0;;
exec) up
  n=$(($(cat "$T/n" 2>/dev/null || echo 0)+1)); echo $n > "$T/n"
  env > "$T/env.$n"
  lib=/usr/lib/libx.dylib; have=_a
  if [ -n "$DYLD_LIBRARY_PATH" ]; then lib="$DYLD_LIBRARY_PATH/libx.dylib"; have=$(cat "${lib#/Volumes/SystemRoot}"); fi
  [ -f "$T/hook.$n" ] && . "$T/hook.$n"
  echo "dyld: loaded: $lib"
  case $have in *_b*) exit 0;; esac
  printf 'dyld: Symbol not found: _b\n  Referenced from: /Applications/X.app/Contents/MacOS/X\n  Expected in: %s\n' "$lib"
  exit 134;;
esac)SH";

// Stands in for darling-verify-build.py: the control library exports _a, the patched one what the patch says.
inline const QByteArray kBuildTool = R"PY(import json, os, subprocess, sys, time
args = dict(zip(sys.argv[1::2], sys.argv[2::2]))
here = os.path.dirname(os.path.realpath(__file__))
with open(here + "/build.args", "w") as stream:
    json.dump(args, stream)
if os.path.exists(here + "/build.fail"):
    sys.exit("darling-verify-build: refused: because")
result = {}
for arm, text in (("control", "_a"), ("patched", open(args["--patch"]).read())):
    directory = f"{args['--out']}/{arm}/override"
    os.makedirs(directory)
    with open(directory + "/libx.dylib", "w") as stream:
        stream.write(text)
    result[arm] = {"binary": directory + "/libx.dylib", "prepend": {"DYLD_LIBRARY_PATH": directory}}
if os.path.exists(here + "/build.hang"):
    # A step in a session of its own, which only the tool's own cleanup ends.
    step = subprocess.Popen(["/bin/sleep", "30"], start_new_session=True)
    try:
        with open(here + "/pids", "w") as stream:
            stream.write(f"{os.getpid()}\n{step.pid}\n")
        time.sleep(30)
    finally:
        step.kill()
        step.wait()
if os.path.exists(here + "/build.elsewhere"):
    elsewhere = here + "/elsewhere"
    os.makedirs(elsewhere)
    os.rename(result["patched"]["binary"], elsewhere + "/libx.dylib")
    result["patched"] = {"binary": elsewhere + "/libx.dylib", "prepend": {"DYLD_LIBRARY_PATH": elsewhere}}
print(json.dumps(result))
)PY";
