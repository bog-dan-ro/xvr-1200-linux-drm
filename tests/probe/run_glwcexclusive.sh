#!/bin/sh
# The exclusive fullscreen window's two buffers (glwcexclusive.c), with the
# displayed IMAGE grabbed straight out of BAR0 while the probe holds still:
# the image the display scans out must be the window's GL_FRONT alone and the
# other image its GL_BACK alone.  docs/12-buffers-and-presentation.md
# sections 12.3.8 and 12.3.9.
#
# Run on an otherwise empty 1024x768 X :1 desktop with no window manager: an
# obscured or reparented window is never granted exclusive presentation.
set -eu

tag=${1:?usage: run_glwcexclusive.sh <tag>}
out=/root/wildcat/exclusive-$tag
state=/sys/kernel/debug/dri/0/wildcat_state
mkdir -p "$out"

field()
{
	awk -v k="$1" '$1 == k { print $2; exit }' "$state"
}

wait_for()
{
	file=$1
	pattern=$2
	i=0
	while ! grep -q "$pattern" "$file" 2>/dev/null; do
		i=$((i + 1))
		if [ "$i" -ge 300 ]; then
			echo "timeout waiting for $pattern in $file" >&2
			cat "$file" >&2 || true
			return 1
		fi
		sleep 0.1
	done
}

grab()
{
	if dmesg | grep -q 'engine wedged'; then
		echo 'REFUSED: engine wedged; BAR left alone' >&2
		return 1
	fi
	DISPLAY=:1 /root/wildcat/probe/wcfbgrab-word "$@"
}

cleanup() {
	[ -n "${probe_pid:-}" ] && kill "$probe_pid" 2>/dev/null || true
	[ -n "${probe_pid:-}" ] && wait "$probe_pid" 2>/dev/null || true
	exec 3>&-
	rm -f "$out/probe.fifo"
}
trap cleanup EXIT HUP INT TERM

[ "$(DISPLAY=:1 xdpyinfo | awk '/dimensions:/{print $2}')" = 1024x768 ] || {
	echo "wrong desktop size" >&2; exit 2;
}
[ "$(field hidden_draw_files)" = 0 ] && [ "$(field double_buf_owner)" = none ] || {
	echo "another GL client holds the display" >&2; exit 2;
}
sync
mkfifo "$out/probe.fifo"
exec 3<>"$out/probe.fifo"
/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
	/root/wildcat/probe/glwcexclusive <"$out/probe.fifo" \
	>"$out/probe.log" 2>&1 &
probe_pid=$!
wait_for "$out/probe.log" 'READY glass'
sleep 0.5
db=$(field double_buffered)
owner=$(field double_buf_owner)
disp=$(field display_image)
other=$((1 - disp))
echo "double_buffered $db, owner $owner, display_image $disp"
[ "$db" = 1 ] && [ "$owner" = held ] || {
	echo "the window is not the exclusive double-buffered owner" >&2; exit 1;
}
grab "$out/displayed.ppm" 1024x768 "$disp"
grab "$out/other.ppm" 1024x768 "$other"
printf x >&3
wait "$probe_pid" || { probe_pid=; cat "$out/probe.log"; exit 1; }
probe_pid=
grep -aE '^\[FAIL\]|^== ' "$out/probe.log"
grep -aq '^== PASS' "$out/probe.log"

# Correct pixels alone could be softpipe's: require the native paths.
log=$out/probe.log
if ! grep -aqE 'exclusive window buffer resumed from its image after an FBO: [1-9]' "$log" ||
   ! grep -aqE 'exclusive window front/back: [1-9][0-9]* resumed in their image, [0-9]+ reloaded from their shadow \(0 failed\), [1-9][0-9]* back reads' "$log" ||
   ! grep -aqE 'front-readbacks=[1-9]' "$log" ||
   grep -aqE 'NOT DRAWN|SUBMIT/.*failed|TARGET/.*failed' "$log"; then
	echo "the exclusive window did not take the native paths" >&2
	grep -aE 'exclusive window|front-readbacks|NOT DRAWN|failed' "$log" >&2 || true
	exit 1
fi
grep -aE 'exclusive window' "$log"

# PPM files are produced by wcfbgrab-word with this exact fixed header.
python3 - "$out/displayed.ppm" "$out/other.ppm" <<'PY'
import sys

def counts(path):
    data = open(path, 'rb').read()
    header = b'P6\n1024 768\n255\n'
    if not data.startswith(header) or len(data) != len(header) + 1024 * 768 * 3:
        sys.exit('%s: not a 1024x768 grab' % path)
    px = data[len(header):]
    c = {}
    for i in range(0, len(px), 3):
        k = px[i:i + 3]
        c[k] = c.get(k, 0) + 1
    return c

GREEN, BLUE = b'\x00\xff\x00', b'\x00\x00\xff'
RED, YELLOW = b'\xff\x00\x00', b'\xff\xff\x00'
shown = counts(sys.argv[1])
hidden = counts(sys.argv[2])
want_shown = {GREEN: 1024 * 768 - 512 * 384, BLUE: 512 * 384}
want_hidden = {RED: 1024 * 768 - 64 * 64, YELLOW: 64 * 64}
ok = shown == want_shown and hidden == want_hidden
print('displayed IMAGE: %s' % {k.hex(): v for k, v in shown.items()})
print('other IMAGE:     %s' % {k.hex(): v for k, v in hidden.items()})
if not ok:
    sys.exit('FAIL: the displayed IMAGE is not the front alone, or the other not the back')
print('PASS: the displayed IMAGE is the front alone and the other the back alone')
PY
