#!/bin/sh
# q2count.sh -- how many yquake2 client PROCESSES exist right now.
#
# ⚠ This counts processes, nothing else.  It is a hygiene check ("is the blade
# idle before I measure?", "did anything survive the stop?") and it is sampled
# at moments when the answer should be zero.  It is NOT a count of wildcat GL
# clients and says nothing about whether the driver saw a client: a
# `q2_clients=0` from before the run and another from after the kill are both
# expected, and reading them as "the client never registered" is a mistake this
# project has actually made.  For what the driver saw, read the client's own
# statistics block or debugfs wildcat_state.
pids=$(pgrep -x quake2) || true
echo "q2_clients=$(echo $pids | wc -w)"
for p in $pids; do
	echo "  pid=$p state=$(awk '{print $3}' /proc/"$p"/stat 2>/dev/null)"
done
