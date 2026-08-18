#!/bin/sh
# benchlock.sh -- run exactly one timed workload on an otherwise idle blade.
#
# findings/profile/handoff_performance_2026-08-08.md makes this mandatory:
# parallel benchmarks do not shorten the experiment, they invalidate it.  This
# wrapper takes an exclusive host-wide lock, refuses to start if any other
# benchmark, game, perf session or test client is present, records the
# environment the run happened in, and brackets it with kernel-log snapshots so
# an unexpected console-eligible message can invalidate the measurement.
#
#   usage: benchlock.sh <logfile> <command> [args...]
#
# Exit 1 = refused (lock held, or an interfering process is running).

set -e
LOCK=/var/lock/wildcat-bench.lock
LOG="$1"; shift
[ -n "$LOG" ] || { echo "usage: benchlock.sh <logfile> <command>..."; exit 2; }

# Re-exec under an exclusive, non-blocking flock.
if [ -z "$BENCHLOCK_HELD" ]; then
	BENCHLOCK_HELD=1 flock -n "$LOCK" "$0" "$LOG" "$@"
	rc=$?
	[ "$rc" = 1 ] && echo "(exit 1: refused -- lock held or blade not idle)"
	exit $rc
fi

# Nothing else may be running.  ioquake3 catches SIGTERM and hangs in GL
# shutdown, so a stale client is a real hazard: refuse rather than measure.
busy=""
for p in ioquake3 quake2 yquake2 perf glxgears piglit wcasibench wcmembench wcreadbench; do
	n=$(pgrep -x "$p" 2>/dev/null | wc -l)
	[ "$n" = "0" ] || busy="$busy $p($n)"
done
if [ -n "$busy" ]; then
	echo "REFUSED: interfering processes running:$busy"
	exit 1
fi

#
# Hide the text cursor on the console for the duration of the run.
#
# This is NOT cosmetic.  fbcon redraws the blinking cursor about twice a second;
# each redraw is console damage, which goes through drm_fb_helper_damage_work ->
# wildcat_fb_dirty and competes with 3D submission for the same engine and
# dma_mutex.  Measured on 2026-08-10 with a 32-deep fullscreen-quad fill
# (wc3dscene -F 32), cursor visible vs hidden vs visible again:
#
#   396.1 -> 417.2 -> 397.0 MPixel/s     i.e. the cursor costs 5.1%
#
# That is larger than most changes this project measures, so leaving it on
# would silently tax every timed run.  cursor_blink alone is NOT enough: once
# the VT has been told to hide the cursor, the blink setting is irrelevant, and
# toggling blink back on does not bring it back.  Restore it on the way out so
# an interactive console is not left without a cursor.
CURSOR_TTY=/dev/tty0
if [ -w "$CURSOR_TTY" ]; then
	printf '\033[?25l' > "$CURSOR_TTY" 2>/dev/null || true
	trap 'printf "\033[?25h" > "$CURSOR_TTY" 2>/dev/null || true' EXIT INT TERM
fi

exec >"$LOG" 2>&1
echo "=== benchlock run $(date -u +%Y-%m-%dT%H:%M:%SZ)"
echo "command: $*"
echo
# THIS BLADE BOOTS WITH `ignore_loglevel` AND A 9600-BAUD SERIAL CONSOLE.
#
# Together those mean every printk, at any level, is written out one character at
# a time at 9600 baud -- roughly a millisecond per character, so an 80-column
# line stalls the kernel for ~80 ms with interrupts disabled for much of it.  It
# is not a small tax on a measurement, it is a different machine: with it on, the
# swap-atomicity regression test wcswapmisr fails because the display-select FILL
# misses its ~650 us blanking window, and it fails ONLY in the suite, which is
# what makes it look like a code regression.
#
# This file already recorded `ignore_loglevel` and nobody read it.  So now it is
# turned OFF and the fact is printed loudly.  The runtime knob does not survive a
# reboot; the durable fix is removing `ignore_loglevel` from the boot cmdline.
quiet_console() {
	knob=/sys/module/printk/parameters/ignore_loglevel

	[ -w "$knob" ] || return 0
	[ "$(cat "$knob")" = "Y" ] || return 0
	echo N > "$knob" 2>/dev/null || return 0
	echo "!!! ignore_loglevel was ON -- every printk was going to the"
	echo "!!! ${consdev:-serial} console.  Turned OFF for this run."
	echo "!!! It is still on the BOOT CMDLINE, so it returns on reboot:"
	echo "!!!   remove ignore_loglevel from the kernel command line."
}

echo "=== environment"
uname -a
echo "cmdline: $(cat /proc/cmdline)"
consdev=$(grep -o 'console=ttyS[^ ]*' /proc/cmdline | head -1)
quiet_console
echo "ignore_loglevel: $(cat /sys/module/printk/parameters/ignore_loglevel)"
echo "printk: $(cat /proc/sys/kernel/printk)"
echo "serial console: ${consdev:-none}"
echo "uptime: $(uptime)"
echo "module: $(readelf -nW /root/wildcat/wildcat_kms.ko 2>/dev/null | \
	grep -A1 'Build ID' | tr -d '\n' | sed 's/.*Build ID: //')"
echo "wildcat params:"
for f in /sys/module/wildcat_kms/parameters/*; do
	printf "  %s=%s\n" "$(basename "$f")" "$(cat "$f" 2>/dev/null)"
done
echo "gcc: $(gcc --version | head -1)"
echo "cpu: $(grep -m1 '^cpu' /proc/cpuinfo)  caps: $(grep -m1 cpucaps /proc/cpuinfo)"
# There is no governor to pin on this platform: the kernel exposes no cpufreq
# and no cpuidle for sparc64/Jalapeno, and clock_tick is fixed.  Record it, so
# a future run on a machine that DOES scale cannot be silently compared.
if [ -r /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor ]; then
	echo "governor: $(cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor | tr '\n' ' ')"
else
	echo "governor: none (no cpufreq); clock_tick $(cat /sys/devices/system/cpu/cpu0/clock_tick) Hz fixed"
fi
[ -d /sys/devices/system/cpu/cpu0/cpuidle ] && echo "cpuidle: present" || \
	echo "cpuidle: none"
echo
before=$(dmesg | wc -l)
echo "=== last kernel message before the run:"
dmesg | tail -1
echo
echo "=== output"
set +e
"$@"
rc=$?
echo
echo "=== kernel messages emitted during the run"
echo "    (any line here invalidates a timed result):"
dmesg | tail -n +$((before + 1))
echo "=== exit $rc at $(date -u +%Y-%m-%dT%H:%M:%SZ)"
exit $rc
