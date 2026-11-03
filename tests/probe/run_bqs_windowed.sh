#!/bin/sh
# run_bqs_windowed.sh -- mandatory B.QS WINDOWED game gate.
#
# run_bqs_games.sh proves the fullscreen scanout lease.  Nothing else runs a
# game as an ordinary window, which is what the ABI 1.66 snapshot textures,
# TEXCOPY and the staged CPU fallback exist for -- and the path a desktop user
# sees most.  Start the desktop at 1920x1080, verify a windowed render-node
# client's pixels through the compositor, then run the Quake II and Quake III
# timedemos in 640x480 windows.
#
# Pass: both games complete on the native renderer, no DRAW is refused, B.QS
# composites them (no direct presentation), each producer's snapshot counters
# show frames that skipped staging -- the snapshot path, not a silent fallback
# to the CPU -- and the kernel log gains no failure line.  The fps are
# reported, not gated: this blade drifts across a boot.
#
# usage: run_bqs_windowed.sh <tag>    (X must be down; B.QS takes KMS)
set -eu

TAG=${1:-run}
SOCK=bqs-windowed-gate-$$
W=${WINDOW_W:-640}
H=${WINDOW_H:-480}
MESA_RUN=${MESA_RUN:-/root/wildcat/bench/mesa-run.sh}
if [ -z "${BQS_BINARY:-}" ]; then
	if [ -x /root/src/B.QS/build/bqs ]; then
		BQS_BINARY=/root/src/B.QS/build/bqs
	else
		BQS_BINARY=/usr/bin/bqs
	fi
fi
STATE=${WILDCAT_STATE:-/sys/kernel/debug/dri/0/wildcat_state}
OUT=/tmp/gate_bqs_windowed_$TAG
BQS_LOG=$OUT/bqs.log
BQS_PID=
GAME_PID=

export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/0}
export WAYLAND_DISPLAY=$SOCK

cleanup() {
	[ -z "$GAME_PID" ] || kill -TERM "$GAME_PID" 2>/dev/null || true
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
	echo "      logs: $OUT"
	exit 1
}

# "snapshots: N engine copies (M frames not staged)" from a client's report.
unstaged() {
	sed -n 's/.*snapshots: [0-9]* engine copies (\([0-9]*\) frames not staged).*/\1/p' "$1" |
		tail -1
}

[ -x "$BQS_BINARY" ] || fail "$BQS_BINARY is not executable"
[ -x "$MESA_RUN" ] || fail "$MESA_RUN is not executable"
[ -x /root/wildcat/wcwaylandgl ] || fail "/root/wildcat/wcwaylandgl is absent (make test-deploy)"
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
! dmesg | grep -q 'engine wedged' || fail "the engine is wedged -- power cycle first"

rm -rf "$OUT"
mkdir -p "$OUT" "$XDG_RUNTIME_DIR"
dmesg > "$OUT/dmesg.before"
cp "$STATE" "$OUT/state.before"

echo "### B.QS windowed gate: desktop 1920x1080, Quake II and III in ${W}x${H} windows"
unset BQS_DIRECT_PRESENT
QT_QPA_PLATFORM=offscreen BQS_FULLSCREEN_MODESET=1 \
	BQS_PRESENT_TIMING=1 setsid "$MESA_RUN" "$BQS_BINARY" --kms \
	--size 1920x1080 --wayland-socket-name "$SOCK" >"$BQS_LOG" 2>&1 </dev/null &
BQS_PID=$!
n=0
while ! grep -aq 'B.QS output: 1920 x 1080' "$BQS_LOG" && kill -0 "$BQS_PID" 2>/dev/null &&
      [ $n -lt 80 ]; do
	n=$((n + 1))
	sleep 1
done
grep -aq 'B.QS output: 1920 x 1080' "$BQS_LOG" || fail "B.QS did not start at 1920x1080"
echo "PASS: B.QS owns a 1920x1080 CRTC"

timeout -k 5 60 "$MESA_RUN" env WILDCAT_TRACE=1 /root/wildcat/wcwaylandgl \
	-d -s 640x480 -f 100 >"$OUT/triangle.log" 2>&1 ||
	fail "the windowed render-node client failed"
grep -aq '^PASS: pixels verified' "$OUT/triangle.log" ||
	fail "the windowed client's pixels did not verify through B.QS"
echo "PASS: windowed render-node client, pixels verified through the compositor"

# Yamagi Quake II's gl1 module links libglvnd while this Mesa build has glvnd
# disabled; retain the explicit libGL preload the other game arms use.
Q2DIR=${Q2DIR:-/usr/lib/yamagi-quake2}
Q2DATADIR=${Q2DATADIR:-/usr/share/games/quake2}
Q2PRELOAD=
[ ! -f /root/mesa/b-wildcat/src/glx/libGL.so.1 ] || \
	Q2PRELOAD=/root/mesa/b-wildcat/src/glx/libGL.so.1
mkdir -p "$OUT/q2home/YamagiQ2/baseq2"
setsid "$MESA_RUN" env WILDCAT_NATIVE=1 vblank_mode=0 \
	SDL_VIDEODRIVER=wayland SDL_VIDEO_WAYLAND_MODE_EMULATION=1 YQ2_ALLOW_ROOT=1 \
	XDG_DATA_HOME="$OUT/q2home" LD_PRELOAD="$Q2PRELOAD" \
	sh -c 'cd "$1" && shift && exec stdbuf -oL -eL "$@"' sh "$Q2DIR" \
	./quake2 -datadir "$Q2DATADIR" +set vid_renderer gl1 +set s_initsound 0 \
	+set r_mode -1 +set r_customwidth "$W" +set r_customheight "$H" \
	+set vid_fullscreen 0 +set gl_swapinterval 0 +set gl1_multitexture 1 \
	+set gl1_overbrightbits 0 +set timedemo 1 +demomap demo1.dm2 \
	>"$OUT/q2.log" 2>&1 </dev/null &
GAME_PID=$!
n=0
while kill -0 "$GAME_PID" 2>/dev/null; do
	grep -aqE '[1-9][0-9]* frames, [0-9.]+ seconds' "$OUT/q2.log" && break
	n=$((n + 1))
	[ $n -lt 150 ] || break
	sleep 1
done
grep -aqE '[1-9][0-9]* frames, [0-9.]+ seconds' "$OUT/q2.log" ||
	fail "Quake II did not complete its windowed timedemo"
# SIGTERM lets yquake2 exit through atexit, which prints the driver report.
kill -TERM "$GAME_PID" 2>/dev/null || true
n=0
while kill -0 "$GAME_PID" 2>/dev/null && [ $n -lt 40 ]; do
	n=$((n + 1))
	sleep 0.25
done
kill -KILL "$GAME_PID" 2>/dev/null || true
wait "$GAME_PID" 2>/dev/null || true
GAME_PID=
grep -aq "native draw submission" "$OUT/q2.log" ||
	fail "Quake II did not use the Wildcat native renderer"
sleep 2

timeout -k 5 180 "$MESA_RUN" env WILDCAT_NATIVE=1 vblank_mode=0 \
	SDL_VIDEODRIVER=wayland SDL_VIDEO_WAYLAND_MODE_EMULATION=0 \
	/usr/lib/ioquake3/ioquake3 +set fs_basepath /usr/share/games/quake3 \
	+set fs_homepath "$OUT/q3home" +set cl_renderer opengl1 \
	+set s_initsound 0 +set r_fullscreen 0 +set r_mode -1 \
	+set r_customwidth "$W" +set r_customheight "$H" \
	+set r_ext_multitexture 0 +set timedemo 1 +set nextdemo quit +demo four \
	>"$OUT/q3.log" 2>&1 </dev/null || true
grep -aq '^1260 frames.*seconds' "$OUT/q3.log" ||
	fail "Quake III did not complete its windowed timedemo"
grep -aq "native draw submission" "$OUT/q3.log" ||
	fail "Quake III did not use the Wildcat native renderer"
sleep 2

! grep -aq 'SUBMIT/DRAW failed' "$OUT/q2.log" "$OUT/q3.log" ||
	fail "the kernel refused a windowed game's draw"
! grep -aq 'B.QS direct presentation for' "$BQS_LOG" ||
	fail "a windowed game was presented directly instead of composited"
# A window wider than 1024 gets no snapshot (the stopgap behind
# WC_ENGINE_COPY_MAX_WIDTH): it is staged every frame, by design.
if [ "${WILDCAT_SNAPSHOT:-1}" != 0 ] && [ "$W" -le 1024 ]; then
	q2u=$(unstaged "$OUT/q2.log")
	q3u=$(unstaged "$OUT/q3.log")
	[ "${q2u:-0}" -gt 0 ] ||
		fail "Quake II never skipped staging: B.QS did not sample its snapshots"
	[ "${q3u:-0}" -gt 0 ] ||
		fail "Quake III never skipped staging: B.QS did not sample its snapshots"
fi

cp "$STATE" "$OUT/state.after"
dmesg > "$OUT/dmesg.after"
tail -n +"$(( $(wc -l < "$OUT/dmesg.before") + 1 ))" "$OUT/dmesg.after" > "$OUT/dmesg.delta"
! grep -aEi 'engine wedged|DRAW rejected|ring drain timeout|WARNING:|Oops|BUG:|error trap' \
	"$OUT/dmesg.delta" || fail "the kernel logged a failure during the windowed games"

q2=$(grep -aoE '[0-9]+ frames, [0-9.]+ seconds: [0-9.]+ fps' "$OUT/q2.log" | tail -1)
q3=$(grep -a '^1260 frames.*seconds' "$OUT/q3.log" | tail -1)
echo "PASS: windowed Quake II  $q2; ${q2u:-?} frames not staged"
echo "PASS: windowed Quake III $q3; ${q3u:-?} frames not staged"
