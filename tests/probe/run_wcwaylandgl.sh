#!/bin/sh
# run_wcwaylandgl.sh -- the end-to-end accelerated Wayland arm.
#
# An unprivileged client on the RENDER NODE draws with the geometry engine while
# a compositor holds the display, and the pixels it produces are checked against
# what the triangle should be.  This is the regression lock for the render-node
# path: ABI 1.59 target coexistence, the GEM command BO, and the big-endian
# Wayland visual table all fail visibly here and nowhere else in the gate.
#
# Three assertions, because any one of them passes on its own while the path is
# broken:
#
#   - PIXELS.  For a long time this path reported native rendering, swapped
#     frames and drew nothing: the command BO could not be allocated on a render
#     node, so no DRAW reached the kernel, while every counter stayed green.
#   - NATIVE EXECUTION.  A pixel pass does not distinguish the hardware from
#     softpipe -- softpipe draws the same triangle correctly.  So the run must
#     also show draws on the geometry engine and no softpipe divert.
#   - NO KERNEL WARNING.  A wedge or a refused DRAW invalidates the rest.
#
#   usage: run_wcwaylandgl.sh <tag>   (X must be down: the compositor takes KMS)
set -e
TAG=${1:-run}
OUT=/tmp/gate_wcwaylandgl_$TAG.log
FRAMES=${WCWL_FRAMES:-1000}
SOCK=wcwl-gate-$$
if [ -z "${BQS_BINARY:-}" ]; then
	if [ -x /root/src/B.QS/build/bqs ]; then
		BQS_BINARY=/root/src/B.QS/build/bqs
	else
		BQS_BINARY=/usr/bin/bqs
	fi
fi
MESA_RUN=${MESA_RUN:-/root/wildcat/bench/mesa-run.sh}

[ -x "$BQS_BINARY" ] || { echo "SKIP: $BQS_BINARY is not installed"; exit 0; }
[ -x /root/wildcat/wcwaylandgl ] || { echo "SKIP: wcwaylandgl was not built"; exit 0; }
if pgrep -x Xorg >/dev/null; then
	echo "REFUSED: X is up -- the compositor needs KMS"
	exit 1
fi

export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/0}
mkdir -p "$XDG_RUNTIME_DIR"

cleanup() {
	[ -n "$BQS_PID" ] && kill "$BQS_PID" 2>/dev/null || true
	# Wait for the condition, not an interval: the compositor holds DRM
	# master and the next arm cannot modeset until it is gone.
	n=0
	while kill -0 "$BQS_PID" 2>/dev/null && [ $n -lt 40 ]; do
		n=$((n + 1))
		sleep 0.25
	done
}
trap cleanup EXIT

dmesg -c >/dev/null 2>&1 || true
QT_QPA_PLATFORM=offscreen "$MESA_RUN" "$BQS_BINARY" --kms --wayland-socket-name "$SOCK" \
	>/tmp/gate_wcwaylandgl_bqs_$TAG.log 2>&1 &
BQS_PID=$!

n=0
while [ ! -S "$XDG_RUNTIME_DIR/$SOCK" ] && [ $n -lt 80 ]; do
	n=$((n + 1))
	sleep 0.25
done
if [ ! -S "$XDG_RUNTIME_DIR/$SOCK" ]; then
	echo "FAIL: the compositor never created $SOCK"
	tail -5 /tmp/gate_wcwaylandgl_bqs_$TAG.log
	exit 1
fi

WAYLAND_DISPLAY=$SOCK WILDCAT_TRACE=1 \
	"$MESA_RUN" /root/wildcat/wcwaylandgl -f "$FRAMES" >"$OUT" 2>&1 || true

rc=0
grep -aq "^PASS: pixels verified" "$OUT" || {
	echo "FAIL: pixels not verified"
	grep -aE "^FAIL|^config:|GL_RENDERER" "$OUT" | head -4
	rc=1
}
grep -aq "^PASS: $FRAMES frames swapped" "$OUT" || {
	echo "FAIL: did not complete $FRAMES swaps"
	rc=1
}
# Native execution, not softpipe drawing the same triangle correctly.
if grep -aq "softpipe divert" "$OUT"; then
	echo "FAIL: the client diverted to softpipe"
	grep -a "softpipe divert" "$OUT" | head -1
	rc=1
fi
if ! grep -aq "on the geometry engine, 0 fell back" "$OUT"; then
	echo "FAIL: draws did not reach the geometry engine"
	grep -a "hardware T&L" "$OUT" | head -1
	rc=1
fi
if dmesg | grep -aqE "engine wedged|DRAW rejected|ring drain timeout"; then
	echo "FAIL: the kernel complained during the run"
	dmesg | grep -aE "engine wedged|DRAW rejected|ring drain timeout" | tail -2
	rc=1
fi

# What the COMPOSITOR did with the buffer, which is a separate question from
# whether the client rendered into it.  Not an assertion yet: B.QS drops every
# accelerated buffer because its static bqs-dmabuf client-buffer integration is
# never registered with Qt, so the window is empty however good the pixels are.
# Report it every run -- that gap was invisible until somebody looked at the
# screen -- and make it a hard failure once B.QS imports.
bqslog=/tmp/gate_wcwaylandgl_bqs_$TAG.log
if grep -aq "could not import an accelerated client buffer" "$bqslog"; then
	n=$(grep -ac "could not import an accelerated client buffer" "$bqslog")
	echo "NOTE: the compositor dropped $n accelerated buffer(s) -- the window is"
	echo "      EMPTY on screen.  Client-side rendering is unaffected; this is"
	echo "      B.QS's client-buffer integration, not the driver."
else
	echo "NOTE: the compositor reported no buffer-import failure"
fi

if [ $rc -eq 0 ]; then
	grep -aE "^config:|^GL_RENDERER|^PASS" "$OUT"
	echo "PASS: render-node client drew $FRAMES frames natively, pixels verified"
fi
exit $rc
