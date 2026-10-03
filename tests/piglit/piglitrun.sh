#!/bin/sh
# piglitrun.sh -- run a piglit profile against the Wildcat native GL path.
#
# docs/15-testing-and-instruments.md section 15.11 workstream E: piglit is
# this project's OpenGL conformance criterion.  Two of its hygiene rules apply
# directly here:
#
#   - "A GL client run bare tests nothing" -- it needs the Mesa devenv and
#     WILDCAT_NATIVE, else it silently runs the softpipe bootstrap.  This
#     script records GL_RENDERER so the result can never be misread.
#   - exactly one GL client at a time on an otherwise idle blade, so this must
#     run under benchlock.sh, which holds the exclusive host-wide lock and
#     brackets the run with kernel-log snapshots.
#
# usage:
#   cd /root/wildcat/bench
#   ./benchlock.sh $PWD/piglit_sanity.log ./piglitrun.sh tests/sanity.py sanity
#
#   piglitrun.sh <profile> <results-name> [extra piglit args...]
#
# Piglit is always run with:
#   -1        no concurrency.  The driver serves one GL client at a time and
#             parallel clients render to the same screen and hold pool blocks.
#   -p glx    the window-system path the games and the DDX actually use.
#   -s        sync results after every test, so a wedge does not lose the run.
#   --dmesg   record a per-test kernel-log difference.  It filters to
#             notice-and-above, so our KERN_INFO buffering-transition lines do
#             not trip it, but a driver warning or error turns pass into
#             dmesg-warn / fail into dmesg-fail.

set -e

if [ -d /root/work/piglit/framework ]; then
	PIGLIT=${PIGLIT:-/root/work/piglit}
	PIGLIT_CMD=${PIGLIT_CMD:-$PIGLIT/piglit}
else
	PIGLIT=${PIGLIT:-/usr/lib/sparc64-linux-gnu/piglit}
	PIGLIT_CMD=${PIGLIT_CMD:-/usr/bin/piglit}
fi
MESA=${MESA:-/root/mesa}
BUILD=${BUILD:-b-wildcat}
MESA_SOURCE=${MESA_SOURCE:-$MESA}
if [ ! -d "$MESA_SOURCE/.git" ] && [ -d "$MESA/src/.git" ]; then
	MESA_SOURCE=$MESA/src
fi
RESULTS=${RESULTS:-/root/wildcat/piglit-results}
TIMEOUT=${PIGLIT_TIMEOUT:-900}
MESA_RUN=${MESA_RUN:-/root/wildcat/bench/mesa-run.sh}
# NATIVE=1 the native draw path (the thing under test), 2 to render to the
# screen even when the framebuffer is not scanout-sized, 0 for the softpipe
# bootstrap.  0 is the control arm: a test that fails there too is not ours.
NATIVE=${NATIVE:-1}
: "${DISPLAY:=:1}"
export DISPLAY

PROFILE="$1"
NAME="$2"
if [ -z "$PROFILE" ] || [ -z "$NAME" ]; then
	echo "usage: piglitrun.sh <profile> <results-name> [extra piglit args...]"
	exit 2
fi
shift 2

if [ -z "$BENCHLOCK_HELD" ]; then
	echo "REFUSED: run me under benchlock.sh -- one workload at a time"
	exit 1
fi
if ! xdpyinfo >/dev/null 2>&1; then
	echo "REFUSED: no X server on DISPLAY=$DISPLAY"
	exit 1
fi
for p in ioquake3 yquake2 quake2 glxgears; do
	n=$(pgrep -x "$p" 2>/dev/null | wc -l)
	if [ "$n" != "0" ]; then
		echo "REFUSED: $n $p client(s) running"
		exit 1
	fi
done

# The scanout gate.  Proved: X's screen blanking disables the
# KMS CRTC ("xset s activate" -> mode_valid=0, "xset s reset" -> mode_valid=1).
# With no valid mode, wildcat_cs_query_scanout() finds nothing,
# wildcat_vbuf_target() drops every batch with "no CRTC is scanning out", and
# because our vbuf_render replaced softpipe's, *nothing* is drawn -- not on the
# hardware and not in software.  Every probe then reads back black and the
# whole run is a measurement of a blanked screen.  So: unblank, stop the
# screensaver for the duration, and refuse to run without a scanout.
DISPLAY=$DISPLAY xset s reset 2>/dev/null || true
DISPLAY=$DISPLAY xset s off 2>/dev/null || true
# Xorg's DPMS timer is independent of the screen saver.  Its default 600 s
# timeout is shorter than this profile: a run can start with a valid CRTC,
# power the monitor off near the end, and report black-pixel failures.  Force
# it on before disabling DPMS for the run.
DISPLAY=$DISPLAY xset dpms force on 2>/dev/null || true
DISPLAY=$DISPLAY xset -dpms 2>/dev/null || true
# Resolve this before the script changes to $MESA below.  Keeping `./wccrtcprobe`
# made the pre-run gate work from /root/wildcat/bench but silently skipped the
# post-run gate after `cd /root/mesa`.
SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
CRTCPROBE=${CRTCPROBE:-$SCRIPT_DIR/wccrtcprobe}
if [ -x "$CRTCPROBE" ]; then
	if ! "$CRTCPROBE" /dev/dri/card0 > "${TMPDIR:-/tmp}/wccrtc.before" 2>&1; then
		echo "REFUSED: no CRTC is scanning out, so every native draw would be"
		echo "         dropped and every test would read back black.  Unblank"
		echo "         the screen (DISPLAY=$DISPLAY xset s reset; xset s off)"
		echo "         and try again.  Probe said:"
		sed 's/^/         /' "${TMPDIR:-/tmp}/wccrtc.before"
		exit 1
	fi
else
	echo "WARNING: $CRTCPROBE not built; running without the scanout gate"
fi

OUT="$RESULTS/$NAME"
mkdir -p "$OUT"

DEV_GALLIUM=$(find "$MESA/$BUILD/src/gallium/targets/dri" -maxdepth 1 \
	-name 'libgallium-*.so' -type f 2>/dev/null | sort | tail -1)
if [ "${MESA_INSTALLED:-0}" != 1 ] && [ -n "$DEV_GALLIUM" ]; then
	GALLIUM_LIB=$DEV_GALLIUM
	GL_LIB="$MESA/$BUILD/src/glx/libGL.so.1"
	if git -C "$MESA_SOURCE" rev-parse HEAD >/dev/null 2>&1; then
		MESA_ID=$(git -C "$MESA_SOURCE" rev-parse HEAD)
	else
		MESA_VERSION=$(sed -n 's/.*"version": "\([^"]*\)".*/\1/p' \
			"$MESA/$BUILD/meson-info/intro-projectinfo.json" 2>/dev/null |
			head -1)
		MESA_ID="${MESA_VERSION:-unknown} (exported source at $MESA_SOURCE)"
	fi
else
	GALLIUM_LIB=$(dpkg -L mesa-libgallium 2>/dev/null | grep '/libgallium-.*\.so$' | head -1)
	GL_LIB=/usr/lib/sparc64-linux-gnu/libGL.so.1
	MESA_ID=$(dpkg-query -W -f='${Version}' mesa-libgallium 2>/dev/null)
fi

# Exactly what was tested, so the result can be reproduced or challenged.
{
	echo "date:    $(date -u +%Y-%m-%dT%H:%M:%SZ)"
	echo "profile: $PROFILE"
	echo "args:    $*"
	echo "WILDCAT_NATIVE: $([ "$NATIVE" = 0 ] && echo '(unset -- softpipe control arm)' || echo "$NATIVE")"
	if [ -d "$PIGLIT/.git" ]; then
		echo "piglit:  $(cd "$PIGLIT" && git rev-parse HEAD)"
		echo "piglit local changes:"
		(cd "$PIGLIT" && git status --porcelain) | sed 's/^/    /'
	else
		echo "piglit:  $(dpkg-query -W -f='${Version}' piglit 2>/dev/null)"
		echo "piglit root: $PIGLIT"
	fi
	echo "mesa:    $MESA_ID"
	echo "libgallium: $GALLIUM_LIB"
	echo "libgallium build-id: $(readelf -nW "$GALLIUM_LIB" | \
		grep -A1 'Build ID' | tr -d '\n' | sed 's/.*Build ID: //')"
	echo "libGL build-id:      $(readelf -nW "$GL_LIB" | \
		grep -A1 'Build ID' | tr -d '\n' | sed 's/.*Build ID: //')"
	echo "wildcat_kms build-id: $(readelf -nW /root/wildcat/wildcat_kms.ko 2>/dev/null | \
		grep -A1 'Build ID' | tr -d '\n' | sed 's/.*Build ID: //')"
	echo "kernel:  $(uname -r)"
	echo "cmdline: $(cat /proc/cmdline)"
	echo "ignore_loglevel: $(cat /sys/module/printk/parameters/ignore_loglevel)"
	echo "printk:  $(cat /proc/sys/kernel/printk)"
	echo "X:       $(pgrep -a -x Xorg | head -1)"
	echo "screen:  $(xdpyinfo | grep -m1 dimensions)"
	echo "screensaver: $(xset q | grep -A1 'Screen Saver' | tr -s ' ' | tr '\n' ' ')"
	echo "scanout before the run:"
	sed 's/^/    /' "${TMPDIR:-/tmp}/wccrtc.before" 2>/dev/null
	echo "wildcat module parameters:"
	for f in /sys/module/wildcat_kms/parameters/*; do
		printf "    %s=%s\n" "$(basename "$f")" "$(cat "$f" 2>/dev/null)"
	done
} > "$OUT/environment.txt"
if [ -d "$PIGLIT/.git" ]; then
	(cd "$PIGLIT" && git diff) > "$OUT/piglit-local.diff"
else
	: > "$OUT/piglit-local.diff"
fi

echo "=== environment"
cat "$OUT/environment.txt"
echo
echo "=== piglit local diff: $(wc -l < "$OUT/piglit-local.diff") lines (saved)"
echo

# Everything below runs inside the Mesa devenv so libGL/libgallium resolve to
# the wildcat build rather than the system libglvnd stack.  The inner script
# takes everything as positional parameters: extra piglit arguments are
# regexes and must keep their quoting.
# Deliberately unquoted below: this must word-split into "env" plus at most one
# assignment.  "$@" still carries the extra piglit arguments.
if [ "$NATIVE" = "0" ]; then
	ENVPREFIX="env"			# control arm: no WILDCAT_NATIVE at all
else
	ENVPREFIX="env WILDCAT_NATIVE=$NATIVE"
fi
"$MESA_RUN" $ENVPREFIX sh -c '
	PIGLIT=$1; PIGLIT_CMD=$2; OUT=$3; TMOUT=$4; PROFILE=$5
	shift 5
	cd "$PIGLIT" || exit 1
	echo "=== GL under test (must say native draw submission)"
	wflinfo --platform glx --api gl 2>/dev/null | tee "$OUT/wflinfo.txt" | head -6
	echo
	echo "=== piglit run"
	rm -rf "$OUT/results"
	"$PIGLIT_CMD" run -1 -p glx -s --dmesg --timeout "$TMOUT" "$@" "$PROFILE" "$OUT/results"
	rc=$?
	echo "piglit run exit: $rc"
	echo
	echo "=== summary"
	"$PIGLIT_CMD" summary console "$OUT/results" | tee "$OUT/summary.txt" | tail -20
	# The RUN'\''s failure must be this script'\''s failure: a
	# profile that crashed at load produced no results, the summary then
	# died on the empty directory, and the pipeline'\''s masked exit let the
	# chain print DONE rc=0 over a run that never happened -- the
	# gate-harness-rot failure mode exactly.
	exit "$rc"
' sh "$PIGLIT" "$PIGLIT_CMD" "$OUT" "$TIMEOUT" "$PROFILE" "$@"
rc=$?

# The gate again, at the other end: if the screen blanked mid-run every test
# after that point read back black and the result set is mixed.
echo
echo "=== scanout after the run"
if [ -x "$CRTCPROBE" ]; then
	if "$CRTCPROBE" /dev/dri/card0 | tee "$OUT/wccrtc.after" | \
			grep -E 'crtc\[0\]|RESULT'; then
		:
	else
		echo "!!! the CRTC lost its mode during the run -- results after the"
		echo "!!! point it blanked are a measurement of a blank screen, not"
		echo "!!! of OpenGL.  Re-run."
		rc=1
	fi
fi

# `piglit run` returns success after a completed profile even when individual
# tests fail.  This is an acceptance harness, so every non-skip failure class
# is fatal rather than merely printed in the summary.
if grep -Eq '^ *(fail|crash|timeout|incomplete|dmesg-warn|dmesg-fail): +[1-9]' \
		"$OUT/summary.txt"; then
	echo "!!! Piglit reported a nonzero failure category -- see $OUT/summary.txt"
	rc=1
fi
exit $rc
