#!/bin/bash
# Lab-only, one GPU workload at a time. Health monitoring reads RAM only.
set -eu
arm=${1:?sync or wayland}
tag=${2:?tag}
out=/root/wildcat/$tag
health=/sys/kernel/debug/dri/0/wildcat_health
ko=/root/wildcat/wildcat_kms.ko
mkdir -p "$out"
pkill -x Xorg || true
while pgrep -x Xorg >/dev/null; do sleep 0.5; done
for p in bqs ioquake3 quake2 wcwaylandgl; do
	pgrep -x "$p" >/dev/null && { echo "REFUSED: $p running"; exit 1; }
done
grep -q '^wedged 0' "$health"
grep -q '^recovering 0' "$health"
dmesg > "$out/dmesg.before"
sync
rmmod wildcat_kms
sync
echo N > /sys/module/printk/parameters/ignore_loglevel
dmesg -n 1
case $arm in
sync)
	insmod "$ko" indirect_exec=1 dma_ring=0 dmabench=50
	chvt 1
	cat /sys/kernel/debug/dri/0/wildcat_state > "$out/state.before"
	sync
	python3 - "$health" > "$out/console.log" <<'PY'
import os, sys, time
fd = os.open('/dev/tty1', os.O_WRONLY)
start = time.monotonic()
i = 0
while time.monotonic() - start < 300:
    if i % 200 == 0 and 'wedged 0\n' not in open(sys.argv[1]).read():
        raise SystemExit(f'engine wedged after {i} lines; console soak stopped')
    os.write(fd, (f'h13 sync DMA scroll {i:06d} ' + '0123456789' * 8 + '\n').encode())
    i += 1
    time.sleep(.005)
os.close(fd)
print(f'{i} console lines in {time.monotonic()-start:.3f}s')
PY
	grep -q '^wedged 0' "$health"
	cat /sys/kernel/debug/dri/0/wildcat_state > "$out/state.after"
	sync
	timeout 120 /root/wildcat/wc2dupload > "$out/upload.after" 2>&1
	;;
wayland)
	insmod "$ko" indirect_exec=1 target_switch_queued=1 zs_readback_explicit=1 nofbdev=1
	export XDG_RUNTIME_DIR=/run/user/0 WAYLAND_DISPLAY=h13-soak
	mkdir -p "$XDG_RUNTIME_DIR"
	rm -f "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY"
	sync
	QT_QPA_PLATFORM=offscreen BQS_DIRECT_PRESENT=1 \
		/root/wildcat/bench/mesa-run.sh /root/src/B.QS/build/bqs \
		--kms --size 1920x1080 --wayland-socket-name "$WAYLAND_DISPLAY" \
		> "$out/bqs.log" 2>&1 </dev/null &
	bqs=$!
	for ((i=0; i<80; i++)); do
		test -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" && break
		kill -0 "$bqs"
		sleep 1
	done
	test -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY"
	sleep 3
	sync
	start=$SECONDS
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 vblank_mode=0 \
		WILDCAT_TRACE=1 WCWL_COMPLEX_DRAW=1 WCWL_RESIZE_EVERY=120 \
		WCWL_FULLSCREEN_EVERY=240 WCWL_FRAME_PAUSE_US=0 \
		/root/wildcat/wcwaylandgl -d -s 800x600 -r 1024x768 -f 1000000000 \
		> "$out/client.log" 2>&1 &
	client=$!
	while kill -0 "$client" 2>/dev/null && (( SECONDS - start < 1800 )); do
		if ! grep -q '^wedged 0' "$health"; then break; fi
		sleep 5
	done
	elapsed=$((SECONDS-start))
	cat "$health" > "$out/health.after"
	kill "$client" 2>/dev/null || true
	wait "$client" 2>/dev/null || true
	kill "$bqs" 2>/dev/null || true
	wait "$bqs" 2>/dev/null || true
	printf 'elapsed %s seconds\n' "$elapsed" > "$out/summary"
	grep -c '^RESIZE:' "$out/client.log" >> "$out/summary" || true
	grep -c '^FULLSCREEN:' "$out/client.log" >> "$out/summary" || true
	grep -q '^wedged 0' "$out/health.after"
	cat /sys/kernel/debug/dri/0/wildcat_state > "$out/state.after"
	test "$elapsed" -ge 1800
	;;
*) exit 2;;
esac
cat "$health" > "$out/health.final"
dmesg > "$out/dmesg.after"
sync
touch "$out/done"
echo "PASS: $arm lifecycle soak"
