#!/bin/sh
# Compare the same Quake III timedemo at 1280x720 and 1024x768 through
# B.QS's fullscreen scanout lease. Start with Xorg down and an idle engine.
# Q3_SIZES="1024x768 1280x720" reverses the order for a second run.
set -eu

TAG=${1:-run}
OUT=/root/wildcat/q3fullscreen-$TAG
SOCK=q3full-$$
MESA_RUN=${MESA_RUN:-/root/wildcat/bench/mesa-run.sh}
BQS_BINARY=${BQS_BINARY:-/root/src/B.QS/build/bqs}
STATE=${WILDCAT_STATE:-/sys/kernel/debug/dri/0/wildcat_state}
BQS_PID=

export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/0}
export WAYLAND_DISPLAY=$SOCK

cleanup() {
	[ -n "$BQS_PID" ] && kill "$BQS_PID" 2>/dev/null || true
	n=0
	while [ -n "$BQS_PID" ] && kill -0 "$BQS_PID" 2>/dev/null && [ "$n" -lt 40 ]; do
		n=$((n + 1))
		sleep 0.25
	done
	rm -f "$XDG_RUNTIME_DIR/$SOCK"
	sync
}
trap cleanup EXIT

for p in Xorg bqs ioquake3 quake2; do
	pgrep -x "$p" >/dev/null && { echo "FAIL: $p is running"; exit 1; }
done
dmesg | grep -q 'engine wedged' && { echo 'FAIL: engine wedged'; exit 1; }
grep -h cg_csr /sys/kernel/debug/dri/*/wildcat_engine 2>/dev/null |
	grep -q 'idle, no request error' || { echo 'FAIL: engine not idle'; exit 1; }

mkdir -p "$OUT" "$XDG_RUNTIME_DIR"
dmesg > "$OUT/dmesg.before"
printf 'module %s; width %s; quiet IRQ %s\n' \
	"$(cat /sys/module/wildcat_kms/srcversion)" \
	"$(cat /sys/module/wildcat_kms/parameters/engine_copy_max_width)" \
	"$(cat /sys/module/wildcat_kms/parameters/texcopy_quiet_irq)" |
	tee "$OUT/summary.txt"
sync

QT_QPA_PLATFORM=offscreen BQS_DIRECT_PRESENT=1 BQS_FULLSCREEN_MODESET=1 \
	setsid "$MESA_RUN" "$BQS_BINARY" --kms --size 1920x1080 \
	--wayland-socket-name "$SOCK" >"$OUT/bqs.log" 2>&1 </dev/null &
BQS_PID=$!
n=0
while ! grep -aq 'B.QS output: 1920 x 1080' "$OUT/bqs.log"; do
	kill -0 "$BQS_PID" 2>/dev/null || { echo 'FAIL: B.QS exited'; exit 1; }
	n=$((n + 1)); [ "$n" -lt 80 ] || { echo 'FAIL: B.QS did not start'; exit 1; }
	sleep 1
done
sleep 3

for SIZE in ${Q3_SIZES:-1280x720 1024x768}; do
	W=${SIZE%x*}
	H=${SIZE#*x}
	set +e
	timeout -k 5 180 "$MESA_RUN" env WILDCAT_NATIVE=1 vblank_mode=0 \
		SDL_VIDEODRIVER=wayland SDL_VIDEO_WAYLAND_MODE_EMULATION=1 \
		/usr/lib/ioquake3/ioquake3 +set fs_basepath /usr/share/games/quake3 \
		+set fs_homepath "$OUT/q3home-$SIZE" +set cl_renderer opengl1 \
		+set s_initsound 0 +set r_fullscreen 1 +set r_mode -1 \
		+set r_customwidth "$W" +set r_customheight "$H" \
		+set r_ext_multitexture 0 +set timedemo 1 \
		+set nextdemo quit +demo four >"$OUT/q3-$SIZE.log" 2>&1 </dev/null
	RC=$?
	set -e
	RESULT=$(grep -a '^1260 frames.*seconds' "$OUT/q3-$SIZE.log" | tail -1)
	if [ "$RC" -ne 0 ] || [ -z "$RESULT" ] || dmesg | grep -q 'engine wedged'; then
		echo "FAIL: $SIZE exit $RC" | tee -a "$OUT/summary.txt"
		dmesg > "$OUT/dmesg.after"
		exit 1
	fi
	printf '%s: %s\n' "$SIZE" "$RESULT" | tee -a "$OUT/summary.txt"
	sleep 2
done

grep -aq 'fullscreen true.*QSize(1280, 720)' "$OUT/bqs.log" || {
	echo 'FAIL: 1280x720 was not fullscreen' | tee -a "$OUT/summary.txt"
	exit 1
}
grep -aq 'fullscreen true.*QSize(1024, 768)' "$OUT/bqs.log" || {
	echo 'FAIL: 1024x768 was not fullscreen' | tee -a "$OUT/summary.txt"
	exit 1
}
grep '^scanout_lease' "$STATE" > "$OUT/scanout_lease.txt"
dmesg > "$OUT/dmesg.after"
echo 'PASS: both fullscreen demos completed through B.QS' | tee -a "$OUT/summary.txt"
