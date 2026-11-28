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
#   opt-in    -> DUAL_HEAD=1 adds the dual-head check (both displays awake)
#   2. X down  -> WILDCAT_MESA=1 run-suite.sh mesa
#   3. X down  -> run-suite.sh multitex
#   4. X down  -> wc3dscene                    triangle rate, unless SCENE=0
#   4a X down  -> wczswrite                    ABI 1.69 depth write, unless ZSWRITE=0
#   4b X down  -> wcwaylandgl                  render-node pixel gate
#   4c X down  -> B.QS at 1080p + Quake III/II fullscreen/mode-change gate
#   4e X down  -> B.QS at 1080p + Quake II/III in 640x480 WINDOWS (composited,
#                 ABI 1.66 snapshots), unless BQS_WINDOWED=0
#   4f X down  -> B.QS blink detector: MISR through idle / CPU hogs / idle,
#                 zero singletons, unless BQS_MISR=0
#   4d X up    -> probe/glwcfog, glwcstipple, glwclogicop, glwcstencil,
#                 glwctexenv, glxnativepbuffer, glwcmsaa, glwcaccum,
#                 glwcfcalpha, glwcpushback, glwcpacked,
#                 glwcclamp                                hardware PIXEL gates
#                 (and glwcdbswitch: partial draws after a windowed
#                 draw-buffer switch, native then the software control)
#   4g X up    -> glwcquads twice: native quads against triangle lists
#   4g' X up   -> glwcstrips twice: native strips and fans against lists
#   4g'- X up  -> glwctwopass: two passes in different primitive classes
#   4g'' X up  -> glwclines twice: points and lines on the engine (and native
#                 line strips/loops) against the draw module
#   4g''' X up -> glwcedge twice: GL edge flags and long unfilled polygons on
#                 the engine against the draw module
#   4h X up    -> glwcflat twice: GL_FLAT by default, then every arm on the
#                 Cougar flat bit (WILDCAT_HW_FLAT=2)
#   4i X up    -> run_glwcexclusive.sh: the exclusive window's FBO excursions,
#                 GL_FRONT/GL_BACK, and a BAR0 grab of the displayed IMAGE
#   5. X up    -> glwcscene                    the same scene through GL
#   6. X up    -> q3vogons.sh <tag>            Quake III
#   7. X up    -> q2baseline.sh <tag>          yquake2, unless Q2=0
#   8. X up    -> planet_asteroid_belt_bench   lit/display-list arm, unless PLANET=0
#
# WHY THE SCENE PROBES AND NOT JUST THE GAMES.  A game's fps moves for reasons
# that have nothing to do with the change under test -- it drifts across a boot,
# it is bounded by the app and the state tracker for most of its frame, and it
# reports one number with no breakdown.  wc3dscene and glwcscene render a fixed
# scene for a fixed wall time and report a MEDIAN of three reps with the spread,
# plus where the time went (CPU build vs swap-copy vs SWAP), so a regression in
# one stage is visible instead of averaged away.
#
# THE TWO ARE A MATCHED PAIR: the same scene, one straight down the ioctl and one
# through Mesa.  That is what makes them useful -- the DIFFERENCE between them is
# Mesa's overhead, so it localises a regression to the kernel/submission path or
# to the driver above it.  The pair is only meaningful while both render exactly
# the same thing, so the geometry is passed EXPLICITLY below rather than left to
# each binary's defaults, which today happen to agree (4000 tris, size 0.05, 3
# reps, >=10 s each) and would silently stop agreeing if either changed.
# glwcscene needs -n to draw-and-glFinish without swapping, which is what
# wc3dscene does.
SCENE_ARGS="-t 4000 -s 0.05 -r 3 -T 10"
#
# Exits non-zero, and does NOT measure, if any gate fails.  GATE=0 skips the
# gates for a pure A/B sweep of one unchanged build -- use it only when the
# build has already been gated in this session.
#
# WHY TWO GAMES.  They are not redundant: yquake2 refused a DRAW
# on 2 runs out of 2 where Quake III refused one on 3 out of 12, and it was the
# yquake2 run that made the failure impossible to dismiss as noise.  The two also
# stress different state -- Quake II drives depth, alpha and texturing together
# through a combined fragment block Quake III never emits.  A single-workload
# gate is a gate against one game's habits.  Q2=0 skips it when only the Quake
# III number is wanted.
set -e
TAG=${1:-run}
shift 2>/dev/null || true

require_param() {
	name=$1
	expected=$2
	path=/sys/module/wildcat_kms/parameters/$name
	actual=$(cat "$path" 2>/dev/null || echo absent)
	if [ "$actual" != "$expected" ]; then
		echo "### GATE REFUSED: wildcat_kms $name=$actual, expected $expected"
		echo "### reload with: indirect_exec=1 present_copy=1 zs_readback_explicit=1 target_switch_queued=1"
		exit 1
	fi
}

# The exact 4x FBConfig exists only with the indirect execution table, and the
# B.QS game arm is specifically a scanout-lease test.  Discovering either
# missing parameter after minutes of otherwise-valid tests wastes a full gate
# and makes the later symptom look like a rendering regression.
require_param dual_head N
require_param indirect_exec Y
require_param zs_readback_explicit 1
# The module default.  Gates once ran at 0 as a precaution after a panic; the
# precaution never isolated anything (the NEXTCB == CURCB wedge predates the
# option and recurred at 0), and a gate must measure what a normal boot runs.  Checked here so that a diagnostic
# reload at 0 cannot pass as an accepted result.
require_param target_switch_queued ${TARGET_SWITCH_QUEUED:-1}
if [ "${BQS_GAMES:-1}" = "1" ]; then
	require_param present_copy 1
fi

# See run-suite.sh: this blade boots with ignore_loglevel and a 9600-baud serial
# console, which alone is enough to fail a timing-sensitive test and to depress
# any number measured here.  Both halves of this script quiet it themselves, so
# this is belt and braces for a reordering.
if [ -w /sys/module/printk/parameters/ignore_loglevel ] &&
   [ "$(cat /sys/module/printk/parameters/ignore_loglevel)" = "Y" ]; then
	echo N > /sys/module/printk/parameters/ignore_loglevel
	echo "### ignore_loglevel was ON -- turned OFF (still on the boot cmdline)"
fi

XMODULES=${WILDCAT_XORG_MODULE_PATH:-/usr/lib/xorg/modules}
XCMD="Xorg :1 -modulepath $XMODULES -logfile /var/log/Xorg.1.log -noreset vt7"
XGBM_BACKENDS_PATH=/root/mesa/b-wildcat/src/gbm/backends/dri
XLD_LIBRARY_PATH=/root/mesa/b-wildcat/src/gbm:/root/mesa/b-wildcat/src/gallium/targets/dri:/root/mesa/b-wildcat/src/glx:/root/mesa/b-wildcat/src/egl
XLIBGL_DRIVERS_PATH=/root/mesa/b-wildcat/src/gallium/targets/dril

# WAIT FOR THE CONDITION, NOT AN INTERVAL.  This used to be "pkill; sleep 3",
# and three seconds is not always enough for an X server that has been running
# GL clients to exit and release DRM master.  When it is not, the regression
# tier fails exactly the subtests that need master -- 21 of wc2dtest's 33,
# 21 of wc2d_after_3d's, 2 of wc3dtest's -- and reads as a rendering regression
# in whatever change is being gated.  Cost one gate cycle and a
# misattribution; a fresh rmmod/insmod with X down gave 21/21.
x_down() {
	pkill -x Xorg 2>/dev/null || true
	n=0
	while pgrep -x Xorg >/dev/null 2>&1; do
		n=$((n + 1))
		if [ $n -gt 60 ]; then
			echo "### Xorg did not exit after 30 s -- refusing to measure"
			exit 1
		fi
		sleep 0.5
	done
	# The process is gone; give the DRM fd teardown a moment to complete.
	sleep 2
}
# X IS STARTED WITH FDS 3-5 CLOSED ON PURPOSE.  benchlock.sh holds its host-wide
# lock as an open descriptor and setsid inherits it, so an X server started
# inside a benchlock run keeps that lock alive for as long as X lives -- and
# every later benchmark is then refused, silently, with the lock held by a
# process that has nothing to do with benchmarking.  Cost one debugging round
# trip; `fuser -v /run/lock/wildcat-bench.lock` names the culprit.
x_up() {
	pgrep -x Xorg >/dev/null && return 0
	# A B.QS arm has just let the seat go.  seatd restores the console when its
	# client leaves, and an X server that asks for its VT in that same moment
	# gets a switch seatd cannot acknowledge ("Could not ack VT release:
	# Invalid argument"): Xorg then waits in vt_waitactive for ever, which once
	# hung a gate for 35 minutes.  Let the compositor go completely, then give
	# seatd a moment.
	n=0
	while pgrep -x bqs >/dev/null; do
		n=$((n + 1))
		[ $n -gt 40 ] && { echo "a B.QS instance is still running"; return 1; }
		sleep 0.5
	done
	sleep 3
	# The DRI2 AIGLX provider is the config-only dril target backed by this
	# build's EGL/GBM stack.  Starting X against the system libraries silently
	# drops the native four-sample GLX configs before the pixel-gate half.
	# shellcheck disable=SC2086
	if [ "${MESA_INSTALLED:-0}" != 1 ] && [ -d /root/mesa/b-wildcat/meson-private ]; then
		GBM_BACKENDS_PATH=$XGBM_BACKENDS_PATH \
		LD_LIBRARY_PATH=$XLD_LIBRARY_PATH \
		LIBGL_DRIVERS_PATH=$XLIBGL_DRIVERS_PATH \
		setsid $XCMD >/dev/null 2>&1 3>&- 4>&- 5>&- &
	else
		setsid $XCMD >/dev/null 2>&1 3>&- 4>&- 5>&- &
	fi
	n=0
	while ! pgrep -x Xorg >/dev/null; do
		n=$((n + 1))
		[ $n -gt 30 ] && { echo "X failed to start"; return 1; }
		sleep 1
	done
	# The process existing is not the server being up: a stuck VT switch keeps
	# it alive and silent, and the first client then blocks for ever.  Require
	# a real connection.
	n=0
	while ! DISPLAY=:1 timeout 5 xset q >/dev/null 2>&1; do
		n=$((n + 1))
		if [ $n -gt 30 ]; then
			echo "X started but never accepted a connection -- a stuck VT switch?"
			journalctl -u seatd --no-pager -n 5 2>/dev/null || true
			return 1
		fi
		sleep 1
	done
	sleep 4
	DISPLAY=:1 xrandr --output DVI-I-1 --mode 1024x768 >/dev/null 2>&1 || true
	# The X-up half of this run is well over the screen saver's 600 s default,
	# and a blanked CRTC does not fail loudly: the driver prints `scanout 0x0`
	# and `no CRTC is scanning out` while GL_RENDERER keeps saying "native draw
	# submission", so a pixel gate can report PASS while measuring softpipe.
	# That happened.  Turn it off every time X comes up -- and DPMS with it:
	# its 600 s standby blanks the CRTC the same way (seen 2026-09-28, the
	# driver logging `no CRTC is scanning out` under a PASSING probe), and
	# only input or an SDL game resets its timer, never rendering.
	DISPLAY=:1 xset s off s noblank -dpms >/dev/null 2>&1 || true
}

# SDL3's exclusive-fullscreen transition is an EWMH request.  On bare Xorg it
# waits for a window manager, times out and silently falls back to a centred
# 640x480 window; the Quake II demo then never starts.  Own a non-compositing
# WM only for the game arms.  The raw screen-sized GLX probes above must remain
# undecorated because a WM moves them off the direct scanout path.
WM_PID=
wm_down() {
	[ -n "$WM_PID" ] || return 0
	kill "$WM_PID" 2>/dev/null || true
	wait "$WM_PID" 2>/dev/null || true
	WM_PID=
}
wm_up() {
	pgrep -x xfwm4 >/dev/null && return 0
	DISPLAY=:1 setsid xfwm4 --compositor=off \
		>"/tmp/gate_xfwm4_$TAG.log" 2>&1 </dev/null &
	WM_PID=$!
	n=0
	while ! DISPLAY=:1 xprop -root _NET_SUPPORTING_WM_CHECK 2>/dev/null |
		grep -q 'window id'; do
		n=$((n + 1))
		if [ $n -gt 20 ]; then
			echo "### xfwm4 did not claim the X screen -- refusing game arms"
			return 1
		fi
		sleep 0.5
	done
}
trap wm_down EXIT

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

# Exercise both heads on request while both displays are awake: the TV drops
# HPD in standby. Restore the topology off before the single-head gates and
# measurements. GATE=0 remains a pure timing run.
if [ "${GATE:-1}" = 1 ] && [ "${DUAL_HEAD:-0}" = 1 ]; then
	echo
	echo "### dual head (mixed clocks, isolated KMS pixels and private ABI guards)"
	x_down
	log=/tmp/gate_dual_$TAG.log
	if ! /root/wildcat/bench/dualrun.sh "$TAG" >"$log" 2>&1; then
		cat "$log"
		echo "### GATE FAILED: dual head"
		exit 1
	fi
	tail -2 "$log"
fi

if [ "${GATE:-1}" = "1" ]; then
	# X's mode setup invalidates the first-use geometry image. MSAA must
	# work as the first native client, as well as in the later warm probe.
	x_down
	x_up
	echo "### glwcmsaa cold (first native client after X modeset)"
	log=/tmp/gate_glwcmsaa_cold_$TAG.log
	if ! /root/wildcat/bench/mesa-run.sh env DISPLAY=:1 WILDCAT_NATIVE=1 \
		WILDCAT_NATIVE_QUADS=1 /root/wildcat/probe/glwcmsaa >"$log" 2>&1 ||
	   ! grep -aq '^== PASS: 0 failure(s) ==' "$log"; then
		echo "### GATE FAILED: cold MSAA -- see $log"
		grep -a '\[FAIL\]' "$log" || true
		exit 1
	fi
	tail -1 "$log"
	x_down
	gate regression /root/wildcat/tests/run-suite.sh regression
	WILDCAT_MESA=1 gate mesa /root/wildcat/tests/run-suite.sh mesa
	gate multitex /root/wildcat/tests/run-suite.sh multitex
fi

if [ "${GATE:-1}" = 1 ]; then
	x_down
	echo "### P7 snapshot damage (generation, region and invalidation)"
	log=/tmp/gate_wcsnapdamage_$TAG.log
	if ! /root/wildcat/wcsnapdamage >"$log" 2>&1; then
		cat "$log"
		exit 1
	fi
	tail -1 "$log"
fi

# wc3dscene needs DRM master, so it has to be measured while X is down.
if [ "${SCENE:-1}" = "1" ]; then
	x_down
	echo
	echo "### wc3dscene (X down, direct ioctl)"
	# shellcheck disable=SC2086
	/root/wildcat/wc3dscene $SCENE_ARGS > /tmp/gate_scene_$TAG.log 2>&1 || true
	grep -aE "^  MEDIAN|^  rep " /tmp/gate_scene_$TAG.log ||
		echo "### wc3dscene produced no result line -- see /tmp/gate_scene_$TAG.log"
fi

# ABI 1.69 ZS_WRITE, also X down (it needs DRM master): the host depth write
# checked against the depth readback on the display target and on an offscreen
# one, the readback -> write -> readback identity the Mesa push-back relies on,
# and its refusals.
if [ "${ZSWRITE:-1}" = "1" ]; then
	x_down
	echo
	echo "### wczswrite (X down, direct ioctl)"
	log=/tmp/gate_wczswrite_$TAG.log
	if ! /root/wildcat/probe/wczswrite >"$log" 2>&1 ||
	   ! grep -q "^PASS: 0 failure(s)" "$log"; then
		echo "### GATE FAILED: wczswrite -- see $log"
		grep -a "^FAIL" "$log" | head -8
		exit 1
	fi
	tail -1 "$log"
fi

# The accelerated Wayland client, also X down: the compositor takes KMS.  This
# is the only arm that exercises the render node end to end, and the only one
# that would have caught a path reporting native draws while submitting none.
if [ "${WAYLAND:-1}" = "1" ]; then
	echo
	echo "### wcwaylandgl (X down, render node under a compositor)"
	log=/tmp/gate_wcwaylandgl_arm_$TAG.log
	if ! /root/wildcat/probe/run_wcwaylandgl.sh "$TAG" >"$log" 2>&1; then
		echo "### GATE FAILED: wcwaylandgl -- see $log"
		tail -12 "$log"
		exit 1
	fi
	tail -3 "$log"
fi

# A render-node triangle proves import and composition, but it does not cover
# exclusive fullscreen, mode changes, lease back-pressure or returning to the
# desktop.  Keep the two real games mandatory under B.QS as well as X.  The
# helper starts B.QS at 1920x1080, and rejects the historical false pass where
# the timedemo completed while the monitor retained a frozen frame.
if [ "${BQS_GAMES:-1}" = "1" ]; then
	echo
	echo "### B.QS + Quake III/II (X down, 1080p desktop and mode changes)"
	log=/tmp/gate_bqs_games_arm_$TAG.log
	if ! /root/wildcat/probe/run_bqs_games.sh "$TAG" >"$log" 2>&1; then
		echo "### GATE FAILED: B.QS games -- see $log"
		tail -30 "$log"
		exit 1
	fi
	tail -8 "$log"
fi

# The fullscreen arm proves the scanout lease; a desktop user mostly sees games
# as ordinary windows, which is the ABI 1.66 snapshot path (with TEXCOPY and the
# staged CPU copy as fallbacks).  The arm fails if a producer never skipped its
# staging readback, so a silent fallback to the slow path cannot pass.  The fps
# are printed for the trend, not gated.
if [ "${BQS_WINDOWED:-1}" = "1" ]; then
	echo
	echo "### B.QS windowed Quake II/III (X down, composited)"
	log=/tmp/gate_bqs_windowed_arm_$TAG.log
	if ! /root/wildcat/probe/run_bqs_windowed.sh "$TAG" >"$log" 2>&1; then
		echo "### GATE FAILED: B.QS windowed games -- see $log"
		tail -30 "$log"
		exit 1
	fi
	tail -4 "$log"
fi

# A frame scanned out mid-draw is a blink the eye catches and a pixel gate
# does not: the display-select FILL once ran under another file's target state.
# The scanout signature (MISR) of a static composited client is sampled through
# idle, CPU-hog and idle phases; one sample unlike its two equal neighbours is a
# blink.  Needs an untouched desktop: a moving cursor changes every frame too,
# which is why only singletons, not distinct signatures, are counted.
if [ "${BQS_MISR:-1}" = "1" ]; then
	echo
	echo "### B.QS blink detector (X down, MISR, idle / CPU hogs / idle)"
	log=/tmp/gate_bqs_misr_arm_$TAG.log
	summary=/root/wildcat/misr-gate-$TAG/summary.txt
	if ! PHASE_S=${MISR_PHASE_S:-15} /root/wildcat/probe/bqs_misr_watch.sh \
			"gate-$TAG" >"$log" 2>&1 || [ ! -s "$summary" ]; then
		echo "### GATE FAILED: B.QS blink detector did not run -- see $log"
		tail -20 "$log"
		exit 1
	fi
	cat "$summary"
	if awk '$7 != 0 || $9 != 0 { bad = 1 } END { exit !bad }' "$summary"; then
		echo "### GATE FAILED: a frame was scanned out mid-draw (singletons above)"
		exit 1
	fi
fi

x_up || { echo "### GATE FAILED: X did not come up"; exit 1; }

# ---------------------------------------------------------------------------
# PIXEL GATES, X up.  These are pass/fail, not measurements, and they belong
# here rather than in a "run these by hand" list.  A narrow colour-only
# FBO shape use the native path, but Piglit is not a stable hardware witness:
# many tests use unsupported ZS/multiple-attachment shapes, and a pixel pass
# alone does not distinguish native execution from softpipe.  These probes use
# deliberately supported drawables and enforce their native statistics.  Each
# also refuses to report unless GL_RENDERER says the native path is installed.
#
# They were hand-run through ABI 1.33 and that is exactly how a gate rots: the
# session that adds a feature remembers, the session that regresses it does not.
if [ "${GATE:-1}" = 1 ]; then
	echo "### P7 partial presentation and back-buffer validity (native and software pixels)"
	log=/tmp/gate_glwcpartial_$TAG.log
	: >"$log"
	for native in 1 0; do
		for buffering in single double; do
			args=""
			[ "$buffering" = single ] || args="--double"
			if ! /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=$native DISPLAY=:1 \
				/root/wildcat/probe/glwcpartial $args >>"$log" 2>&1; then
				cat "$log"
				exit 1
			fi
		done
	done
	grep '^PASS: P7' "$log"
fi

for probe in glwcfog glwcstipple glwclogicop glwcstencil glwctexenv \
	     glxnativepbuffer glwcmsaa glwcaccum glwcfcalpha glwcclip glwcpoly \
	     glwctexgen glwclight glwccopy glwcla glwccube glwcwindow \
	     glwcpushback glwcpacked glwcclamp glwcbitmap glwcfrontread \
	     glwczscopy glwcdrawtex glwcpolysmooth glwcmsaa8 glwcmsaa16 glwcmsaaalpha \
	     glwcdbswitch; do
	if [ ! -x /root/wildcat/probe/$probe ]; then
		echo "### GATE SKIPPED: /root/wildcat/probe/$probe is absent"
		echo "###   (make probe-deploy)"
		continue
	fi
	echo
	echo "### $probe (X up, hardware pixels)"
	log=/tmp/gate_${probe}_$TAG.log
	# glwcfcalpha is the fast-clear TAG's witness, so it must run with the
	# tag armed unconditionally (fastclear=1).  The module's default is 2
	# (auto: a context whose tag a DRAW had to materialize stops arming),
	# under which this probe's later cases would silently run ordinary
	# clears and pass without testing the arm.  Restore the default after.
	fcparam=/sys/module/wildcat_kms/parameters/fastclear
	fcsaved=""
	if [ "$probe" = glwcfcalpha ] && [ -w "$fcparam" ]; then
		fcsaved=$(cat "$fcparam")
		echo 1 > "$fcparam"
		echo "### fastclear=1 for this probe (module default $fcsaved restored after)"
	fi
	# Native filled quads are opt-in (they clip differently from lists, see
	# glwctwopass); these two probes exist to prove them beside the clip and
	# multisample routines, and assert the native quad count below.
	qenv=WILDCAT_NATIVE_QUADS=0
	case "$probe" in glwcclip|glwcmsaa) qenv=WILDCAT_NATIVE_QUADS=1 ;; esac
	/root/wildcat/bench/mesa-run.sh \
		env WILDCAT_NATIVE=1 $qenv DISPLAY=:1 /root/wildcat/probe/$probe \
		>"$log" 2>&1 || true
	[ -n "$fcsaved" ] && echo "$fcsaved" > "$fcparam"
	if [ "$probe" = glwcaccum ]; then
		# The GL pixels can pass while teardown leaves X unable to paint.
		# Exercise the 2D boundary before starting another GL client.
		DISPLAY=:1 xsetroot -solid black
		DISPLAY=:1 xset q >/dev/null
	fi
	if [ "$(awk '$1 == "engine_wedged" {print $2}' \
		/sys/kernel/debug/dri/0/wildcat_state)" = 1 ]; then
		echo "### GATE FAILED: $probe teardown wedged the engine; no further probes"
		exit 1
	fi
	# A draw-module batch the stream layer refused was not drawn at all; a
	# probe's pixels may still pass (it reads a clear colour it expected), so
	# the census line fails the gate on its own.
	if grep -aqE '(draw-module batches|hardware T.L payloads) NOT DRAWN' "$log"; then
		echo "### GATE FAILED: $probe lost draws the stream layer refused -- see $log"
		grep -a 'NOT DRAWN' "$log"
		exit 1
	fi
	if grep -aq "^== PASS" "$log"; then
		if [ "$probe" = glwcdrawtex ] &&
		   { ! grep -aqE 'wildcat: [2-9][0-9]* batches submitted' "$log" ||
		     grep -aqE 'diverted to softpipe:.*texture-program=[1-9]' "$log"; }; then
			echo "### GATE FAILED: textured/zoomed DrawPixels did not use two native batches -- see $log"
			exit 1
		fi
		if [ "$probe" = glwczscopy ] &&
		   { ! grep -aqE 'hw-depth-copies=[1-9]' "$log" ||
		     ! grep -aqE 'hw-depth-drawpixels=[1-9]' "$log" ||
		     ! grep -aqE 'hw-stencil-copies=[1-9]' "$log" ||
		     ! grep -aqE 'hw-stencil-drawpixels=[1-9]' "$log"; }; then
			echo "### GATE FAILED: glwczscopy passed without hardware Z and S paths -- see $log"
			exit 1
		fi
		# One glass serves both attachments of a window: the incoming
		# buffer must be reloaded onto it at a mid-frame switch, or a
		# partial draw lands on the other buffer's pixels.  The same
		# pixels come from softpipe, so require native batches and the
		# reload counter with no failure.
		if [ "$probe" = glwcdbswitch ] &&
		   { ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
		     ! grep -aqE 'reloaded onto the glass at a draw-buffer switch: [1-9][0-9]* \(0 failed\)' "$log"; }; then
			echo "### GATE FAILED: glwcdbswitch passed without native batches and reloads -- see $log"
			grep -aE 'wildcat: .*batches submitted|reloaded onto the glass' "$log" || true
			exit 1
		fi
		if [ "$probe" = glwcfrontread ] &&
		   ! grep -aqE 'front-readbacks=[1-9]' "$log"; then
			echo "### GATE FAILED: glwcfrontread passed without a hardware front read -- see $log"
			exit 1
		fi
		if [ "$probe" = glwcbitmap ] &&
		   { ! grep -aqE 'diverted to softpipe:.*bitmap-fragment=[1-9]' "$log" ||
		     grep -aqE 'DROPPED .*fragment=[1-9]' "$log"; }; then
			echo "### GATE FAILED: glwcbitmap passed without a clean fragment divert -- see $log"
			grep -aE 'DROPPED|diverted to softpipe' "$log" || true
			exit 1
		fi
		# This extends glwcfog with a single-2D-texture arm.  Correct pixels
		# alone could still be softpipe; require submitted geometry draws and
		# forbid both fog diversion counters.
		if [ "$probe" = glwcfog ]; then
			if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
			   ! grep -aqE 'wildcat: hardware T.L: [1-9][0-9]* draws' "$log" ||
			   grep -aqE 'diverted to softpipe:.*fog=[1-9][0-9]*' "$log" ||
			   grep -aqE 'fog dropped on the draw module=[1-9][0-9]*' "$log"; then
				echo "### GATE FAILED: glwcfog pixels passed without clean native statistics -- see $log"
				grep -aE 'wildcat: .*batches submitted|wildcat: hardware T.L|wildcat: diverted to softpipe:' "$log" || true
				exit 1
			fi
		fi
		# The texture environments the engine cannot express (the DOT3x2 row) must
		# DIVERT -- the silent modulate fall-through is how they rendered
		# wrong with zero counters -- while the recognized modes stay
		# native in the same run.  GL_ADD is read since ABI 1.68.
		if [ "$probe" = glwctexenv ]; then
			if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
			   ! grep -aqE 'diverted to softpipe:.*texture-program=[1-9]' "$log"; then
				echo "### GATE FAILED: glwctexenv passed without the divert/native split -- see $log"
				grep -aE 'wildcat: .*batches submitted|diverted to softpipe' "$log" || true
				exit 1
			fi
		fi
		# The ownership latch: the diverted (scaled DOT3) quad must be handed
		# back (colour and depth, no failures), and the native quads after
		# it must stay native -- identical pixels would come from softpipe
		# too, so only the counters tell the push-back from the latch.
		if [ "$probe" = glwcpushback ]; then
			if ! grep -aqE 'diverted to softpipe:.*texture-program=[1-9].*sw-owned-color=0 sw-owned-depth=0' "$log" ||
			   ! grep -aqE 'pushed back after a divert: colour [1-9][0-9]* \(0 failed\), depth [1-9][0-9]* \(0 failed\)' "$log"; then
				echo "### GATE FAILED: glwcpushback passed without a clean push-back -- see $log"
				grep -aE 'diverted to softpipe|pushed back' "$log" || true
				exit 1
			fi
		fi
		# The windowed-read gate: reads of a window at (0,0) -- where
		# piglit puts every window, on the render band -- must be THIS
		# frame's, not one behind (the window-system copy used to paint
		# the stale client buffer over the band).  The quads must be
		# geometry-engine draws, or the probe measured softpipe.
		if [ "$probe" = glwcwindow ]; then
			if ! grep -aqE 'wildcat: hardware T.L: [1-9][0-9]* draws' "$log" ||
			   ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log"; then
				echo "### GATE FAILED: glwcwindow pixels passed without native draws -- see $log"
				grep -aE 'wildcat: .*batches submitted|wildcat: hardware T.L' "$log" || true
				exit 1
			fi
		fi
		# ABI 1.72: packed vertices.  The float layouts draw the same
		# pixels, so only the counter says the packed ones were drawn --
		# required while the module serves them (packed_vertex=Y).
		if [ "$probe" = glwcpacked ] &&
		   [ "$(cat /sys/module/wildcat_kms/parameters/packed_vertex 2>/dev/null)" = Y ]; then
			if ! grep -aqE 'by the fast packer, [1-9][0-9]* packed\)' "$log"; then
				echo "### GATE FAILED: glwcpacked passed without packed triangles -- see $log"
				grep -aE 'wildcat: hardware T.L' "$log" || true
				exit 1
			fi
		fi
		# ABI 1.42: user clip planes run on the geometry engine.  Correct
		# pixels alone could be the draw module's clipper; require geometry
		# draws and forbid the draw-module fallback.  ABI 1.43: the same for
		# polygon mode, whose fallback (the draw module's unfilled stage)
		# also draws correct hardware lines.
		# glwctexgen: object/eye-linear texgen and the texture matrix
		# must stay on the engine (the reader's two-input texcoord map).
		# glwclight (ABI 1.44): one directional light, colour material,
		# glMaterial, specular and emission, all on the lit routines.
		# glwcpoly's pointsmooth arm compares the smooth POINT face with
		# smooth GL_POINTS, which take the draw module (since handoff 02
		# task 4 points are engine draws, but a smooth one is refused by
		# name); its twosided3d / twosided2u arms are differing faces
		# beside a 3D target and two units, which the draw module serves
		# (the engine's 0x22 draws them nondeterministically).  Those are
		# the fallback reasons it may show, and the second must be there.
		if [ "$probe" = glwcpoly ]; then
			if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
			   ! grep -aqE 'wildcat: hardware T.L: [1-9][0-9]* draws' "$log" ||
			   ! grep -aq 'fell back [0-9]* x: differing polygon modes beside a 3D/cube target or two units' "$log" ||
			   grep -a 'fell back [0-9]* x:' "$log" |
			   grep -av 'differing polygon modes beside a 3D/cube target or two units' |
			   grep -avq 'a smooth point (the draw module'; then
				echo "### GATE FAILED: glwcpoly pixels passed without clean native statistics -- see $log"
				grep -aE 'wildcat: .*batches submitted|wildcat: hardware T.L|fell back' "$log" || true
				exit 1
			fi
		fi
		if [ "$probe" = glwcclip ] ||
		   [ "$probe" = glwctexgen ] || [ "$probe" = glwclight ]; then
			if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
			   ! grep -aqE 'wildcat: hardware T.L: [1-9][0-9]* draws' "$log" ||
			   ! grep -aqE 'geometry engine, 0 fell back to the draw module' "$log"; then
				echo "### GATE FAILED: $probe pixels passed without clean native statistics -- see $log"
				grep -aE 'wildcat: .*batches submitted|wildcat: hardware T.L|wildcat: diverted to softpipe:' "$log" || true
				exit 1
			fi
		fi
		# ABI 1.88: glwcclip's arms draw GL_QUADS, which go to the clip
		# routine natively under their own begin header.
		if [ "$probe" = glwcclip ] &&
		   ! grep -aqE 'wildcat: [1-9][0-9]* quad draws native' "$log"; then
			echo "### GATE FAILED: glwcclip clipped no native quads -- see $log"
			exit 1
		fi
		# ABI 1.48 flipped the twolights assertion, and the lighting work flipped
		# glwclight's `normalize` one the same way: GL_NORMALIZE is
		# native AND exact now (the PACKER computes the unit normal;
		# the engine's coarse rsqrt is never used), so the arm is in
		# the default run above and the clean-native-statistics check
		# already covers it.  The old opt-in block asserted the
		# OPPOSITE -- that the draw must fall back -- and failing that
		# assertion is how the a19 gate caught the flip.
		# ABI 1.80: the packer's affine map draws the same pixels as the
		# engine's planes and texture matrix, so glwctexgen must also
		# show both engine counts.
		# ABI 1.81: fogsphere/fogobjrot draw the same pixels on softpipe,
		# so a fog divert fails the gate too.
		if [ "$probe" = glwctexgen ] &&
		   { ! grep -aqE 'hardware T.L: [1-9][0-9]* draws with object-linear texgen planes and [1-9][0-9]* with a live texture matrix' "$log" ||
		     grep -aqE 'diverted to softpipe:.* fog=[1-9]' "$log"; }; then
			echo "### GATE FAILED: glwctexgen drew linear texgen / the texture matrix without the engine -- see $log"
			grep -aE 'object-linear texgen|hardware T.L' "$log" || true
			exit 1
		fi
		# ABI 1.45: the native in-framebuffer copy.  Correct pixels alone
		# could be a lucky CPU blit of the software shadow -- the exact
		# bug the feature fixes -- so the copy counter is required, not
		# just the pixels.
		if [ "$probe" = glwccopy ]; then
			if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
			   ! grep -aqE 'hw-copies=[1-9]' "$log"; then
				echo "### GATE FAILED: glwccopy pixels passed without a hardware copy -- see $log"
				grep -aE 'wildcat: .*batches submitted|hw-copies' "$log" || true
				exit 1
			fi
		fi
		# The engine clamps an out-of-range vertex colour per vertex, and
		# the driver relies on it: under the default rule no host clamp
		# runs on any of this probe's routines (docs 9.10.6).  Correct
		# pixels from softpipe would prove nothing, so require geometry
		# draws and no draw-module fallback.
		if [ "$probe" = glwcclamp ]; then
			if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
			   ! grep -aqE 'wildcat: hardware T.L: [1-9][0-9]* draws' "$log" ||
			   ! grep -aqE 'geometry engine, 0 fell back to the draw module' "$log"; then
				echo "### GATE FAILED: glwcclamp pixels passed without native statistics -- see $log"
				grep -aE 'wildcat: .*batches submitted|wildcat: hardware T.L' "$log" || true
				exit 1
			fi
		fi
		# LUMINANCE_ALPHA alpha planes, plain and LATC-compressed.
		# The probe itself asserts the storage really is compressed;
		# correct pixels alone could still be softpipe, so require the
		# native statistics.
		if [ "$probe" = glwcla ]; then
			if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
			   ! grep -aqE 'wildcat: hardware T.L: [1-9][0-9]* draws' "$log"; then
				echo "### GATE FAILED: glwcla pixels passed without native statistics -- see $log"
				grep -aE 'wildcat: .*batches submitted|wildcat: hardware T.L' "$log" || true
				exit 1
			fi
		fi
		# Cube maps.  The faces arm must run natively (the face-slot
		# face-slot header on silicon) and the mipmap arm must DIVERT
		# -- cubes are single-level on this hardware, so correct
		# mipmapped pixels can only come from softpipe, and a driver
		# that quietly samples level 0 natively passes pixels while
		# rendering real apps wrong.  Both counters from one log.
		if [ "$probe" = glwccube ]; then
			if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
			   ! grep -aqE 'wildcat: hardware T.L: [1-9][0-9]* draws' "$log" ||
			   ! grep -aqE 'diverted to softpipe:.*cube-mipmap=[1-9]' "$log" ||
			   ! grep -aqE 'diverted to softpipe:.*cube-mirror=[1-9]' "$log"; then
				echo "### GATE FAILED: glwccube needs native faces AND a mipmap and a mirror divert -- see $log"
				grep -aE 'wildcat: .*batches submitted|wildcat: hardware T.L|diverted to softpipe' "$log" || true
				exit 1
			fi
		fi
		# glwcstencil once passed all 78 pixels while 68/69 draws ran on
		# softpipe.  Its process-exit counters are the witness that this gate
		# measured the hardware path rather than a correct CPU fallback.
		if [ "$probe" = glwcstencil ]; then
			if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
			   grep -aqE 'diverted to softpipe:.*stencil=[1-9][0-9]*' "$log" ||
			   grep -aqE 'diverted to softpipe:.*sw-owned-depth=[1-9][0-9]*' "$log"; then
				echo "### GATE FAILED: glwcstencil pixels passed without clean native statistics -- see $log"
				grep -aE 'wildcat: .*batches submitted|wildcat: diverted to softpipe:' "$log" || true
				exit 1
			fi
		fi
		if [ "$probe" = glxnativepbuffer ]; then
			if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
			   ! grep -aq '0 fell back to the draw module' "$log" ||
			   ! grep -aq 'DROPPED prim=0 framebuffer=0 depth=0 fragment=0 scissor=0' "$log"; then
				echo "### GATE FAILED: GLX pbuffer pixels passed without clean native statistics -- see $log"
				grep -aE 'wildcat: .*batches submitted|wildcat: hardware T.L' "$log" || true
				exit 1
			fi
		fi
		# Multisampling is useful only if every pixel arm stayed native and the
		# device-global resolver/store ownership was released by context
		# teardown.  The probe asserts the latter; process-exit counters prove
		# that no correct-looking pixels came from the draw module or softpipe.
		if [ "$probe" = glwcmsaa ]; then
			if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
			   ! grep -aq '0 fell back to the draw module' "$log" ||
			   ! grep -aq 'DROPPED prim=0 framebuffer=0 depth=0 fragment=0 scissor=0' "$log" ||
			   ! grep -aqE 'hardware T.L: [1-9][0-9]* draws with object-linear texgen planes' "$log" ||
			   ! grep -aqE 'wildcat: [1-9][0-9]* quad draws native' "$log" ||
			   grep -aqE 'diverted to softpipe:.*=[1-9]' "$log"; then
				echo "### GATE FAILED: GLX MSAA pixels passed without clean native statistics -- see $log"
				grep -aE 'wildcat: .*batches submitted|wildcat: hardware T.L' "$log" || true
				exit 1
			fi
		fi
		# Native accumulation is authoritative until a fallback replays its
		# journal.  Correct pixels alone do not prove hardware execution, so
		# require the expanded probe's typed counters and owner release.
		if [ "$probe" = glwcaccum ]; then
			counter_line='counter delta  : clear 9, load 3, accum 1, return 7,'
			counter_line="$counter_line mult 1, add 6; failures 0"
			owner_line='destroying the GL context releases accumulation ownership'
			if ! grep -aq "$counter_line" "$log" ||
			   ! grep -aq "$owner_line" "$log" ||
			   ! grep -aq 'cannot steal the persistent accumulation store' "$log"; then
				echo "### GATE FAILED: GLX accumulation pixels passed " \
				     "without exact ABI/lifetime evidence -- see $log"
				grep -aE 'counter delta|accumulation ownership' "$log" || true
				exit 1
			fi
		fi
		grep -aE "^== PASS" "$log"
	else
		echo "### GATE FAILED: $probe -- see $log"
		grep -aE "^  \[FAIL\]|^== FAIL|native draw path" "$log" | head -20
		exit 1
	fi
done

# The matching software control must also reach the actual X window after
# draws and moves, without accidentally testing the native renderer again.
echo
echo "### glwcwindow software (X up, explicit control)"
log=/tmp/gate_glwcwindow_software_$TAG.log
if ! /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=0 DISPLAY=:1 \
     /root/wildcat/probe/glwcwindow >"$log" 2>&1 ||
   ! grep -aq '^== PASS' "$log" ||
   ! grep -aq 'explicit software control' "$log"; then
	echo "### GATE FAILED: glwcwindow software -- see $log"
	tail -20 "$log"
	exit 1
fi
grep -a '^== PASS' "$log"

# glwcdbswitch's explicit software control: the same nine checks without the
# native renderer, so a failure in the native arm is ours and not the probe's.
echo
echo "### glwcdbswitch software (X up, explicit control)"
log=/tmp/gate_glwcdbswitch_software_$TAG.log
if [ -x /root/wildcat/probe/glwcdbswitch ]; then
	if ! /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=0 DISPLAY=:1 \
	     /root/wildcat/probe/glwcdbswitch >"$log" 2>&1 ||
	   ! grep -aq '^== PASS' "$log" ||
	   ! grep -aq 'explicit software control' "$log"; then
		echo "### GATE FAILED: glwcdbswitch software -- see $log"
		tail -20 "$log"
		exit 1
	fi
	grep -a '^== PASS' "$log"
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwcdbswitch is absent (make probe-deploy)"
fi

# The same depth/stencil writes must retain exact pixels on the explicit
# software path. The main probe loop above still requires all four native
# copy/DrawPixels counters; this control does not replace those assertions.
echo
echo "### glwczscopy software (X up, explicit control)"
log=/tmp/gate_glwczscopy_software_$TAG.log
if ! /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=0 DISPLAY=:1 \
     /root/wildcat/probe/glwczscopy >"$log" 2>&1 ||
   ! grep -aq '^== PASS' "$log"; then
	echo "### GATE FAILED: glwczscopy software -- see $log"
	tail -20 "$log"
	exit 1
fi
grep -a '^== PASS' "$log"

# The default glwccopy run contains other native copies.  Isolate the measured
# overlap and negative-zoom arms so each own counter proves engine execution.
if [ -x /root/wildcat/probe/glwccopy ]; then
	for zoom_arm in zoomoverlap zoomneg; do
		echo
		echo "### glwccopy $zoom_arm (X up, native zoom copy)"
		zlog=/tmp/gate_glwccopy_${zoom_arm}_$TAG.log
		/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
			GLWCCOPY_ARM=$zoom_arm DISPLAY=:1 /root/wildcat/probe/glwccopy \
			>"$zlog" 2>&1 || true
		if ! grep -aq '^== PASS' "$zlog" ||
		   ! grep -aqE 'hw-copies=[1-9]' "$zlog"; then
			echo "### GATE FAILED: $zoom_arm needs correct pixels and a native copy -- see $zlog"
			grep -aE '^  \[FAIL\]|^== |hw-copies' "$zlog" | head -20 || true
			exit 1
		fi
		grep -a '^== PASS' "$zlog"
	done
fi

# Filled GL_QUADS / GL_QUAD_STRIP under their own begin headers.  The
# reference is the same scene decomposed into triangle lists
# (WILDCAT_NATIVE_QUADS=0): every compared region must hash identically, and
# the native run must actually have sent its quads natively.  Region "diag" is
# a non-planar quad, reported only.
if [ -x /root/wildcat/probe/glwcquads ]; then
	echo
	echo "### glwcquads (X up, native quads against triangle lists)"
	qlog0=/tmp/gate_glwcquads_lists_$TAG.log
	qlog1=/tmp/gate_glwcquads_native_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 WILDCAT_NATIVE_QUADS=0 \
		DISPLAY=:1 /root/wildcat/probe/glwcquads >"$qlog0" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 WILDCAT_NATIVE_QUADS=1 \
		DISPLAY=:1 /root/wildcat/probe/glwcquads >"$qlog1" 2>&1 || true
	if ! grep -aq "^== PASS" "$qlog0" || ! grep -aq "^== PASS" "$qlog1"; then
		echo "### GATE FAILED: glwcquads -- see $qlog0 and $qlog1"
		exit 1
	fi
	grep -a '^region' "$qlog0" | grep -v informational >"$qlog0.regions"
	grep -a '^region' "$qlog1" | grep -v informational >"$qlog1.regions"
	if ! cmp -s "$qlog0.regions" "$qlog1.regions"; then
		echo "### GATE FAILED: native quads drew different pixels from the lists"
		diff "$qlog0.regions" "$qlog1.regions" || true
		exit 1
	fi
	if ! grep -aqE 'wildcat: [1-9][0-9]* quad draws native' "$qlog1" ||
	   grep -aqE 'quad draws native' "$qlog0"; then
		echo "### GATE FAILED: glwcquads did not compare native quads with lists"
		grep -aE 'quad draws native|hardware T.L' "$qlog0" "$qlog1" || true
		exit 1
	fi
	grep -aE 'quad draws native|^diag' "$qlog1"
	echo "== PASS: native quads match the triangle lists region for region =="
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwcquads is absent (make probe-deploy)"
fi

# glwctwopass: Quake II's two-pass lightmap path (pass 1 indexed triangles,
# pass 2 a triangle fan, depth LEQUAL) must darken every pixel pass 1 drew,
# for polygons inside the frustum and for those crossing the near plane or a
# screen edge.  Default settings, and the same-class control arms.
if [ -x /root/wildcat/probe/glwctwopass ]; then
	echo
	echo "### glwctwopass (X up, two passes in different primitive classes)"
	tlog0=/tmp/gate_glwctwopass_default_$TAG.log
	tlog1=/tmp/gate_glwctwopass_fanfan_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 P1ROUTE=elements P2ROUTE=fan \
		DISPLAY=:1 /root/wildcat/probe/glwctwopass >"$tlog0" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 P1ROUTE=fan P2ROUTE=fan \
		DISPLAY=:1 /root/wildcat/probe/glwctwopass >"$tlog1" 2>&1 || true
	if ! grep -aq "^== PASS" "$tlog0" || ! grep -aq "^== PASS" "$tlog1"; then
		echo "### GATE FAILED: glwctwopass -- see $tlog0 and $tlog1"
		exit 1
	fi
	if ! grep -aq 'GL_RENDERER:.*native draw submission' "$tlog0"; then
		echo "### GATE FAILED: glwctwopass did not run on the engine"
		exit 1
	fi
	echo "== PASS: a lightmap pass in another primitive class darkens every base-pass pixel =="
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwctwopass is absent (make probe-deploy)"
fi

# Native filled quads and strips/fans are opt-in (=1) since 2026-11-28: they
# clip differently from triangle lists (glwctwopass below).  These two arms
# still prove them pixel-exact on unclipped geometry.
# ABI 1.108: GL_TRIANGLE_STRIP / GL_TRIANGLE_FAN under their own begin headers.
# The reference is the same scene decomposed into triangle lists
# (WILDCAT_NATIVE_STRIPS=0): every compared region must hash identically, and
# the native run must actually have sent strips or fans natively.  Region
# "odd" uses non-affine colours and is reported only.
if [ -x /root/wildcat/probe/glwcstrips ]; then
	echo
	echo "### glwcstrips (X up, native strips and fans against triangle lists)"
	slog0=/tmp/gate_glwcstrips_lists_$TAG.log
	slog1=/tmp/gate_glwcstrips_native_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 WILDCAT_NATIVE_STRIPS=0 \
		DISPLAY=:1 /root/wildcat/probe/glwcstrips >"$slog0" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 WILDCAT_NATIVE_STRIPS=1 \
		DISPLAY=:1 /root/wildcat/probe/glwcstrips >"$slog1" 2>&1 || true
	if ! grep -aq "^== PASS" "$slog0" || ! grep -aq "^== PASS" "$slog1"; then
		echo "### GATE FAILED: glwcstrips -- see $slog0 and $slog1"
		exit 1
	fi
	grep -a '^region' "$slog0" | grep -v informational >"$slog0.regions"
	grep -a '^region' "$slog1" | grep -v informational >"$slog1.regions"
	if ! cmp -s "$slog0.regions" "$slog1.regions"; then
		echo "### GATE FAILED: native strips/fans drew different pixels from the lists"
		diff "$slog0.regions" "$slog1.regions" || true
		exit 1
	fi
	if ! grep -aqE 'wildcat: [1-9][0-9]* triangle strip/fan draws native' "$slog1" ||
	   grep -aqE 'triangle strip/fan draws native' "$slog0"; then
		echo "### GATE FAILED: glwcstrips did not compare native strips and fans with lists"
		grep -aE 'strip/fan draws native|hardware T.L' "$slog0" "$slog1" || true
		exit 1
	fi
	grep -aE 'strip/fan draws native' "$slog1"
	echo "== PASS: native strips and fans match the triangle lists region for region =="
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwcstrips is absent (make probe-deploy)"
fi

# Handoff 02 task 4 / ABI 1.109: points and lines on the geometry engine, line
# strips and loops under their own begin headers.  WILDCAT_HWTL_POINTS_LINES=0
# is the draw module's path for every one of them.  The two cannot be
# bit-identical -- the draw module's window-to-NDC round trip through 1/768 is
# inexact and can flip a rasterization tie -- so the native run compares each
# region with the control run's pixels inside the probe's budget (glwclines.c),
# and must report engine point and line draws (strips/loops among them) where
# the control reports none.  The fog region is informational (the control run
# fogs it in softpipe); the probe checks its samples against GL's formula.
if [ -x /root/wildcat/probe/glwclines ]; then
	echo
	echo "### glwclines (X up, points and lines on the engine against the draw module)"
	llog0=/tmp/gate_glwclines_drawmod_$TAG.log
	llog1=/tmp/gate_glwclines_native_$TAG.log
	lref=/tmp/gate_glwclines_ref_$TAG
	lnat=/tmp/gate_glwclines_nat_$TAG
	rm -rf "$lref" "$lnat"
	mkdir -p "$lref" "$lnat"
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 WILDCAT_HWTL_POINTS_LINES=0 \
		GLWC_DUMP="$lref" DISPLAY=:1 /root/wildcat/probe/glwclines >"$llog0" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 GLWC_DUMP="$lnat" \
		GLWC_REFERENCE="$lref" DISPLAY=:1 /root/wildcat/probe/glwclines >"$llog1" 2>&1 || true
	if ! grep -aq "^== PASS" "$llog0" || ! grep -aq "^== PASS" "$llog1"; then
		echo "### GATE FAILED: glwclines -- see $llog0 and $llog1"
		grep -aE 'FAIL|differ from the draw module' "$llog1" || true
		exit 1
	fi
	if ! grep -aqE 'wildcat: [1-9][0-9]* point and [1-9][0-9]* line draws on the geometry engine, [1-9][0-9]* of them line strips' "$llog1" ||
	   grep -aqE 'line draws on the geometry engine' "$llog0"; then
		echo "### GATE FAILED: glwclines did not compare engine points/lines with the draw module"
		grep -aE 'line draws on the geometry engine|hardware T.L' "$llog0" "$llog1" || true
		exit 1
	fi
	grep -aE 'line draws on the geometry engine|differ from the draw module' "$llog1" |
		grep -vE ': 0 pixels differ' || true
	echo "== PASS: points and lines on the engine match the draw module inside the budget =="
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwclines is absent (make probe-deploy)"
fi

# ABI 1.110: an unfilled GL_POLYGON with GL edge flags, or longer than one
# packet, as the edge-flagged polygon class.  WILDCAT_NATIVE_EDGES=0 is the
# draw module's unfilled stage.  Each run judges its regions against exact
# references drawn in the same run; across the runs the LIT MASK of every
# region must agree (the two paths' line colours differ by 1 LSB on a few
# pixels, so the colour hashes are not compared).  The native run must report
# edge-flagged polygons carrying GL edge flags and may fall back only for the
# GL_QUADS region, whose edge flags stay with the draw module.
if [ -x /root/wildcat/probe/glwcedge ]; then
	echo
	echo "### glwcedge (X up, edge flags and long polygons on the engine against the draw module)"
	elog0=/tmp/gate_glwcedge_drawmod_$TAG.log
	elog1=/tmp/gate_glwcedge_native_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 WILDCAT_NATIVE_EDGES=0 \
		DISPLAY=:1 /root/wildcat/probe/glwcedge >"$elog0" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
		DISPLAY=:1 /root/wildcat/probe/glwcedge >"$elog1" 2>&1 || true
	if ! grep -aq "^== PASS" "$elog0" || ! grep -aq "^== PASS" "$elog1"; then
		echo "### GATE FAILED: glwcedge -- see $elog0 and $elog1"
		grep -a "FAIL" "$elog0" "$elog1" || true
		exit 1
	fi
	grep -a '^region' "$elog0" | awk '{print $2, $6, $8}' >"$elog0.masks"
	grep -a '^region' "$elog1" | awk '{print $2, $6, $8}' >"$elog1.masks"
	if [ ! -s "$elog1.masks" ] || ! cmp -s "$elog0.masks" "$elog1.masks"; then
		echo "### GATE FAILED: edge-flagged polygons lit different pixels from the draw module"
		diff "$elog0.masks" "$elog1.masks" || true
		exit 1
	fi
	if ! grep -aqE 'wildcat: [1-9][0-9]* unfilled polygon draws native as edge-flagged polygons \([1-9][0-9]* packets\), [1-9][0-9]* of them with GL edge flags' "$elog1" ||
	   grep -aqE 'draws native as edge-flagged polygons' "$elog0" ||
	   grep -aE 'fell back [0-9]+ x: ' "$elog1" | grep -avq 'x: an unfilled polygon has edge flags$'; then
		echo "### GATE FAILED: glwcedge did not compare native edge-flagged polygons with the draw module"
		grep -aE 'edge-flagged polygons|fell back|hardware T.L' "$elog0" "$elog1" || true
		exit 1
	fi
	grep -aE 'edge-flagged polygons' "$elog1"
	echo "== PASS: edge-flagged polygons light the draw module's pixels region for region =="
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwcedge is absent (make probe-deploy)"
fi

# ABI 1.75: GL_FLAT on the Cougar (geometry-mode bit 0).  The default run puts
# the lit arms on the bit and the unlit ones on provoking-vertex replication;
# WILDCAT_HW_FLAT=2 puts every arm on the bit, which is the only run that
# exercises the bit under a clip, a texture and fog.  Both must be pixel-exact
# to GL's rule AND wholly native: the draw module draws GL_FLAT correctly too,
# so a fallback would pass the pixels.
if [ -x /root/wildcat/probe/glwcflat ]; then
	for fm in 1 2; do
		echo
		echo "### glwcflat (X up, WILDCAT_HW_FLAT=$fm)"
		flog=/tmp/gate_glwcflat_m${fm}_$TAG.log
		/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
			WILDCAT_HW_FLAT=$fm DISPLAY=:1 /root/wildcat/probe/glwcflat \
			>"$flog" 2>&1 || true
		if ! grep -aq "^== PASS" "$flog"; then
			echo "### GATE FAILED: glwcflat WILDCAT_HW_FLAT=$fm -- see $flog"
			grep -a "FAIL" "$flog" | head -20 || true
			exit 1
		fi
		if ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$flog" ||
		   ! grep -aqE 'wildcat: hardware T.L: [1-9][0-9]* draws' "$flog" ||
		   ! grep -aqE 'geometry engine, 0 fell back to the draw module' "$flog"; then
			echo "### GATE FAILED: glwcflat WILDCAT_HW_FLAT=$fm passed without clean native statistics -- see $flog"
			grep -aE 'wildcat: .*batches submitted|wildcat: hardware T.L|wildcat: diverted to softpipe:' "$flog" || true
			exit 1
		fi
		grep -a "^== PASS" "$flog"
	done
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwcflat is absent (make probe-deploy)"
fi

# Polygon offset, read back from the depth buffer, on the geometry engine and on
# the draw module (WILDCAT_HWTL=0).  The draw module used to offset a FILL face
# itself AND arm the Cougar, so every CPU-T&L polygon was offset twice (3 LSB
# per unit, twice the slope term).  Both runs must pass and print the same
# RESULT lines: one offset rule whichever path draws the polygon.  The LINE and
# POINT faces go to the draw module on purpose, so only the first run's FILL
# arms are required to be geometry draws.
if [ -x /root/wildcat/probe/glwcoffset ]; then
	echo
	echo "### glwcoffset (X up, polygon offset on HW T&L and on the draw module)"
	olog0=/tmp/gate_glwcoffset_hwtl_$TAG.log
	olog1=/tmp/gate_glwcoffset_cpu_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
		/root/wildcat/probe/glwcoffset >"$olog0" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 WILDCAT_HWTL=0 \
		DISPLAY=:1 /root/wildcat/probe/glwcoffset >"$olog1" 2>&1 || true
	if ! grep -aq "^== PASS" "$olog0" || ! grep -aq "^== PASS" "$olog1"; then
		echo "### GATE FAILED: glwcoffset -- see $olog0 and $olog1"
		grep -aE "^  \[FAIL\]" "$olog0" "$olog1" | head -20
		exit 1
	fi
	if ! grep -aqE 'wildcat: hardware T.L: [1-9][0-9]* draws' "$olog0" ||
	   ! grep -aqE 'wildcat: hardware T.L: 0 draws' "$olog1"; then
		echo "### GATE FAILED: glwcoffset did not compare the engine with the draw module"
		grep -aE 'wildcat: hardware T.L' "$olog0" "$olog1" || true
		exit 1
	fi
	grep -a '^RESULT' "$olog0" >"$olog0.results"
	grep -a '^RESULT' "$olog1" >"$olog1.results"
	if ! cmp -s "$olog0.results" "$olog1.results"; then
		echo "### GATE FAILED: polygon offset differs between the engine and the draw module"
		diff "$olog0.results" "$olog1.results" || true
		exit 1
	fi
	cat "$olog0.results"
	echo "== PASS: one polygon offset on the engine and on the draw module =="
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwcoffset is absent (make probe-deploy)"
fi

# ABI 1.92 native texel formats.  Every class must sample exactly as RGBA8
# storage does: the probe's GL checks pass in both arms, its per-case hashes
# are identical with WILDCAT_TEXEL_FORMATS=0 (all RGBA8) and by default, and the
# default arm's census names every class while the reference arm uses none.
if [ -x /root/wildcat/probe/glwctexfmt ]; then
	echo
	echo "### glwctexfmt (X up, native texel formats against RGBA8 storage)"
	flog0=/tmp/gate_glwctexfmt_native_$TAG.log
	flog1=/tmp/gate_glwctexfmt_rgba8_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
		/root/wildcat/probe/glwctexfmt >"$flog0" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
		WILDCAT_TEXEL_FORMATS=0 DISPLAY=:1 \
		/root/wildcat/probe/glwctexfmt >"$flog1" 2>&1 || true
	if ! grep -aq "^== PASS" "$flog0" || ! grep -aq "^== PASS" "$flog1"; then
		echo "### GATE FAILED: glwctexfmt -- see $flog0 and $flog1"
		grep -aE "^  \[FAIL\]" "$flog0" "$flog1" | head -20
		exit 1
	fi
	if ! grep -aqE 'native texel format \(RGB5_A1 [1-9][0-9]*, RGBA4 [1-9][0-9]*, LA8 [1-9][0-9]*, RGB8 [1-9][0-9]*, A8 [1-9][0-9]*, L8 [1-9][0-9]*, I8 [1-9][0-9]*\)' "$flog0" ||
	   grep -aq 'native texel format' "$flog1" ||
	   grep -aqE 'diverted to softpipe:.*texture-program=[1-9]' "$flog0" "$flog1"; then
		echo "### GATE FAILED: glwctexfmt did not compare every native class with RGBA8"
		grep -aE 'native texel format|diverted to softpipe' "$flog0" "$flog1" || true
		exit 1
	fi
	grep -a '^CASE' "$flog0" >"$flog0.cases"
	grep -a '^CASE' "$flog1" >"$flog1.cases"
	if [ "$(wc -l <"$flog0.cases")" -lt 45 ] ||
	   ! cmp -s "$flog0.cases" "$flog1.cases"; then
		echo "### GATE FAILED: a native texel format samples differently from RGBA8"
		diff "$flog0.cases" "$flog1.cases" || true
		exit 1
	fi
	grep -a 'native texel format' "$flog0"
	echo "== PASS: $(wc -l <"$flog0.cases") cases identical in every native texel format and in RGBA8 =="
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwctexfmt is absent (make probe-deploy)"
fi

# ABI 1.93 GL_COMBINE.  Every combiner function, source, operand and scale,
# alone and as unit 1 beside a fixed unit 0, must be GL-exact natively and on
# the CPU reference arm, the default arm must read single- and two-unit
# programs and divert fewer draws than the reference, and the reference arm
# must read none.
if [ -x /root/wildcat/probe/glwccombine ]; then
	echo
	echo "### glwccombine (X up, GL_COMBINE on the engine)"
	clog0=/tmp/gate_glwccombine_native_$TAG.log
	clog1=/tmp/gate_glwccombine_cpu_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
		/root/wildcat/probe/glwccombine >"$clog0" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
		WILDCAT_TEXENV_COMBINE=0 DISPLAY=:1 \
		/root/wildcat/probe/glwccombine >"$clog1" 2>&1 || true
	if ! grep -aq "^== PASS" "$clog0" || ! grep -aq "^== PASS" "$clog1"; then
		echo "### GATE FAILED: glwccombine -- see $clog0 and $clog1"
		grep -aE "^  \[FAIL\]" "$clog0" "$clog1" | head -20
		exit 1
	fi
	cdiv0=$(grep -aoE 'texture-program=[0-9]+' "$clog0" | head -1 | cut -d= -f2)
	cdiv1=$(grep -aoE 'texture-program=[0-9]+' "$clog1" | head -1 | cut -d= -f2)
	if ! grep -aqE '[1-9][0-9]* fragment programs read as GL_COMBINE' "$clog0" ||
	   ! grep -aqE '[1-9][0-9]* two-unit programs read by what they compute' "$clog0" ||
	   grep -aq 'read as GL_COMBINE' "$clog1" ||
	   [ "${cdiv0:-0}" -ge "${cdiv1:-0}" ]; then
		echo "### GATE FAILED: glwccombine did not run GL_COMBINE on the engine"
		grep -aE 'read as GL_COMBINE|diverted to softpipe' "$clog0" "$clog1" || true
		exit 1
	fi
	grep -a 'read as GL_COMBINE' "$clog0"
	echo "== PASS: GL_COMBINE exact, ${cdiv0:-0} draws diverted against ${cdiv1:-0} on the CPU arm =="
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwccombine is absent (make probe-deploy)"
fi

# ABI 1.94 two-unit and 1.95 3D mip chains, 1.96 LOD bias.  Each pixel names
# the level each unit sampled; both arms must be exact, the default arm must
# bind chains on two units and divert none of those draws, the 3D ones or the
# biased ones, and with all three off the reference arm must divert them rather
# than sample the wrong level.
if [ -x /root/wildcat/probe/glwcmip ]; then
	echo
	echo "### glwcmip (X up, a mip chain on each of two units)"
	mlog0=/tmp/gate_glwcmip_native_$TAG.log
	mlog1=/tmp/gate_glwcmip_cpu_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
		/root/wildcat/probe/glwcmip >"$mlog0" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
		WILDCAT_TWO_UNIT_MIPMAP=0 WILDCAT_MIPMAP_3D=0 WILDCAT_LOD_BIAS=0 \
		DISPLAY=:1 \
		/root/wildcat/probe/glwcmip >"$mlog1" 2>&1 || true
	if ! grep -aq "^== PASS" "$mlog0" || ! grep -aq "^== PASS" "$mlog1"; then
		echo "### GATE FAILED: glwcmip -- see $mlog0 and $mlog1"
		grep -aE "^  \[FAIL\]" "$mlog0" "$mlog1" | head -20
		exit 1
	fi
	mdiv0=$(grep -aoE 'two-unit-mipmap=[0-9]+' "$mlog0" | head -1 | cut -d= -f2)
	mdiv1=$(grep -aoE 'two-unit-mipmap=[0-9]+' "$mlog1" | head -1 | cut -d= -f2)
	vdiv0=$(grep -aoE '3d-mipmap=[0-9]+' "$mlog0" | head -1 | cut -d= -f2)
	vdiv1=$(grep -aoE '3d-mipmap=[0-9]+' "$mlog1" | head -1 | cut -d= -f2)
	bdiv0=$(grep -aoE 'lod-bias=[0-9]+' "$mlog0" | head -1 | cut -d= -f2)
	bdiv1=$(grep -aoE 'lod-bias=[0-9]+' "$mlog1" | head -1 | cut -d= -f2)
	if ! grep -aqE '[1-9][0-9]* two-unit texture binds with a mip chain' "$mlog0" ||
	   [ "${mdiv0:-0}" -ne 0 ] || [ "${mdiv1:-0}" -eq 0 ] ||
	   [ "${vdiv0:-0}" -ne 0 ] || [ "${vdiv1:-0}" -eq 0 ] ||
	   [ "${bdiv0:-0}" -ne 0 ] || [ "${bdiv1:-0}" -eq 0 ]; then
		echo "### GATE FAILED: glwcmip did not put two chains on the engine"
		grep -aE 'mip chain|diverted to softpipe' "$mlog0" "$mlog1" || true
		exit 1
	fi
	grep -a 'mip chain' "$mlog0"
	echo "== PASS: every level exact on one unit, two units, 3D and under a LOD bias; ${mdiv1:-0} + ${vdiv1:-0} + ${bdiv1:-0} draws diverted without them =="
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwcmip is absent (make probe-deploy)"
fi

# ABI 1.99: prove that GL actually submits 0x57 rather than passing only by
# taking st_generate_mipmap's software fallback.  The direct probe checks a
# neighbouring allocation, and both GL arms check every generated texel.
if [ -x /root/wildcat/probe/wc3dmipmap ] &&
   [ -x /root/wildcat/probe/glwcmipmapgen ]; then
	echo
	echo "### mipmap generation (X up, hardware and CPU reference)"
	mg_direct=/tmp/gate_wc3dmipmap_$TAG.log
	mg_native=/tmp/gate_glwcmipmapgen_native_$TAG.log
	mg_cpu=/tmp/gate_glwcmipmapgen_cpu_$TAG.log
	mg_small=/tmp/gate_glwcmipmapgen_small_$TAG.log
	mg_trace=/tmp/gate_glwcmipmapgen_native_$TAG.strace
	sync
	/root/wildcat/probe/wc3dmipmap /dev/dri/renderD128 >"$mg_direct" 2>&1 || true
	strace -f -e ioctl -o "$mg_trace" /root/wildcat/bench/mesa-run.sh \
		env WILDCAT_NATIVE=1 WILDCAT_MIPMAP_CPU_MAX_PIXELS=0 DISPLAY=:1 \
		/root/wildcat/probe/glwcmipmapgen >"$mg_native" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=0 DISPLAY=:1 \
		/root/wildcat/probe/glwcmipmapgen >"$mg_cpu" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
		WILDCAT_MIPMAP_CPU_MAX_PIXELS=65536 DISPLAY=:1 \
		/root/wildcat/probe/glwcmipmapgen 128 >"$mg_small" 2>&1 || true
	if ! grep -aq '^PASS: 4x4 RGBA8' "$mg_direct" ||
	   ! grep -aq '^PASS: 0 mismatches' "$mg_native" ||
	   ! grep -aq '^PASS: 0 mismatches' "$mg_cpu" ||
	   ! grep -aq '^PASS: 0 mismatches' "$mg_small" ||
	   ! grep -aqE 'mipmap generation: [1-9][0-9]* CPU, 0 GPU' "$mg_small" ||
	   ! grep -aqE '_IOC\(_IOC_WRITE, 0x64, 0x55, 0x50\).* = 0$' "$mg_trace"; then
		echo "### GATE FAILED: mipmap -- see $mg_direct $mg_native $mg_cpu $mg_small $mg_trace"
		cat "$mg_direct" "$mg_native" "$mg_cpu" "$mg_small"
		exit 1
	fi
	echo "== PASS: opcode 0x57 reached GL, small CPU and software mip texels exact, neighbour intact =="
else
	echo "### GATE SKIPPED: mipmap probes absent (make probe-deploy)"
fi

# glCopyTex[Sub]Image: the copied texels must be the framebuffer's in both
# visual arms. The unscaled colour copy by format translation must beat
# softpipe's blitter (WILDCAT_COPY_TRANSLATE=0).
if [ -x /root/wildcat/probe/glwccopytex ]; then
	echo
	echo "### glwccopytex (X up, glCopyTexSubImage)"
	xlog0=/tmp/gate_glwccopytex_native_$TAG.log
	xlog1=/tmp/gate_glwccopytex_blitter_$TAG.log
	xlog2=/tmp/gate_glwccopytex_alpha_$TAG.log
	xlog3=/tmp/gate_glwccopytex_new_alpha_$TAG.log
	xlog4=/tmp/gate_glwccopytex_new_rgb_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
		/root/wildcat/probe/glwccopytex >"$xlog0" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
		WILDCAT_COPY_TRANSLATE=0 GLWCCOPYTEX_N=10 DISPLAY=:1 \
		/root/wildcat/probe/glwccopytex >"$xlog1" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
		GLWCCOPYTEX_ALPHA=1 DISPLAY=:1 \
		/root/wildcat/probe/glwccopytex >"$xlog2" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
		GLWCCOPYTEX_ALPHA=1 GLWCCOPYTEX_NEW=1 DISPLAY=:1 \
		/root/wildcat/probe/glwccopytex >"$xlog3" 2>&1 || true
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
		GLWCCOPYTEX_NEW=1 DISPLAY=:1 \
		/root/wildcat/probe/glwccopytex >"$xlog4" 2>&1 || true
	if ! grep -aq "^== PASS" "$xlog0" ||
	   ! grep -aq "^== PASS" "$xlog1" ||
	   ! grep -aq "^== PASS" "$xlog2" ||
	   ! grep -aq "^== PASS" "$xlog3" ||
	   ! grep -aq "^== PASS" "$xlog4" ||
	   ! grep -aq 'copies into a texture on the engine, 1 read back for the CPU (0 failed)' "$xlog2" ||
	   ! grep -aq '1 copies into a texture on the engine, 1 read back for the CPU (0 failed)' "$xlog3" ||
	   grep -aq 'copies into a texture on the engine' "$xlog4"; then
		echo "### GATE FAILED: glwccopytex -- see $xlog0, $xlog1, $xlog2, $xlog3 and $xlog4"
		grep -aE "^  \[FAIL\]" "$xlog0" "$xlog1" "$xlog2" "$xlog3" "$xlog4" | head -20
		exit 1
	fi
	xms0=$(grep -aoE 'glCopyTexSubImage: [0-9]+' "$xlog0" | head -1 | grep -oE '[0-9]+$')
	xms1=$(grep -aoE 'glCopyTexSubImage: [0-9]+' "$xlog1" | head -1 | grep -oE '[0-9]+$')
	if [ "${xms0:-999999}" -ge "${xms1:-0}" ]; then
		echo "### GATE FAILED: glwccopytex: the translated copy (${xms0:-?} ms) is not faster than the blitter (${xms1:-?} ms)"
		exit 1
	fi
	grep -aE 'glCopyTex(Sub)?Image:' "$xlog0" "$xlog1" "$xlog2" "$xlog3" "$xlog4"
	echo "== PASS: copied texels exact; ${xms0} ms per 256x256 copy against ${xms1} ms through the blitter =="
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwccopytex is absent (make probe-deploy)"
fi

# The vertex arrays and draw calls hardware T&L used to refuse or DROP: byte,
# short, int and double arrays, vec4 positions, multi-draws (immediate mode's
# glBegin groups too, and a fogged one, which lost its fog on the draw
# module), primitive restart and instancing.  Every arm must be pixel-right
# and on the engine, except vec4w2 (a w of 2), whose fan/current-colour layout
# is outside the native XYZW triangle-list envelope. No draw may be dropped.
if [ -x /root/wildcat/probe/glwcarrays ]; then
	echo
	echo "### glwcarrays (X up, vertex formats and multi-draws on the engine)"
	alog=/tmp/gate_glwcarrays_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
		/root/wildcat/probe/glwcarrays >"$alog" 2>&1 || true
	if ! grep -aq "^== PASS" "$alog"; then
		echo "### GATE FAILED: glwcarrays -- see $alog"
		grep -aE "^  \[FAIL\]" "$alog" | head -20
		exit 1
	fi
	if ! grep -aqE 'wildcat: hardware T.L: [1-9][0-9]* draws' "$alog" ||
	   ! grep -aq ' 0 dropped for an undecodable vertex format' "$alog" ||
	   ! grep -aqE 'fell back [0-9]+ x: non-unit position w outside the native XYZW envelope' "$alog" ||
	   [ "$(grep -ac 'fell back [0-9]* x:' "$alog")" != 1 ] ||
	   ! grep -aqE 'projective texture coordinates: [1-9][0-9]* vertices with q != 1 sent as' "$alog" ||
	   grep -aq 'diverted to softpipe:.*fog=[1-9]' "$alog"; then
		echo "### GATE FAILED: glwcarrays passed without the expected native statistics -- see $alog"
		grep -aE 'wildcat: hardware T.L|fell back|multi-draw|diverted to softpipe' "$alog" || true
		exit 1
	fi
	grep -aE 'multi-draw|divided per fragment|^== PASS' "$alog"
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwcarrays is absent (make probe-deploy)"
fi

# GL line stipple on independent GL_LINES by the Cougar (the draw module's
# stage only keeps strips and loops).  The pixels would be the same from the
# stage, so the census line that counts Cougar-stippled batches is required.
if [ -x /root/wildcat/probe/glwclstipple ]; then
	echo
	echo "### glwclstipple (X up, Cougar line stipple)"
	llog=/tmp/gate_glwclstipple_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
		/root/wildcat/probe/glwclstipple >"$llog" 2>&1 || true
	if ! grep -aq "^== PASS" "$llog" ||
	   ! grep -aqE 'wildcat: [1-9][0-9]* stippled line batches drawn with the Cougar' "$llog"; then
		echo "### GATE FAILED: glwclstipple -- see $llog"
		grep -aE "^  \[FAIL\]|stippled line batches" "$llog" | head -20
		exit 1
	fi
	grep -aE 'stippled line batches|^== PASS' "$llog"
else
	echo "### GATE SKIPPED: /root/wildcat/probe/glwclstipple is absent (make probe-deploy)"
fi

# Points and lines drawn right after a clipped engine draw.  They go through
# the draw module, which has already clipped them, so the engine's user-clip
# state must not follow them there (its routine takes triangles only, and a
# stale one refused the whole batch).  Pixels only: those two draws are
# draw-module draws by design, which the default glwcclip run forbids.
if [ -x /root/wildcat/probe/glwcclip ]; then
	echo
	echo "### glwcclip after (X up, points and lines after a clipped draw)"
	clog=/tmp/gate_glwcclip_after_$TAG.log
	/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
		GLWCCLIP_ARM=after /root/wildcat/probe/glwcclip >"$clog" 2>&1 || true
	if ! grep -aq "^== PASS" "$clog"; then
		echo "### GATE FAILED: glwcclip after -- see $clog"
		grep -aE "^  \[FAIL\]" "$clog" | head -20
		exit 1
	fi
	grep -aE 'unclipped GL_|^== PASS' "$clog"
fi

# Explicit offscreen colour targets share the modeset's device-global depth
# store.  Exercise both Z24 and packed Z24S8, and both the game's depth-only
# mixed path and a colour+depth-clear path that must stay wholly native.  Each
# arm performs 200 leave/rebind transitions and reads Z/S back through the
# owner-bound kernel ABI.  Do not set WILDCAT_OFFSCREEN_DEPTH here: this gate is
# specifically the witness that the promoted Mesa default is active.
for zs in depth stencil; do
	for path in mixed native; do
		echo
		echo "### glwcoffdepth $zs/$path (X up, 200 target transitions)"
		log=/tmp/gate_glwcoffdepth_${zs}_${path}_$TAG.log
		case "$zs/$path" in
		depth/mixed)
			/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
				GLWCOFFDEPTH_VERIFY_ZS=1 DISPLAY=:1 \
				/root/wildcat/probe/glwcoffdepth 200 ;;
		depth/native)
			/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
				GLWCOFFDEPTH_VERIFY_ZS=1 GLWCOFFDEPTH_CLEAR_COLOUR=1 \
				DISPLAY=:1 /root/wildcat/probe/glwcoffdepth 200 ;;
		stencil/mixed)
			/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
				GLWCOFFDEPTH_VERIFY_ZS=1 GLWCOFFDEPTH_STENCIL=1 \
				DISPLAY=:1 /root/wildcat/probe/glwcoffdepth 200 ;;
		stencil/native)
			/root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 \
				GLWCOFFDEPTH_VERIFY_ZS=1 GLWCOFFDEPTH_STENCIL=1 \
				GLWCOFFDEPTH_CLEAR_COLOUR=1 DISPLAY=:1 \
				/root/wildcat/probe/glwcoffdepth 200 ;;
		esac >"$log" 2>&1 || true
		if ! grep -aq '^== PASS' "$log"; then
			echo "### GATE FAILED: glwcoffdepth $zs/$path -- see $log"
			grep -aE '^  \[FAIL\]|^== FAIL|bad (depth|stencil)' "$log" | head -20
			exit 1
		fi
		if [ "$path" = native ] &&
		   { ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted' "$log" ||
		     ! grep -aq 'DROPPED prim=0 framebuffer=0 depth=0 fragment=0 scissor=0' "$log"; }; then
			echo "### GATE FAILED: glwcoffdepth $zs/$path passed without clean native statistics -- see $log"
			grep -aE 'wildcat: .*batches submitted|wildcat: diverted to softpipe:|DROPPED' "$log" || true
			exit 1
		fi
		grep -aE '^  (200/200|bad (depth|stencil))|^== PASS' "$log"
	done
done

# Twelve independent window clients must all stay native. A separate
# accumulation owner still exercises refusal, release, retry and teardown.
for mode in table accum; do
	echo
	echo "### glwchidden $mode (X up, resource failure and lifecycle)"
	log=/tmp/gate_glwchidden_${mode}_$TAG.log
	if ! /root/wildcat/probe/run_glwchidden.sh "$TAG-$mode" "$mode" \
	     >"$log" 2>&1; then
		echo "### GATE FAILED: glwchidden $mode -- see $log"
		tail -25 "$log"
		exit 1
	fi
	tail -4 "$log"
done

# Resolve-buffer association must survive every supported MSAA swap, and a
# software-diverted frame must replace the preceding native image. Read actual
# X pixels on every frame, including the return to native drawing.
DISPLAY=:1 xrandr --output DVI-I-1 --mode 640x480
for samples in 0 8 16; do
	echo
	echo "### glwcpresent $samples (X up, swap pixels and native ownership)"
	log=/tmp/gate_glwcpresent_${samples}_$TAG.log
	if ! /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
	     /root/wildcat/probe/glwcpresent "$samples" >"$log" 2>&1; then
		echo "### GATE FAILED: glwcpresent $samples -- see $log"
		tail -20 "$log"
		exit 1
	fi
	if [ "$(awk '$1 == "engine_wedged" {print $2}' \
		/sys/kernel/debug/dri/0/wildcat_state)" != 0 ] ||
	   ! grep -aq '^== PASS' "$log" ||
	   ! grep -aqE 'wildcat: [1-9][0-9]* batches submitted; DROPPED prim=0 framebuffer=0 depth=0 fragment=0 scissor=0' "$log" ||
	   ! grep -aqE 'hardware T.L: [1-9][0-9]* draws .*geometry engine, 0 fell back to the draw module, 0 dropped' "$log" ||
	   grep -aqE 'NOT DRAWN|SUBMIT/.*failed|sw-owned-color=[1-9]' "$log"; then
		echo "### GATE FAILED: glwcpresent $samples needs clean native draws and teardown -- see $log"
		exit 1
	fi
	if [ "$samples" = 0 ]; then
		if ! grep -aq 'pushed back after a divert: colour 2 (0 failed)' "$log" ||
		   ! grep -aq 'hardware T&L: 4 draws ' "$log"; then
			echo "### GATE FAILED: glwcpresent 0 needs four native and two software frames -- see $log"
			exit 1
		fi
	elif grep -aqE 'diverted to softpipe:.*=[1-9]' "$log"; then
		echo "### GATE FAILED: glwcpresent $samples diverted from native MSAA -- see $log"
		exit 1
	fi
	grep -aE '^frame |^== PASS' "$log"
done
DISPLAY=:1 xrandr --output DVI-I-1 --mode 1024x768

for mode in double late single windowed windowed-late; do
	echo
	echo "### glwcocclude $mode (X up, visible IMAGE and X captures)"
	log=/tmp/gate_glwcocclude_${mode}_$TAG.log
	if ! /root/wildcat/probe/run_glwcocclude.sh "$TAG-$mode" "$mode" >"$log" 2>&1; then
		echo "### GATE FAILED: glwcocclude $mode -- see $log"
		tail -20 "$log"
		exit 1
	fi
	tail -4 "$log"
done

echo
echo "### glwcxyzw (X up, homogeneous positions and pixel controls)"
# ABI 1.115: projective positions through native T&L, and both controls.
xyzwlog=/tmp/gate_glwcxyzw_$TAG.log
if ! /root/wildcat/probe/run_glwcxyzw.sh "$TAG" >"$xyzwlog" 2>&1; then
	echo "### GATE FAILED: glwcxyzw -- see $xyzwlog"
	tail -20 "$xyzwlog"
	exit 1
fi
echo "### glwcxyzw passed (native, software vertices, full software)"

# The exclusive fullscreen window's two buffers: an FBO excursion at both
# swap parities keeps the back in its IMAGE (ABI 1.111), GL_FRONT is the
# displayed IMAGE (ABI 1.112), and a BAR0 grab of the displayed IMAGE shows
# the front alone.  No window manager may run here: a reparented window is
# never granted exclusive presentation.
echo
echo "### glwcexclusive (X up, exclusive front/back and FBO excursions)"
log=/tmp/gate_glwcexclusive_$TAG.log
if ! /root/wildcat/probe/run_glwcexclusive.sh "$TAG" >"$log" 2>&1; then
	echo "### GATE FAILED: glwcexclusive -- see $log"
	tail -25 "$log"
	exit 1
fi
tail -4 "$log"

if [ "${SCENE:-1}" = "1" ]; then
	echo
	echo "### glwcscene (X up, through GL)"
	/root/wildcat/bench/benchlock.sh /tmp/gate_glscene_$TAG.log \
		/root/wildcat/bench/mesa-run.sh \
		env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcscene -n $SCENE_ARGS \
		>/dev/null 2>&1 || true
	if ! grep -aE "^  MEDIAN|^  rep " /tmp/gate_glscene_$TAG.log; then
		echo "### glwcscene produced no result line -- see /tmp/gate_glscene_$TAG.log"
		exit 1
	fi
fi

# matrix_square_rotating: a full-screen double-buffered GLX client, 16000
# textured glyph quads a frame, 10 s of its own.  Measured rather than gated --
# it reports a frame rate, not pass/fail.
#
# TWO HYGIENE RULES APPLY, and both have bitten before:
#   - it must run inside the Mesa devenv or libGL resolves to the system Mesa and
#     the whole thing measures softpipe (findings: GL_RENDERER: softpipe at
#     247 ms/frame).  So the renderer line is asserted, not just printed.
#   - vblank_mode=0, because the DDX invents a 60 Hz MSC and caps any client that
#     does not turn it off itself; the benchmark asks for GLX_EXT_swap_control but
#     must not be trusted to have got it
#     (docs/12-buffers-and-presentation.md section 12.4).
if [ "${MATRIX:-1}" = "1" ]; then
	echo
	echo "### matrix_square_rotating (X up, full-screen GLX, double-buffered)"
	log=/tmp/gate_matrix_$TAG.log
	/root/wildcat/bench/benchlock.sh "$log" \
		/root/wildcat/bench/mesa-run.sh \
		env WILDCAT_NATIVE=1 DISPLAY=:1 vblank_mode=0 \
		/root/wildcat/matrix_square_rotating \
		>/dev/null 2>&1 || true
	if ! grep -aq "GL_RENDERER.*Wildcat" "$log"; then
		echo "### NOT MEASURED: renderer was not the Wildcat driver --"
		echo "### $(grep -a 'GL_RENDERER' "$log" | head -1)"
		echo "### see $log"
	else
		grep -aE "^Average FPS|^Total Frames|^Resolution|^Geometry" "$log" |
			sed 's/^/  /'
	fi
fi

# planet_asteroid_belt_bench: the broad fixed-function arm -- lighting, display
# lists, per-object modelview matrices, texturing, blending and a GL_POINTS star
# field.  It is the only thing in the gate that exercises fixed-function
# LIGHTING, and that is exactly what it is here to watch: lit geometry declines
# hardware T&L with "the colour output is not affine" (a lighting computation is
# not affine in a vertex attribute), so ~9900 of its ~11300 draws a run are on
# the software vertex interpreter.  If hardware lighting is ever implemented,
# this is the number that must move.
#
# Run with --no-fog DELIBERATELY.  With fog on, every draw diverts to softpipe
# (fog=4207) and the run measures softpipe at 0.52 fps rather than this driver;
# matrix_square_rotating is already the fog instrument, so this arm is pointed at
# the hardware path instead. Same two hygiene rules as above.
if [ "${PLANET:-1}" = "1" ]; then
	echo
	echo "### planet_asteroid_belt_bench (X up, --no-fog, lit + display lists)"
	log=/tmp/gate_planet_$TAG.log
	/root/wildcat/bench/benchlock.sh "$log" \
		/root/wildcat/bench/mesa-run.sh \
		env WILDCAT_NATIVE=1 DISPLAY=:1 vblank_mode=0 \
		/root/wildcat/planet_asteroid_belt_bench --no-fog \
		>/dev/null 2>&1 || true
	if ! grep -aq "GL_RENDERER.*Wildcat" "$log"; then
		echo "### NOT MEASURED: renderer was not the Wildcat driver --"
		echo "### $(grep -a 'GL_RENDERER' "$log" | head -1)"
		echo "### see $log"
	else
		grep -aE "^Average FPS|^Total frames|^Resolution" "$log" |
			sed 's/^/  /'
	fi
fi

echo
echo "### Quake III"
wm_up
/root/wildcat/bench/q3vogons.sh "$TAG" "$@"

# yquake2 second, and NOT exec'd, so its result is reached.  It modesets the
# CRTC to whatever its config says and a killed run leaves it there, so restore
# the X mode afterwards or the next measurement silently runs at the wrong size.
if [ "${Q2:-1}" = "1" ]; then
	echo
	echo "### yquake2"
	Q2W=1024 Q2H=768 /root/wildcat/bench/benchlock.sh \
		/tmp/gate_q2_$TAG.log \
		/root/wildcat/bench/q2baseline.sh "$TAG" "$@"
	grep -aE "^[1-9][0-9]* frames,.*seconds:.*fps|REFUSED AT LEAST ONE DRAW|no DRAW was refused" \
		/tmp/gate_q2_$TAG.log
	DISPLAY=:1 xrandr --output DVI-I-1 --mode 1024x768 >/dev/null 2>&1 || true
fi
wm_down

