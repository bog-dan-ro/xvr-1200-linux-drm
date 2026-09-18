#!/bin/sh
# q2baseline.sh -- one yquake2 timedemo with counters bracketed to the run.
#
# The Quake II counterpart of q3baseline.sh.  yquake2 was brought up on
#  but deliberately never timed (a compiler was running on the blade),
# so this establishes the protocol as well as the number.
#
# Run under benchlock.sh, which holds the exclusive lock and records the
# environment.  This script adds what a quotable measurement requires on top:
# a verified client count before and after, a warm page cache, and driver and
# kernel counter deltas taken at the SAME boundaries as the timing.
#
#   usage: q2baseline.sh <tag> [extra WCENV assignments]
#     e.g. q2baseline.sh nosubmit WILDCAT_NO_SUBMIT=1
#
# Differences from Q3 that matter:
#   - the demo is started with `demomap`, NOT `map`.  `+map demo1.dm2` silently
#     loads nothing at all: the client comes up, renders the menu, and sits
#     there until the cap kills it, with no error and no timedemo line.
#   - like Quake III, yquake2 does NOT exit when the timedemo finishes -- it
#     drops back to the MENU and keeps rendering, which would pollute the
#     counter delta.  So poll for the result line, snapshot at that boundary,
#     then kill.
#   - the client needs LD_PRELOAD of our libGL (q2run1.sh bakes that in):
#     ref_gl1.so links libglvnd, our Mesa is glvnd=disabled.

set -e
TAG=${1:-run}
shift 2>/dev/null || true
EXTRA="$*"
Q2DIR=${Q2DIR:-/usr/lib/yamagi-quake2}
Q2DATADIR=${Q2DATADIR:-/usr/share/games/quake2}
Q2XDG=${Q2XDG:-/root/wildcat/q2home-$TAG}
Q2PRE=${Q2PRE:-}
W=${Q2W:-1280}
H=${Q2H:-720}
DEMO=${Q2DEMO:-demo1.dm2}
STATE=/sys/kernel/debug/dri/0/wildcat_state
LOG=/tmp/q2_$TAG.log
# The helper scripts live BESIDE this one, because `make gate-deploy` ships
# tests/probe/*.sh as a set.  This used to call /root/q2run1.sh, /root/q2kill.sh
# and "$HERE"/q2count.sh by absolute path -- so the copies gate-deploy installed
# were never the copies that ran, and two of the three had no source of truth in
# the repo at all.  Same rot the Makefile's gate-deploy comment describes.
HERE=$(cd "$(dirname "$0")" && pwd)

echo "### q2baseline tag=$TAG  ${W}x${H}  demo=$DEMO  WCENV='$EXTRA'"
echo "### Q2DIR=$Q2DIR"
echo "### Q2XDG=$Q2XDG"
mkdir -p "$Q2XDG/YamagiQ2/baseq2"

# 1. no client may be alive before we start
"$HERE"/q2count.sh
if [ "$(pgrep -x quake2 | wc -l)" != "0" ]; then
	echo "REFUSED: a client is already running"; exit 1
fi
if ! pgrep -x Xorg >/dev/null; then
	echo "REFUSED: no X server"; exit 1
fi

# 2. warm the page cache -- the 184 MB pak0 dominates a cold first run
echo "### warming the page cache"
cat "$Q2DATADIR"/baseq2/*.pak >/dev/null 2>&1 || true
cat "$Q2DIR"/quake2 >/dev/null 2>&1 || true
cat "$Q2DIR"/ref_gl1.so >/dev/null 2>&1 || true

# 3. counters before
echo "### wildcat_state BEFORE"
cat $STATE 2>/dev/null || echo "(no debugfs state)"

# 4. the run.  timedemo 1 must be set BEFORE the demomap command; the result
# line is what bounds the counter interval, since the client returns to the
# menu rather than exiting.
rm -f "$LOG"
# Q2PRE goes in FRONT of the map command: Quake II applies "+set" in order, so
# anything that must be true before the level loads has to precede it.
#
# THE CANONICAL RENDER CONFIG IS PINNED HERE, not trusted to config.cfg
# (Quake II archives these and rewrites the file on every exit, so a stray
# hand run would silently change what the gate measures):
#   gl1_multitexture 1  -- single-pass world on two native units.  The old
#       forced 0 predates two-unit support; with the REPLACE-form recognizer
#       the whole world runs native single-pass: 25.5 -> 32.3
#       fps, culling on, demo completing.
#   gl1_overbrightbits 0 -- its GL_COMBINE env has no native shape and
#       diverts; 0 is also yquake2's default.
Q2W="$W" Q2H="$H" Q2DATADIR="$Q2DATADIR" Q2XDG="$Q2XDG" \
	Q2ARGS="+set gl1_multitexture 1 +set gl1_overbrightbits 0 $Q2PRE +set timedemo 1 +demomap $DEMO" WCENV="$EXTRA" \
	setsid "$HERE"/q2run1.sh >"$LOG" 2>&1 </dev/null &
#
# HARD CAP: never let a client sit on the screen longer than Q2CAP seconds of
# life.  A run that renders nothing still burns the blade and blocks the lock,
# and a client left alive is the hazard the hygiene rules exist for.
#
# 35 s.  The demo completes in ~25 s and the poll now sees the result line within
# a second of it finishing, so 35 is the whole run plus headroom.
#
# It was 80 s, sized for a harness that could not detect the end of the demo at
# all: with the client block-buffered the poll never matched, so EVERY run ran to
# the cap and the cap had to cover the worst case blind.  Now that the detection
# works (see RESULT_RE below) the cap only bounds the case where the demo never
# starts or never finishes -- which is the case it should have been sized for.
# Keep it tight: yquake2 can come up and sit in the MENU, and a menu that renders
# forever looks exactly like a demo running slowly, so a long cap turns "it never
# started" into lost minutes and an invalid result.
CAP=${Q2CAP:-35}
# The line Com_Printf emits at the end of a timedemo, cl_network.c:307:
#     "%i frames, %3.1f seconds: %3.1f fps\n\n"
# The pattern below has always matched that format.  What used to defeat it was
# BUFFERING, not the pattern: the client's stdout is this redirected file, so the
# line sat in a 4 KB stdio buffer and never reached the disk while the process
# lived.  q2run1.sh now runs the client line-buffered, so this poll sees the line
# within a second of the demo ending.  Do not "fix" the pattern.
RESULT_RE="frames,.*seconds:.*fps"
# n counts seconds since the client was launched, INCLUDING the settle below, so
# Q2CAP is the client's whole permitted lifetime rather than that plus five.
SETTLE=5
n=$SETTLE
sleep $SETTLE
capped=0
while pgrep -x quake2 >/dev/null; do
	if grep -aq "$RESULT_RE" "$LOG"; then
		break
	fi
	n=$((n + 2))
	if [ $n -ge $CAP ]; then
		echo "### CAP: stopping the client after ${n}s -- it never reported a"
		echo "### timedemo result while running.  If a result appears below"
		echo "### anyway, live detection is broken and the number is still real."
		capped=1
		break
	fi
	sleep 2
done

# 5. counters after, at the demo boundary
echo "### wildcat_state AFTER"
cat $STATE 2>/dev/null || echo "(no debugfs state)"

# 6. what the run said
echo "### renderer (must be 'native draw submission', not softpipe)"
grep -a "GL_RENDERER\|native draw submission\|softpipe" "$LOG" | head -4
live_result=0
if grep -aq "$RESULT_RE" "$LOG"; then
	live_result=1
	echo "### timedemo result"
	grep -a "$RESULT_RE" "$LOG"
fi

# 7. stop the client -- SIGTERM first, so stdio flushes at exit
"$HERE"/q2kill.sh || true
# A killed client leaves its 1280x720@60 mode behind; return the screen to the
# gate mode so the next arm is measured on the 75 Hz ladder (screenmode.sh).
"$HERE"/screenmode.sh || true

# 7a. RE-READ after the stop, but only if the live poll came up empty.  A
# graceful exit flushes whatever the client still held, so this is what turns a
# capped run into a reported number instead of a silently discarded one.  If the
# result only shows up HERE, the harness -- not the game -- is what failed, and
# it says so rather than letting a real measurement be read as a broken arm.
if [ "$live_result" = 0 ]; then
	if grep -aq "$RESULT_RE" "$LOG"; then
		echo "### timedemo result (only visible AFTER the stop)"
		grep -a "$RESULT_RE" "$LOG"
		echo "### ⚠ HARNESS BUG, not a game failure: the demo completed but the"
		echo "### poll never saw the result line while the client was alive, so"
		echo "### the counter interval above is NOT bounded by the demo and the"
		echo "### fps is the only trustworthy figure here.  Check that q2run1.sh"
		echo "### still runs the client under stdbuf -oL."
	else
		echo "NO TIMEDEMO LINE -- the run did not complete"
	fi
fi
echo "### wildcat_drops"
grep -a "wildcat_drops\|drops=\|draws=" "$LOG" | tail -20 || true
"$HERE"/q2count.sh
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
# cries wolf every time is worse than no gate; this one did until .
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
if ! grep -aqE '^[1-9][0-9]* frames,.*seconds:.*fps' "$LOG"; then
	echo "### INVALID: Quake II did not run a non-empty timedemo"
	exit 1
fi
