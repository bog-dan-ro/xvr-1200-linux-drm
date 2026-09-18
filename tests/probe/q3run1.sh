#!/bin/sh
# Run exactly one packaged Debian ioquake3 client on the Wildcat GL stack.
set -eu

[ "$(pgrep -x ioquake3 2>/dev/null | wc -l)" = 0 ] || {
	echo "REFUSED: an ioquake3 client is already running" >&2
	exit 1
}
: "${Q3DIR:=/usr/lib/ioquake3}"
: "${Q3BIN:=$Q3DIR/ioquake3}"
: "${Q3DATADIR:=/usr/share/games/quake3}"
: "${Q3HOME:=/root/wildcat/q3home}"
: "${Q3W:=1280}"
: "${Q3H:=720}"
: "${Q3MTX:=0}"
: "${Q3GAME:=}"
: "${WCENV:=}"
[ -x "$Q3BIN" ] || { echo "q3run1: missing $Q3BIN" >&2; exit 1; }
[ -f "$Q3DATADIR/baseq3/pak0.pk3" ] || {
	echo "q3run1: missing Quake III data in $Q3DATADIR" >&2
	exit 1
}
mkdir -p "$Q3HOME/baseq3"
for module in cgame.so qagame.so ui.so; do
	[ -f "$Q3DIR/baseq3/$module" ] || {
		echo "q3run1: missing native module $Q3DIR/baseq3/$module" >&2
		exit 1
	}
	ln -sf "$Q3DIR/baseq3/$module" "$Q3HOME/baseq3/$module"
done

exec /root/wildcat/bench/mesa-run.sh env DISPLAY=:1 WILDCAT_NATIVE=1 \
	vblank_mode=0 SDL_VIDEODRIVER=x11 $WCENV "$Q3BIN" \
	+set fs_basepath "$Q3DATADIR" +set fs_homepath "$Q3HOME" \
	+set cl_renderer opengl1 +set s_initsound 0 \
	+set r_fullscreen 1 +set r_mode -1 \
	+set r_customwidth "$Q3W" +set r_customheight "$Q3H" \
	+set r_ext_multitexture "$Q3MTX" $Q3GAME
