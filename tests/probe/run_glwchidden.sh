#!/bin/sh
# Hidden-image membership and accumulation refusal/lifecycle.
# Use only on a dedicated 1024x768 X :1 desktop with no other GL clients.
set -eu

tag=${1:?usage: run_glwchidden.sh <tag> [table|accum]}
mode=${2:-table}
if [ "$mode" = table ]; then
	# Membership is per-file now: all twelve must acquire and render natively.
	log=/root/wildcat/hidden-$tag-windows.log
	before=$(awk '$1 == "x11_front_draws" { print $2 }' /sys/kernel/debug/dri/0/wildcat_state)
	sync
	timeout 90 /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
		/root/wildcat/probe/glwcwindows >"$log" 2>&1
	cat "$log"
	[ "$(grep -cE 'wildcat: [1-9][0-9]* batches submitted' "$log")" = 12 ]
	! grep -qE 'hidden-unavailable=[1-9]' "$log"
	after=$(awk '$1 == "x11_front_draws" { print $2 }' /sys/kernel/debug/dri/0/wildcat_state)
	[ -n "$before" ] && [ -n "$after" ] && [ "$((after - before))" -ge 23 ]
	echo "PASS: $((after - before)) engine compositions for twelve windows and eleven repaints"
	exit 0
fi
case "$mode" in
	accum) holder_arg=--accum; ready='READY accum owner=1'; wanted_count=0 ;;
	*) echo "unknown mode: $mode" >&2; exit 2 ;;
esac
out=/root/wildcat/hidden-$tag
state=/sys/kernel/debug/dri/0/wildcat_state
mkdir -p "$out"

count() {
	awk '$1 == "hidden_draw_files" { print $2; exit }' "$state"
}

wait_for() {
	file=$1
	pattern=$2
	i=0
	while ! grep -q "$pattern" "$file" 2>/dev/null; do
		i=$((i + 1))
		if [ "$i" -ge 100 ]; then
			echo "timeout waiting for $pattern in $file" >&2
			cat "$file" >&2 || true
			return 1
		fi
		sleep 0.1
	done
}

cleanup() {
	[ -n "${holder_pid:-}" ] && kill "$holder_pid" 2>/dev/null || true
	[ -n "${probe_pid:-}" ] && kill "$probe_pid" 2>/dev/null || true
	[ -n "${holder_pid:-}" ] && wait "$holder_pid" 2>/dev/null || true
	[ -n "${probe_pid:-}" ] && wait "$probe_pid" 2>/dev/null || true
	exec 3>&- 4>&-
	rm -f "$out/holder.fifo" "$out/probe.fifo"
}
trap cleanup EXIT HUP INT TERM

[ "$(count)" = 0 ] || { echo "hidden owners already active" >&2; exit 2; }
[ "$(DISPLAY=:1 xdpyinfo | awk '/dimensions:/{print $2}')" = 1024x768 ] || {
	echo "wrong desktop size" >&2; exit 2;
}
sync
DISPLAY=:1 xsetroot -solid black
DISPLAY=:1 /root/wildcat/probe/wcfbgrab-word "$out/before.ppm" 1024x768 0

mkfifo "$out/holder.fifo" "$out/probe.fifo"
exec 3<>"$out/holder.fifo" 4<>"$out/probe.fifo"
/root/wildcat/probe/wchiddenhold "$holder_arg" \
	<"$out/holder.fifo" >"$out/holder.log" 2>&1 &
holder_pid=$!
wait_for "$out/holder.log" "$ready"
[ "$(count)" = "$wanted_count" ] || {
	echo "holder count wrong for $mode" >&2; exit 1;
}
if [ "$mode" = accum ]; then
	grep -q '^accum_owner       held$' "$state" || {
		echo "accumulation ownership not established" >&2; exit 1;
	}
fi

/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
	/root/wildcat/probe/glwchidden --hold-repaint \
	<"$out/probe.fifo" >"$out/probe.log" 2>&1 &
probe_pid=$!
wait_for "$out/probe.log" 'READY first draw complete'
[ "$(count)" = "$wanted_count" ] || {
	echo "windowed client changed holder count" >&2; exit 1;
}
DISPLAY=:1 /root/wildcat/probe/wcfbgrab-word "$out/holding.ppm" 1024x768 0

printf x >&3
wait "$holder_pid"
holder_pid=
[ "$(count)" = 0 ] || { echo "holder release left stale files" >&2; exit 1; }
grep -q '^accum_owner       none$' "$state" || {
	echo "accumulation owner left stale" >&2; exit 1;
}
grep -q '^display_image     0$' "$state" || {
	echo "IMAGE0 not displayed after holder release" >&2; exit 1;
}
DISPLAY=:1 /root/wildcat/probe/wcfbgrab-word "$out/released.ppm" 1024x768 0

printf x >&4
wait_for "$out/probe.log" 'READY software repaint complete'
DISPLAY=:1 /root/wildcat/probe/wcfbgrab-word "$out/repainted.ppm" 1024x768 0

# PPM files are produced by wcfbgrab-word with this exact fixed header.
# Compare every pixel of the top-left 128x128 band, which lies outside the
# only GL window at (330,420).  A native clear after the holders leave
# recolours this region even though XGetImage of the client can still pass.
python3 - "$out/before.ppm" "$out/holding.ppm" \
	"$out/released.ppm" "$out/repainted.ppm" <<'PY'
import sys

def load(path):
    data = open(path, 'rb').read()
    header = b'P6\n1024 768\n255\n'
    if not data.startswith(header) or len(data) != len(header) + 1024 * 768 * 3:
        raise SystemExit(f'invalid PPM: {path}')
    return data[len(header):]

before, holding, released, repainted = map(load, sys.argv[1:])

def changed(a, b):
    return sum(a[(y * 1024 + x) * 3:(y * 1024 + x) * 3 + 3] !=
               b[(y * 1024 + x) * 3:(y * 1024 + x) * 3 + 3]
               for y in range(128) for x in range(128))

first = changed(before, holding)
second = changed(released, repainted)
print(f'outside-window IMAGE0 pixels changed while held: {first}/16384')
print(f'outside-window IMAGE0 pixels changed after release: {second}/16384')
if first or second:
    raise SystemExit(1)
PY

printf x >&4
wait "$probe_pid"
probe_pid=
grep -q '^== PASS: 0 failure(s) ==$' "$out/probe.log" || {
	echo "GL or X pixel delivery failed" >&2; exit 1;
}
grep -qE 'diverted to softpipe:.*hidden-unavailable=[1-9]' "$out/probe.log" || {
	echo "resource failure did not take the software path" >&2; exit 1;
}
grep -qE 'wildcat: [1-9][0-9]* batches submitted' "$out/probe.log" || {
	echo "same-context retry never returned to native drawing" >&2; exit 1;
}
[ "$(count)" = 0 ] || { echo "reacquired file not released" >&2; exit 1; }
DISPLAY=:1 /root/wildcat/probe/wcfbgrab-word "$out/reacquired.ppm" 1024x768 0
python3 - "$out/repainted.ppm" "$out/reacquired.ppm" <<'PY'
import sys

header = b'P6\n1024 768\n255\n'
def load(path):
    data = open(path, 'rb').read()
    if not data.startswith(header) or len(data) != len(header) + 1024 * 768 * 3:
        raise SystemExit(f'invalid PPM: {path}')
    return data[len(header):]

a, b = map(load, sys.argv[1:])
changed = sum(a[(y * 1024 + x) * 3:(y * 1024 + x) * 3 + 3] !=
              b[(y * 1024 + x) * 3:(y * 1024 + x) * 3 + 3]
              for y in range(128) for x in range(128))
print(f'outside-window IMAGE0 pixels changed after reacquisition: {changed}/16384')
if changed:
    raise SystemExit(1)
PY

/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
	/root/wildcat/probe/glwchidden \
	>"$out/retry.log" 2>&1
grep -q '^== PASS: 0 failure(s) ==$' "$out/retry.log"
grep -qE 'wildcat: [1-9][0-9]* batches submitted' "$out/retry.log"
[ "$(count)" = 0 ] || { echo "retry left stale files" >&2; exit 1; }
DISPLAY=:1 /root/wildcat/probe/wcfbgrab-word "$out/shared-before.ppm" 1024x768 0
/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
	/root/wildcat/probe/glwchidden --two-contexts \
	>"$out/shared.log" 2>&1
grep -q '^== PASS: 0 failure(s) ==$' "$out/shared.log"
grep -qE 'wildcat: [1-9][0-9]* batches submitted' "$out/shared.log"
DISPLAY=:1 /root/wildcat/probe/wcfbgrab-word "$out/shared-after.ppm" 1024x768 0
python3 - "$out/shared-before.ppm" "$out/shared-after.ppm" <<'PY'
import sys

header = b'P6\n1024 768\n255\n'
def load(path):
    data = open(path, 'rb').read()
    if not data.startswith(header) or len(data) != len(header) + 1024 * 768 * 3:
        raise SystemExit(f'invalid PPM: {path}')
    return data[len(header):]

a, b = map(load, sys.argv[1:])
changed = sum(a[(y * 1024 + x) * 3:(y * 1024 + x) * 3 + 3] !=
              b[(y * 1024 + x) * 3:(y * 1024 + x) * 3 + 3]
              for y in range(128) for x in range(128))
print(f'outside-window IMAGE0 pixels changed across shared-context exit: {changed}/16384')
if changed:
    raise SystemExit(1)
PY
[ "$(count)" = 0 ] || { echo "shared contexts left stale files" >&2; exit 1; }
echo "PASS: exhausted client delivered pixels without changing desktop; release and retry clean"
