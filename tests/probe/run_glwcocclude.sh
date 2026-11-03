#!/bin/sh
# Occlusion baseline witness. Run on an otherwise empty 1024x768 X :1 desktop.
set -eu

tag=${1:?usage: run_glwcocclude.sh <tag> [double|single|windowed|late|competitor]}
mode=${2:-double}
case "$mode" in
	double) probe_arg= ;;
	single) probe_arg=--single ;;
	windowed) probe_arg=--windowed ;;
	late) probe_arg=--late-overlay ;;
	windowed-late) probe_arg=--windowed-late ;;
	competitor) probe_arg= ;;
	*) echo "invalid mode: $mode" >&2; exit 2 ;;
esac
out=/root/wildcat/occlude-$tag
state=/sys/kernel/debug/dri/0/wildcat_state
mkdir -p "$out"

display_image()
{
	awk '$1 == "display_image" { print $2; exit }' "$state"
}

grab()
{
	if dmesg | grep -q 'engine wedged'; then
		echo 'REFUSED: engine wedged; BAR left alone' >&2
		return 1
	fi
	DISPLAY=:1 /root/wildcat/probe/wcfbgrab-word "$@"
}

wait_for()
{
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

cleanup()
{
	[ -n "${probe_pid:-}" ] && kill "$probe_pid" 2>/dev/null || true
	[ -n "${probe_pid:-}" ] && wait "$probe_pid" 2>/dev/null || true
	[ -n "${holder_pid:-}" ] && kill "$holder_pid" 2>/dev/null || true
	[ -n "${holder_pid:-}" ] && wait "$holder_pid" 2>/dev/null || true
	exec 3>&- 4>&-
	rm -f "$out/control.fifo" "$out/holder.fifo"
}
trap cleanup EXIT HUP INT TERM

[ "$(DISPLAY=:1 xdpyinfo | awk '/dimensions:/ { print $2 }')" = 1024x768 ] ||
	{ echo "requires 1024x768 X :1" >&2; exit 2; }
[ "$(awk '$1 == "hidden_draw_files" { print $2 }' "$state")" = 0 ] ||
	{ echo "hidden owner present" >&2; exit 2; }
sync
DISPLAY=:1 xsetroot -solid black
mkfifo "$out/control.fifo"
exec 3<>"$out/control.fifo"
(cd /root/mesa && meson devenv -C b-wildcat \
	env WILDCAT_NATIVE=1 DISPLAY=:1 \
	/root/wildcat/probe/glwcocclude $probe_arg) \
	<"$out/control.fifo" >"$out/probe.log" 2>&1 &
probe_pid=$!
if [ "$mode" = late ] || [ "$mode" = windowed-late ]; then
	wait_for "$out/probe.log" 'READY initial GL window mapped'
else
	wait_for "$out/probe.log" 'READY overlay mapped'
fi
sleep 0.3
if [ "$mode" = competitor ]; then
	mkfifo "$out/holder.fifo"
	exec 4<>"$out/holder.fifo"
	/root/wildcat/probe/wchiddenhold --exclusive \
		<"$out/holder.fifo" >"$out/holder.log" 2>&1 &
	holder_pid=$!
	wait_for "$out/holder.log" 'READY exclusive owner=1'
	grep -q 'PASS competing hidden claim denied EBUSY' "$out/holder.log"
	grep -q 'PASS competing COPY denied EBUSY' "$out/holder.log"
	grep -q 'PASS competing legacy CLEAR denied EBUSY' "$out/holder.log"
	grep -q 'PASS competing TARGET denied EBUSY' "$out/holder.log"
fi
cat "$state" >"$out/state-before.txt"
before_image=$(display_image)
grab \
	"$out/before.ppm" 1024x768 "$before_image"

printf x >&3
if [ "$mode" = late ] || [ "$mode" = windowed-late ]; then
	wait_for "$out/probe.log" 'READY overlay mapped after first swap'
	sleep 0.3
	cat "$state" >"$out/state-middle.txt"
	middle_image=$(display_image)
	grab \
		"$out/middle.ppm" 1024x768 "$middle_image"
	printf x >&3
fi
wait_for "$out/probe.log" 'READY GL frames complete'
sleep 0.3
cat "$state" >"$out/state-after.txt"
after_image=$(display_image)
grab \
	"$out/after.ppm" 1024x768 "$after_image"
printf x >&3
wait "$probe_pid"
probe_pid=
grep -q '^== PASS: 0 failure(s) ==$' "$out/probe.log"

python3 - "$out/before.ppm" "$out/after.ppm" "$mode" "$out/middle.ppm" <<'PY'
from pathlib import Path
import sys

header = b'P6\n1024 768\n255\n'
def pixel(path, x, y):
    data = Path(path).read_bytes()
    if not data.startswith(header) or len(data) != len(header) + 1024 * 768 * 3:
        raise SystemExit(f'invalid PPM: {path}')
    start = len(header) + (y * 1024 + x) * 3
    return tuple(data[start:start + 3])

before = pixel(sys.argv[1], 350, 350)
after = pixel(sys.argv[2], 350, 350)
gl_after = pixel(sys.argv[2], 50, 50)
print(f'overlay on displayed image: before={before} after={after}')
print(f'GL quad on displayed image: {gl_after}')
def near(a, b):
    return all(abs(x-y) <= 8 for x, y in zip(a, b))
if sys.argv[3] in ('late', 'windowed-late'):
    middle = pixel(sys.argv[4], 350, 350)
    print(f'overlay after mapping during GL ownership: {middle}')
    if near(before, (220, 40, 40)):
        raise SystemExit('late overlay was unexpectedly visible before mapping')
    if not near(middle, (220, 40, 40)):
        raise SystemExit('OCCLUSION VIOLATION: newly mapped X overlay did not reach the displayed image')
elif not near(before, (220, 40, 40)):
    raise SystemExit('baseline overlay never reached displayed image')
if sys.argv[3] == 'competitor':
    if not near(after, before):
        raise SystemExit('owner isolation failed: competitor changed displayed overlay')
    if near(gl_after, (30, 70, 230)):
        raise SystemExit('competitor unexpectedly drew to the displayed image')
    print('PASS: competing file did not change the owner display; GL fallback delivery remains open')
    sys.exit(0)
if not near(gl_after, (30, 70, 230)):
    raise SystemExit('native GL quad did not reach displayed image')
if not near(after, (220, 40, 40) if sys.argv[3] in ('late', 'windowed-late') else before):
    raise SystemExit('OCCLUSION VIOLATION: GL covered an X window above it')
print('PASS: occluded X window retained on displayed image')
PY
if [ "$mode" = competitor ]; then
	grep -q 'typed CLEAR failed: Device or resource busy' "$out/probe.log"
	grep -q 'SUBMIT/SWAP failed: Device or resource busy' "$out/probe.log"
	grep -q 'wildcat: 0 batches submitted' "$out/probe.log"
	grep -q 'X capture GL window GL quad: 30/70/230' "$out/probe.log"
	grep -q 'X capture root GL quad: 30/70/230' "$out/probe.log"
else
	grep -qE 'wildcat: [1-9][0-9]* batches submitted' "$out/probe.log"
	grep -q 'X capture GL window GL quad: 30/70/230' "$out/probe.log"
	grep -q 'X capture root GL quad: 30/70/230' "$out/probe.log"
fi
