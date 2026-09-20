#!/bin/sh
# A ten-second verdict on fullscreen Quake III, instead of a seven-minute one.
#
# Everything that has gone wrong with exclusive fullscreen so far was visible
# within seconds of the game starting: a refused render target, a drawable of
# the wrong size, a mode that bounced.  Waiting for a timedemo to finish to
# learn that costs minutes per iteration and answers no question the first ten
# seconds did not.
#
#   usage: q3check.sh [seconds]     (default 12; needs B.QS already running)
set -u
WAIT=${1:-12}
export XDG_RUNTIME_DIR=/run/user/0 WAYLAND_DISPLAY=bqs-0
pkill -9 -x ioquake3 2>/dev/null
pgrep -x bqs >/dev/null || { echo "REFUSED: no compositor"; exit 1; }
: > /tmp/q3check.log

setsid /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 vblank_mode=0 \
	SDL_VIDEODRIVER=wayland SDL_VIDEO_WAYLAND_MODE_EMULATION=0 \
	WILDCAT_OFFSCREEN_DEPTH=1 /usr/lib/ioquake3/ioquake3 \
	+set fs_basepath /usr/share/games/quake3 +set fs_homepath /root/wildcat/q3home \
	+set cl_renderer opengl1 +set s_initsound 0 +set r_fullscreen 1 +set r_mode -1 \
	+set r_customwidth 640 +set r_customheight 480 +set r_ext_multitexture 0 \
	+set timedemo 1 +demo four >/tmp/q3check.log 2>&1 </dev/null &
sleep "$WAIT"

echo "### CRTC:        $(/root/wildcat/bench/wccrtcprobe /dev/dri/card0 2>/dev/null | grep -o 'mode="[0-9x]*"')"
echo "### kernel:      $(grep -aE '^target ' /sys/kernel/debug/dri/0/wildcat_state)"
echo "### mode events: $(grep -ac 'output mode is now' /tmp/bqsFS.log 2>/dev/null) -- $(grep -a 'output mode is now' /tmp/bqsFS.log 2>/dev/null | tail -2 | tr '\n' ' ')"
printf '### refused targets: '
grep -a "RENDER_TARGET/CREATE" /tmp/q3check.log | sed 's/.*CREATE //' | sort | uniq -c | tr '\n' ' '
echo
echo "### refused draws:   $(grep -ac 'SUBMIT/DRAW failed' /tmp/q3check.log)"
echo "### client CPU:      $(ps -o %cpu= -C ioquake3 2>/dev/null | tr -d ' ')"
echo "### compositor CPU:  $(ps -o time= -C bqs 2>/dev/null | tr -d ' ')"
pkill -9 -x ioquake3 2>/dev/null
