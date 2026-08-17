#!/bin/sh
# Run EXACTLY one yquake2 client in the foreground of its own session.
# Caller does:  setsid /root/q2run1.sh >log 2>&1 </dev/null &
#
# Q2W/Q2H pick the resolution (must match the X screen, or the framebuffer is
# not the scanout and double buffering is silently skipped -- see
# wildcat_vbuf_fb_is_scanout).  Q2ARGS appends anything else (e.g. a timedemo).
n=$(pgrep -x quake2 | wc -l)
if [ "$n" != "0" ]; then echo "REFUSED: $n client(s) already running"; exit 1; fi
: "${Q2W:=1280}"
: "${Q2H:=720}"
: "${Q2ARGS:=}"
cd /root/mesa
exec env DISPLAY=:1 meson devenv -C b-wildcat env WILDCAT_NATIVE=1 SDL_VIDEODRIVER=x11 YQ2_ALLOW_ROOT=1 LD_PRELOAD=/root/mesa/b-wildcat/src/glx/libGL.so.1 $WCENV \
  sh -c "cd /root/games/yquake2/build/release && exec ./quake2 +set vid_renderer gl1 +set s_initsound 0 +set r_mode -1 +set r_customwidth $Q2W +set r_customheight $Q2H +set vid_fullscreen 1 $Q2ARGS"
