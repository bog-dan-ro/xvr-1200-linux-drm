#!/bin/sh
# SPDX-License-Identifier: MIT
#
# On-target test runner for wildcat_kms.  Driven by the dev-host Makefile
# (`make test`, `make test-<group>`), but usable directly on the blade:
#
#     /root/wildcat/tests/run-suite.sh regression
#     /root/wildcat/tests/run-suite.sh probe
#     /root/wildcat/tests/run-suite.sh drm          # one group
#
# TWO TIERS -- keep them separate.
#
#   REGRESSION  Proven on hardware and expected to keep passing.  A FAIL here
#               means something broke; `make test` gates on it.  A regression
#               test that is currently known-broken is listed in XFAIL below,
#               so it stays visible without hiding NEW breakage: it reports
#               XFAIL when it fails as expected and XPASS (which fails the run)
#               when it starts working, so the list cannot rot.
#
#   PROBE       Bring-up diagnostics for functionality that is not implemented
#               or not yet proven.  Sources live in tests/probe/ (see its
#               README) and are deliberately NOT wired into `make test`.  They
#               are EXPECTED to fail and never gate anything.  Promote a probe
#               to REGRESSION the day it passes on hardware: move the source
#               back to tests/, add it to ON_TARGET_TESTS and to a regression
#               group here, and say so in the commit.
#
# Every test prints one line: RESULT <name> <status> <detail>, with status in
# PASS FAIL XFAIL XPASS SKIP.  SKIP is only ever for a missing prerequisite
# (module not loaded, no DISPLAY, no Mesa) -- never for a test that ran.
set -u

DIR=$(cd "$(dirname "$0")/.." && pwd)
NODE=${NODE:-/dev/dri/card0}

# Regression tests that are currently broken.  Each needs a reason and the
# commit the failure was last reproduced at, so it cannot become a dumping
# ground.
#
# (empty today)
XFAIL=""

PASS=0; FAIL=0; SKIP=0; XFAIL_N=0; PROBE_FAIL=0
FAILED_NAMES=

is_xfail() {
	for x in $XFAIL; do [ "$x" = "$1" ] && return 0; done
	return 1
}

emit() {	# emit <name> <status> [detail]
	printf 'RESULT %-22s %-5s %s\n' "$1" "$2" "${3:-}"
	case $2 in
	PASS)  PASS=$((PASS + 1)) ;;
	SKIP)  SKIP=$((SKIP + 1)) ;;
	XFAIL) XFAIL_N=$((XFAIL_N + 1)) ;;
	PFAIL) PROBE_FAIL=$((PROBE_FAIL + 1)) ;;
	*)     FAIL=$((FAIL + 1)); FAILED_NAMES="$FAILED_NAMES $1" ;;
	esac
}

have_module() { [ -e "$NODE" ]; }

# _run <tier> <name> <timeout> <command...>
_run() {
	tier=$1; name=$2; tmo=$3; shift 3
	case $1 in
	./*) [ -x "$DIR/${1#./}" ] || { emit "$name" SKIP "not built"; return; } ;;
	*)   command -v "$1" >/dev/null 2>&1 || { emit "$name" SKIP "no $1"; return; } ;;
	esac
	out=$(cd "$DIR" && timeout "$tmo" "$@" 2>&1); rc=$?
	summary=$(printf '%s' "$out" | grep -aiE 'summary|PASS:|fail|error' | tail -1)
	[ $rc -eq 124 ] && summary="timed out after ${tmo}s"

	if [ "$tier" = probe ]; then
		[ $rc -eq 0 ] && emit "$name" PASS "$summary (probe)" \
			      || emit "$name" PFAIL "rc=$rc $summary"
		return
	fi
	if is_xfail "$name"; then
		[ $rc -eq 0 ] && emit "$name" XPASS "now passing -- remove from XFAIL" \
			      || emit "$name" XFAIL "rc=$rc $summary"
		return
	fi
	[ $rc -eq 0 ] && emit "$name" PASS "$summary" || emit "$name" FAIL "rc=$rc $summary"
}

reg()   { _run regression "$@"; }
probe() { _run probe      "$@"; }

# ---- REGRESSION groups ---------------------------------------------------

group_drm() {
	have_module || { emit drm SKIP "no $NODE (module not loaded)"; return; }
	reg wildcat_info 30  ./wildcat_info
	reg wc2dtest     120 ./wc2dtest
	reg wc3dtest     120 ./wc3dtest
	for d in 16x16 32x128 64x64 128x32 256x256; do
		reg "wc3dtex_$d" 90 ./wc3dtex "$NODE" "$d" full
	done
	reg wc3dtex_rb   90 ./wc3dtex "$NODE" 64x64 rb
}

# P3 texture SAMPLING -- a probe, not a gate: the bind state is emitted and the
# DRAW completes, but no correct textured pixel has been produced yet, and the
# disable path breaks an otherwise-proven untextured triangle.  See
# findings/phase7_dri/p3_texture_sampling_first_hardware_2026-07-31.md.
# Both sub-gates can be run alone ("sample" / "restore") to keep the two
# independent.
group_texdraw() {
	have_module || { emit texdraw SKIP "no $NODE"; return; }
	probe wc3dtexdraw_sample  120 ./probe/wc3dtexdraw "$NODE" sample
	probe wc3dtexdraw_restore 120 ./probe/wc3dtexdraw "$NODE" restore
}

group_fb() {
	[ -e /dev/fb0 ] || { emit fb SKIP "no /dev/fb0"; return; }
	reg fbgrad 60 python3 tests/fbgrad.py
}

# ---- PROBE groups --------------------------------------------------------

group_xorg() {
	[ -n "${DISPLAY:-}" ] || { emit xorg SKIP "no DISPLAY"; return; }
	probe x11scancheck   120 ./probe/x11scancheck
	probe x11windowcheck 120 ./probe/x11windowcheck
	probe x11typestress  120 ./probe/x11typestress
}

# wc3ddepth PASSES, but it is deliberately NOT in `regression`.
#
# ANY 3D operation silently kills the 2D engine until a POWER CYCLE -- one bare
# DRM_IOCTL_WILDCAT_CLEAR is enough, no modeset and no DRAW required, and a
# module reload does not recover it.  So every pixel-comparing test after a 3D
# op fails (wc2dtest 33/0 -> 11/22), fbcon stops repainting, and nothing reports
# an error.  Open driver bug, not a fault of this test:
# findings/phase7_dri/2d_dies_after_3d_op_2026-07-31.md, reproducer
# tests/probe/wcclear.c.
#
# Consequence for the suite: the gate must run BEFORE anything that touches 3D,
# and wc3ddepth has to stay out of `make test` for it to be re-runnable.
# Run it with `make test-depth`, then reboot.
group_depth() {
	have_module || { emit depth SKIP "no $NODE"; return; }
	reg wc3ddepth 240 ./wc3ddepth
	echo "NOTE: wc3ddepth leaves the display wrong; REBOOT before the gate."
}

group_mesa() {
	have_module || { emit mesa SKIP "no $NODE"; return; }
	[ -n "${WILDCAT_MESA:-}" ] || {
		emit mesa SKIP "set WILDCAT_MESA=1 to opt in (needs the native Gallium driver)"
		return; }
	probe glnativetriangle 120 ./probe/glnativetriangle
	probe eglgbmtriangle   120 ./probe/eglgbmtriangle
	probe eglgbmswap       120 ./probe/eglgbmswap
}

case "${1:-regression}" in
regression) group_drm; group_fb ;;
probe)      group_depth; group_xorg; group_mesa ;;
drm)        group_drm ;;
fb)         group_fb ;;
depth)      group_depth ;;
texdraw)    group_texdraw ;;
xorg)       group_xorg ;;
mesa)       group_mesa ;;
all)        group_drm; group_fb; group_depth; group_xorg; group_mesa ;;
*) echo "usage: $0 [regression|probe|drm|fb|depth|texdraw|xorg|mesa|all]" >&2; exit 2 ;;
esac

echo
echo "== $PASS passed, $FAIL failed, $XFAIL_N xfail, $PROBE_FAIL probe-fail, $SKIP skipped =="
[ $FAIL -eq 0 ] || echo "   REGRESSIONS:$FAILED_NAMES"
[ $PROBE_FAIL -eq 0 ] || echo "   (probe failures are expected and do not gate)"
[ $FAIL -eq 0 ]
