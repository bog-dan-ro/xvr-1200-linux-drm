#!/bin/sh
# Report the exact ioquake3 client set used by the benchmark hygiene checks.
set -eu

pids=$(pgrep -x ioquake3 2>/dev/null || true)
if [ -n "$pids" ]; then
	ps -o pid=,ppid=,stat=,etime=,comm= -p "$(echo "$pids" | paste -sd, -)"
fi
echo "q3_clients=$(printf '%s\n' "$pids" | awk 'NF { n++ } END { print n + 0 }')"
