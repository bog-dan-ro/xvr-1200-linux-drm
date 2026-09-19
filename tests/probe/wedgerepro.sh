#!/bin/sh
# wedgerepro.sh -- try to provoke the ring-drain wedge with the instrument armed.
#
# The wedge (findings/phase4_memory_dma/ring_wedge_nextcb_equals_curcb_2026-09-19.md)
# has been seen twice, both times minutes into sustained GL with module reloads in
# the mix, and both times reporting the same state: 3 in-flight, ctrl 00000007,
# NEXTCB == CURCB.  The drain timeout now names its caller, flags NEXTCB == CURCB
# and prints whether a ring restart kick had fired and how long ago, so the next
# occurrence is a decision rather than a sighting.
#
# ⚠ nofbdev=1 is MANDATORY here.  Without it fbcon's deferred-io damage worker
# keeps drawing on a poisoned aperture and panics the box with no user action at
# all (findings/PCI_recovery.md section 2.4), which destroys the evidence this
# run exists to collect.
#
# ⚠ A wedge is recovered ONLY by a physical power cycle.  This script stops the
# moment it sees one; it must never reload afterwards (modreload.sh refuses too).
#
# ⚠ But nofbdev=1 may also remove the TRIGGER.  Both observed wedges differ in what
# preceded them: one had MSAA and 84 s of silence on a quiet console, the other a
# module load, fbcon taking over, and a ~25-line `vblank wait timed out` backtrace
# 47 s earlier on a LOUD 9600-baud console -- about two seconds of printk with DMA
# in flight.  So the console and fbdev are variables, not constants:
#
#   WR_PARAMS   insmod parameters       (default "indirect_exec=1 nofbdev=1")
#   WR_CONSOLE  quiet | loud            (default quiet)
#
# Reproducing the second occurrence needs `WR_PARAMS="indirect_exec=1"
# WR_CONSOLE=loud`, and then a wedge will very likely PANIC rather than merely
# hang, because fbcon's damage worker is live.  The instrumented drain message is
# printed before that happens and reaches the serial console, so the evidence
# survives -- read it there, not from the journal.
#
#   usage: wedgerepro.sh [max-minutes]        default 45
set -u
MAX_MIN=${1:-45}
PARAMS=${WR_PARAMS:-indirect_exec=1 nofbdev=1}
CONSOLE=${WR_CONSOLE:-quiet}
if [ "$CONSOLE" = loud ]; then
	echo Y > /sys/module/printk/parameters/ignore_loglevel; dmesg -n 7
else
	echo N > /sys/module/printk/parameters/ignore_loglevel; dmesg -n 1
fi
LOG=/root/work/wedgerepro.log
STATE=/sys/kernel/debug/dri/0/wildcat_recover
SCENE_ARGS="-t 4000 -s 0.05 -r 2 -T 10"
deadline=$(( $(date +%s) + MAX_MIN * 60 ))
: > "$LOG"

ring() { grep -E "^ring " "$STATE" 2>/dev/null || echo "ring (unreadable)"; }

wedged() {
	dmesg | grep -q "engine wedged" || return 1
	{
		echo "=== WEDGED during: $1 (iteration $2)"
		echo "=== ring counters at the wedge:"
		ring
		echo "=== the messages:"
		dmesg | grep -E "ring drain timeout|restarts |engine wedged|nobody cared" | tail -12
	} | tee -a "$LOG"
	return 0
}

i=0
while [ "$(date +%s)" -lt "$deadline" ]; do
	i=$((i + 1))
	echo "--- iteration $i  $(date -u +%H:%M:%S)  $(ring)" | tee -a "$LOG"

	# shellcheck disable=SC2086
	/root/wildcat/bench/modreload.sh $PARAMS \
		>> "$LOG" 2>&1 || { echo "reload refused -- stopping" | tee -a "$LOG"; break; }
	sync
	wedged "reload" "$i" && break

	# MSAA was the last driver activity before the first wedge, and nothing
	# else in this loop touches the multisample store.
	env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcmsaa >> "$LOG" 2>&1 || true
	sync
	wedged "glwcmsaa" "$i" && break

	env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcscene -n $SCENE_ARGS \
		>> "$LOG" 2>&1 || true
	sync
	wedged "glwcscene" "$i" && break

	env WILDCAT_NATIVE=1 DISPLAY=:1 vblank_mode=0 \
		/root/wildcat/planet_asteroid_belt_bench --no-fog >> "$LOG" 2>&1 || true
	sync
	wedged "planet" "$i" && break

	pkill -x Xorg 2>/dev/null || true
	n=0; while pgrep -x Xorg >/dev/null 2>&1; do n=$((n+1)); [ $n -gt 40 ] && break; sleep 0.5; done
	sleep 1
	/root/wildcat/wc3dscene -F 8 -r 2 -T 5 >> "$LOG" 2>&1 || true
	sync
	wedged "wc3dscene" "$i" && break
done
echo "=== stopped after $i iterations; final $(ring)" | tee -a "$LOG"
