#!/bin/sh
# Stop ioquake3 without allowing a stuck GL teardown to hold the display.
set -eu

pids=$(pgrep -x ioquake3 2>/dev/null || true)
[ -z "$pids" ] || kill $pids 2>/dev/null || true
n=0
while pgrep -x ioquake3 >/dev/null 2>&1 && [ "$n" -lt 20 ]; do
	sleep 0.1
	n=$((n + 1))
done
if pgrep -x ioquake3 >/dev/null 2>&1; then
	pids=$(pgrep -x ioquake3 2>/dev/null || true)
	[ -z "$pids" ] || kill -KILL $pids 2>/dev/null || true
fi
echo "q3_clients_remaining=$(pgrep -x ioquake3 2>/dev/null | wc -l)"
