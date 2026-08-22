#!/bin/sh
# q2kill.sh -- stop every yquake2 client, giving it a chance to flush first.
#
# SIGTERM, wait, and only then SIGKILL.  The order matters for a reason that
# cost this project a whole benchmark arm: yquake2's stdout is a redirected FILE
# and therefore block-buffered, so the timedemo result line can still be sitting
# in the client's stdio buffer when the harness decides to stop it.  SIGKILL
# throws that buffer away, and the run reports "NO TIMEDEMO LINE -- the run did
# not complete" about a demo that completed perfectly.  SIGTERM lets libc flush
# at exit, so even a run whose live detection failed leaves a readable log.
# (q2run1.sh also line-buffers the client, which fixes the detection itself;
# this is the belt to that braces, and it is what makes an old-style capped run
# still yield its number.)
#
# ESCALATION IS MANDATORY, not optional.  A GL client that ignores SIGTERM and
# hangs in teardown is a real hazard on this blade -- ioquake3 does exactly that
# -- and a client left alive holds the bench lock and the screen.  So the grace
# period is bounded and SIGKILL always follows.
#
#   usage: q2kill.sh [grace-seconds]      (default 8)
GRACE=${1:-8}

pids=$(pgrep -x quake2) || true
if [ -n "$pids" ]; then
	for p in $pids; do kill -TERM "$p" 2>/dev/null || true; done
	n=0
	while [ $n -lt "$GRACE" ] && pgrep -x quake2 >/dev/null; do
		sleep 1
		n=$((n + 1))
	done
	if pgrep -x quake2 >/dev/null; then
		echo "q2kill: SIGTERM ignored for ${GRACE}s -- escalating to SIGKILL"
		for i in 1 2 3 4 5 6; do
			pids=$(pgrep -x quake2) || true
			[ -z "$pids" ] && break
			for p in $pids; do kill -9 "$p" 2>/dev/null || true; done
			sleep 1
		done
	fi
fi
echo "q2_clients_remaining=$(pgrep -x quake2 | wc -l)"
