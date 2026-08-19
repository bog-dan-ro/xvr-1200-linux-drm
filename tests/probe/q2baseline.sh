#!/bin/sh
# q2baseline.sh -- one yquake2 timedemo with counters bracketed to the run.
#
# The Quake II counterpart of q3baseline.sh.  yquake2 was brought up on
# 2026-08-08 but deliberately never timed (a compiler was running on the blade),
# so this establishes the protocol as well as the number.
#
# Run under benchlock.sh, which holds the exclusive lock and records the
# environment.  This script adds what the performance handoff requires on top:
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
Q2DIR=${Q2DIR:-/root/games/yquake2/build/release}
W=${Q2W:-1280}
H=${Q2H:-720}
DEMO=${Q2DEMO:-demo1.dm2}
STATE=/sys/kernel/debug/dri/0/wildcat_state
LOG=/tmp/q2_$TAG.log

echo "### q2baseline tag=$TAG  ${W}x${H}  demo=$DEMO  WCENV='$EXTRA'"
echo "### Q2DIR=$Q2DIR"

# 1. no client may be alive before we start
/root/q2count.sh
if [ "$(pgrep -x quake2 | wc -l)" != "0" ]; then
	echo "REFUSED: a client is already running"; exit 1
fi
if ! pgrep -x Xorg >/dev/null; then
	echo "REFUSED: no X server"; exit 1
fi

# 2. warm the page cache -- the 184 MB pak0 dominates a cold first run
echo "### warming the page cache"
cat "$Q2DIR"/baseq2/*.pak >/dev/null 2>&1 || true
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
Q2W="$W" Q2H="$H" \
	Q2ARGS="$Q2PRE +set timedemo 1 +demomap $DEMO" WCENV="$EXTRA" \
	setsid /root/q2run1.sh >"$LOG" 2>&1 </dev/null &
#
# HARD CAP: never let a client sit on the screen longer than Q2CAP seconds.
# A run that renders nothing still burns the blade and blocks the lock, and a
# client left alive is the hazard the hygiene rules exist for.  When the cap
# fires the result is INVALID by construction and says so.
# 80 s, not 180: yquake2 does not always reach the demo.  It can come up and sit
# in the MENU -- and a menu that renders forever looks exactly like a demo that
# is running slowly, so a long cap turns "it never started" into three lost
# minutes and an invalid result.  demo1 renders in ~48 s but the level load in
# front of it is not free, and 60 s cut a legitimate run short; 80 is the whole
# thing plus headroom and no more.
CAP=${Q2CAP:-80}
n=0
sleep 5
while pgrep -x quake2 >/dev/null; do
	if grep -aq "frames,.*seconds:.*fps" "$LOG"; then
		break
	fi
	n=$((n + 2))
	if [ $n -ge $CAP ]; then
		echo "### CAP: killing the client after ${n}s -- RESULT INVALID"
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
echo "### timedemo result"
grep -a "frames,.*seconds:.*fps" "$LOG" || echo "NO TIMEDEMO LINE -- the run did not complete"

# 7. stop anything left over
/root/q2kill.sh >/dev/null 2>&1 || true
echo "### wildcat_drops"
grep -a "wildcat_drops\|drops=\|draws=" "$LOG" | tail -20 || true
/root/q2count.sh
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
# cries wolf every time is worse than no gate; this one did until 2026-08-19.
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
