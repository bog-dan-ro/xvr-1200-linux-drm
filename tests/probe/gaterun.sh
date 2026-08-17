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
#   3. X up    -> q3vogons.sh <tag>
#
# Exits non-zero, and does NOT measure, if either gate fails.  GATE=0 skips the
# gates for a pure A/B sweep of one unchanged build -- use it only when the
# build has already been gated in this session.
set -e
TAG=${1:-run}
shift 2>/dev/null || true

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
fi

x_up
exec /root/wildcat/bench/q3vogons.sh "$TAG" "$@"
