#!/bin/bash
# Lab-only, one GPU workload at a time. Health monitoring reads RAM only.
set -eu
arm=${1:?sync or wayland}
tag=${2:?tag}
out=/root/wildcat/$tag
health=/sys/kernel/debug/dri/0/wildcat_health
ko=/root/wildcat/wildcat_kms.ko
if [ "$arm" = sync ] && [ "${WC_FBDEV_MMAP_REPRO:-0}" != 1 ]; then
	echo "REFUSED: raw fbdev mmap can hang shmem teardown on this kernel."
	echo "Use WC_FBDEV_MMAP_REPRO=1 only to reproduce that recorded lab issue."
	exit 2
fi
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
	python3 - "$health" "$out" > "$out/fbdev.log" <<'PY'
import mmap, struct, sys, time
from pathlib import Path
health, out = Path(sys.argv[1]), Path(sys.argv[2])
stride = int(Path('/sys/class/graphics/fb0/stride').read_text())
width, height = map(int, Path('/sys/class/graphics/fb0/virtual_size').read_text().split(','))
bind = Path('/sys/class/vtconsole/vtcon1/bind')
old_bind = bind.read_text()
colors = (0x00204060, 0x00c08020)
frames = [((struct.pack('=I', c) * width) + bytes(stride - width*4))*height for c in colors]
try:
    # Exercise the fbdev damage/scanout path without entering the TTY echo
    # loop that stopped the earlier shutdown. Leave no console cursor writer.
    bind.write_text('0\n')
    with open('/dev/fb0', 'r+b', buffering=0) as fb:
        shadow = mmap.mmap(fb.fileno(), stride*height)
        start = time.monotonic()
        i = 0
        while time.monotonic() - start < 300:
            if 'wedged 0\n' not in health.read_text():
                raise SystemExit(f'engine wedged after {i} frames; fbdev soak stopped')
            shadow[:] = frames[i & 1]
            shadow.flush()
            i += 1
            time.sleep(.03)
        shadow.close()
    time.sleep(1)
    (out/'frame.expected').write_text(f'{width} {height} {colors[(i-1)&1]:06x}\n')
    print(f'{i} full fbdev frames in {time.monotonic()-start:.3f}s', flush=True)
finally:
    bind.write_text(old_bind)
PY
	grep -q '^wedged 0' "$health"
	cat /sys/kernel/debug/dri/0/wildcat_state > "$out/state.after"
	sync
	timeout 120 /root/wildcat/wc2dupload > "$out/upload.after" 2>&1
	;;
wayland)
	seconds=${WC_SOAK_SECONDS:-1800}
	test "$seconds" -gt 0
	bqs= client= bqs_launcher= client_launcher=
	cleanup_wayland() {
		for p in "$client" "$bqs"; do
			[ -z "$p" ] || kill "$p" 2>/dev/null || true
		done
		for p in "$client_launcher" "$bqs_launcher"; do
			[ -z "$p" ] || wait "$p" 2>/dev/null || true
		done
	}
	trap cleanup_wayland EXIT
	insmod "$ko" indirect_exec=1 target_switch_queued=1 zs_readback_explicit=1 nofbdev=1
	export XDG_RUNTIME_DIR=/run/user/0 WAYLAND_DISPLAY=h13-soak
	mkdir -p "$XDG_RUNTIME_DIR"
	rm -f "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY"
	sync
	QT_QPA_PLATFORM=offscreen BQS_DIRECT_PRESENT=1 \
		/root/wildcat/bench/mesa-run.sh /root/src/B.QS/build/bqs \
		--kms --size 1920x1080 --wayland-socket-name "$WAYLAND_DISPLAY" \
		> "$out/bqs.log" 2>&1 </dev/null &
	bqs_launcher=$!
	for ((i=0; i<80; i++)); do
		bqs=$(pgrep -n -x bqs || true)
		test -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" && break
		kill -0 "$bqs_launcher"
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
	client_launcher=$!
	for ((i=0; i<60; i++)); do
		client=$(pgrep -n -x wcwaylandgl || true)
		test -n "$client" && break
		kill -0 "$client_launcher"
		sleep 0.1
	done
	test -n "$client"
	while kill -0 "$client" 2>/dev/null && (( SECONDS - start < seconds )); do
		if ! grep -q '^wedged 0' "$health"; then break; fi
		sleep 5
	done
	elapsed=$((SECONDS-start))
	cat "$health" > "$out/health.after"
	cleanup_wayland
	client= bqs= client_launcher= bqs_launcher=
	printf 'elapsed %s seconds\n' "$elapsed" > "$out/summary"
	grep -c '^RESIZE:' "$out/client.log" >> "$out/summary" || true
	grep -c '^FULLSCREEN:' "$out/client.log" >> "$out/summary" || true
	grep -q '^wedged 0' "$out/health.after"
	cat /sys/kernel/debug/dri/0/wildcat_state > "$out/state.after"
	test "$elapsed" -ge "$seconds"
	;;
*) exit 2;;
esac
cat "$health" > "$out/health.final"
dmesg > "$out/dmesg.after"
sync
touch "$out/done"
echo "PASS: $arm lifecycle soak"
