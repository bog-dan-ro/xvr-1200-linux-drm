#!/bin/sh
# q3profile.sh -- profile ONLY a steady-state 3D interval of a running client.
#
# The rule is explicit: do not launch a game under perf, that
# records loading, initialisation and map setup.  So this starts the client
# normally, waits until it is actually rendering the demo, lets it warm, and
# only then attaches perf to the already-running PID for a precisely delimited
# interval -- with wildcat_state snapshotted at exactly the same boundaries so
# the samples can be attributed to a known number of frames.
#
#   usage: q3profile.sh <tag> <mode> [warm_s] [dur_s]
#     mode = cg    perf record -e cycles --call-graph fp   (attribution)
#            flat  perf record -e cycles                   (no unwind overhead)
#            stat  perf stat -e cycles,instructions        (IPC; 2 counters, no
#                                                           multiplexing)
#            sys   perf stat -e raw_syscalls:sys_enter     (syscalls per frame)
#            task  perf stat -e task-clock                 (CPU ms per frame: the
#                                                           one number that says
#                                                           how far a frame is
#                                                           from a vblank edge)
#            sysw  system-wide companion, cycles, whole machine
#
# UltraSPARC IIIi has only ~2 PMU counters: asking for more multiplexes and
# scales the result, so the modes above never request more than two.

set -e
# q3run1.sh and q3kill.sh are deployed beside this script (make probe-deploy),
# as q3baseline.sh finds them; /root no longer holds copies.
HERE=$(CDPATH= cd "$(dirname "$0")" && pwd)
TAG=${1:-p}
MODE=${2:-cg}
WARM=${3:-25}
DUR=${4:-60}
# The packaged client and data, exactly as q3baseline.sh (the gate) runs them.
Q3DIR=${Q3DIR:-/usr/lib/ioquake3}
Q3DATADIR=${Q3DATADIR:-/usr/share/games/quake3}
W=${Q3W:-1280}
H=${Q3H:-720}
STATE=/sys/kernel/debug/dri/0/wildcat_state
OUT=/root/wildcat/bench/perf_$TAG
LOG=/tmp/q3prof_$TAG.log

swaps() { awk '/^swap_count/{print $2}' $STATE 2>/dev/null || echo 0; }

echo "### q3profile tag=$TAG mode=$MODE warm=${WARM}s dur=${DUR}s ${W}x${H}"
[ "$(pgrep -x ioquake3 | wc -l)" = "0" ] || { echo "REFUSED: client running"; exit 1; }
pgrep -x Xorg >/dev/null || { echo "REFUSED: no X server"; exit 1; }
pgrep -x perf >/dev/null && { echo "REFUSED: a perf session is running"; exit 1; }

echo "### warming the page cache"
cat "$Q3DATADIR"/baseq3/*.pk3 "$Q3DIR"/ioquake3 >/dev/null 2>&1 || true

rm -f "$LOG"
Q3DIR="$Q3DIR" Q3W="$W" Q3H="$H" \
	Q3GAME="+set timedemo 1 ${Q3CVARS:-} +demo ${Q3DEMO:-four}" \
	setsid "$HERE"/q3run1.sh >"$LOG" 2>&1 </dev/null &

# Wait for STEADY rendering: swap_count has to advance by a real frame's worth
# over a 2 s window.  Map load does no swaps, and the brief menu does far
# fewer, so this is what separates "running" from "rendering the demo".
# q3run1.sh goes through `meson devenv` and a wrapper shell, so for the first
# several seconds there is no ioquake3 process at all.  Absence only means
# death AFTER we have seen it alive once.
echo "### waiting for the demo to render"
prev=$(swaps); n=0; seen=0
while :; do
	sleep 2
	cur=$(swaps); d=$((cur - prev)); prev=$cur
	n=$((n + 2))
	[ "$d" -ge 15 ] && break
	if [ $n -gt 240 ]; then echo "### TIMEOUT waiting for steady 3D"; \
		"$HERE"/q3kill.sh; exit 1; fi
	if pgrep -x ioquake3 >/dev/null; then
		seen=1
	elif [ "$seen" = "1" ]; then
		echo "### client died after ${n}s"; exit 1
	fi
done
echo "### steady after ${n}s (${d} swaps in the last 2 s)"

PID=$(pgrep -x ioquake3 | head -1)
echo "### client pid $PID; warming ${WARM}s of steady 3D before sampling"
cp /proc/$PID/maps $OUT.maps 2>/dev/null || true
sleep "$WARM"

# ---- the measured interval -------------------------------------------------
S0=$(swaps)
T0=$(date +%s)
case "$MODE" in
cg)   perf record -e cycles -F 499 --call-graph fp -p "$PID" \
	-o $OUT.data -- sleep "$DUR" 2>$OUT.perferr ;;
flat) perf record -e cycles -F 997 -p "$PID" \
	-o $OUT.data -- sleep "$DUR" 2>$OUT.perferr ;;
stat) perf stat -e cycles,instructions -p "$PID" \
	-o $OUT.stat -- sleep "$DUR" 2>$OUT.perferr ;;
sys)  perf stat -e raw_syscalls:sys_enter,raw_syscalls:sys_exit -p "$PID" \
	-o $OUT.stat -- sleep "$DUR" 2>$OUT.perferr ;;
task) perf stat -e task-clock,context-switches -p "$PID" \
	-o $OUT.stat -- sleep "$DUR" 2>$OUT.perferr ;;
sysw) perf record -e cycles -F 499 -a -o $OUT.data -- sleep "$DUR" \
	2>$OUT.perferr ;;
*)    echo "unknown mode $MODE"; "$HERE"/q3kill.sh; exit 2 ;;
esac
T1=$(date +%s)
S1=$(swaps)
# ----------------------------------------------------------------------------

ELAPSED=$((T1 - T0))   # whole seconds; bc is not installed on the blade
FRAMES=$((S1 - S0))
echo "### interval: $FRAMES swaps in ${ELAPSED}s"
echo "$FRAMES $ELAPSED" | awk '{printf "### %.2f fps during the sampled interval\n", $1/$2}'

# The client must still have been rendering the demo for the WHOLE interval:
# if the timedemo ended part way through, the samples are not steady-state 3D.
if grep -aq "frames.*seconds" "$LOG"; then
	echo "### WARNING: the timedemo finished during or before the interval:"
	grep -a "frames.*seconds" "$LOG"
	echo "### -> this profile is NOT purely steady-state; discard it"
fi

"$HERE"/q3kill.sh
echo "### perf stderr:"; cat $OUT.perferr 2>/dev/null | grep -v "bpf_prog_info\|btf" || true
[ -f $OUT.stat ] && { echo "### perf stat:"; cat $OUT.stat; }
# task mode: CPU milliseconds per frame, against the 13.33 ms vblank period.
if [ "$MODE" = task ] && [ -f $OUT.stat ] && [ "$FRAMES" -gt 0 ]; then
	awk -v f="$FRAMES" -v e="$ELAPSED" '/task-clock/ { gsub(",", "", $1);
		ms = $1; printf "### CPU %.2f ms/frame of %.2f ms/frame wall = %.0f%% busy (%.2f vblank periods of CPU)\n",
		ms / f, e * 1000 / f, 100 * ms / (e * 1000), ms / f / 13.333 }' $OUT.stat
fi
[ -f $OUT.data ] && { echo "### samples:"; perf report -i $OUT.data --stdio \
	--header-only 2>/dev/null | grep -E "nr_events|sample|cpus" | head -5; }
echo "### output in $OUT.*"
