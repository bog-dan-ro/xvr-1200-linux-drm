#!/bin/sh
# ablib.sh -- interleaved same-boot A/B of TWO libgallium builds.
#
# The blade's fps drifts across a boot (docs/16-testing-and-instruments.md section 16.11, "blade benchmark
# drift"), so two builds are only comparable when their runs are interleaved.
# This runs every fps arm of gaterun.sh for build A and build B in the order
# A B B A A B ... (ROUNDS pairs), swapping the file the Mesa devenv loads,
# and prints per-arm medians at the end.  The file present at start is put
# back on exit, whatever happens.
#
#   usage: ablib.sh <tag> <libA.so> <libB.so> [rounds=3] [arms="scene matrix planet q3 q2"]
#     optional arm "imgui": $IMGUI_BENCH (default /home/bogdan/imgui-bench/
#     example_sdl2_opengl2_bench, imgui/examples/example_sdl2_opengl2_bench in the
#     RE tree), heavy scene, mean GL submit ms/frame.  It runs under B.QS
#     (wayland-0 of uid 1000), so it needs B.QS up instead of X: run it on its own.
#     e.g. ablib.sh lang /root/mesa/ab/libgallium-c.so /root/mesa/ab/libgallium-cpp.so
#
# Output: /root/mesa/ab/<tag>.csv (arm,lib,run,value,unit) and a summary.
# glwcscene and imgui report ms/frame (lower is better); the others report fps.
#
# Needs X :1 up (the gate's), no clients, and benchlock.sh in $BENCH.  Each
# run goes through benchlock.sh, so a stale client refuses the run rather
# than polluting it.  The swap is a rename (new inode), never an in-place
# overwrite of a mapped file.
set -u
TAG=${1:?tag}; LIBA=${2:?libA}; LIBB=${3:?libB}; ROUNDS=${4:-3}
ARMS=${5:-"scene matrix planet q3 q2"}
# The dev tree's library, whatever Mesa version it builds (piglitrun.sh finds it the same way).
# Exactly one: swapping a file the devenv does not load would A/B nothing.
TARGET=$(find /root/mesa/b-wildcat/src/gallium/targets/dri -maxdepth 1 \
	-name 'libgallium-*.so' -type f 2>/dev/null)
[ "$(printf '%s\n' "$TARGET" | grep -c .)" = 1 ] || {
	echo "ablib: want one dev libgallium-*.so, found: ${TARGET:-none}"; exit 1; }
BENCH=${BENCH:-/root/wildcat/bench}
OUT=/root/mesa/ab; mkdir -p "$OUT"
CSV=$OUT/$TAG.csv
SCENE_ARGS=${SCENE_ARGS:-"-t 4000 -s 0.05 -r 3 -T 10"}
IMGUI_BENCH=${IMGUI_BENCH:-/home/bogdan/imgui-bench/example_sdl2_opengl2_bench}

[ -f "$LIBA" ] && [ -f "$LIBB" ] || { echo "ablib: missing lib"; exit 1; }
ORIG=$OUT/.ablib-orig-$TAG.so
cp -p "$TARGET" "$ORIG"
# The game arms need a window manager, as in gaterun.sh: without one SDL 3's
# fullscreen switch times out ("no window becoming fullscreen"), yquake2 falls
# back to a 640x480 window and its timedemo renders 0 frames.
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
		>"/tmp/ablib_xfwm4_$TAG.log" 2>&1 </dev/null &
	WM_PID=$!
	n=0
	while ! DISPLAY=:1 xprop -root _NET_SUPPORTING_WM_CHECK 2>/dev/null |
		grep -q 'window id'; do
		n=$((n + 1))
		[ $n -gt 20 ] && { echo "ablib: xfwm4 did not claim the X screen" >&2; return 1; }
		sleep 0.5
	done
}
restore() { wm_down; mv -f "$ORIG" "$TARGET" 2>/dev/null; }
# A signal must END the run: a trap handler that merely restores would let the
# script continue into its next swap (observed ).
trap restore EXIT
trap 'restore; trap - EXIT; exit 130' INT TERM

swap() {  # $1 = A|B
	src=$LIBA; [ "$1" = B ] && src=$LIBB
	cp -p "$src" "$TARGET.ablib-tmp" && mv -f "$TARGET.ablib-tmp" "$TARGET"
	want=$(sha256sum "$src" | cut -c1-16); have=$(sha256sum "$TARGET" | cut -c1-16)
	[ "$want" = "$have" ] || { echo "ablib: swap to $1 failed"; exit 1; }
}

pin() { [ -x "$BENCH/screenmode.sh" ] && "$BENCH/screenmode.sh" >/dev/null 2>&1; true; }

run_arm() {  # $1 = arm, $2 = A|B, $3 = run index -> prints value
	arm=$1; lib=$2; n=$3; log=/tmp/ablib_${TAG}_${arm}_${lib}${n}.log
	pin
	case $arm in
	scene)
		"$BENCH/benchlock.sh" "$log" env -C /root/mesa meson devenv -C b-wildcat \
			env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcscene -n $SCENE_ARGS \
			>/dev/null 2>&1 || true
		grep -a "^  MEDIAN" "$log" | awk '{print $2}' ;;
	matrix)
		"$BENCH/benchlock.sh" "$log" env -C /root/mesa meson devenv -C b-wildcat \
			env WILDCAT_NATIVE=1 DISPLAY=:1 vblank_mode=0 /root/wildcat/matrix_square_rotating \
			>/dev/null 2>&1 || true
		grep -aq "GL_RENDERER.*Wildcat" "$log" && grep -a "^Average FPS" "$log" | awk '{print $NF}' ;;
	planet)
		"$BENCH/benchlock.sh" "$log" env -C /root/mesa meson devenv -C b-wildcat \
			env WILDCAT_NATIVE=1 DISPLAY=:1 vblank_mode=0 /root/wildcat/planet_asteroid_belt_bench --no-fog \
			>/dev/null 2>&1 || true
		grep -aq "GL_RENDERER.*Wildcat" "$log" && grep -a "^Average FPS" "$log" | awk '{print $NF}' ;;
	q3)
		"$BENCH/q3vogons.sh" "ablib_${TAG}_${lib}${n}" >"$log" 2>&1 || true
		grep -a "frames.*seconds" "$log" | head -1 | sed -E 's/.* ([0-9.]+) fps.*/\1/' ;;
	q2)
		Q2W=1024 Q2H=768 "$BENCH/benchlock.sh" "$log" "$BENCH/q2baseline.sh" "ablib_${TAG}_${lib}${n}" \
			>/dev/null 2>&1 || true
		grep -a "frames,.*seconds:.*fps" "$log" | head -1 | sed -E 's/.*: ([0-9.]+) fps.*/\1/' ;;
	imgui)
		# The client's packing + submission CPU per frame (the frame rate itself is
		# held to the vblank).  Under B.QS, the target: the gate's X screen is
		# 1024x768, a 1280x800 window does not fit the render target the kernel
		# binds there, and every draw is refused native and goes to softpipe.
		"$BENCH/benchlock.sh" "$log" env -C /root/mesa meson devenv -C b-wildcat \
			env WILDCAT_NATIVE=1 XDG_RUNTIME_DIR=/run/user/1000 WAYLAND_DISPLAY=wayland-0 \
			SDL_VIDEODRIVER=wayland "$IMGUI_BENCH" --scene heavy --frames 600 --finish 1 \
			>/dev/null 2>&1 || true
		grep -aq "GL_RENDERER.*Wildcat" "$log" && grep -a "^summary: submit" "$log" | awk '{print $3}' ;;
	esac
}

: > "$CSV"
echo "### ablib $TAG: A=$LIBA B=$LIBB rounds=$ROUNDS arms=$ARMS"
for arm in $ARMS; do
	# Here, not in run_arm: that runs in a $(...) subshell and would lose WM_PID.
	case $arm in q3|q2) wm_up || exit 1 ;; esac
	unit=fps; case $arm in scene|imgui) unit=ms ;; esac
	i=0
	while [ $i -lt "$ROUNDS" ]; do
		if [ $((i % 2)) -eq 0 ]; then order="A B"; else order="B A"; fi
		for lib in $order; do
			swap "$lib"
			v=$(run_arm "$arm" "$lib" "$i")
			[ -n "$v" ] || v=NA
			echo "$arm,$lib,$i,$v,$unit" | tee -a "$CSV"
		done
		i=$((i + 1))
	done
done
echo "### summary (median of each side; scene, imgui = ms/frame lower is better, rest = fps)"
for arm in $ARMS; do
	for lib in A B; do
		vals=$(grep "^$arm,$lib," "$CSV" | cut -d, -f4 | grep -v NA | sort -n)
		n=$(echo "$vals" | grep -c .)
		med=$(echo "$vals" | awk '{a[NR]=$1} END{if(NR==0){print "NA"}else if(NR%2){print a[(NR+1)/2]}else{printf "%.3f\n",(a[NR/2]+a[NR/2+1])/2}}')
		printf '  %-7s %s  n=%d  median=%s  [%s]\n' "$arm" "$lib" "$n" "$med" "$(echo $vals | tr ' ' ',')"
	done
done
echo "### csv: $CSV"
