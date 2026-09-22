#!/bin/sh
# Two demos in one process, with a renderer restart/resolution change between
# them, followed by a clean exit. B.QS must already own WAYLAND_DISPLAY.
set -eu
: "${XDG_RUNTIME_DIR:=/run/user/0}"
: "${WAYLAND_DISPLAY:=bqs-0}"
export XDG_RUNTIME_DIR WAYLAND_DISPLAY
pgrep -x bqs >/dev/null || { echo 'REFUSED: no compositor'; exit 1; }
if pgrep -x ioquake3 >/dev/null; then
	echo 'REFUSED: ioquake3 is already running'
	exit 1
fi
export SDL_VIDEODRIVER=wayland SDL_VIDEO_WAYLAND_MODE_EMULATION=1
export WILDCAT_NATIVE=1 WILDCAT_OFFSCREEN_DEPTH=1 vblank_mode=0
timeout 150 /root/wildcat/bench/mesa-run.sh /usr/lib/ioquake3/ioquake3 \
	+set fs_basepath /usr/share/games/quake3 \
	+set fs_homepath /root/wildcat/q3home \
	+set cl_renderer opengl1 +set s_initsound 0 \
	+set r_fullscreen 1 +set r_mode -1 \
	+set r_customwidth 640 +set r_customheight 480 \
	+set r_ext_multitexture 0 +set timedemo 1 \
	+set nextdemo 'set r_customwidth 1024; set r_customheight 768; vid_restart; demo four; set nextdemo quit' \
	+demo four
