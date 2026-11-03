#!/bin/sh
# run_bqs_games.sh -- mandatory B.QS fullscreen/mode-change game gate.
#
# Start the desktop at 1920x1080, run two Quake III demos in one process with
# a 640x480 -> 1024x768 vid_restart between them, then run the real Quake II
# demo at 1024x768.  A timedemo result alone is not a presentation test: one
# broken implementation completed faster while the monitor retained one old
# frame.  The scanout-lease counters are therefore part of the pass criterion.
#
# usage: run_bqs_games.sh <tag>    (X must be down; B.QS takes KMS)
set -eu

TAG=${1:-run}
SOCK=bqs-game-gate-$$
BQS_SIZE=${BQS_SIZE:-1920x1080}
MESA_RUN=${MESA_RUN:-/root/wildcat/bench/mesa-run.sh}
if [ -z "${BQS_BINARY:-}" ]; then
	if [ -x /root/src/B.QS/build/bqs ]; then
		BQS_BINARY=/root/src/B.QS/build/bqs
	else
		BQS_BINARY=/usr/bin/bqs
	fi
fi
PROBE=${CRTCPROBE:-/root/wildcat/bench/wccrtcprobe}
STATE=${WILDCAT_STATE:-/sys/kernel/debug/dri/0/wildcat_state}
BQS_LOG=/tmp/gate_bqs_games_bqs_$TAG.log
Q3_LOG=/tmp/gate_bqs_q3_$TAG.log
Q2_LOG=/tmp/gate_bqs_q2_$TAG.log
BQS_PID=

export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/0}
export WAYLAND_DISPLAY=$SOCK

cleanup() {
	pkill -TERM -x ioquake3 2>/dev/null || true
	pkill -TERM -x quake2 2>/dev/null || true
	[ -n "$BQS_PID" ] && kill "$BQS_PID" 2>/dev/null || true
	n=0
	while [ -n "$BQS_PID" ] && kill -0 "$BQS_PID" 2>/dev/null && [ $n -lt 40 ]; do
		n=$((n + 1))
		sleep 0.25
	done
	rm -f "$XDG_RUNTIME_DIR/$SOCK"
}
trap cleanup EXIT

fail() {
	echo "FAIL: $*"
	echo "      B.QS log: $BQS_LOG"
	echo "      Q3 log:   $Q3_LOG"
	echo "      Q2 log:   $Q2_LOG"
	exit 1
}

lease_field() {
	field=$1
	awk -v field="$field" '
		/^scanout_lease/ {
			for (i = 1; i < NF; i++)
				if ($i == field) { print $(i + 1); exit }
		}' "$STATE"
}

crtc_mode() {
	"$PROBE" /dev/dri/card0 2>/dev/null |
		sed -n 's/.*mode="\([0-9][0-9]*x[0-9][0-9]*\)".*/\1/p' | head -1
}

wait_mode() {
	expected=$1
	n=0
	while [ "$(crtc_mode)" != "$expected" ] && [ $n -lt 40 ]; do
		n=$((n + 1))
		sleep 0.25
	done
	[ "$(crtc_mode)" = "$expected" ]
}

[ -x "$BQS_BINARY" ] || fail "$BQS_BINARY is not executable"
[ -x "$MESA_RUN" ] || fail "$MESA_RUN is not executable"
[ -x "$PROBE" ] || fail "$PROBE is not executable"
[ -r "$STATE" ] || fail "$STATE is not readable"
if pgrep -x Xorg >/dev/null; then
	fail "X is up -- B.QS needs DRM master"
fi
if pgrep -x bqs >/dev/null; then
	fail "another B.QS instance is already running"
fi
if pgrep -x ioquake3 >/dev/null || pgrep -x quake2 >/dev/null; then
	fail "a game client is already running"
fi

mkdir -p "$XDG_RUNTIME_DIR"
rm -f "$BQS_LOG" "$Q3_LOG" "$Q2_LOG" "$XDG_RUNTIME_DIR/$SOCK"
dmesg -c >/dev/null 2>&1 || true

echo "### B.QS game gate: desktop $BQS_SIZE, Q3 640x480 -> 1024x768, Q2 1024x768"
unset BQS_DIRECT_PRESENT
QT_QPA_PLATFORM=offscreen BQS_FULLSCREEN_MODESET=1 \
	setsid "$MESA_RUN" "$BQS_BINARY" --kms --size "$BQS_SIZE" \
	--wayland-socket-name "$SOCK" >"$BQS_LOG" 2>&1 </dev/null &
BQS_PID=$!

n=0
while [ ! -S "$XDG_RUNTIME_DIR/$SOCK" ] && kill -0 "$BQS_PID" 2>/dev/null && [ $n -lt 80 ]; do
	n=$((n + 1))
	sleep 0.25
done
[ -S "$XDG_RUNTIME_DIR/$SOCK" ] || fail "B.QS did not create $SOCK"
n=0
while ! grep -aq 'B.QS output:' "$BQS_LOG" && kill -0 "$BQS_PID" 2>/dev/null && [ $n -lt 40 ]; do
	n=$((n + 1))
	sleep 0.25
done
wait_mode "$BQS_SIZE" || fail "B.QS started at $(crtc_mode), expected $BQS_SIZE"
grep -aq "B.QS output: 1920 x 1080" "$BQS_LOG" ||
	fail "B.QS did not report a 1920x1080 output"
grep -aq "B.QS direct presentation available" "$BQS_LOG" ||
	fail "direct presentation is unavailable"
echo "PASS: B.QS owns a $BQS_SIZE CRTC"

q3_presented_before=$(lease_field presented)
q3_acquired_before=$(lease_field acquired)
if ! timeout -k 5 170 /root/wildcat/bench/q3resize.sh >"$Q3_LOG" 2>&1; then
	tail -20 "$Q3_LOG"
	fail "Quake III resolution-change run failed"
fi
q3_results=$(grep -ac '^1260 frames.*seconds' "$Q3_LOG" || true)
[ "$q3_results" = 2 ] || fail "Quake III produced $q3_results complete demos, expected 2"
grep -aq "GL_RENDERER.*Wildcat" "$Q3_LOG" ||
	grep -aq "native draw submission" "$Q3_LOG" ||
	fail "Quake III did not use the Wildcat native renderer"
! grep -aq "SUBMIT/DRAW failed" "$Q3_LOG" || fail "the kernel refused a Quake III draw"
sleep 1
q3_presented_after=$(lease_field presented)
q3_acquired_after=$(lease_field acquired)
q3_presented=$((q3_presented_after - q3_presented_before))
q3_acquired=$((q3_acquired_after - q3_acquired_before))
[ $q3_presented -ge 2000 ] ||
	fail "Quake III completed but only $q3_presented frames reached the scanout lease"
[ $q3_acquired -ge 2 ] ||
	fail "Quake III did not reacquire the lease across vid_restart ($q3_acquired acquisitions)"
grep -aq 'fullscreen true.*QSize(640, 480)' "$BQS_LOG" ||
	fail "B.QS did not observe Quake III at 640x480"
grep -aq 'fullscreen true.*QSize(1024, 768)' "$BQS_LOG" ||
	fail "B.QS did not observe Quake III at 1024x768"
[ "$(lease_field active)" = 0 ] || fail "Quake III left the scanout lease active"
wait_mode "$BQS_SIZE" || fail "desktop did not return to $BQS_SIZE after Quake III"
echo "PASS: Quake III changed 640x480 -> 1024x768; $q3_presented frames presented, $q3_acquired leases"
grep -a '^1260 frames.*seconds' "$Q3_LOG" | sed 's/^/  /'

# Yamagi Quake II's gl1 module links libglvnd while this Mesa build has glvnd
# disabled, so retain the explicit libGL preload used by the X gate.
Q2DIR=${Q2DIR:-/usr/lib/yamagi-quake2}
Q2BIN=${Q2BIN:-$Q2DIR/quake2}
Q2DATADIR=${Q2DATADIR:-/usr/share/games/quake2}
Q2XDG=${Q2XDG:-/root/wildcat/q2home-bqs-$TAG}
Q2PRELOAD=
[ ! -f /root/mesa/b-wildcat/src/glx/libGL.so.1 ] || \
	Q2PRELOAD=/root/mesa/b-wildcat/src/glx/libGL.so.1
mkdir -p "$Q2XDG/YamagiQ2/baseq2"
cat "$Q2DATADIR"/baseq2/*.pak >/dev/null 2>&1 || true

q2_presented_before=$(lease_field presented)
q2_acquired_before=$(lease_field acquired)
setsid "$MESA_RUN" env WILDCAT_NATIVE=1 vblank_mode=0 \
	SDL_VIDEODRIVER=wayland SDL_VIDEO_WAYLAND_MODE_EMULATION=1 YQ2_ALLOW_ROOT=1 \
	XDG_DATA_HOME="$Q2XDG" LD_PRELOAD="$Q2PRELOAD" \
	sh -c 'cd "$1" && shift && exec stdbuf -oL -eL "$@"' sh "$Q2DIR" \
	"$Q2BIN" -datadir "$Q2DATADIR" +set vid_renderer gl1 +set s_initsound 0 \
	+set r_mode -1 +set r_customwidth 1024 +set r_customheight 768 \
	+set vid_fullscreen 1 +set gl_swapinterval 0 +set gl1_multitexture 1 \
	+set gl1_overbrightbits 0 +set timedemo 1 +demomap demo1.dm2 \
	>"$Q2_LOG" 2>&1 </dev/null &
Q2_PID=$!

n=0
while kill -0 "$Q2_PID" 2>/dev/null; do
	grep -aqE '^[1-9][0-9]* frames,.*seconds:.*fps' "$Q2_LOG" && break
	n=$((n + 1))
	[ $n -lt 90 ] || break
	sleep 1
done
if ! grep -aqE '^[1-9][0-9]* frames,.*seconds:.*fps' "$Q2_LOG"; then
	tail -20 "$Q2_LOG"
	fail "Quake II did not complete its timedemo"
fi
kill -TERM "$Q2_PID" 2>/dev/null || true
n=0
while kill -0 "$Q2_PID" 2>/dev/null && [ $n -lt 20 ]; do
	n=$((n + 1))
	sleep 0.25
done
kill -KILL "$Q2_PID" 2>/dev/null || true
wait "$Q2_PID" 2>/dev/null || true

grep -aq "GL_RENDERER.*Wildcat" "$Q2_LOG" ||
	grep -aq "native draw submission" "$Q2_LOG" ||
	fail "Quake II did not use the Wildcat native renderer"
! grep -aq "compositor lacks support for.*zwp_relative_pointer_manager_v1" "$Q2_LOG" ||
	fail "B.QS did not advertise relative-pointer support to Quake II"
! grep -aq "SUBMIT/DRAW failed" "$Q2_LOG" || fail "the kernel refused a Quake II draw"
sleep 1
q2_presented_after=$(lease_field presented)
q2_acquired_after=$(lease_field acquired)
q2_presented=$((q2_presented_after - q2_presented_before))
q2_acquired=$((q2_acquired_after - q2_acquired_before))
[ $q2_presented -ge 500 ] ||
	fail "Quake II completed but only $q2_presented frames reached the scanout lease"
[ $q2_acquired -ge 1 ] || fail "Quake II never acquired the scanout lease"
[ "$(lease_field active)" = 0 ] || fail "Quake II left the scanout lease active"
wait_mode "$BQS_SIZE" || fail "desktop did not return to $BQS_SIZE after Quake II"
if dmesg | grep -aqE 'engine wedged|DRAW rejected|ring drain timeout'; then
	dmesg | grep -aE 'engine wedged|DRAW rejected|ring drain timeout' | tail -5
	fail "the kernel reported a rendering failure"
fi
echo "PASS: Quake II presented $q2_presented frames through $q2_acquired lease(s)"
grep -aE '^[1-9][0-9]* frames,.*seconds:.*fps' "$Q2_LOG" | sed 's/^/  /'
echo "PASS: B.QS fullscreen game gate; desktop restored to $(crtc_mode)"
