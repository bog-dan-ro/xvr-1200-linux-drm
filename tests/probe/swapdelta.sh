#!/bin/sh
# swapdelta.sh -- run a command and print the kernel SWAP counters it consumed.
#
# The per-swap averages in /sys/kernel/debug/dri/0/wildcat_state are
# process-lifetime totals, so they cannot attribute one run.  This brackets a
# command with the same snapshot and prints the DELTA per swap: how much of the
# swap ioctl was the vblank spin, the ring drain, the render finish and the
# packet, in microseconds.  That is what separates "the present waits for a
# retrace" from "the present misses one".
#
#   usage: swapdelta.sh <label> <command> [args...]
set -e
STATE=/sys/kernel/debug/dri/0/wildcat_state
LABEL=$1; shift

snap() {
	awk '/^swap_count/{c=$2}
	     /^swap_ns/{drain=$3; fin=$5; pkt=$7; vbl=$12; io=$14; lock=$16}
	     /^swap_vblank/{hit=$2; miss=$4}
	     END{print c, drain, fin, pkt, vbl, io, lock, hit, miss}' $STATE
}

before=$(snap)
"$@"
rc=$?
after=$(snap)

echo "$before|$after" | awk -F'|' '{
	split($1, b, " "); split($2, a, " ");
	n = a[1] - b[1];
	if (n <= 0) { print "### no swaps in this interval"; exit }
	printf "### %s: %d swaps\n", LABEL, n;
	printf "###   ioctl   %8.1f us/swap\n", (a[6]-b[6])/n/1000;
	printf "###     drain %8.1f us/swap\n", (a[2]-b[2])/n/1000;
	printf "###     finish%8.1f us/swap\n", (a[3]-b[3])/n/1000;
	printf "###     packet%8.1f us/swap  (of which vblank spin %.1f us)\n", \
		(a[4]-b[4])/n/1000, (a[5]-b[5])/n/1000;
	printf "###     lock  %8.1f us/swap\n", (a[7]-b[7])/n/1000;
	printf "###   vblank  %d in-window, %d missed\n", a[8]-b[8], a[9]-b[9];
}' LABEL="$LABEL"
exit $rc
