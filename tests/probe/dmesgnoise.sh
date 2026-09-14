#!/bin/sh
# dmesgnoise.sh -- count a dmesg pattern over N module reloads, with a chosen
# source of console traffic.  Written for the `vblank wait timed out` warning, kept
# because "is this splat mine or the environment's" is a recurring question and
# a single clean load is never the answer.
#
#   usage: dmesgnoise.sh <module.ko> <rounds> <tag> [mode] [pattern]
#
#   mode  quiet   -- ignore_loglevel=N: NOTHING reaches a console       (default)
#         fbcon   -- ignore_loglevel=N + 3000 lines/round to /dev/tty1:
#                    many fbdev damage commits, still no serial traffic
#         serial  -- ignore_loglevel=Y: every kernel message goes to
#                    console=ttyS0,9600 as well as tty0
#         loud    -- serial + 40 extra lines/round to /dev/kmsg: the DELIBERATE
#                    reproducer.  40 lines is ~3.7 s of wire time at 9600 baud,
#                    matched to the 4 s observation window and recoverable.
#
# WHY THE MODES.  That investigation proved (the documentation set in docs/
# docs/16-testing-and-instruments.md section 16.12) that this blade's 9600-baud
# serial console transmits with LOCAL INTERRUPTS DISABLED -- sunsu_console_write
# holds the port lock irqsave and wait_for_xmitr busy-waits ~1.04 ms per
# CHARACTER -- and that wildcat's irq 40 is delivered to CPU0 alone.  So one
# ~96-character kernel line blocks the wildcat ISR for DRM's entire 100 ms
# vblank budget.  `quiet` vs `serial` is therefore the A/B that tells an
# environment artefact from a driver defect, and `fbcon` is the control that
# rules out "more damage commits" as the cause: 893 commits in `fbcon` produced
# zero splats where 24 in `serial` produced two.
#
# `loud` IS CAPPED AT 40 LINES ON PURPOSE.  4000 was tried; /dev/kmsg accepts
# records far faster than 960 char/s drains them, so the backlog made the blade
# unreachable for ~25 minutes with RCU stalls on both CPUs.  Do not raise the cap.
#
# Direct confirmation of the mechanism, if you would rather measure than count:
# serviced VRT edges over a fixed wall interval, from wildcat_state, were
# 60.0/s quiet and 15.5/s while 200 lines went to the serial console -- 74% of
# the blanking edges collapsed because CPU0 could not take the interrupt.
set -e
KO=$1
N=${2:-10}
TAG=${3:-run}
MODE=${4:-quiet}
PAT=${5:-vblank wait timed out}
[ -n "$KO" ] && [ -r "$KO" ] || { echo "usage: $0 <module.ko> <rounds> <tag> [quiet|fbcon|serial|loud] [pattern]"; exit 2; }

case $MODE in
serial|loud) echo Y > /sys/module/printk/parameters/ignore_loglevel ;;
*)           echo N > /sys/module/printk/parameters/ignore_loglevel ;;
esac

LOG=/root/wildcat/dmesgnoise-$TAG.log
: > "$LOG"
LINE='dmesgnoise-0123456789-0123456789-0123456789-0123456789-0123456789-0'
hits=0
commits=0
i=1
while [ $i -le "$N" ]; do
	if lsmod | grep -q '^wildcat_kms'; then
		rmmod wildcat_kms || { echo "round $i: rmmod FAILED" | tee -a "$LOG"; exit 1; }
	fi
	sync
	dmesg -C >/dev/null
	BP=""
	if [ "$MODE" = fbcon ]; then
		( j=0; while [ $j -lt 3000 ]; do echo "$LINE" > /dev/tty1 2>/dev/null; j=$((j + 1)); done ) &
		BP=$!
	elif [ "$MODE" = loud ]; then
		( j=0; while [ $j -lt 40 ]; do echo "$LINE" > /dev/kmsg; j=$((j + 1)); done ) &
		BP=$!
	fi
	insmod "$KO" || { echo "round $i: insmod FAILED" | tee -a "$LOG"; exit 1; }
	sleep 4
	# `wait` on a job we just SIGTERMed returns 143.  Under `set -e` that is
	# the command after the final `&&`, so it aborted the whole run after
	# round 1 -- silently, with an empty log and exit 0.  Swallow both.
	if [ -n "$BP" ]; then
		kill $BP 2>/dev/null || true
		wait $BP 2>/dev/null || true
	fi
	n=$(dmesg | grep -c "$PAT" || true)
	sw=$(sed -n 's/^scanout_writes *\([0-9]*\).*/\1/p' \
		/sys/kernel/debug/dri/0/wildcat_state 2>/dev/null)
	hits=$((hits + n))
	commits=$((commits + ${sw:-0}))
	echo "$TAG round $i: hits=$n damage_commits=${sw:-?}" | tee -a "$LOG"
	i=$((i + 1))
done
echo "$TAG TOTAL over $N loads (mode=$MODE): hits=$hits damage_commits=$commits" | tee -a "$LOG"
