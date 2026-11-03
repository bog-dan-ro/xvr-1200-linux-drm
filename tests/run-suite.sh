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

# QUIET THE SERIAL CONSOLE BEFORE TOUCHING THE HARDWARE.
#
# This blade boots with `ignore_loglevel` and `console=ttyS0,9600`.  Together
# those write every printk, at any level, one character at a time at 9600 baud --
# about a millisecond per character, so one 80-column line stalls the kernel for
# ~80 ms.  That is not a tax on a test, it is a different machine.
#
# It cost real time once: wcswapmisr failed because the display-select FILL
# missed its ~650 us blanking window, and it failed only inside the suite (where
# earlier tests emit messages) and not standalone -- which looks exactly like a
# code regression in the swap path.  With the console quiet the same build is
# 20/20.
#
# The knob does not survive a reboot.  The durable fix is removing
# `ignore_loglevel` from the boot command line.
quiet_console() {
	knob=/sys/module/printk/parameters/ignore_loglevel

	[ -w "$knob" ] && [ "$(cat "$knob")" = "Y" ] || return 0
	echo N > "$knob" 2>/dev/null || return 0
	echo "NOTE: ignore_loglevel was ON; turned it OFF for this run."
	echo "NOTE: it is on the boot cmdline, so it returns on reboot --"
	echo "NOTE: remove ignore_loglevel from the kernel command line."
}
quiet_console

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
	# A kernel fault can require a hard reset of this development target.
	# Start every hardware test with no unrelated filesystem writes pending.
	sync
	if [ -n "${WILDCAT_TEST_LOGDIR:-}" ]; then
		# A serial-only kernel panic loses command-substitution output. Keep
		# per-test stdout on persistent storage for recovery acceptance.
		mkdir -p "$WILDCAT_TEST_LOGDIR" || exit 1
		log=$WILDCAT_TEST_LOGDIR/$name.log
		(cd "$DIR" && timeout "$tmo" stdbuf -oL -eL "$@") >"$log" 2>&1
		rc=$?
		out=$(cat "$log")
	else
		out=$(cd "$DIR" && timeout "$tmo" "$@" 2>&1); rc=$?
	fi
	if [ "$name" = wcswapmisr ] && [ "${WCSWAPMISR_TRACE:-0}" = 1 ]; then
		printf '%s\n' "$out"
	fi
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
	# W1/W2: render-safe GEM and serialized colour targets must not expose KMS,
	# dumb BOs, display selection or native DRAW submission.
	reg wcrendernode 30 ./wcrendernode
	reg wcrendertarget 30 ./wcrendertarget
	reg wcrendersubmit 30 ./wcrendersubmit
	# A render-node target may queue its next frame behind the presenting
	# file's sole, already-flushed held swap. Exercise 100 target switches,
	# both hidden images and asymmetric pixels, then every lifetime/refusal
	# guard. PRESENT_COPY itself remains opt-in, so enable only for this test.
	present_copy_param=/sys/module/wildcat_kms/parameters/present_copy
	if [ -w "$present_copy_param" ]; then
		present_copy_saved=$(cat "$present_copy_param")
		echo 1 > "$present_copy_param"
		reg wcpresentcopy 120 env WC_PRESENT_PATTERN=1 WC_SCANOUT_LEASE=1 \
			WC_PRESENT_FRAMES=100 ./wcpresentcopy
		echo "$present_copy_saved" > "$present_copy_param"
	else
		emit wcpresentcopy SKIP "no writable present_copy parameter"
	fi
	# ABI 1.60/1.64: a render-node target copied by the engine into another
	# file's texture, only behind the producer's FRAME token.
	reg wctexcopy    60 ./wctexcopy
	reg wcx11policy  60 ./wcx11policy
	# ABI 1.66 snapshots: sampling another file's texture by grant, the
	# producer's COPY into its buffer's snapshot (a copy, not a view), and a
	# lifetime that follows the buffer -- an exited producer's last frame
	# stays sampleable, and the texture is freed, pool exact, with the buffer.
	reg wc3dtexdraw_cross 120 ./probe/wc3dtexdraw "$NODE" cross
	# VRT IRQ delivery, DRM MSC accounting, event-driven legacy page flips,
	# and restoration of the framebuffer that was active before the test.
	reg wcvblank     30  ./wcvblank
	# Hardware gamma, atomic/legacy entry points, malformed LUTs and all
	# four DPMS states. Uses guarded debugfs MISR, no user BAR mapping.
	reg wcdisplay    60  ./wcdisplay
	reg wc2dtest     120 ./wc2dtest
	# B4: typed 0x31701080 host-image upload, including a payload larger
	# than the vendor command threshold, padded pitch and fail-closed inputs.
	reg wc2dupload   120 ./wc2dupload
	reg wc3dtest     120 ./wc3dtest
	# The exact pre-lit fog selector pair.  The positive arms distinguish
	# untextured output 0xbd from one-2D-texture output 0xbf by pixel colour;
	# the negative arm mutates 0xbf back to 0xbd and requires -EINVAL.
	reg wc3dfog      120 ./wc3dfog "$NODE" all
	# ABI 1.33: the polygon stipple, at the layer the two GL tests cannot
	# isolate.  glwcstipple and piglit's wc-polygon-stipple both check GL's
	# rule, which is the hardware's rule composed with st/mesa's row
	# inversion and the framebuffer's placement in the target -- three
	# transforms, one verdict.  This pins the bottom one on its own, reading
	# BAR0 directly, and it is the only cover for the kernel's
	# CMD_STATE_POLYSTIPPLE validator arm.
	reg wc3dstipple  120 ./wc3dstipple
	# ABI 1.34: the two halves of the fragment frame, each at
	# the layer no GL test can isolate.  gl-1.0-logicop checks GL's rule,
	# which is the hardware ROP composed with Gallium's pipe_logicop
	# ordering (NOT the X11 GX order) and st/mesa's colour handling; the
	# stencil tests add softpipe's shadow zs surface on top of that.  These
	# two pin the bottom layer, and they are the only cover for the CLEAR
	# ioctl's stencil arm, the STENCIL readback, and the validator's
	# refusals -- including that a client cannot set the unproved dither
	# bit 28.
	reg wc3dlogicop  120 ./wc3dlogicop
	reg wc3dstencil  180 ./wc3dstencil
	# ABI 1.76: up to 32 lights, which no GL client can ask for while Mesa's
	# MAX_LIGHTS is 8 -- every slot of a 32-light table read, the sums up
	# to 32, and register 27's count of 33 refused.
	reg wc3dlights   180 ./wc3dlights "$NODE" all
	# A fragment clear used to leave shared raster state selected for 3D,
	# turning the otherwise-green 2D result from 33/0 into 11/22.
	reg wc2d_after_3d 120 ./wc2dtest
	for d in 16x16 32x128 64x64 128x32 256x256; do
		reg "wc3dtex_$d" 90 ./wc3dtex "$NODE" "$d" full
	done
	reg wc3dtex_rb   90 ./wc3dtex "$NODE" 64x64 rb
	# ABI 1.15: several textures resident at once must not overwrite each
	# other, the pool must refuse an overflow, and freeing must coalesce.
	reg wc3dtex_multi 120 ./wc3dtex "$NODE" 32x32 multi
	# ABI 1.28: a map larger than the DMA bounce is uploaded as several
	# PassThrough segments.  This cannot check the big map's CONTENT -- a map
	# that needs chunking is past the readback ceiling by definition -- so it
	# checks the things that are checkable and that nothing else covers: that
	# the upload is accepted at all, that the allocations on both sides of it
	# are byte-intact afterwards (an off-by-one in the chunk offset or count
	# corrupts a neighbour, silently), and that the readback of the same map is
	# still refused.  Content is piglit's streaming-texture-leak.
	reg wc3dtex_chunk 180 ./wc3dtex "$NODE" 32x32 chunk
	# ABI 1.92: every native texel format round-trips at sizes whose rows
	# are not whole words, at the vendor's 16x32 / 32x32 tile footprint.
	reg wc3dtex_formats 120 ./wc3dtex "$NODE" 4x4 formats
	# ABI 1.67: a load of a band of rows changes exactly those rows -- the
	# load command's height word is rows << 16 | y.  A driver uploads what a
	# client damaged through this instead of the whole padded map.
	reg wc3dtexsub   60 ./wc3dtexsub /dev/dri/renderD128 all
	# The whole pool has to be USABLE, not just accounted for: fill it, and
	# read every texture back high-address-first so an ignored address bit
	# shows up as a mismatch instead of a plausible read.  On the XVR-1200's
	# 128 MiB mirrored pool, 256x256 fills it in 512 allocations and 32x32 in
	# 32768 -- the second is also the proof that the
	# allocation count is bounded by the pool and nothing else.
	reg wc3dtex_fill_256 180 ./wc3dtex "$NODE" 256x256 fill
	reg wc3dtex_fill_32k 180 ./wc3dtex "$NODE" 32x32 fill
	# Submission must stay reachable from a non-master client (direct GL
	# under X) and stay refused on a render node.
	reg wcauth       60 ./wcauth
	# glReadPixels needs the rendered pixels moved back out of the target.
	reg wcreadback   60 ./wcreadback
	# The double-buffer display switch must be atomic with respect to scanout.
	# It is a control-plane FILL, so issued mid-frame it switches part way down
	# and the top keeps sourcing the plane that is now the draw target -- which
	# is ioquake3's flickering menu text.  Only a frame signature (MISR) can see
	# this; no memory grab can.  Needs debugfs.
	reg wcswapmisr   60 ./wcswapmisr 15 100
	# The rasteriser must actually COVER the viewport.  Three viewport-filling
	# quads, each a different colour: afterwards every sampled pixel -- and
	# all four exact corners -- must be the last quad's colour, checked
	# straight out of the BAR0 aperture.  This is the correctness half of the
	# fill-rate measurement (docs/15-testing-and-instruments.md section 15.11); a
	# MPixel/s figure means nothing if the pixels were never written, and a
	# viewport or scissor one pixel short shows up at the corners.
	reg wc3dscene_fill 60 ./wc3dscene -F 3 -C
	# ABI 1.23 cross-draw batching: ONE submission carrying three complete
	# state blocks, ~75 typed entries (the pre-1.23 ceiling was 64).  Both
	# halves matter.  The kernel's vertex-mode validator checks every
	# STATE_VMODES packet against the texture binding the SUBMISSION has
	# established so far, so an appended state block that re-sends the
	# fresh-context untextured mode is -EINVAL -- and the error is reported
	# once for the whole batch, so every draw in it disappears with no
	# per-draw complaint.  The gate asserts the correct stream draws all
	# three bands AND that the wrong one is still refused.
	reg wc3dbatch    90 ./wc3dbatch
}

# Texture SAMPLING -- a probe, not a gate: the bind state is emitted and the
# DRAW completes, but no correct textured pixel has been produced yet, and the
# disable path breaks an otherwise-proven untextured triangle.  See
# docs/11-textures.md section 11.6
# Both sub-gates can be run alone ("sample" / "restore") to keep the two
# independent.
group_texdraw() {
	have_module || { emit texdraw SKIP "no $NODE"; return; }
	probe wc3dtexdraw_sample  120 ./probe/wc3dtexdraw "$NODE" sample
	probe wc3dtexdraw_restore 120 ./probe/wc3dtexdraw "$NODE" restore
}

# Multitexture.  A probe, not a gate: everything but the vertex stream is proven
# RE (docs/11-textures.md section 11.11), and the streams
# are what these settle.  q1 and split are the ABI 1.24 packed vertex and assert
# what it really does -- ONE projective (s,t,r,q), unit 1 getting no per-vertex
# coordinate.  swap is the control that proves each unit samples its own texture
# rather than assuming it.  attr is the ABI 1.25 per-attribute stream, the one
# that has to separate the two units.
group_multitex() {
	have_module || { emit multitex SKIP "no $NODE"; return; }
	probe wc3dmultitex_q1    120 ./probe/wc3dmultitex "$NODE" q1
	probe wc3dmultitex_split 120 ./probe/wc3dmultitex "$NODE" split
	probe wc3dmultitex_swap  120 ./probe/wc3dmultitex "$NODE" swap
	probe wc3dmultitex_attr  120 ./probe/wc3dmultitex "$NODE" attr
	# The same per-attribute draw with a CMD_STATE_FRAGMENT block appended --
	# the one thing a real GL client's stream adds that these gates never had.
	# It is here because it FAILED when it was first run: the fragment block's
	# routing word re-broadcast and unit 1 went silent while unit 0 kept
	# sampling, which is invisible in any gate that omits the block.
	probe wc3dmultitex_attrfrag 120 ./probe/wc3dmultitex "$NODE" attrfrag
	# The performance question multitexture exists to answer, and the sweep
	# that answers it honestly: fixed coverage, varying tessellation.  The
	# `bench` quad sweep alone reads as a 1.3x per-pixel penalty that is
	# really a two-enormous-triangles pipeline stall.
	probe wc3dmultitex_tess  300 ./probe/wc3dmultitex "$NODE" tess
	# ABI 1.27: two units WITH backface culling, which is what makes
	# multitexture worth enabling.  It answers three things no static analysis
	# could: routine 0x22 alone does not cull, the 0xc6 per-face cull function
	# alone does not either, and together they cull the same winding the
	# one-unit reference path does.  Two windings of the same quad in two screen
	# halves, so the gate reports which survived instead of assuming which face
	# is front.
	probe wc3dmultitex_cull  180 ./probe/wc3dmultitex "$NODE" cull
	# The projective divide happens per FRAGMENT: q varying 1 -> 3 across a
	# quad puts the half-texture boundary a quarter of the way across, not
	# in the middle.  Two units bound (qvary) and ABI 1.79's one unit
	# (qvary1, the layout Mesa sends for glTexCoord4).
	probe wc3dmultitex_qvary  120 ./probe/wc3dmultitex "$NODE" qvary
	probe wc3dmultitex_qvary1 120 ./probe/wc3dmultitex "$NODE" qvary1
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

# wc3ddepth remains a separate, slower gate.  The former test-order restriction
# is gone: the driver now restores the vendor 2D machine state after fragment
# work, and the follow-up 2D validator makes that transition part of this gate.
group_depth() {
	have_module || { emit depth SKIP "no $NODE"; return; }
	reg wc3ddepth 240 ./wc3ddepth
	reg wc2d_after_depth 120 ./wc2dtest
}

# A GL probe reaches the hardware only inside the Mesa build's devenv and with
# WILDCAT_NATIVE set.  Run bare, it silently falls back to the softpipe bootstrap
# and every "which IMAGE changed" answer is 0/8 -- which is exactly how
# eglgbmswap looked like a 6-failure driver bug for two sessions when in fact it
# was never on the native path.  NATIVE=2 for the glnative* probes (their FBO is
# not scanout-sized), NATIVE=1 for the real EGL window surfaces.
MESA_DIR=${MESA_DIR:-/root/mesa}
MESA_BUILD=${MESA_BUILD:-b-wildcat}
MESA_RUN=${MESA_RUN:-/root/wildcat/bench/mesa-run.sh}

# mesa_run <tier> <name> <timeout> <native> <relative-binary> [VAR=val ...]
# Extra env assignments go through `env`, NOT as a shell prefix: a prefix
# assignment before a FUNCTION call is not reliably exported, so the variant
# would silently run in the default mode and pass for the wrong reason.
mesa_run() {
	tier=$1; name=$2; tmo=$3; native=$4; bin=$5; shift 5
	[ -x "$DIR/${bin#./}" ] || { emit "$name" SKIP "not built"; return; }
	[ -x "$MESA_RUN" ] || {
		emit "$name" SKIP "no $MESA_RUN"; return; }
	"$tier" "$name" "$tmo" "$MESA_RUN" \
		env "WILDCAT_NATIVE=$native" "$@" "$DIR/${bin#./}"
}
mesa_probe() { mesa_run probe "$@"; }

group_mesa() {
	have_module || { emit mesa SKIP "no $NODE"; return; }
	[ -n "${WILDCAT_MESA:-}" ] || {
		emit mesa SKIP "set WILDCAT_MESA=1 to opt in (needs the native Gallium driver)"
		return; }
	mesa_probe glnativetriangle   120 2 ./probe/glnativetriangle
	mesa_probe glnativetexdraw    120 2 ./probe/glnativetexdraw
	mesa_probe glnativepolyoffset 120 2 ./probe/glnativepolyoffset
	mesa_probe glnativedrawpixels 120 2 ./probe/glnativedrawpixels
	mesa_probe glnativereadpixels 120 2 ./probe/glnativereadpixels
	mesa_probe glnativescissor    120 2 ./probe/glnativescissor
	# MULTITEXTURE through real GL, promoted straight to a gate: it passed on
	# hardware the day the Mesa two-unit path landed (ABI 1.26).  Two units,
	# two coordinate sets on different axes, the image swap that proves each
	# unit samples its own, the teardown to one unit and back, and both
	# GL_MODULATE arms -- none of which any direct-DRM probe can reach,
	# because the environment only exists as compiled fragment-program tokens.
	mesa_run reg glnativemultitex 180 2 ./probe/glnativemultitex
	# TEXTURE COORDINATE BOUNDARIES, gated from the day it passed.
	# It measures where the sampler stops returning texels and starts
	# returning the border colour, in texel units, on both axes -- and it
	# derives the pixel->coordinate map from the hardware's own CLAMP_TO_EDGE
	# transitions, so it assumes nothing about the viewport.  That is what
	# makes it a gate rather than a diagnostic: a half- or one-texel drift in
	# any wrap mode fails it with a number, and it was what proved the
	# border-colour boundary correct when texwrap said otherwise.
	mesa_run reg glnativetexborder 120 2 ./probe/glnativetexborder
	mesa_probe eglgbmtriangle     120 1 ./probe/eglgbmtriangle
	# Promoted from probe to gate: passes on hardware once run on
	# the native path.  It is the only test of a real EGL window surface's
	# double buffering -- exactly one plane per frame, and alternating.
	mesa_run reg eglgbmswap       120 1 ./eglgbmswap
	# Untextured blending, the one blend shape nothing else covered: the AVP
	# work proved only the TEXTURED path.  Both colour sources have to work --
	# a colour array, and glColor4f with no array, which Mesa folds into a
	# fragment constant.  The second rendered opaque white (Quake II's damage
	# flash) until.
	mesa_run reg glnativeblend        120 2 ./glnativeblend
	mesa_run reg glnativeblend_current 120 2 ./glnativeblend \
		GLNATIVE_BLEND_CURRENT=1
	# ABI 1.36: the production WILDCAT_NATIVE=1 offscreen path.  The first FBO
	# is rendered natively, staged by ordered engine readback on the bind, then
	# uploaded and sampled into a second native FBO.  TRACE is part of the gate:
	# its log distinguishes submitted draws from a pixel-correct softpipe pass.
	mesa_run reg glnativefbo          180 1 ./glnativefbo WILDCAT_TRACE=1
}

case "${1:-regression}" in
regression) group_drm; group_fb ;;
probe)      group_depth; group_xorg; group_mesa ;;
drm)        group_drm ;;
fb)         group_fb ;;
depth)      group_depth ;;
texdraw)    group_texdraw ;;
multitex)   group_multitex ;;
xorg)       group_xorg ;;
mesa)       group_mesa ;;
all)        group_drm; group_fb; group_depth; group_xorg; group_mesa ;;
*) echo "usage: $0 [regression|probe|drm|fb|depth|texdraw|multitex|xorg|mesa|all]" >&2; exit 2 ;;
esac

echo
echo "== $PASS passed, $FAIL failed, $XFAIL_N xfail, $PROBE_FAIL probe-fail, $SKIP skipped =="
[ $FAIL -eq 0 ] || echo "   REGRESSIONS:$FAILED_NAMES"
[ $PROBE_FAIL -eq 0 ] || echo "   (probe failures are expected and do not gate)"
sync
[ $FAIL -eq 0 ]
