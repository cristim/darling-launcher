#!/usr/bin/env bash
# usage, on a throwaway runner, in this order: nightly.sh install <darling-launcher> | boot | programs |
# upper <darling-launcher> | tamper <darling-launcher>. Installs the newest darlinghq nightly for this user and runs it.
set -euo pipefail
shopt -s inherit_errexit

data=$HOME/.darling-launcher work=$HOME/nightly-ci
die() { echo "::error::nightly: $*" >&2; exit 1; }
proved() { echo "PROVED: $*"; }
nightly_id() { cat "$work/id"; }
root() { echo "$data/runtimes/$(nightly_id)/opt/darling"; }

install_newest() {
	local launcher=$1 builds build result dir
	mkdir -p "$work"
	builds=$("$launcher" nightly list --json --limit 20)  # newest first
	build=$(jq -er '[.data.builds[] | select(.complete and (.tooOld | not))][0].id' <<< "$builds")
	jq -e --arg build "$build" '.data.builds[0].id == $build' <<< "$builds" > /dev/null ||
		echo "::warning::testing $build: the newest nightly is incomplete, $(jq -c '.data.builds[0]' <<< "$builds")"
	echo "$build" > "$work/id"
	result=$("$launcher" nightly install "$build" --json) || die "install failed: $result"
	dir=$data/runtimes/$build
	[[ -x $dir/opt/darling/bin/darling ]] || die "no bin/darling in $build"
	[[ -s $data/runtimes/$build.manifest ]] || die "$build has no manifest"
	jq -e '.manifest_sha256 | test("^[0-9a-f]{64}$")' "$dir/nightly-receipt.json" > /dev/null || die "the receipt names no manifest"
	[[ ! -u $dir/opt/darling/bin/darling ]] || die "bin/darling is setuid"
	proved "installed $build as uid $UID, manifest $(wc -c < "$data/runtimes/$build.manifest") bytes, receipt $(jq -c '{commit, manifest_sha256}' "$dir/nightly-receipt.json")"
}

# A prefix that was absent or empty when the nightly was recorded for it says so: nothing wrote into it before that.
never_setuid() {
	local record
	record=$data/prefix-records/$(printf %s "$(realpath "$1")" | sha256sum | cut -d' ' -f1).json
	jq -e '.never_setuid == true' "$record" > /dev/null || die "no never_setuid for $1: $(cat "$record")"
}

# The run engine starts guests only through a gate; a runner has nothing to wait for. $1: further app_roots.
configure() {
	mkdir -p "$HOME/.config/cristim" "$work/slot" "$work/apps"
	chmod go-w "$HOME/.config" "$HOME/.config/cristim"
	jq -n --arg work "$work" --arg runtimes "$data/runtimes" --arg system "$(root)/libexec/darling" '{
		gate: {argv: ["/usr/bin/bash", "-c", "shift; exec \"$@\"", "gate", "{slot}"]},
		slot_roots: [$work], install_roots: [$runtimes], app_roots: [$system, ($work + "/apps")]}' \
		> "$HOME/.config/cristim/darling-launcher-run.json"
	chmod 600 "$HOME/.config/cristim/darling-launcher-run.json"
}

# run <request json>: prints the state of the finished run
run() {
	local out id rc=0
	out=$(DARLING_LAUNCHER_MCP_ALLOW_ACTIONS=1 python3 -I tools/darling-run.py start - --confirm --wait <<< "$1") || rc=$?
	echo "$out" >&2
	id=$(head -1 <<< "$out")
	((rc == 0)) || { cat "$data/runs/$id"/{supervisor,gate}.log >&2 || :; die "the run $id did not end as done"; }
	python3 -I tools/darling-run.py status "$id" --json
}

request() { # <apps json>
	jq -n --arg slot "$work/slot" --arg install "$(root)" --argjson apps "$1" \
		'{slot: $slot, install: $install, apps: $apps, max_wait_s: 60, display: {mode: "none"}}'
}

boot() {
	local state exe
	configure
	exe=$(root)/libexec/darling/usr/bin/sw_vers
	[[ -x $exe ]] || die "the nightly has no usr/bin/sw_vers"
	[[ ! -e $work/slot/dprefix ]] || die "the prefix exists already"
	state=$(run "$(request "$(jq -n --arg exe "$exe" \
		'[{id: "sw_vers", exe: $exe, bound_s: 120, expect: {regex: "^ProductName:", want: "ProductName:"}}]')")")
	cat "$(jq -r '.arms[0].apps[0].log' <<< "$state")"
	[[ -d $work/slot/dprefix/private/etc ]] || die "the prefix was not initialized"
	jq -e '.state == "done" and .arms[0].apps[0].status == "passed" and .arms[0].apps[0].rc == 0' <<< "$state" > /dev/null ||
		die "sw_vers did not pass: $(jq -c '.arms' <<< "$state")"
	jq -e '.install.runtime_files == "checked"' <<< "$state" > /dev/null || die "runtime_files: $(jq -c .install <<< "$state")"
	never_setuid "$work/slot/dprefix"
	proved "first boot in an empty prefix, $(jq -c '{state, app: .arms[0].apps[0] | {id, status, rc}, install: .install | {version, runtime_files}}' <<< "$state")"
}

programs() {
	local state got system exe=$work/apps/probe
	system=$(root)/libexec/darling
	# No SDK: declare the one function used, and link against the nightly's own libSystem.
	cat > "$work/probe.c" <<-'END'
		long write(int, const void *, unsigned long);
		int main(int argc, char **argv) {
		    char how = argc > 1 ? argv[1][0] : 0;
		    write(1, "probe ran\n", 10);
		    if (how == 'c') *(volatile int *)0 = 1;
		    return how == '3' ? 3 : 0;
		}
	END
	clang -target x86_64-apple-macos11 -ffreestanding -c "$work/probe.c" -o "$work/probe.o"
	ld64.lld -arch x86_64 -platform_version macos 11.0 11.0 -syslibroot "$system" -lSystem -o "$exe" "$work/probe.o"
	chmod +x "$exe"
	state=$(run "$(request "$(jq -n --arg exe "$exe" \
		'[["exit0", "0"], ["exit3", "3"], ["crash", "crash"]] | map({id: .[0], exe: $exe, args: [.[1]], bound_s: 60})')")")
	got=$(jq -r '.arms[0].apps[] | "\(.id) \(.status) rc=\(.rc) signal=\(.crash.signal? // "-")"' <<< "$state")
	echo "$got"
	while read -r log; do grep -qx 'probe ran' "$log" || { cat "$log"; die "the program did not run: $log"; }; done \
		< <(jq -r '.arms[0].apps[].log' <<< "$state")
	while read -r log; do echo "--- $log"; tail -20 "$log"; done < <(jq -r '.arms[0].apps[].log' <<< "$state")
	jq -e '[.arms[0].apps[] | [.status, .rc]] == [["exited", 0], ["exited", 3], ["crashed", 139]]' <<< "$state" > /dev/null ||
		die "wrong results: $got"
	proved "compiled C program: ${got//$'\n'/; }"
}

# What three starts leave in a new prefix that no app was run in, listed with the prefix unmounted: paths and types,
# never contents. Then the update plan from that nightly to the newest one must find nothing in the way.
upper() {
	local launcher=$1 old new prefix=$work/upper-prefix bin result began=$SECONDS
	new=$(nightly_id)
	result=$("$launcher" nightly list --json --limit 20) || die "nightly list failed: $result"
	old=$(jq -r --arg new "$new" '[.data.builds[] | select(.complete and (.tooOld | not) and .id < $new)][0].id // empty' <<< "$result")
	[[ -n $old ]] || { echo "::warning::no usable nightly older than $new: the update plan was not tried"; return; }
	result=$("$launcher" nightly install "$old" --json) || die "install of $old failed: $result"
	echo "installed $old in $((SECONDS - began)) s"
	du -sh "$data/runtimes/$old" "$data/runtimes/$new" "$data"
	df -h "$data"
	bin=$data/runtimes/$old/opt/darling/bin/darling
	# Without a terminal darling would fall back to a copy of the system files; fail instead.
	export DARLING_NOOVERLAYFS=0
	in_prefix() { DPREFIX=$prefix DARLING_ROOTLESS=1 timeout 120 "$bin" "$@"; }
	# Finished certificate imports: the line about the root store is the last thing the importer writes; after it
	# it only looks for the System keychain.
	imports() {
		local log=
		[[ ! -d $prefix ]] || log=$(find "$prefix" -name darling-hostcerts.log -type f)
		[[ -z $log ]] && echo 0 || grep -c 'SystemRootCertificates\.keychain.*certificates' "$log" || :
	}
	importing() { pgrep -f '[d]arling-hostcerts-import' > /dev/null; }
	cycle() {
		local before
		before=$(imports)
		if (($1 == 1)); then
			result=$("$launcher" nightly use "$old" --prefix "$prefix" --json) || die "nightly use: $result"
		else
			in_prefix shell /usr/bin/true || die "boot $1 failed"
		fi
		for _ in $(seq 180); do
			(($(imports) > before)) && ! importing && break
			sleep 1
		done
		(($(imports) > before)) && ! importing || die "boot $1: the certificate import did not finish"
		[[ -f $prefix/Library/Keychains/System.keychain ]] || die "boot $1: no System keychain"
		in_prefix shutdown || die "boot $1: shutdown failed"
		for _ in $(seq 60); do pgrep -f "[d]arlingserver $prefix" > /dev/null || break; sleep 1; done
		! pgrep -f "[d]arlingserver $prefix" > /dev/null || die "boot $1: the server is still running"
		echo "boot $1 done after $((SECONDS - began)) s, $(imports) certificate imports so far"
	}
	cycle 1
	cycle 2
	# A configured version below 11: the next start rewrites SystemVersion.plist and removes the Compat one.
	cat > "$prefix/Library/Preferences/org.darlinghq.platform.plist" <<-'END'
		<?xml version="1.0" encoding="UTF-8"?>
		<plist version="1.0"><dict>
		<key>OSProductVersion</key><string>10.15.7</string>
		<key>OSVersion</key><string>19H2</string>
		<key>OSRelease</key><string>19.6.0</string>
		</dict></plist>
	END
	cycle 3
	grep -q '10\.15\.7' "$prefix/System/Library/CoreServices/SystemVersion.plist" || die "the configured version was not applied"
	[[ -c $prefix/System/Library/CoreServices/SystemVersionCompat.plist ]] || die "the Compat file was not removed"
	never_setuid "$prefix"
	echo ".darling-fsmode: $(cat "$prefix/.darling-fsmode" 2> /dev/null || echo absent)"
	find "$data/runtimes/$old/opt/darling/libexec/darling" -mindepth 1 -printf '%y\t%P\n' > "$work/from.list"
	find "$data/runtimes/$new/opt/darling/libexec/darling" -mindepth 1 -printf '%y\t%P\n' > "$work/to.list"
	find "$prefix" -mindepth 1 -path "$prefix/.darling-launcher" -prune -o -printf '%y\t%P\n' > "$work/upper.list"
	echo "upper layer, $(wc -l < "$work/upper.list") entries. Not directories, and directories where a nightly has something else."
	echo "type in the prefix, in $old, in $new (- is not shipped), path:"
	awk -F'\t' 'FILENAME == ARGV[1] { from[$2] = $1; next }
		FILENAME == ARGV[2] { to[$2] = $1; next }
		{ f = $2 in from ? from[$2] : "-"; t = $2 in to ? to[$2] : "-" }
		$1 != "d" || (f != "-" && f != "d") || (t != "-" && t != "d") { print $1 "\t" f "\t" t "\t" $2 }' \
		"$work/from.list" "$work/to.list" "$work/upper.list" | LC_ALL=C sort -t "$(printf '\t')" -k4 |
		sed "s/\b$(id -un)\b/<login>/g"
	result=$("$launcher" prefix plan "$prefix" --to "$new" --json) || die "prefix plan: $result"
	jq -c '.data | .summary, .blocking[]' <<< "$result" | sed "s/\b$(id -un)\b/<login>/g"
	jq -e '.data.opaque_markers_known and .data.summary.blocking == 0' <<< "$result" > /dev/null ||
		die "the plan from $old to $new is blocked after three starts and no app"
	du -sh "$prefix"
	proved "no blocking entry from $old to $new after three starts and no app, in $((SECONDS - began)) s"
}

tamper() {
	local launcher=$1 prefix=$work/use-prefix file=usr/bin/sw_vers path result rc=0 byte id state
	path=$(root)/libexec/darling/$file
	use() { "$launcher" nightly use "$(nightly_id)" --prefix "$prefix" --json; }
	stop() { DPREFIX=$prefix DARLING_ROOTLESS=1 timeout 60 "$(root)/bin/darling" shutdown; }
	# first the untouched nightly is accepted, so that the refusal below is about the change
	result=$(use) || die "nightly use refused the untouched nightly: $result"
	stop
	never_setuid "$prefix"
	[[ -f $path && ! -L $path && -w $path ]] || die "cannot change $file in place"
	byte=$(tail -c1 "$path" | od -An -tu1 | tr -d ' ')
	printf '%b' "\\x$(printf %02x $((byte ^ 1)))" | dd of="$path" bs=1 seek=$(($(stat -c %s "$path") - 1)) conv=notrunc status=none
	result=$(use) || rc=$?
	echo "$result"
	((rc == 3)) || die "nightly use ended with $rc, not with a refusal, after a byte of $file changed"
	jq -e --arg file "$file was changed" '.error.code == "refused" and (.error.message | contains($file))' <<< "$result" > /dev/null ||
		die "the refusal does not name $file"
	proved "one byte of $file changed: $(jq -c .error <<< "$result")"
	# the run engine has a check of its own; its run ends as failed, which is what is wanted here
	id=$(DARLING_LAUNCHER_MCP_ALLOW_ACTIONS=1 python3 -I tools/darling-run.py start - --confirm --wait \
		<<< "$(request "$(jq -n --arg exe "$path" '[{id: "changed", exe: $exe, bound_s: 60}]')")" | head -1) || :
	state=$(python3 -I tools/darling-run.py status "$id" --json)
	jq -e --arg file "$file was changed" '.state == "failed" and .install.runtime_files == "changed" and
		(.arms[0].apps[0] | .status == "INVALID" and (.invalid_reason | contains($file)))' <<< "$state" > /dev/null ||
		die "the run engine did not refuse the changed nightly: $state"
	proved "the run engine refused it too: $(jq -c '{state, runtime_files: .install.runtime_files, app: .arms[0].apps[0].status}' <<< "$state")"
}

case ${1:-} in
install) install_newest "$2" ;;
boot) boot ;;
programs) programs ;;
upper) upper "$2" ;;
tamper) tamper "$2" ;;
*) die "unknown command: ${1:-}" ;;
esac
