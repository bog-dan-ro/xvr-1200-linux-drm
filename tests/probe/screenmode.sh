#!/bin/sh
# screenmode.sh -- pin the X screen to the gate's mode AND refresh rate.
#
#   usage: screenmode.sh [WxH] [RATE]      default 1024x768 75.03
#
# Why this exists (2026-09-02): the frame clock is quantized to vblank edges,
# so the REFRESH RATE is part of every benchmark number -- and SDL chooses a
# fullscreen mode's refresh from the CURRENT desktop refresh when the game asks
# for "0".  Quake II's 1280x720 exists only at 60 Hz on this monitor, and a
# killed client never restores the mode, so any client started after Quake II
# ran at 1024x768@60 instead of @75.03: a 30 fps two-edge ladder instead of
# 37.5.  Quake III sat on that ladder unmeasured for a whole profile session.
# Every arm now starts from, and every stop returns to, the pinned mode.
MODE=${1:-1024x768}
RATE=${2:-75.03}
export DISPLAY=${DISPLAY:-:1}
cur=$(xrandr 2>/dev/null | awk '/\*/ { for (i = 2; i <= NF; i++) if ($i ~ /\*/) { r = $i; sub(/[*+]+/, "", r); print $1 "@" r; exit } }')
if [ "$cur" != "$MODE@$RATE" ]; then
	# The RandR 1.1 form (-s/-r) cannot select the rate on this server
	# ("Rate 75.03 Hz not available for this size"); the 1.2 form can.
	out=$(xrandr 2>/dev/null | awk '/ connected/ { print $1; exit }')
	xrandr --output "${out:-DVI-I-1}" --mode "$MODE" --rate "$RATE" >/dev/null 2>&1 ||
		xrandr -s "$MODE" >/dev/null 2>&1
	sleep 1
	new=$(xrandr 2>/dev/null | awk '/\*/ { for (i = 2; i <= NF; i++) if ($i ~ /\*/) { r = $i; sub(/[*+]+/, "", r); print $1 "@" r; exit } }')
	echo "### screen: was $cur, now $new (pinned $MODE@$RATE)"
	[ "$new" = "$MODE@$RATE" ] || { echo "### WARNING: screen mode is NOT the pinned one"; exit 1; }
else
	echo "### screen: $cur (pinned)"
fi
exit 0
