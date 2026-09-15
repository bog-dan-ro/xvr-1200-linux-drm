#!/bin/sh
# SPDX-License-Identifier: MIT
# Interactive fullscreen Quake III launcher for the production Wildcat stack.
#
# Use the canonical game mode and restore the desktop afterwards.  The mode
# transition is part of normal fullscreen use and therefore must stay tested;
# see docs/12-buffers-and-presentation.md sections 12.2.4 and 12.10.5.
set -u

DISPLAY=${DISPLAY:-:1}
export DISPLAY
LOGDIR=${WILDCAT_GAME_LOGDIR:-/root/games/logs}
HELPER=${WILDCAT_Q3_HELPER:-/root/q3run1.sh}
Q3DIR=${Q3DIR:-/root/games/ioqauke3/ioq3/b/RelWithDebInfo}

pgrep -x Xorg >/dev/null || {
	echo "quake3-wildcat: Xorg is not running on $DISPLAY" >&2
	exit 1
}
test -x "$HELPER" || {
	echo "quake3-wildcat: missing $HELPER" >&2
	exit 1
}
test -x "$Q3DIR/ioquake3" || {
	echo "quake3-wildcat: missing $Q3DIR/ioquake3" >&2
	exit 1
}

exec 9>/var/lock/wildcat-bench.lock
flock -n 9 || {
	echo "quake3-wildcat: another graphics test or game holds the lock" >&2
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
	echo "quake3-wildcat: cannot determine the active X mode" >&2
	exit 1
	;;
esac
mode=${current%@*}
rate=${current#*@}
game_width=${Q3W:-1024}
game_height=${Q3H:-768}

mkdir -p "$LOGDIR"
stamp=$(date -u +%Y%m%dT%H%M%SZ)
log=$LOGDIR/quake3-wildcat-$stamp.log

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
	echo "quake3-wildcat: log kept at $log"
	exit "$rc"
}
trap finish EXIT HUP INT TERM

quality='+set r_colorbits 32 +set r_texturebits 32 +set r_depthbits 24'
quality="$quality +set r_picmip 0 +set r_vertexLight 0 +set r_lodbias 0"
quality="$quality +set r_subdivisions 4 +set r_detailtextures 1"
quality="$quality +set r_fastsky 0 +set r_textureMode GL_LINEAR_MIPMAP_LINEAR"
quality="$quality +set r_swapInterval 0 +set com_maxfps 0 +set cg_drawFPS 1"
quality="$quality +set vm_cgame 0 +set vm_game 0 +set vm_ui 0"

{
	echo "=== quake3-wildcat $stamp"
	echo "display=$DISPLAY mode=$mode rate=$rate"
	sha256sum /root/wildcat/wildcat_kms.ko "$HELPER" "$Q3DIR/ioquake3"
	echo "srcversion=$(cat /sys/module/wildcat_kms/srcversion 2>/dev/null || echo unavailable)"
} >"$log"

echo "Starting fullscreen Quake III at ${game_width}x${game_height}; desktop is $mode@$rate"
echo "Output is recorded in $log"
rc=0
Q3DIR=$Q3DIR Q3W=$game_width Q3H=$game_height Q3MTX=1 \
	Q3GAME="+set com_basegame baseq3 $quality $*" \
	"$HELPER" >>"$log" 2>&1 || rc=$?
exit "$rc"
