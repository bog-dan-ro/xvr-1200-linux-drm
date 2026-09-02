#!/bin/sh
# pacesweep.sh -- map the frame-clock pacing law with glwcpace.
#
#   usage: pacesweep.sh <tag> [cpu_us list] [tris]
#     default CPU dials: 2000 6000 10000 14000 18000 22000  (µs of pure CPU per
#     frame, i.e. 0.15 .. 1.65 vblank periods at 75 Hz), 500 small triangles.
#
# Each dial runs 8 s under the bench lock, screen pinned, and prints the
# average fps plus the histogram of frame periods in vblank units.  On a
# quantized clock every dial lands on an integer number of periods; on an
# un-quantized one the mass sits at (cpu + driver) / period.  The summary line
# per dial is what to quote: "cpu=14000us  fps=..  p50=.. periods".
set -e
TAG=${1:-pace}
DIALS=${2:-"2000 6000 10000 14000 18000 22000"}
TRIS=${3:-500}
BENCH=/root/wildcat/bench
LOG=/tmp/pacesweep_$TAG.log
: > "$LOG"
"$BENCH"/screenmode.sh || exit 1
for c in $DIALS; do
	"$BENCH"/benchlock.sh /tmp/pace_${TAG}_$c.log \
		env -C /root/mesa meson devenv -C b-wildcat \
		env WILDCAT_NATIVE=1 DISPLAY=:1 vblank_mode=0 \
		/root/wildcat/glwcpace -q -c "$c" -t "$TRIS" -T 8 >/dev/null 2>&1 || true
	f=/tmp/pace_${TAG}_$c.log
	fps=$(grep -a "^Average FPS" "$f" | sed 's/.*: *\([0-9.]*\).*/\1/')
	p50=$(grep -a "^Average FPS" "$f" | sed 's/.*p50 \([0-9.]*\).*/\1/')
	vb=$(grep -a "vblank period" "$f" | sed 's/.*period \([0-9.]*\) ms.*/\1/')
	echo "### cpu=${c}us tris=$TRIS  fps=$fps  p50=$p50 ms = $(echo "$p50 $vb" | awk '{ if ($2 > 0) printf "%.2f", $1/$2; else print "?" }') vblank periods" | tee -a "$LOG"
	grep -a "^  *[0-9]" "$f" | tee -a "$LOG"
done
echo "### sweep log: $LOG"
