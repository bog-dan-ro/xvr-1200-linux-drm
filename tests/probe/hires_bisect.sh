#!/bin/sh
# hires_bisect.sh -- reproducer for the composited hang with a client wider than
# 1024: B.QS at 1920x1080 composites one render-node GL window of WxH.
#
#   usage: hires_bisect.sh <tag> [snapshot|texcopy|cpu] [WxH] [frames]
#
#   snapshot  the default path: ABI 1.66 snapshot textures
#   texcopy   WILDCAT_SNAPSHOT=0: the compositor TEXCOPYs the producer's target
#   cpu       WILDCAT_SNAPSHOT=0 WILDCAT_TEXCOPY=0: staged buffer, CPU upload
#
# The variant's environment reaches both B.QS and the client.  The console is
# set to KERN_NOTICE (dmesg -n 5) so the Cheetah handler's ERROR/AFSR/AFAR
# lines reach the serial console if this panics: they print at KERN_WARNING,
# because the handler still thinks the error recoverable when it logs them,
# so dmesg -n 4 hides them as surely as -n 1.
set -eu

TAG=${1:?tag}
VARIANT=${2:-snapshot}
SIZE=${3:-1280x720}
FRAMES=${4:-1000}
SOCK=bqs-hires-$$
MESA_RUN=${MESA_RUN:-/root/wildcat/bench/mesa-run.sh}
BQS_BINARY=${BQS_BINARY:-/root/src/B.QS/build/bqs}
OUT=/root/wildcat/hires-$TAG
BQS_PID=

case $VARIANT in
snapshot) ENV= ;;
texcopy) ENV="WILDCAT_SNAPSHOT=0" ;;
cpu) ENV="WILDCAT_SNAPSHOT=0 WILDCAT_TEXCOPY=0" ;;
*) echo "unknown variant $VARIANT"; exit 2 ;;
esac

export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/0}
export WAYLAND_DISPLAY=$SOCK

cleanup() {
	pkill -TERM -x wcwaylandgl 2>/dev/null || true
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

for p in Xorg bqs ioquake3 quake2 wcwaylandgl; do
	if pgrep -x "$p" >/dev/null; then echo "FAIL: $p is running"; exit 1; fi
done
if dmesg | grep -q 'engine wedged'; then echo "FAIL: the engine is wedged"; exit 1; fi

mkdir -p "$OUT" "$XDG_RUNTIME_DIR"
echo N > /sys/module/printk/parameters/ignore_loglevel
dmesg -n 5
dmesg > "$OUT/dmesg.before"
echo "variant $VARIANT ($ENV) size $SIZE frames $FRAMES module $(cat /sys/module/wildcat_kms/srcversion)" |
	tee "$OUT/summary.txt"
sync
# shellcheck disable=SC2086
env $ENV QT_QPA_PLATFORM=offscreen BQS_DIRECT_PRESENT=1 BQS_PRESENT_TIMING=1 \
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
echo "### $SIZE window, $FRAMES frames, from $(date +%T)" | tee -a "$OUT/summary.txt"
sync
# shellcheck disable=SC2086
timeout -k 5 120 "$MESA_RUN" env $ENV WILDCAT_TRACE=1 /root/wildcat/wcwaylandgl \
	-d -s "$SIZE" -f "$FRAMES" >"$OUT/client.log" 2>&1 </dev/null || true
grep -a '^PASS:' "$OUT/client.log" | tee -a "$OUT/summary.txt" || true
grep -a 'snapshots:\|shared buffers' "$OUT/client.log" | tee -a "$OUT/summary.txt" || true
if dmesg | grep -q 'engine wedged'; then
	echo "WEDGED" | tee -a "$OUT/summary.txt"
	dmesg > "$OUT/dmesg.after"
	exit 1
fi
dmesg > "$OUT/dmesg.after"
echo "survived at $(date +%T)" | tee -a "$OUT/summary.txt"
