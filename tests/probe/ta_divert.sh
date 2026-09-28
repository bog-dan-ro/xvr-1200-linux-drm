#!/bin/sh
# ta_divert.sh -- does Quake III: Team Arena divert texture programs to the CPU?
#
# Runs Team Arena under X (:1) for SECS seconds -- in its main menu, or on MAP
# with +devmap -- then stops it with SIGTERM so the driver prints its divert
# report at exit.  ioquake3 collapses additive shader stages into a two-unit
# GL_MODULATE x GL_ADD pass whenever multitexture and GL_ADD are available,
# and a driver that cannot express that program diverts it; the ownership
# latch then keeps every later draw on the CPU.  So the report's
# `texture-program=` and `sw-owned-*` counters are the answer, and the frame
# count says whether the client stayed fast.
#
#   usage: ta_divert.sh <tag> [dev|installed] [menu|<map>] [secs]
#
#   dev        the Mesa build tree (bench/mesa-run.sh)
#   installed  the packaged Mesa
#
# WCENV adds client environment, e.g. WCENV=WILDCAT_DUMP_FS=1 to have the
# driver print each program it diverts.
#
# Needs X up on :1 and nothing else drawing.  Team Arena's own demos are the
# dm_48 protocol, which ioquake3 cannot play, so there is no timedemo.
set -eu

TAG=${1:?tag}
ARM=${2:-dev}
MAP=${3:-menu}
SECS=${4:-60}
OUT=/root/wildcat/ta-$TAG-$ARM-$MAP
Q3BIN=${Q3BIN:-/usr/lib/ioquake3/ioquake3}
WCENV=${WCENV:-}
PID=

fail() {
	echo "FAIL: $*"
	exit 1
}

cleanup() {
	[ -z "$PID" ] || kill -KILL "$PID" 2>/dev/null || true
}
trap cleanup EXIT

case $ARM in
dev) RUN=/root/wildcat/bench/mesa-run.sh ;;
installed) RUN= ;;
*) fail "unknown arm $ARM" ;;
esac
if pgrep -x ioquake3 >/dev/null; then
	fail "an ioquake3 client is already running"
fi
if dmesg | grep -q 'engine wedged'; then
	fail "the engine is wedged -- power cycle first"
fi
DISPLAY=:1 timeout 5 xset q >/dev/null 2>&1 || fail "X is not up on :1"
[ -x "$Q3BIN" ] || fail "$Q3BIN is missing"

GAME="+set fs_game missionpack"
[ "$MAP" = menu ] || GAME="$GAME +devmap $MAP"
rm -rf "$OUT"
mkdir -p "$OUT/home"
# shellcheck disable=SC2086
setsid $RUN env DISPLAY=:1 WILDCAT_NATIVE=1 vblank_mode=0 SDL_VIDEODRIVER=x11 \
	$WCENV stdbuf -oL -eL "$Q3BIN" +set fs_basepath /usr/share/games/quake3 \
	+set fs_homepath "$OUT/home" +set cl_renderer opengl1 +set s_initsound 0 \
	+set r_fullscreen 1 +set r_mode -1 +set r_customwidth 800 \
	+set r_customheight 600 +set r_ext_multitexture 1 \
	+set r_ext_texture_env_add 1 $GAME >"$OUT/q3.log" 2>&1 </dev/null &
PID=$!
sleep "$SECS"
kill -0 "$PID" 2>/dev/null || fail "Team Arena exited early (see $OUT/q3.log)"
# SIGTERM lets ioquake3 leave through atexit, where the driver's report prints.
kill -TERM "$PID" 2>/dev/null || true
n=0
while kill -0 "$PID" 2>/dev/null && [ $n -lt 80 ]; do
	n=$((n + 1))
	sleep 0.25
done
kill -KILL "$PID" 2>/dev/null || true
wait "$PID" 2>/dev/null || true
PID=

frames=$(sed -n 's/.*wildcat: \([0-9]*\) frames,.*/\1/p' "$OUT/q3.log" | tail -1)
divert=$(grep -a 'texture-program=' "$OUT/q3.log" | tail -1 || true)
echo "### Team Arena, $ARM Mesa, $MAP, ${SECS}s: ${frames:-?} frames"
if [ -n "$divert" ]; then
	echo "DIVERTED: $divert"
else
	echo "no divert line: every draw stayed native"
fi
