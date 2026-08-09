#!/bin/sh
# q3baseline.sh -- one ioquake3 timedemo with counters bracketed to the run.
#
# Run under benchlock.sh, which holds the exclusive lock and records the
# environment.  This script adds what the performance handoff requires on top:
# a verified client count before and after, a warm page cache, and driver and
# kernel counter deltas taken at the SAME boundaries as the timing, so the
# cumulative process-lifetime numbers can be attributed.
#
#   usage: q3baseline.sh <tag> [extra WCENV assignments]
#     e.g. q3baseline.sh nosubmit WILDCAT_NO_SUBMIT=1

set -e
TAG=${1:-run}
shift 2>/dev/null || true
EXTRA="$*"
Q3DIR=${Q3DIR:-/root/games/ioqauke3/ioq3/b/RelWithDebInfo}
W=${Q3W:-1280}
H=${Q3H:-720}
STATE=/sys/kernel/debug/dri/0/wildcat_state
LOG=/tmp/q3_$TAG.log

echo "### q3baseline tag=$TAG  ${W}x${H}  WCENV='$EXTRA'"
echo "### Q3DIR=$Q3DIR"

# 1. no client may be alive before we start (SIGTERM hangs it; q3kill SIGKILLs)
/root/q3count.sh
if [ "$(pgrep -x ioquake3 | wc -l)" != "0" ]; then
	echo "REFUSED: a client is already running"; exit 1
fi
if ! pgrep -x Xorg >/dev/null; then
	echo "REFUSED: no X server"; exit 1
fi

# 2. warm the page cache -- the 479 MB pak0 dominates a cold first run
echo "### warming the page cache"
cat "$Q3DIR"/baseq3/*.pk3 >/dev/null 2>&1 || true
cat "$Q3DIR"/ioquake3 >/dev/null 2>&1 || true

# 3. counters before
echo "### wildcat_state BEFORE"
cat $STATE 2>/dev/null || echo "(no debugfs state)"

# 4. the run
rm -f "$LOG"
Q3DIR="$Q3DIR" Q3W="$W" Q3H="$H" \
	Q3GAME="+set timedemo 1 +demo four" WCENV="$EXTRA" \
	setsid /root/q3run1.sh >"$LOG" 2>&1 </dev/null &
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

# 7. now stop it.  SIGKILL: ioquake3 catches SIGTERM and hangs in GL shutdown.
# That also means atexit never runs, so the Mesa wildcat_drops dump is not
# available here -- the kernel counter deltas above are the interval evidence.
/root/q3kill.sh
echo "### wildcat_drops (only present if the client exited cleanly)"
grep -a "wildcat_drops\|drops=\|draws=" "$LOG" | tail -20 || true
/root/q3count.sh
echo "### log kept at $LOG"
