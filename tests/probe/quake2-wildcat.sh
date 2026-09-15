#!/bin/sh
# SPDX-License-Identifier: MIT
# Interactive fullscreen yquake2 launcher for the production Wildcat stack.
#
# Use the canonical game mode and restore the desktop afterwards.  The mode
# transition is part of normal fullscreen use and therefore must stay tested;
# see docs/12-buffers-and-presentation.md sections 12.2.4 and 12.10.5.
set -u

DISPLAY=${DISPLAY:-:1}
export DISPLAY
LOGDIR=${WILDCAT_GAME_LOGDIR:-/root/games/logs}
HELPER=${WILDCAT_Q2_HELPER:-/root/wildcat/bench/q2run1.sh}

pgrep -x Xorg >/dev/null || {
	echo "quake2-wildcat: Xorg is not running on $DISPLAY" >&2
	exit 1
}
test -x "$HELPER" || {
	echo "quake2-wildcat: missing $HELPER" >&2
	exit 1
}

exec 9>/var/lock/wildcat-bench.lock
flock -n 9 || {
	echo "quake2-wildcat: another graphics test or game holds the lock" >&2
	exit 1
}

current=$(xrandr --current 2>/dev/null | awk '
	/\*/ {
		for (i = 2; i <= NF; i++) {
			if ($i ~ /\*/) {
				rate = $i
				sub(/[*+]+/, "", rate)
				print $1 "@" rate
				exit
			}
		}
	}')
case "$current" in
*x*@*) ;;
*)
	echo "quake2-wildcat: cannot determine the active X mode" >&2
	exit 1
	;;
esac
mode=${current%@*}
rate=${current#*@}
game_width=${Q2W:-1280}
game_height=${Q2H:-720}

mkdir -p "$LOGDIR"
stamp=$(date -u +%Y%m%dT%H%M%SZ)
log=$LOGDIR/quake2-wildcat-$stamp.log

restore_mode()
{
	if pgrep -x Xorg >/dev/null 2>&1; then
		DISPLAY=$DISPLAY /root/wildcat/bench/screenmode.sh \
			"$mode" "$rate" >>"$log" 2>&1 || true
	fi
}

finish()
{
	rc=$?
	trap - EXIT HUP INT TERM
	restore_mode
	echo "quake2-wildcat: log kept at $log"
	exit "$rc"
}
trap finish EXIT HUP INT TERM

{
	echo "=== quake2-wildcat $stamp"
	echo "display=$DISPLAY mode=$mode rate=$rate"
	sha256sum /root/wildcat/wildcat_kms.ko "$HELPER"
	echo "srcversion=$(cat /sys/module/wildcat_kms/srcversion 2>/dev/null || echo unavailable)"
} >"$log"

echo "Starting fullscreen Quake II at ${game_width}x${game_height}; desktop is $mode@$rate"
echo "Output is recorded in $log"
rc=0
Q2W=$game_width Q2H=$game_height \
	Q2ARGS="+set gl1_multitexture 1 +set gl1_overbrightbits 0 +set cl_showfps 1 $*" \
	"$HELPER" >>"$log" 2>&1 || rc=$?
exit "$rc"
