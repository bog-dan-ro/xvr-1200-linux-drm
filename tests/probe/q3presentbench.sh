#!/bin/sh
# One controlled presentation timedemo using installed Mesa (no mesa-run.sh).
# The caller owns the X server / compositor and must stop concurrent builds.
# Usage: sh q3presentbench.sh x11|wayland /absolute/log-prefix
set -eu
BACKEND=${1:?x11 or wayland}
PREFIX=${2:?absolute log prefix}
case "$BACKEND" in x11|wayland) ;; *) exit 2;; esac
case "$PREFIX" in /*) ;; *) exit 2;; esac
if pgrep -x ioquake3 >/dev/null; then
	echo 'REFUSED: a game is already running' >&2
	exit 1
fi
unset LD_LIBRARY_PATH LIBGL_DRIVERS_PATH GBM_BACKENDS_PATH
export DISPLAY=:1 XDG_RUNTIME_DIR=/run/user/0 WAYLAND_DISPLAY=bqs-0
export SDL_VIDEODRIVER=$BACKEND SDL_VIDEO_WAYLAND_MODE_EMULATION=1
export WILDCAT_NATIVE=1 vblank_mode=0
if [ "$BACKEND" = x11 ]; then
	sh /root/wildcat/bench/screenmode.sh 1024x768 75.03
else
	pgrep -x bqs >/dev/null || { echo 'REFUSED: no BQS'; exit 1; }
fi
STATE=/sys/kernel/debug/dri/0/wildcat_state
state_value() {
	file=$1
	row=$2
	field=$3
	awk -v row="$row" -v field="$field" '
		$1 == row {
			if (field == "") { print $2; exit }
			for (i = 1; i < NF; i++)
				if ($i == field) { print $(i + 1); exit }
		}' "$file"
}
{
	printf 'kernel: '
	uname -r
	printf 'module: '
	cat /sys/module/wildcat_kms/srcversion
	for parameter in indirect_exec present_copy target_switch_queued swap_queue swap_async; do
		printf '%s: ' "$parameter"
		cat "/sys/module/wildcat_kms/parameters/$parameter" 2>/dev/null || true
	done
	if [ "$BACKEND" = wayland ]; then
		BQS_PID=$(pgrep -x bqs)
		printf 'compositor: '
		readlink "/proc/$BQS_PID/exe"
		cat "/proc/$BQS_PID/maps"
	fi
} >"$PREFIX-stack.log"
cat "$STATE" >"$PREFIX-before.log"
cat /usr/share/games/quake3/baseq3/*.pk3 >/dev/null
set -- /usr/lib/ioquake3/ioquake3 \
	+set fs_basepath /usr/share/games/quake3 \
	+set fs_homepath /root/wildcat/q3home \
	+set cl_renderer opengl1 +set s_initsound 0 +set vm_cgame 0 \
	+set r_fullscreen 1 +set r_mode -1 \
	+set r_customwidth 1024 +set r_customheight 768 \
	+set r_displayRefresh 75 +set r_swapInterval 0 \
	+set r_ext_multitexture 0 +set r_colorbits 32 \
	+set r_texturebits 32 +set r_depthbits 24 +set r_picmip 0 \
	+set r_textureMode GL_LINEAR_MIPMAP_LINEAR \
	+set timedemo 1 +set nextdemo quit +demo four
if [ -n "${Q3_RUNNER:-}" ]; then
	set -- "$Q3_RUNNER" "$@"
fi
timeout -k 5 150 "$@" >"$PREFIX-client.log" 2>&1 </dev/null &
RUN_PID=$!
sleep 5
GAME_PID=$(pgrep -x ioquake3 || true)
if [ -n "$GAME_PID" ]; then
	cat "/proc/$GAME_PID/maps" >"$PREFIX-maps.log"
	/root/wildcat/bench/wccrtcprobe /dev/dri/card0 >"$PREFIX-crtc.log" 2>&1 || true
fi
STATUS=0
wait "$RUN_PID" || STATUS=$?
cat "$STATE" >"$PREFIX-after.log"
dmesg >"$PREFIX-dmesg.log"
echo "### $BACKEND exit=$STATUS"
grep -aE 'GL_RENDERER|frames.*seconds|of .*wall|SWAP split|SUBMIT/DRAW failed|RENDER_TARGET/CREATE|texture residency' "$PREFIX-client.log" || true
exec_before=$(state_value "$PREFIX-before.log" execute_tables "")
exec_after=$(state_value "$PREFIX-after.log" execute_tables "")
present_before=$(state_value "$PREFIX-before.log" scanout_lease presented)
present_after=$(state_value "$PREFIX-after.log" scanout_lease presented)
: "${exec_before:=0}" "${exec_after:=0}" "${present_before:=0}" "${present_after:=0}"
echo "### kernel delta: execute-table updates +$((exec_after - exec_before)); lease presentations +$((present_after - present_before))"
[ "$STATUS" = 0 ]
grep -aq 'frames.*seconds' "$PREFIX-client.log"
grep -aq 'cgame.so) found vmMain' "$PREFIX-client.log"
