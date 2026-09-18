#!/bin/sh
# Run EXACTLY one yquake2 client in the foreground of its own session.
# Caller does:  setsid /root/q2run1.sh >log 2>&1 </dev/null &
#
# Q2W/Q2H pick the resolution (must match the X screen, or the framebuffer is
# not the scanout and double buffering is silently skipped -- see
# wildcat_vbuf_fb_is_scanout).  Q2ARGS appends anything else (e.g. a timedemo).
#
# LINE-BUFFERED ON PURPOSE (stdbuf -oL -eL).  Com_Printf goes to stdout, and the
# caller redirects stdout to a FILE, so libc picks full 4 KB buffering: the
# timedemo result line -- about forty bytes -- then sits in the client's buffer
# indefinitely.  q2baseline.sh polls the log for exactly that line to know the
# demo finished, so with block buffering it can never see it, caps out, and
# SIGKILLs the client, which discards the buffer and the number with it.  That
# is the whole of the "yquake2 arm is broken" story: the demo ran fine every
# time.  A truncated last line in an old log (a GL_EXTENSIONS token spliced into
# the next message) is the fingerprint.
#
# stdbuf APPENDS libstdbuf.so to LD_PRELOAD rather than replacing it, so our
# libGL preload below survives -- verified on the blade:
#   LD_PRELOAD=x stdbuf -oL sh -c 'echo $LD_PRELOAD'
#     -> x:/usr/libexec/coreutils/libstdbuf.so
n=$(pgrep -x quake2 | wc -l)
if [ "$n" != "0" ]; then echo "REFUSED: $n client(s) already running"; exit 1; fi
: "${Q2W:=1280}"
: "${Q2H:=720}"
: "${Q2ARGS:=}"
: "${Q2DIR:=/usr/lib/yamagi-quake2}"
: "${Q2DATADIR:=/usr/share/games/quake2}"
: "${Q2XDG:=/root/wildcat/q2home}"
: "${Q2BIN:=$Q2DIR/quake2}"
if [ ! -x "$Q2BIN" ]; then
	echo "q2run1: missing executable $Q2BIN" >&2
	exit 1
fi
preload=
[ ! -f /root/mesa/b-wildcat/src/glx/libGL.so.1 ] || \
	preload=LD_PRELOAD=/root/mesa/b-wildcat/src/glx/libGL.so.1
exec /root/wildcat/bench/mesa-run.sh env DISPLAY=:1 WILDCAT_NATIVE=1 \
  vblank_mode=0 SDL_VIDEODRIVER=x11 YQ2_ALLOW_ROOT=1 \
  XDG_DATA_HOME="$Q2XDG" $preload $WCENV \
  sh -c "cd '$Q2DIR' && exec stdbuf -oL -eL '$Q2BIN' -datadir '$Q2DATADIR' +set vid_renderer gl1 +set s_initsound 0 +set r_mode -1 +set r_customwidth $Q2W +set r_customheight $Q2H +set vid_fullscreen 1 +set gl_swapinterval 0 $Q2ARGS"
