#!/bin/sh
# q3win_loop.sh -- wedge reproducer: one B.QS desktop, windowed Quake III
# timedemos in a loop, stopping at the first failure.
#
#   usage: q3win_loop.sh <tag> [runs]      (X down; env reaches B.QS and Quake,
#                                           e.g. WILDCAT_TEX_ROWS=0)
#
# Every run is gated on a healthy engine first: never start work on a wedged
# card (see the breadcrumb note) -- that is how one wedge became a cascade.
set -eu

TAG=${1:-run}
RUNS=${2:-6}
Q3_TIMEOUT=${Q3_TIMEOUT:-180}
W=${WINDOW_W:-640}
H=${WINDOW_H:-480}
SOCK=bqs-q3win-$$
MESA_RUN=${MESA_RUN:-/root/wildcat/bench/mesa-run.sh}
BQS_BINARY=${BQS_BINARY:-/root/src/B.QS/build/bqs}
OUT=/root/wildcat/q3win-$TAG
BQS_PID=

export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/0}
export WAYLAND_DISPLAY=$SOCK

cleanup() {
	pkill -TERM -x ioquake3 2>/dev/null || true
	[ -n "$BQS_PID" ] && kill "$BQS_PID" 2>/dev/null || true
	n=0
	while [ -n "$BQS_PID" ] && kill -0 "$BQS_PID" 2>/dev/null && [ $n -lt 40 ]; do
		n=$((n + 1))
		sleep 0.25
	done
	rm -f "$XDG_RUNTIME_DIR/$SOCK"
	sync
}
trap cleanup EXIT

wedged() { dmesg | grep -q 'engine wedged'; }

for p in Xorg bqs ioquake3 quake2; do
	if pgrep -x "$p" >/dev/null; then echo "FAIL: $p is running"; exit 1; fi
done
if wedged; then echo "FAIL: the engine is wedged -- power cycle first"; exit 1; fi

mkdir -p "$OUT" "$XDG_RUNTIME_DIR"
echo N > /sys/module/printk/parameters/ignore_loglevel
dmesg -n 1
dmesg > "$OUT/dmesg.before"
env | grep -E '^WILDCAT_' > "$OUT/arm.env" || true
echo "module $(cat /sys/module/wildcat_kms/srcversion); $(tr '\n' ' ' < "$OUT/arm.env")" |
	tee "$OUT/summary.txt"
sync
QT_QPA_PLATFORM=offscreen BQS_DIRECT_PRESENT=1 BQS_PRESENT_TIMING=1 \
	setsid "$MESA_RUN" "$BQS_BINARY" --kms --size 1920x1080 \
	--wayland-socket-name "$SOCK" >"$OUT/bqs.log" 2>&1 </dev/null &
BQS_PID=$!
n=0
while ! grep -aq 'B.QS output: 1920 x 1080' "$OUT/bqs.log"; do
	kill -0 "$BQS_PID" 2>/dev/null || { echo "FAIL: B.QS exited"; exit 1; }
	n=$((n + 1)); [ $n -lt 80 ] || { echo "FAIL: B.QS did not start"; exit 1; }
	sleep 1
done
sleep 3

i=0
while [ $i -lt "$RUNS" ]; do
	i=$((i + 1))
	if wedged; then echo "run $i: engine wedged -- stopping" | tee -a "$OUT/summary.txt"; exit 1; fi
	sync
	timeout -k 5 "$Q3_TIMEOUT" "$MESA_RUN" env WILDCAT_NATIVE=1 vblank_mode=0 \
		SDL_VIDEODRIVER=wayland SDL_VIDEO_WAYLAND_MODE_EMULATION=0 \
		/usr/lib/ioquake3/ioquake3 +set fs_basepath /usr/share/games/quake3 \
		+set fs_homepath "$OUT/q3home" +set cl_renderer opengl1 \
		+set s_initsound 0 +set r_fullscreen 0 +set r_mode -1 \
		+set r_customwidth "$W" +set r_customheight "$H" \
		+set r_ext_multitexture 0 +set timedemo 1 +set nextdemo quit +demo four \
		>"$OUT/q3-$i.log" 2>&1 </dev/null || true
	res=$(grep -a '^1260 frames.*seconds' "$OUT/q3-$i.log" | tail -1)
	if [ -z "$res" ] || wedged; then
		echo "run $i: FAILED ($(grep -ac 'failed: Input/output error' "$OUT/q3-$i.log") EIO lines)" |
			tee -a "$OUT/summary.txt"
		dmesg > "$OUT/dmesg.after"
		exit 1
	fi
	echo "run $i: $res" | tee -a "$OUT/summary.txt"
	sleep 2
done
dmesg > "$OUT/dmesg.after"
echo "PASS: $RUNS windowed Quake III runs" | tee -a "$OUT/summary.txt"
