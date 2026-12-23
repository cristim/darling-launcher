#!/bin/bash
# Runs inside Darling: every app of a spec (see spec.py) in turn, in one session.
# Must work with Darling's bash 3.2 and BSD tools. usage: guest.sh SPEC
ulimit -c 0
exec 3< "$1" || exit 2

next() {
	IFS= read -r -d '' tok <&3 || { echo "SPEC-ERROR truncated"; exit 2; }
}
# Always the first part of a pipeline. exec, so that ps is a child of this script, not of a subshell the filter below misses.
processes() { exec ps -axo pid=,ppid=,comm=; }
# The pid and all its descendants, collected before any of them is killed.
tree() {
	ps -axo pid=,ppid= | awk -v root="$1" '{ kids[$2] = kids[$2] " " $1 }
		END { q = root; while (q != "") { n = split(q, a, " "); q = ""
			for (i = 1; i <= n; i++) { print a[i]; q = q kids[a[i]] } } }'
}

next
[ "$tok" = DRSPEC1 ] || { echo "SPEC-ERROR magic"; exit 2; }
first=1
while next; [ "$tok" != end ]; do
	[ "$tok" = app ] || { echo "SPEC-ERROR record"; exit 2; }
	next; id=$tok
	next; exe=$tok
	next; bound=$tok
	next; log=$tok
	next; errlog=$tok
	next; n=$tok; vars=()
	while [ "$n" -gt 0 ]; do next; vars[${#vars[@]}]=$tok; n=$((n - 1)); done
	next; n=$tok; args=()
	while [ "$n" -gt 0 ]; do next; args[${#args[@]}]=$tok; n=$((n - 1)); done

	[ "$first" = 1 ] || sleep 2
	first=0
	echo "START $id $(date +%s)"
	if [ ! -x "$exe" ]; then
		echo "END $id rc=noexec timeout=0 $(date +%s)"
		continue
	fi
	before=$(processes | awk '{ printf "%s ", $1 }')
	(
		[ -z "$errlog" ] || exec 2> "$errlog"
		unset DISPLAY
		for v in ${vars[@]+"${vars[@]}"}; do export "$v"; done
		# Only the engine sets DISPLAY, for an app that draws on X11: the host's wayland names are not for it.
		[ -z "${DISPLAY-}" ] || unset WAYLAND_DISPLAY XDG_RUNTIME_DIR
		exec "$exe" ${args[@]+"${args[@]}"}
	) > "$log" 2>&1 < /dev/null 3<&- &
	pid=$!
	# Never signalled: under Darling a TERM took effect only once the sleep a bash waits for was over, which
	# held every app for its whole bound. It looks for the app itself and ends at most a second after it.
	(
		last=$((SECONDS + bound))
		while kill -0 "$pid" 2>/dev/null; do
			if [ "$SECONDS" -gt "$last" ]; then
				kill -9 $(tree "$pid") 2>/dev/null
				exit 99
			fi
			sleep 1
		done
	) 3<&- &
	watchdog=$!
	wait "$pid"
	rc=$?
	wait "$watchdog"
	watched=$?
	timeout=0
	[ "$watched" = 99 ] && timeout=1
	processes | awk -v old="$before" -v self="$$" -v id="$id" '
		BEGIN { n = split(old, a, " "); for (i = 1; i <= n; i++) seen[a[i]] = 1 }
		!($1 in seen) && $1 != self && $2 != self { pid = $1; $1 = ""; $2 = ""; sub(/^ +/, ""); print "LEFTOVER " id " " pid " " $0 }'
	echo "END $id rc=$rc timeout=$timeout pid=$pid $(date +%s)"
done
