#!/bin/sh
# Exclusive fullscreen the way a desktop meets it: a 1080p session with other
# apps already open, a game that takes the screen at its own mode, and the
# desktop put back afterwards.
#
# The other apps are deliberately STATIC shm clients (a terminal), not GL
# probes.  A probe that redraws at 60 fps makes the compositor composite every
# frame, which both burns the CPU this test is trying to observe and -- with one
# explicit render target per device today -- competes with the game for it.
# "Two apps open" on a desktop means idle windows, and that is what this opens.
#
# Every mode reading comes from the CARD (wccrtcprobe), never from B.QS's log:
# the compositor believing it changed the mode is not the CRTC having changed.
#   usage: fstest.sh        (X is taken down; B.QS takes KMS)
#
# Kill any stale GL client FIRST, before anything slow.  A stuck one spins at
# 100% CPU on a two-core machine -- it competes with whatever is still building
# -- and it holds the single explicit render target, so the next client cannot
# have one either.
set -u
export XDG_RUNTIME_DIR=/run/user/0
pkill -9 -x ioquake3 2>/dev/null || true
pkill -9 -x wcwaylandgl 2>/dev/null || true
PROBE=/root/wildcat/bench/wccrtcprobe
crtc() { $PROBE /dev/dri/card0 2>/dev/null | grep -o 'mode="[0-9x]*"' | head -1; }
apps() { echo "$(pgrep -xc weston-terminal 2>/dev/null || echo 0) weston-terminal, $(pgrep -xc xterm 2>/dev/null || echo 0) xterm"; }
bqscpu() { ps -o time= -C bqs 2>/dev/null | tr -d ' '; }

sync
pkill -9 -x ioquake3 2>/dev/null; pkill -9 -x wcwaylandgl 2>/dev/null
pkill -x weston-terminal 2>/dev/null; pkill -x xterm 2>/dev/null
pkill -x Xorg 2>/dev/null; sleep 3
pkill -x bqs 2>/dev/null; sleep 2; rm -f /run/user/0/bqs-0

QT_QPA_PLATFORM=offscreen setsid /root/wildcat/bench/mesa-run.sh /root/src/B.QS/build/bqs \
	--kms --size 1920x1080 --wayland-socket-name bqs-0 >/tmp/bqsFS.log 2>&1 </dev/null &
sleep 8
pgrep -x bqs >/dev/null || { echo "COMPOSITOR DIED"; tail -5 /tmp/bqsFS.log; exit 1; }
echo "### 1. desktop CRTC: $(crtc)   (expect 1920x1080)"

export WAYLAND_DISPLAY=bqs-0
setsid weston-terminal >/tmp/wterm.log 2>&1 </dev/null & sleep 4
BQS_DISPLAY=$(sed -n 's/^B.QS X11 display: //p' /tmp/bqsFS.log | tail -1)
if [ -n "$BQS_DISPLAY" ]; then
	DISPLAY=$BQS_DISPLAY setsid xterm >/tmp/xterm.log 2>&1 </dev/null &
else
	echo "### XWayland has not reported a display"
fi
sleep 6
echo "### 2. apps open: $(apps)"
echo "###    compositor CPU so far: $(bqscpu)"

rm -f /tmp/q3fs.log
setsid /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 vblank_mode=0 \
	SDL_VIDEODRIVER=wayland SDL_VIDEO_WAYLAND_MODE_EMULATION=${SDL_VIDEO_WAYLAND_MODE_EMULATION:-1} \
	WILDCAT_OFFSCREEN_DEPTH=1 /usr/lib/ioquake3/ioquake3 \
	+set fs_basepath /usr/share/games/quake3 +set fs_homepath /root/wildcat/q3home \
	+set cl_renderer opengl1 +set s_initsound 0 +set r_fullscreen 1 +set r_mode -1 \
	+set r_customwidth 640 +set r_customheight 480 +set r_ext_multitexture 0 \
	+set timedemo 1 +set nextdemo quit +demo four >/tmp/q3fs.log 2>&1 </dev/null &
sleep 25
BEFORE=$(bqscpu)
echo "### 3. CRTC with the game up: $(crtc)   (expect 640x480)"
echo "###    kernel target: $(grep -aE '^target ' /sys/kernel/debug/dri/0/wildcat_state)"
echo "###    refused draws: $(grep -ac 'SUBMIT/DRAW failed' /tmp/q3fs.log)"

n=0
while ! grep -aq "frames.*seconds" /tmp/q3fs.log 2>/dev/null; do
	pgrep -x ioquake3 >/dev/null || break
	n=$((n + 5)); [ $n -gt 420 ] && { echo "### TIMEOUT"; break; }
	sleep 5
done
echo "### 4. timedemo: $(grep -a 'frames.*seconds' /tmp/q3fs.log || echo none)"
echo "###    compositor CPU during the demo: $BEFORE -> $(bqscpu)"
w=0
while pgrep -x ioquake3 >/dev/null; do w=$((w+1)); [ $w -gt 40 ] && { pkill -9 -x ioquake3; break; }; sleep 1; done
sleep 3
echo "### 5. CRTC after the game exits: $(crtc)   (expect 1920x1080)"
echo "###    apps still open: $(apps)"
echo "### 6. what the driver did:"
grep -a "first softpipe divert\|diverted to softpipe\|batches submitted\|texture residency" /tmp/q3fs.log | tail -4
echo "### 7. compositor said:"
grep -aE "output mode is now|gives the output to|keeps compositing" /tmp/bqsFS.log | tail -5
pkill -x weston-terminal 2>/dev/null; pkill -x xterm 2>/dev/null
