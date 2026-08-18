#!/bin/sh
# gaterun.sh -- gate FIRST, measure second.  Never quote an fps without this.
#
# A performance number from a build whose correctness has not been re-checked is
# worse than no number: it is the number you act on.  This session produced a
# change that made Quake III 60% faster by having the kernel reject most of its
# submissions, and the counters looked plausible.  So the two halves are welded
# together here.
#
#   usage: gaterun.sh <tag> [WCENV assignments...]
#
#   1. X down  -> tests/run-suite.sh regression   (needs DRM master)
#   2. X down  -> WILDCAT_MESA=1 run-suite.sh mesa
#   3. X down  -> run-suite.sh multitex
#   4. X up    -> q3vogons.sh <tag>            Quake III
#   5. X up    -> q2baseline.sh <tag>          yquake2, unless Q2=0
#
# Exits non-zero, and does NOT measure, if any gate fails.  GATE=0 skips the
# gates for a pure A/B sweep of one unchanged build -- use it only when the
# build has already been gated in this session.
#
# WHY TWO GAMES.  They are not redundant: on 2026-08-18 yquake2 refused a DRAW
# on 2 runs out of 2 where Quake III refused one on 3 out of 12, and it was the
# yquake2 run that made the failure impossible to dismiss as noise.  The two also
# stress different state -- Quake II drives depth, alpha and texturing together
# through a combined fragment block Quake III never emits.  A single-workload
# gate is a gate against one game's habits.  Q2=0 skips it when only the Quake
# III number is wanted.
set -e
TAG=${1:-run}
shift 2>/dev/null || true

# See run-suite.sh: this blade boots with ignore_loglevel and a 9600-baud serial
# console, which alone is enough to fail a timing-sensitive test and to depress
# any number measured here.  Both halves of this script quiet it themselves, so
# this is belt and braces for a reordering.
if [ -w /sys/module/printk/parameters/ignore_loglevel ] &&
   [ "$(cat /sys/module/printk/parameters/ignore_loglevel)" = "Y" ]; then
	echo N > /sys/module/printk/parameters/ignore_loglevel
	echo "### ignore_loglevel was ON -- turned OFF (still on the boot cmdline)"
fi

XCMD='Xorg :1 -config /root/wildcat/xorg.conf.1024x768 -modulepath /root/wildcat/ddx-dri3open-stage/lib64/xorg/modules,/usr/lib64/xorg/modules -logfile /var/log/Xorg.1.log -noreset vt7'

x_down() { pkill -x Xorg 2>/dev/null || true; sleep 3; }
x_up() {
	pgrep -x Xorg >/dev/null && return 0
	# shellcheck disable=SC2086
	setsid $XCMD >/dev/null 2>&1 &
	n=0
	while ! pgrep -x Xorg >/dev/null; do
		n=$((n + 1))
		[ $n -gt 30 ] && { echo "X failed to start"; return 1; }
		sleep 1
	done
	sleep 4
}

gate() {
	name=$1; shift
	log=/tmp/gate_${name}_$TAG.log
	echo "### $name gate"
	"$@" >"$log" 2>&1 || true
	tail -2 "$log"
	# Anchor on the suite's FINAL summary line.  Per-test result lines carry
	# their own "N passed, 0 failed" text, so an unanchored grep passes a run
	# whose summary says otherwise -- which it did, once, here.
	if ! grep -q "^== .* 0 failed" "$log"; then
		echo "### $name GATE FAILED -- refusing to measure; see $log"
		exit 1
	fi
}

if [ "${GATE:-1}" = "1" ]; then
	x_down
	gate regression /root/wildcat/tests/run-suite.sh regression
	WILDCAT_MESA=1 gate mesa /root/wildcat/tests/run-suite.sh mesa
	gate multitex /root/wildcat/tests/run-suite.sh multitex
fi

x_up
/root/wildcat/bench/q3vogons.sh "$TAG" "$@"

# yquake2 second, and NOT exec'd, so its result is reached.  It modesets the
# CRTC to whatever its config says and a killed run leaves it there, so restore
# the X mode afterwards or the next measurement silently runs at the wrong size.
if [ "${Q2:-1}" = "1" ]; then
	echo
	echo "### yquake2"
	Q2W=1024 Q2H=768 /root/wildcat/bench/benchlock.sh \
		/tmp/gate_q2_$TAG.log \
		/root/wildcat/bench/q2baseline.sh "$TAG" "$@" || true
	grep -aE "frames,.*seconds:.*fps|REFUSED AT LEAST ONE DRAW|no DRAW was refused" \
		/tmp/gate_q2_$TAG.log || echo "### yquake2 produced no result line"
	DISPLAY=:1 xrandr --output DVI-I-1 --mode 1024x768 >/dev/null 2>&1 || true
fi
