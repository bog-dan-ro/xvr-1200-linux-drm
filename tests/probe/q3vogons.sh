#!/bin/sh
# q3vogons.sh -- ONE canonical Quake III measurement, so every A/B in this
# workstream is taken under identical conditions.
#
#   usage: q3vogons.sh <tag> [WCENV assignments...]
#
# It fixes the conditions docs/15-testing-and-instruments.md section 15.11 established
# and that must not drift between runs:
#
#   * `demo four` (demo001 is protocol 43 and ioquake3 accepts only {67,66})
#   * 1024x768, the X screen size -- if they differ, double buffering is
#     silently skipped (wildcat_vbuf_fb_is_scanout compares sizes)
#   * the vogons.org chart's quality cvars: 32-bit colour and textures,
#     lightmap lighting, full detail, no fps cap
#   * vm_cgame/vm_game/vm_ui 0 -- ioquake3 has no sparc64 QVM JIT, so the
#     default interprets bytecode and costs 9.5% of the frame
#   * Q3QUIT=1 -- the client exits via `nextdemo quit`, which is the only way
#     the Mesa atexit counter dump ever prints
#
# It runs under benchlock.sh (exclusive lock, idle check, hidden console
# cursor, kernel-log brackets) and leaves the whole log in /tmp/q3v_<tag>.log.
set -e
TAG=${1:-run}
shift 2>/dev/null || true

BENCH=${BENCH:-/root/wildcat/bench}
LOG=/tmp/q3v_$TAG.log

# r_textureMode is PINNED here: ioquake3 archives it, so a hand
# A/B that set GL_LINEAR_MIPMAP_NEAREST once left every later run bilinear --
# a silent +15% (the fill is texel-fetch bound).  Trilinear is the chart's
# default; a bilinear arm must say so on its command line.
HQ="+set r_colorbits 32 +set r_texturebits 32 +set r_depthbits 24 \
+set r_picmip 0 +set r_vertexLight 0 +set r_lodbias 0 +set r_subdivisions 4 \
+set r_detailtextures 1 +set r_fastsky 0 +set com_maxfps 0 +set r_textureMode GL_LINEAR_MIPMAP_LINEAR \
+set vm_cgame 0 +set vm_game 0 +set vm_ui 0"

cd "$BENCH"
Q3DEMO=four Q3W=1024 Q3H=768 Q3QUIT=1 Q3CVARS="$HQ" \
	./benchlock.sh "$LOG" ./q3baseline.sh "$TAG" "$@"
rc=$?
echo "### ---- $TAG ----"
if ! grep -a "frames.*seconds" "$LOG"; then
	echo "NO RESULT"
	exit 1
fi
if ! grep -aq 'cgame.so) found vmMain' "$LOG"; then
	echo "INVALID: vm_cgame=0 did not load the native cgame.so; this is the"
	echo "         slower bytecode-interpreter harness, not the canonical run"
	exit 1
fi
grep -a "wildcat: .*frames\|wildcat: of .*wall\|between flushes\|hardware T&L\|batches submitted\|texture residency" "$LOG" || true
echo "### full log: $LOG"
exit $rc
