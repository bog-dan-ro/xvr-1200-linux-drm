#!/bin/sh
# Render-node, game-free wide-copy reproducer.  Start with X down and a
# healthy engine.  WCWL_SNAPSHOT_WIDE=1 exercises producer SNAPSHOT_COPY;
# WCWL_SNAPSHOT_WIDE=0 tests B.QS's consumer TEXCOPY at the driver's limit.
set -eu

TAG=${1:-run}
FRAMES=${WCWL_FRAMES:-500}
SIZE=${WCWL_SIZE:-1280x720}
WCWL_TIMEOUT_S=${WCWL_TIMEOUT_S:-300}
SOCK=wcwl-complex-$$
OUT=/root/wildcat/wcwayland-complex-$TAG
MESA_RUN=${MESA_RUN:-/root/wildcat/bench/mesa-run.sh}
BQS_BINARY=${BQS_BINARY:-/root/src/B.QS/build/bqs}
CLIENT=${WCWL_CLIENT:-/root/wildcat/wcwaylandgl-complex}
DEPTH_OPT=-d
[ "${WCWL_STENCIL:-0}" = 1 ] && DEPTH_OPT=-z
BQS_PID=

export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/0}
export WAYLAND_DISPLAY=$SOCK
if [ "${WCWL_SNAPSHOT_WIDE+x}" ]; then
	export WILDCAT_SNAPSHOT_WIDE=$WCWL_SNAPSHOT_WIDE
else
	unset WILDCAT_SNAPSHOT_WIDE
fi

cleanup() {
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

for p in Xorg bqs ioquake3 quake2; do
	if pgrep -x "$p" >/dev/null; then echo "FAIL: $p is running"; exit 1; fi
done
if dmesg | grep -q 'engine wedged'; then echo 'FAIL: engine wedged'; exit 1; fi
if ! grep -h cg_csr /sys/kernel/debug/dri/*/wildcat_engine 2>/dev/null |
	grep -q 'idle, no request error'; then
	echo 'FAIL: engine not idle'; exit 1
fi

mkdir -p "$OUT" "$XDG_RUNTIME_DIR"
dmesg > "$OUT/dmesg.before"
printf 'module %s; width limit %s; frames %s\n' \
	"$(cat /sys/module/wildcat_kms/srcversion)" \
	"$(cat /sys/module/wildcat_kms/parameters/engine_copy_max_width)" \
	"$FRAMES" | tee "$OUT/summary.txt"
sync

QT_QPA_PLATFORM=offscreen BQS_DIRECT_PRESENT=${WCWL_DIRECT_PRESENT:-1} BQS_PRESENT_TIMING=1 \
	WILDCAT_TRACE=${BQS_TRACE:-0} \
	setsid "$MESA_RUN" "$BQS_BINARY" --kms --size 1920x1080 \
	--wayland-socket-name "$SOCK" >"$OUT/bqs.log" 2>&1 </dev/null &
BQS_PID=$!
n=0
while ! grep -aq 'B.QS output: 1920 x 1080' "$OUT/bqs.log"; do
	kill -0 "$BQS_PID" 2>/dev/null || { echo 'FAIL: B.QS exited'; exit 1; }
	n=$((n + 1)); [ $n -lt 80 ] || { echo 'FAIL: B.QS did not start'; exit 1; }
	sleep 1
done
sleep 3

set +e
timeout -k 5 "$WCWL_TIMEOUT_S" "$MESA_RUN" env WILDCAT_NATIVE=1 \
	WILDCAT_TRACE=${WCWL_TRACE:-0} \
	WCWL_FRAME_PAUSE_US=${WCWL_PAUSE_US:-0} \
	WCWL_COMPLEX_TEXTURE=${WCWL_TEX:-1} \
	WCWL_COMPLEX_BLEND=${WCWL_BLEND:-1} \
	WCWL_COMPLEX_DEPTH=${WCWL_DEPTH:-1} \
	WCWL_COMPLEX_QUADS=${WCWL_QUADS:-192} \
	WCWL_COMPLEX_DRAW=1 "$CLIENT" "$DEPTH_OPT" -s "$SIZE" -f "$FRAMES" \
	>"$OUT/client.log" 2>&1
RC=$?
set -e
dmesg > "$OUT/dmesg.after"
if [ "$RC" -ne 0 ] || dmesg | grep -q 'engine wedged'; then
	printf 'FAIL: client exit %s; wedge %s\n' "$RC" \
		"$(dmesg | grep -c 'engine wedged' || true)" | tee -a "$OUT/summary.txt"
	exit 1
fi
grep -a 'PASS: .* frames swapped\|PASS: pixels verified' "$OUT/client.log" |
	tee -a "$OUT/summary.txt"
echo 'PASS: complex render-node copy run' | tee -a "$OUT/summary.txt"
