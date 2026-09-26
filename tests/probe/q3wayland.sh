#!/bin/sh
# q3wayland.sh -- one ioquake3 timedemo as a WAYLAND client of a running B.QS.
#
# The X counterpart is q3baseline.sh/q3run1.sh.  Everything here is deliberately
# the same workload with the window system swapped, so the two numbers can be
# put next to each other: same demo, same resolution, same cvars, same
# r_ext_multitexture caveat (native texturing is unit 0 only, so Quake III draws
# the lightmap in a second pass and this is pessimistic, not flattering).
#
# What a Wayland client adds, and why it is worth measuring separately:
#   - it renders on the RENDER NODE into a kernel-owned offscreen target while
#     the compositor holds the display, so it exercises target coexistence;
#   - its colour buffer is a rotating window-system back buffer, which is what
#     the back-buffer adoption rule exists for.  Without that rule the whole
#     game runs in softpipe and this script reports about a quarter of a frame
#     per second.
#   - it needs the default offscreen depth path because a game asks for depth.
#     tests/probe/glwcoffdepth.c gates the device-global depth/stencil store and
#     WILDCAT_OFFSCREEN_DEPTH=0 remains available for fail-closed diagnosis.
#
#   usage: q3wayland.sh <tag> [extra WCENV assignments]
#     e.g. Q3W=640 Q3H=480 q3wayland.sh adopt
set -eu
TAG=${1:-wl}
shift 2>/dev/null || true
EXTRA="$*"
: "${Q3DIR:=/usr/lib/ioquake3}"
: "${Q3BIN:=$Q3DIR/ioquake3}"
: "${Q3DATADIR:=/usr/share/games/quake3}"
: "${Q3HOME:=/root/wildcat/q3home}"
: "${Q3W:=1024}"
: "${Q3H:=768}"
: "${Q3MTX:=0}"
: "${Q3DEMO:=four}"
: "${WAYLAND_DISPLAY:=bqs-0}"
: "${XDG_RUNTIME_DIR:=/run/user/0}"
export WAYLAND_DISPLAY XDG_RUNTIME_DIR
LOG=/tmp/q3wl_$TAG.log

# Two otherwise unattributed engine wedges have occurred during larger
# Wayland Quake III runs (1280x720 and 1920x1080).  Keep the standalone helper
# on the repeatedly gated 1024x768 ceiling until that command-stream fault is
# isolated.  Deliberate reproductions must opt in explicitly.
if [ $((Q3W * Q3H)) -gt $((1024 * 768)) ] &&
   [ "${Q3_UNSAFE_HIGHRES:-0}" != 1 ]; then
	echo "REFUSED: ${Q3W}x${Q3H} Wayland Quake III is above the proved-safe ceiling" >&2
	echo "         set Q3_UNSAFE_HIGHRES=1 only for a controlled wedge investigation" >&2
	exit 1
fi

pgrep -x bqs >/dev/null || { echo "REFUSED: no compositor on $WAYLAND_DISPLAY"; exit 1; }
if pgrep -x Xorg >/dev/null; then
	echo "REFUSED: X is up -- the compositor needs KMS"
	exit 1
fi
[ "$(pgrep -x ioquake3 2>/dev/null | wc -l)" = 0 ] || { echo "REFUSED: a client is already running"; exit 1; }
mkdir -p "$Q3HOME/baseq3"
for m in cgame.so qagame.so ui.so; do ln -sf "$Q3DIR/baseq3/$m" "$Q3HOME/baseq3/$m"; done

echo "### q3wayland tag=$TAG ${Q3W}x${Q3H} demo=$Q3DEMO WCENV='$EXTRA'"
rm -f "$LOG"
# nextdemo quit: the client EXITS when the demo ends, so the driver's atexit
# counter dump runs.  A SIGKILLed client never prints the numbers that would
# attribute the frame, which is the whole reason this is not a bare launch.
setsid /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 vblank_mode=0 \
	SDL_VIDEODRIVER=wayland SDL_VIDEO_WAYLAND_MODE_EMULATION=0 $EXTRA \
	"$Q3BIN" +set fs_basepath "$Q3DATADIR" +set fs_homepath "$Q3HOME" \
	+set cl_renderer opengl1 +set s_initsound 0 \
	+set r_fullscreen 1 +set r_mode -1 \
	+set r_customwidth "$Q3W" +set r_customheight "$Q3H" \
	+set r_ext_multitexture "$Q3MTX" \
	+set timedemo 1 +set nextdemo quit +demo "$Q3DEMO" >"$LOG" 2>&1 </dev/null &

# The client takes several seconds to open its window; polling before it exists
# reads "gone" and reports a run that never started.
sleep 10
n=0
while ! grep -aq "frames.*seconds" "$LOG" 2>/dev/null; do
	pgrep -x ioquake3 >/dev/null || { echo "### client exited before a result"; break; }
	n=$((n + 2))
	[ $n -gt 600 ] && { echo "### TIMEOUT after ${n}s"; break; }
	sleep 2
done
w=0
while pgrep -x ioquake3 >/dev/null; do
	w=$((w + 1))
	[ $w -gt 60 ] && { echo "### client did not exit; killing"; pkill -9 -x ioquake3; break; }
	sleep 1
done

echo "### renderer (must say native draw submission)"
grep -a "GL_RENDERER\|native draw submission" "$LOG" | head -2
echo "### timedemo result"
grep -a "frames.*seconds" "$LOG" || echo "NO TIMEDEMO LINE -- the run did not complete"
echo "### driver counters"
grep -a "diverted to softpipe\|batches submitted\|hardware T&L\|of .* s wall\|between flushes\|texture residency" \
	"$LOG" | tail -6
echo "### no line above starting 'diverted to softpipe' means every counter was zero"
echo "### log kept at $LOG"
