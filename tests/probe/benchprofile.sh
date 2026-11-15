#!/bin/sh
# benchprofile.sh -- profile ONLY a steady-state interval of one of our own
# benchmarks (matrix, planet, glwcscene) or of Quake II, the way q3profile.sh
# does it for Quake III: start the client exactly as the gate does, wait until
# it is actually rendering, let it warm, then attach perf to the running PID for
# a delimited interval with wildcat_state snapshotted at the same boundaries.
#
#   usage: benchprofile.sh <tag> <bench> [mode] [warm_s] [dur_s]
#     bench = matrix | planet | scene | q2 | q3
#     mode  = task  perf stat -e task-clock       CPU ms per frame -- THE number:
#                                                 how far a frame is from a
#                                                 13.33 ms vblank edge, and what
#                                                 an un-quantized swap would buy
#             cg    perf record --call-graph fp   attribution
#             flat  perf record -e cycles         no unwind overhead
#             stat  perf stat cycles,instructions IPC (2 counters, no multiplex)
#
#   env:  WCENV="X=1 Y=2"   extra environment for the client (as q2baseline.sh)
#         PLANET_ARGS        planet options (default "--no-fog", the gate's arm)
#         MATRIX_ARGS        matrix options (default none)
#
# The benchmarks are told to run for warm+dur+30 s (planet loops its flight,
# matrix takes -t), so the sampled interval is never near the start or the end.
# Quake II has no such knob: its demo lasts ~21 s, so the q2 defaults are
# warm 4 / dur 12 and the script flags an interval that outlived the demo.
#
# Holds the bench lock (the gate's flock) for the whole run, so a gate cannot
# start mid-profile and vice versa.
# Failed perf runs, finished demos and empty swapping intervals return nonzero.

set -e
# q3run1.sh and q3kill.sh are deployed beside this script (make probe-deploy),
# as q3baseline.sh finds them; /root no longer holds copies.
HERE=$(CDPATH= cd "$(dirname "$0")" && pwd)
TAG=${1:?usage: benchprofile.sh <tag> <bench> [mode] [warm] [dur]}
BENCH=${2:?bench = matrix | planet | scene | q2 | q3}
MODE=${3:-task}
case "$MODE" in
task|cg|flat|stat) ;;
*) echo "unknown mode $MODE"; exit 2 ;;
esac
LOCK=/var/lock/wildcat-bench.lock
if [ -z "$BENCHPROF_LOCKED" ]; then
	BENCHPROF_LOCKED=1 flock -n "$LOCK" "$0" "$@"
	rc=$?
	# flock -n says nothing when it loses; a silent refusal cost an A/B on
	#  (a stopped chain was still holding the lock).
	[ "$rc" = 1 ] && echo "### REFUSED: the bench lock $LOCK is held (another gate or profile is running)"
	exit $rc
fi
STATE=/sys/kernel/debug/dri/0/wildcat_state
OUT=/root/wildcat/bench/perf_${BENCH}_$TAG
LOG=/tmp/benchprof_${BENCH}_$TAG.log

case "$BENCH" in
matrix) COMM=matrix_square_r; WARM=${4:-15}; DUR=${5:-40}; SWAPS=1 ;;
planet) COMM=planet_asteroid; WARM=${4:-15}; DUR=${5:-40}; SWAPS=1 ;;
scene)  COMM=glwcscene;       WARM=${4:-8};  DUR=${5:-20}; SWAPS=0 ;;
q2)     COMM=quake2;          WARM=${4:-4};  DUR=${5:-12}; SWAPS=1 ;;
q3)     COMM=ioquake3;        WARM=${4:-4};  DUR=${5:-18}; SWAPS=1 ;;
*) echo "unknown bench $BENCH"; exit 2 ;;
esac
case "$WARM" in ''|*[!0-9]*) echo "warm must be a nonnegative integer"; exit 2 ;; esac
case "$DUR" in ''|*[!0-9]*) echo "dur must be a positive integer"; exit 2 ;; esac
[ "$DUR" -gt 0 ] || { echo "dur must be a positive integer"; exit 2; }
# The self-timed benches (matrix -t, planet --seconds, scene -T) are told to run
# just past the sampled interval so they EXIT ON THEIR OWN afterwards and their
# atexit driver report (batches, fallbacks, wall split) lands in the log; a
# SIGKILLed client prints nothing.  Steady detection takes ~4-10 s, hence +12.
RUN=$((WARM + DUR + 12))

swaps() { awk '/^swap_count/{print $2}' $STATE 2>/dev/null || echo 0; }
alive() { pgrep -x "$COMM" >/dev/null; }
stop_client() {
	if [ "$BENCH" = q2 ]; then /root/wildcat/bench/q2kill.sh >/dev/null 2>&1 || true; return; fi
	if [ "$BENCH" = q3 ]; then "$HERE"/q3kill.sh >/dev/null 2>&1 || true; return; fi
	pkill -x "$COMM" 2>/dev/null || true
	sleep 1
	pkill -KILL -x "$COMM" 2>/dev/null || true
}
CLIENT_STARTED=0
cleanup() {
	if [ "$CLIENT_STARTED" = 1 ]; then
		stop_client
		"$HERE"/screenmode.sh || true
	fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

echo "### benchprofile tag=$TAG bench=$BENCH mode=$MODE warm=${WARM}s dur=${DUR}s run=${RUN}s WCENV='$WCENV'"
alive && { echo "REFUSED: a $COMM is already running"; exit 1; }
pgrep -x Xorg >/dev/null || { echo "REFUSED: no X server"; exit 1; }
pgrep -x perf >/dev/null && { echo "REFUSED: a perf session is running"; exit 1; }
for p in ioquake3 quake2 glxgears piglit; do
	[ "$p" = "$COMM" ] && continue
	pgrep -x "$p" >/dev/null && { echo "REFUSED: $p is running"; exit 1; }
done

# The serial console at 9600 baud makes every printk a stall; the gate's
# benchlock turns it off for the run and so does this.
knob=/sys/module/printk/parameters/ignore_loglevel
if [ -w "$knob" ] && [ "$(cat "$knob")" = "Y" ]; then
	echo N > "$knob" 2>/dev/null && echo "### ignore_loglevel was ON -- turned OFF for this run"
fi
DISPLAY=:1 xset s off s noblank >/dev/null 2>&1 || true
DISPLAY=:1 xset s reset >/dev/null 2>&1 || true
# The refresh rate is part of the number (see screenmode.sh); start pinned.
/root/wildcat/bench/screenmode.sh || exit 1

rm -f "$LOG"
case "$BENCH" in
matrix)
	env -C /root/mesa meson devenv -C b-wildcat \
		env WILDCAT_NATIVE=1 DISPLAY=:1 vblank_mode=0 $WCENV \
		/root/wildcat/matrix_square_rotating -t $RUN $MATRIX_ARGS \
		>"$LOG" 2>&1 </dev/null &
	;;
planet)
	env -C /root/mesa meson devenv -C b-wildcat \
		env WILDCAT_NATIVE=1 DISPLAY=:1 vblank_mode=0 $WCENV \
		/root/wildcat/planet_asteroid_belt_bench ${PLANET_ARGS:---no-fog} --seconds $RUN \
		>"$LOG" 2>&1 </dev/null &
	;;
scene)
	env -C /root/mesa meson devenv -C b-wildcat \
		env WILDCAT_NATIVE=1 DISPLAY=:1 $WCENV \
		/root/wildcat/probe/glwcscene -n -t 4000 -s 0.05 -r 1 -T $((WARM + DUR + 4)) \
		>"$LOG" 2>&1 </dev/null &
	;;
q3)
	# EXACTLY the gate's Vogons configuration (q3vogons.sh -> q3baseline.sh):
	# the HQ cvar set, 1024x768, demo four, native game dlls, no fps cap.
	# Demo four is 1260 frames: ~32 s at ~40 fps (2026-11-07; it was ~43 s at
	# ~29 fps).  Rendering is steady ~10 s after launch, so warm 4 / dur 18 ends
	# the interval ~8 s before the demo does.  A client that exits early ends
	# the interval with it, and the "not alive" check below says so.
	# The packaged client and data, exactly as q3baseline.sh (the gate) runs them.
	Q3DIR=${Q3DIR:-/usr/lib/ioquake3}
	Q3DATADIR=${Q3DATADIR:-/usr/share/games/quake3}
	HQ="+set r_colorbits 32 +set r_texturebits 32 +set r_depthbits 24 \
+set r_picmip 0 +set r_vertexLight 0 +set r_lodbias 0 +set r_subdivisions 4 \
+set r_detailtextures 1 +set r_fastsky 0 +set com_maxfps 0 +set r_textureMode GL_LINEAR_MIPMAP_LINEAR \
+set vm_cgame 0 +set vm_game 0 +set vm_ui 0"
	cat "$Q3DATADIR"/baseq3/*.pk3 "$Q3DIR"/ioquake3 >/dev/null 2>&1 || true
	Q3DIR="$Q3DIR" Q3W=${Q3W:-1024} Q3H=${Q3H:-768} \
		Q3GAME="+set timedemo 1 $HQ ${Q3CVARS:-} +set nextdemo quit +demo ${Q3DEMO:-four}" WCENV="$WCENV" \
		setsid "$HERE"/q3run1.sh >"$LOG" 2>&1 </dev/null &
	;;
q2)
	cat /root/games/yquake2/build/release/baseq2/*.pak >/dev/null 2>&1 || true
	Q2W=${Q2W:-1280} Q2H=${Q2H:-720} \
		Q2ARGS="+set gl1_multitexture 1 +set gl1_overbrightbits 0 $Q2PRE +set timedemo 1 +demomap ${Q2DEMO:-demo1.dm2}" \
		WCENV="$WCENV" setsid /root/wildcat/bench/q2run1.sh >"$LOG" 2>&1 </dev/null &
	;;
esac
CLIENT_STARTED=1

# Wait for STEADY rendering: for the swapping clients swap_count must advance
# by a real frame's worth over a 2 s window (load and menus do not swap).  The
# devenv wrapper means there is no client process for the first seconds, so
# absence only means death after we have seen it alive once.
echo "### waiting for steady rendering"
prev=$(swaps); n=0; seen=0
while :; do
	sleep 2
	cur=$(swaps); d=$((cur - prev)); prev=$cur
	n=$((n + 2))
	[ -n "$BENCHPROF_TRACE" ] && echo "###   t=${n}s swaps+$d alive=$(pgrep -x "$COMM" | wc -l)"
	if [ "$SWAPS" = 1 ]; then
		[ "$d" -ge 15 ] && break
	else
		alive && break
	fi
	if [ $n -gt 120 ]; then echo "### TIMEOUT waiting for steady rendering"; stop_client; exit 1; fi
	if alive; then seen=1
	elif [ "$seen" = 1 ]; then echo "### client died after ${n}s"; tail -5 "$LOG"; exit 1; fi
done
echo "### steady after ${n}s (${d} swaps in the last 2 s)"
PID=$(pgrep -x "$COMM" || true)
case "$PID" in
''|*[!0-9]*) echo "### INVALID: expected exactly one $COMM pid"; exit 1 ;;
esac
echo "### client pid $PID; warming ${WARM}s before sampling"
sleep "$WARM"
if ! kill -0 "$PID" 2>/dev/null ||
   { { [ "$BENCH" = q2 ] || [ "$BENCH" = q3 ]; } &&
     grep -aq "frames.*seconds" "$LOG"; }; then
	echo "### INVALID: client exited or timedemo finished before sampling"
	exit 1
fi
# Preserve the actual client's runtime identity, rather than the devenv wrapper.
cat /proc/"$PID"/maps > "$OUT.maps"
tr '\000' ' ' < /proc/"$PID"/cmdline > "$OUT.cmdline"
readlink /proc/"$PID"/exe > "$OUT.exe"

# ---- the measured interval -------------------------------------------------
# wildcat_state at both boundaries: the swap hold / drain / wait counters are
# the wall-time instrument (a sleeping wait never shows up in perf).
cp $STATE $OUT.state0 2>/dev/null || true
S0=$(swaps); T0=$(date +%s%N)
# Retain perf's status, then collect the end snapshot even on failure.
PERF_RC=0
case "$MODE" in
task) perf stat -e task-clock,context-switches -p "$PID" -o $OUT.stat -- sleep "$DUR" 2>$OUT.perferr || PERF_RC=$? ;;
cg)   perf record -e cycles -F 499 --call-graph fp -p "$PID" -o $OUT.data -- sleep "$DUR" 2>$OUT.perferr || PERF_RC=$? ;;
flat) perf record -e cycles -F 997 -p "$PID" -o $OUT.data -- sleep "$DUR" 2>$OUT.perferr || PERF_RC=$? ;;
stat) perf stat -e cycles,instructions,task-clock,context-switches -p "$PID" -o $OUT.stat -- sleep "$DUR" 2>$OUT.perferr || PERF_RC=$? ;;
esac
T1=$(date +%s%N); S1=$(swaps)
cp $STATE $OUT.state1 2>/dev/null || true
# ----------------------------------------------------------------------------
ELAPSED_NS=$((T1 - T0)); FRAMES=$((S1 - S0))
ELAPSED=$(awk -v ns="$ELAPSED_NS" 'BEGIN { printf "%.6f", ns / 1e9 }')
INVALID=0
echo "### interval: $FRAMES swaps in ${ELAPSED}s"
[ "$FRAMES" -gt 0 ] && echo "$FRAMES $ELAPSED" | awk '{printf "### %.2f fps during the sampled interval\n", $1/$2}'
if [ "$PERF_RC" != 0 ]; then echo "### INVALID: perf exited $PERF_RC"; INVALID=1; fi
if ! kill -0 "$PID" 2>/dev/null; then
	echo "### INVALID: the client exited during the interval"; INVALID=1
fi
if { [ "$BENCH" = q2 ] || [ "$BENCH" = q3 ]; } &&
   grep -aq "frames.*seconds" "$LOG"; then
	echo "### INVALID: the timedemo finished during or before the interval"
	grep -a "frames.*seconds" "$LOG"
	INVALID=1
fi
if [ "$SWAPS" = 1 ] && [ "$FRAMES" -le 0 ]; then
	echo "### INVALID: no frames were observed during the interval"; INVALID=1
fi

# Quake III already has nextdemo=quit. Let it finish naturally after counters
# stop: SIGTERM can interrupt a GL call and re-enter GL from signal teardown,
# producing an unrelated EBUSY submission after the measured interval.
if [ "$BENCH" = q3 ]; then
	for i in $(seq 1 45); do alive || break; sleep 1; done
fi
# Give a self-timed bench the chance to exit by itself (atexit report), then
# make sure nothing is left. Quake II returns to its menu rather than exiting.
if [ "$SWAPS" = 1 ] && [ "$BENCH" != q2 ] && [ "$BENCH" != q3 ] || [ "$BENCH" = scene ]; then
	for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do alive || break; sleep 1; done
fi
stop_client
CLIENT_STARTED=0
/root/wildcat/bench/screenmode.sh || true
echo "### renderer:"; grep -a "GL_RENDERER\|native draw submission\|softpipe\|scanout\|refusing native" "$LOG" | head -3
echo "### driver report (atexit; unavailable after a forced kill):"
grep -a "wildcat: .*frames\|wildcat: of .*wall\|between flushes\|hardware T&L\|batches submitted\|fell back\|arena\|stall" "$LOG" | cut -c1-220 | head -8
echo "### perf stderr:"; grep -v "bpf_prog_info\|btf" $OUT.perferr 2>/dev/null || true
[ -f $OUT.stat ] && { echo "### perf stat:"; cat $OUT.stat; }
if { [ "$MODE" = task ] || [ "$MODE" = stat ]; } && [ -f $OUT.stat ] && [ "$FRAMES" -gt 0 ]; then
	awk -v f="$FRAMES" -v e="$ELAPSED" '/task-clock/ { gsub(",", "", $1);
		ms = $1; printf "### CPU %.2f ms/frame of %.2f ms/frame wall = %.0f%% busy (%.2f vblank periods of CPU)\n",
		ms / f, e * 1000 / f, 100 * ms / (e * 1000), ms / f / 13.333 }' $OUT.stat
fi
[ -f $OUT.data ] && { echo "### samples:"; perf report -i $OUT.data --stdio --header-only 2>/dev/null | grep -E "nr_events|sample|cpus" | head -5; }
if [ -f $OUT.state0 ] && [ -f $OUT.state1 ] && [ "$FRAMES" -gt 0 ]; then
	# Per-frame wall-time split of the swap ioctl over the interval: drain =
	# (previous hold's release wait +) engine consuming the ring, finish = the
	# flush/read pair (the true engine tail), ioctl = the whole SUBMIT_SWAP.
	# wait = time clients spent in WAIT ioctls.  All from the *_ns counters.
	echo "### per-frame swap split over the interval (ms/frame):"
	awk -v f="$FRAMES" '
		FNR == 1 { file++ }
		/^swap_ns/ { d[file] = $3; fi[file] = $5; io[file] = $14 }
		/^wait_ns/ { w[file] = $2 }
		/^hold_waiters/ { hw[file] = $2; hu[file] = $9 }
		/^swap_async/ { ha[file] = $8 }
		END {
			gsub(",", "", d[1]); gsub(",", "", d[2]); gsub(",", "", fi[1]); gsub(",", "", fi[2]); gsub(",", "", io[1]); gsub(",", "", io[2]);
			printf "###   drain %.2f  finish %.2f  swap-ioctl %.2f  WAIT-ioctl %.2f   (hold waiters +%d, %d us; avg hold now %s us)\n",
				(d[2]-d[1])/f/1e6, (fi[2]-fi[1])/f/1e6, (io[2]-io[1])/f/1e6, (w[2]-w[1])/f/1e6, hw[2]-hw[1], hu[2]-hu[1], ha[2]
		}' $OUT.state0 $OUT.state1
	grep -E "^(swap_async|hold_waiters|swap_isr|wait_count|swap_ns)" $OUT.state1 | sed 's/^/###   now: /'
fi
echo "### client log: $LOG   output: $OUT.*"
exit "$INVALID"
