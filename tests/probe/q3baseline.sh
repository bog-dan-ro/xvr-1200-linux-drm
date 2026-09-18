#!/bin/sh
# q3baseline.sh -- one ioquake3 timedemo with counters bracketed to the run.
#
# Run under benchlock.sh, which holds the exclusive lock and records the
# environment.  This script adds what a quotable measurement requires on top:
# a verified client count before and after, a warm page cache, and driver and
# kernel counter deltas taken at the SAME boundaries as the timing, so the
# cumulative process-lifetime numbers can be attributed.
#
#   usage: q3baseline.sh <tag> [extra WCENV assignments]
#     e.g. q3baseline.sh nosubmit WILDCAT_NO_SUBMIT=1
#
# To match the published vogons.org Quake III comparison chart -- demo001,
# 1024x768, 32-bit colour and textures, lightmap lighting, full detail:
#
#   Q3DEMO=demo001 Q3W=1024 Q3H=768 Q3CVARS="+set r_colorbits 32 \
#     +set r_texturebits 32 +set r_depthbits 24 +set r_picmip 0 \
#     +set r_vertexLight 0 +set r_lodbias 0 +set r_subdivisions 4 \
#     +set r_detailtextures 1 +set r_fastsky 0 +set com_maxfps 0" \
#     q3baseline.sh vogons1024
#
# ONE deviation from that chart is forced and must be stated with any number
# produced this way: q3run1.sh passes r_ext_multitexture 0, because native
# texturing is still texture unit 0 only.  Quake III then draws the lightmap in
# a SECOND pass, so we render the same image with roughly twice the draw calls
# and twice the fill.  That makes our number pessimistic, not flattering, but it
# is not the same workload and must never be quoted as if it were.

set -e
TAG=${1:-run}
shift 2>/dev/null || true
EXTRA="$*"
Q3DIR=${Q3DIR:-/usr/lib/ioquake3}
Q3DATADIR=${Q3DATADIR:-/usr/share/games/quake3}
W=${Q3W:-1280}
H=${Q3H:-720}
# Q3DEMO/Q3CVARS exist so a run can match an EXTERNAL benchmark's published
# conditions without editing this script.  The defaults reproduce every earlier
# result in docs/16-testing-and-instruments.md section 16.11 unchanged (`demo four`, no extra cvars); the
# vogons.org Quake III comparison chart needs
#   Q3DEMO=demo001 Q3W=1024 Q3H=768 Q3CVARS="$Q3CVARS_HQ"
# and the X screen must be the same size or double buffering is silently
# skipped (wildcat_vbuf_fb_is_scanout compares sizes).
DEMO=${Q3DEMO:-four}
CVARS=${Q3CVARS:-}
# Q3QUIT=1 makes the client EXIT when the timedemo finishes, instead of dropping
# back to the game and being SIGKILLed.
#
# That matters for more than tidiness: the Mesa driver dumps its whole counter
# set (per-frame draw/triangle counts, the pack/DRAW/SWAP/TEX split, the
# app-plus-state-tracker share, texture residency) from an `atexit` handler, and
# SIGKILL means it never runs -- so the numbers that would attribute the frame
# have never once been printed for Quake III.
#
# `nextdemo` is the hook: CL_DemoCompleted() calls CL_NextDemo(), which issues
# the cvar's contents as a command (cl_main.c:927, :1181).  Default stays off so
# every earlier result in docs/16-testing-and-instruments.md section 16.11 remains reproducible unchanged.
QUIT=${Q3QUIT:-0}
[ "$QUIT" = "1" ] && CVARS="$CVARS +set nextdemo quit"
STATE=/sys/kernel/debug/dri/0/wildcat_state
LOG=/tmp/q3_$TAG.log
HERE=$(CDPATH= cd "$(dirname "$0")" && pwd)

echo "### q3baseline tag=$TAG  ${W}x${H}  demo=$DEMO  WCENV='$EXTRA'"
echo "### Q3DIR=$Q3DIR"
[ -n "$CVARS" ] && echo "### extra cvars: $CVARS"

# 1. no client may be alive before we start (SIGTERM hangs it; q3kill SIGKILLs)
"$HERE"/q3count.sh
if [ "$(pgrep -x ioquake3 | wc -l)" != "0" ]; then
	echo "REFUSED: a client is already running"; exit 1
fi
if ! pgrep -x Xorg >/dev/null; then
	echo "REFUSED: no X server"; exit 1
fi

# 2. warm the page cache -- the 479 MB pak0 dominates a cold first run
echo "### warming the page cache"
cat "$Q3DATADIR"/baseq3/*.pk3 >/dev/null 2>&1 || true
cat "$Q3DIR"/ioquake3 >/dev/null 2>&1 || true

# 3. counters before
echo "### wildcat_state BEFORE"
cat $STATE 2>/dev/null || echo "(no debugfs state)"

# 4. the run
rm -f "$LOG"
Q3DIR="$Q3DIR" Q3W="$W" Q3H="$H" \
	Q3GAME="+set timedemo 1 $CVARS +demo $DEMO" WCENV="$EXTRA" \
	setsid "$HERE"/q3run1.sh >"$LOG" 2>&1 </dev/null &
sleep 5
# A timedemo does NOT exit when it finishes -- it prints its result and drops
# back to the game, which keeps rendering and would pollute the counter delta.
# Poll for the result line instead, and take the AFTER snapshot the moment it
# appears; only then kill the client.
n=0
while ! grep -aq "frames.*seconds" "$LOG"; do
	if ! pgrep -x ioquake3 >/dev/null; then
		echo "### client exited before printing a result"
		break
	fi
	n=$((n + 2))
	if [ $n -gt 900 ]; then
		echo "### TIMEOUT after ${n}s"
		break
	fi
	sleep 2
done

# 5. counters after, taken at the demo boundary, BEFORE killing the client
echo "### wildcat_state AFTER"
cat $STATE 2>/dev/null || echo "(no debugfs state)"

# 6. what the run said
echo "### renderer (must be 'native draw submission', not softpipe)"
grep -a "GL_RENDERER\|gl_renderer\|native draw submission\|softpipe" "$LOG" | head -4
echo "### timedemo result"
grep -a "frames.*seconds" "$LOG" || echo "NO TIMEDEMO LINE -- the run did not complete"
echo "### native game module (vm_cgame=0)"
if ! grep -a 'cgame.so) found vmMain' "$LOG"; then
	echo "INVALID: vm_cgame=0 did not load the native cgame.so"
	exit 1
fi

# 7. now stop it.  SIGKILL: ioquake3 catches SIGTERM and hangs in GL shutdown.
# That also means atexit never runs, so the Mesa wildcat_drops dump is not
# available here -- the kernel counter deltas above are the interval evidence.
#
# With Q3QUIT=1 the client quits by itself, so give it a bounded chance to run
# its atexit handlers before falling back to SIGKILL.
if [ "$QUIT" = "1" ]; then
	w=0
	while pgrep -x ioquake3 >/dev/null; do
		w=$((w + 1))
		if [ $w -gt 60 ]; then
			echo "### client did not exit within ${w}s -- killing"
			break
		fi
		sleep 1
	done
	[ $w -le 60 ] && echo "### client exited cleanly after ${w}s"
fi
"$HERE"/q3kill.sh
# Return the screen to the gate mode/refresh (see screenmode.sh): a killed
# fullscreen client leaves its mode behind and SDL inherits the refresh.
/root/wildcat/bench/screenmode.sh || true
echo "### Mesa driver counters (atexit; needs Q3QUIT=1)"
grep -a "wildcat: .*frames\|wildcat: of .*wall\|between flushes\|hardware T&L\|batches submitted\|texture residency\|texture path TOTAL\|SWAP split\|wildcat_drops\|drops=\|draws=" \
	"$LOG" | tail -20 || true
"$HERE"/q3count.sh
# 8. DID THE KERNEL REFUSE ANY DRAW?
#
# Nothing used to look, and that is how a validator rejection hid for weeks: a
# lost draw in one frame of a timedemo does not change the picture enough to
# notice and does not change the fps enough to see, so the run just reports a
# number and nobody is any the wiser.  The client prints its diagnostic ONCE per
# process and the kernel's drm_warn_once fires ONCE per module load, so both
# have to be checked here or a run that dropped draws reads as a clean one.
#
# A rejection does not invalidate the timing, but it does mean the frames were
# not the frames the client asked for -- so say so loudly, next to the number.
# NOT `$(grep -c ... || echo 0)`: on no match `grep -c` PRINTS "0" and THEN
# exits 1, so the `|| echo 0` appends a second zero and rejects becomes "0\n0",
# which is != "0" and fires the banner below on every clean run.  A gate that
# cries wolf every time is worse than no gate; this one did until.
rejects=$(grep -ac "SUBMIT/DRAW failed" "$LOG" 2>/dev/null) || rejects=0
case "$rejects" in '' | *[!0-9]*) rejects=0 ;; esac
if [ "$rejects" != "0" ]; then
	echo "### !!! THE KERNEL REFUSED AT LEAST ONE DRAW IN THIS RUN !!!"
	echo "### the client reports its rejection once per process, so this is"
	echo "### a floor, not a count.  The frames rendered are NOT the frames"
	echo "### the client asked for.  Kernel side (once per module load):"
	dmesg | grep "DRAW rejected" | tail -3
	echo "### rmmod/insmod before chasing it, or drm_warn_once will show you"
	echo "### a message from an earlier run whose entry index will not match."
else
	echo "### no DRAW was refused by the kernel in this run"
fi

echo "### log kept at $LOG"
