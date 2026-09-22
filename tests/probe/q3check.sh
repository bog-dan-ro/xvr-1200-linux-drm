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
Q3_WIDTH=${Q3_WIDTH:-640}
Q3_HEIGHT=${Q3_HEIGHT:-480}
case "$WAIT" in ''|*[!0-9]*) echo "seconds must be a positive integer"; exit 2;; esac
[ "$WAIT" -gt 0 ] || exit 2
export XDG_RUNTIME_DIR=/run/user/0 WAYLAND_DISPLAY=bqs-0
pkill -9 -x ioquake3 2>/dev/null
pgrep -x bqs >/dev/null || { echo "REFUSED: no compositor"; exit 1; }
: > /tmp/q3check.log
MODE_BEFORE=$(grep -ac 'output mode is now' /tmp/bqsFS.log 2>/dev/null || true)
MODE_BEFORE=${MODE_BEFORE:-0}

setsid /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 vblank_mode=0 \
	SDL_VIDEODRIVER=wayland SDL_VIDEO_WAYLAND_MODE_EMULATION=${SDL_VIDEO_WAYLAND_MODE_EMULATION:-1} \
	WILDCAT_OFFSCREEN_DEPTH=1 /usr/lib/ioquake3/ioquake3 \
	+set fs_basepath /usr/share/games/quake3 +set fs_homepath /root/wildcat/q3home \
	+set cl_renderer opengl1 +set s_initsound 0 +set r_fullscreen 1 +set r_mode -1 \
	+set r_customwidth "$Q3_WIDTH" +set r_customheight "$Q3_HEIGHT" +set r_ext_multitexture 0 \
	+set timedemo 1 +demo four >/tmp/q3check.log 2>&1 </dev/null &
Q3_PID=$!
SAMPLE=$((WAIT / 2))
[ "$SAMPLE" -gt 10 ] && SAMPLE=10
sleep "$((WAIT - SAMPLE))"
SWAPS_BEFORE=$(awk '$1 == "swap_count" {print $2}' /sys/kernel/debug/dri/0/wildcat_state)
sleep "$SAMPLE"
SWAPS_AFTER=$(awk '$1 == "swap_count" {print $2}' /sys/kernel/debug/dri/0/wildcat_state)
MODE_AFTER=$(grep -ac 'output mode is now' /tmp/bqsFS.log 2>/dev/null || true)
MODE_AFTER=${MODE_AFTER:-0}

echo "### CRTC:        $(/root/wildcat/bench/wccrtcprobe /dev/dri/card0 2>/dev/null | grep -o 'mode="[0-9x]*"')"
echo "### kernel:      $(grep -aE '^target ' /sys/kernel/debug/dri/0/wildcat_state)"
echo "### mode events: $((MODE_AFTER - MODE_BEFORE)) during this run -- $(grep -a 'output mode is now' /tmp/bqsFS.log 2>/dev/null | tail -2 | tr '\n' ' ')"
echo "### swaps:       $((SWAPS_AFTER - SWAPS_BEFORE)) in ${SAMPLE}s (includes compositor redraws)"
printf '### refused targets: '
grep -a "RENDER_TARGET/CREATE" /tmp/q3check.log | sed 's/.*CREATE //' | sort | uniq -c | tr '\n' ' '
echo
echo "### refused draws:   $(grep -ac 'SUBMIT/DRAW failed' /tmp/q3check.log)"
echo "### client CPU:      $(ps -o %cpu= -C ioquake3 2>/dev/null | tr -d ' ')"
echo "### compositor CPU:  $(ps -o time= -C bqs 2>/dev/null | tr -d ' ')"
if ! kill -0 "$Q3_PID" 2>/dev/null; then
	wait "$Q3_PID"
	STATUS=$?
	echo "### client exited before verdict: status $STATUS"
	tail -8 /tmp/q3check.log
	exit 1
fi
kill -9 "$Q3_PID" 2>/dev/null
wait "$Q3_PID" 2>/dev/null || true
