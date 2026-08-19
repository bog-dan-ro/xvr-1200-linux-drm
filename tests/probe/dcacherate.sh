#!/bin/sh
# dcacherate.sh -- the cheap reproducer for the sparc64 D-cache alias bug.
#
# The DRAW validator intermittently refused well-formed command streams because
# the kernel read the client's command BO through a different virtual address
# than the client wrote it through, and on sparc64 those are different D-cache
# sets for the same physical page.  Nothing in the normal test suite sees it:
# the client's "SUBMIT/DRAW failed" is printed once per process, the kernel's is
# a drm_warn_once, and one lost draw in a 1260-frame demo does not move the fps.
#
# copypixels-draw-sync is the cheapest thing that does see it -- about 3 s per
# run, and it failed roughly 10% of the time while the bug was live.  One run
# proves nothing; the point of this script is the RATE over many runs.
#
# Measured rates, for comparison (2026-08-19):
#   flush_dcache_page + read the kernel alias   4 / 40   (the shipped bug)
#   flush_dcache_page + read the linear alias  39 / 40   (proves it was a no-op)
#   __flush_dcache_range + read either          0 / 40   (correct, far too slow)
#   ABI 1.28 copy_from_user the client alias    0 / 40   (correct and free)
#
#   usage: cd /root/wildcat/bench
#          ./benchlock.sh /tmp/dcacherate.log ./dcacherate.sh [runs]
set -e
RUNS=${1:-40}
PIGLIT=${PIGLIT:-/root/work/piglit}
MESA=${MESA:-/root/mesa}
BUILD=${BUILD:-b-wildcat}
TEST=${TEST:-copypixels-draw-sync}
: "${DISPLAY:=:1}"
export DISPLAY

# Same hygiene as piglitrun.sh: one GL client at a time, and a blanked screen
# disables the KMS CRTC, which would drop every native draw and make this
# measure nothing at all.
if [ -z "$BENCHLOCK_HELD" ]; then
	echo "REFUSED: run me under benchlock.sh -- one GL client at a time"
	exit 1
fi
if ! xdpyinfo >/dev/null 2>&1; then
	echo "REFUSED: no X server on DISPLAY=$DISPLAY"
	exit 1
fi
DISPLAY=$DISPLAY xset s reset 2>/dev/null || true
DISPLAY=$DISPLAY xset s off 2>/dev/null || true

echo "test:   $TEST x $RUNS"
echo "module: $(readelf -nW /root/wildcat/wildcat_kms.ko 2>/dev/null | \
	grep -A1 'Build ID' | tr -d '\n' | sed 's/.*Build ID: //')"
echo "abi:    $(cat /sys/module/wildcat_kms/version 2>/dev/null || echo '(no version attr)')"

# drm_warn_once means the kernel says "DRAW rejected" at most once per boot, so
# this is a one-shot signal, not a count.  Report it anyway: seeing it appear
# during the run names the failure, while the RATE is what actually measures.
before=$(dmesg | grep -c 'DRAW rejected' || true)

fail=0
i=0
while [ "$i" -lt "$RUNS" ]; do
	i=$((i + 1))
	out=$(cd "$MESA" && meson devenv -C "$BUILD" \
		env WILDCAT_NATIVE=1 "$PIGLIT/bin/$TEST" -auto 2>&1) || true
	# The C harness prints  PIGLIT: {"result": "pass" }  -- double quotes and a
	# trailing space.  Piglit's python summary uses single quotes for the same
	# thing, so accept both rather than silently counting every pass as a
	# failure, which is exactly what one of these patterns alone did.
	case "$out" in
	*'"result": "pass"'*|*"'result': 'pass'"*)
		;;
	*)
		fail=$((fail + 1))
		echo "run $i: FAIL"
		printf '%s\n' "$out" | grep -v '^MESA: warning' | tail -4 | sed 's/^/    /'
		;;
	esac
done
after=$(dmesg | grep -c 'DRAW rejected' || true)

echo "RATE: $fail failed of $RUNS"
echo "DRAW rejected in dmesg: before=$before after=$after"
[ "$fail" = 0 ]
