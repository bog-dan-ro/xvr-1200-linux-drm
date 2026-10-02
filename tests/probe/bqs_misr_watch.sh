#!/bin/sh
# (kept in drm-wildcat/tests/probe; needs the wcwaylandgl built from this tree, which has -k)
# Eyes-free blink detector.  B.QS at 1920x1080 composes a static windowed GL
# client (the same triangle every frame).  The scanout frame signature (MISR)
# is sampled continuously through three phases: idle, CPU hogs, idle.  A frame
# that is shown mid-draw appears as a signature seen for exactly one sample
# between two equal neighbours (A X A).
set -eu
tag=${1:?tag}; phase_s=${PHASE_S:-30}; hogs=${HOGS:-2}
out=/root/wildcat/misr-$tag
mkdir -p "$out"
export XDG_RUNTIME_DIR=/run/user/0 WAYLAND_DISPLAY=bqs-misr-watch
mesa=/root/wildcat/bench/mesa-run.sh
BQS_BINARY=${BQS_BINARY:-/root/src/B.QS/build/bqs}
misr=/sys/kernel/debug/dri/0/wildcat_misr
bqs_pid=; client_pid=; hog_pids=
cleanup() {
    for p in $hog_pids; do kill "$p" 2>/dev/null || true; done
    [ -z "$client_pid" ] || kill -TERM "$client_pid" 2>/dev/null || true
    [ -z "$bqs_pid" ] || kill -TERM "$bqs_pid" 2>/dev/null || true
    wait 2>/dev/null || true
}
trap cleanup EXIT
# Explicit tests, not `! cmd`: POSIX `set -e` ignores a negated command, so
# those lines never stopped the script -- and on 2026-09-27 it started B.QS on
# an engine that had just wedged.
for p in bqs Xorg quake2 ioquake3; do
    if pgrep -x "$p" >/dev/null; then echo "FAIL: $p is running"; exit 1; fi
done
if dmesg | grep -q "engine wedged"; then
    echo "FAIL: the engine is wedged -- power cycle first"; exit 1
fi
env | grep -E "^BQS_" > "$out/arm.env" || true
cat /sys/kernel/debug/dri/0/wildcat_state > "$out/state.before"
dmesg > "$out/dmesg.before"
sync
env ${BQS_MESA_ENV:-} QT_QPA_PLATFORM=offscreen BQS_PRESENT_TIMING=1 "$mesa" "$BQS_BINARY" --kms \
    --size 1920x1080 --wayland-socket-name "$WAYLAND_DISPLAY" > "$out/bqs.log" 2>&1 &
bqs_pid=$!
n=0
until grep -aq "B.QS output: 1920 x 1080" "$out/bqs.log"; do
    kill -0 "$bqs_pid"; n=$((n + 1)); [ "$n" -lt 80 ]; sleep 1
done
if [ "${CLIENT:-k}" = none ]; then
    sleep 100000 & client_pid=$!
else
    "$mesa" /root/wildcat/wcwaylandgl -k -d -s 640x480 -f 100000 > "$out/client.log" 2>&1 &
    client_pid=$!
fi
sleep 8
sample() {   # phase name, seconds
    end=$(( $(date +%s) + $2 ))
    while [ "$(date +%s)" -lt "$end" ]; do
        kill -0 "$client_pid"; kill -0 "$bqs_pid"
        sw=$(awk "/^swap_count/ {print \$2}" /sys/kernel/debug/dri/0/wildcat_state)
        cat "$misr" | awk -v p="$1" -v sw="$sw" "/^display_image/ { d = \$2 \"/\" \$4 } /^misr/ { split(\$3, a, \"=\"); print p, a[2], \$4, d, sw }"
    done >> "$out/samples.txt"
}
sample idle1 "$phase_s"
i=0
while [ $i -lt "$hogs" ]; do sh -c "while :; do :; done" & hog_pids="$hog_pids $!"; i=$((i + 1)); done
sample hog "$phase_s"
for p in $hog_pids; do kill "$p" 2>/dev/null || true; done; hog_pids=
sample idle2 "$phase_s"
cat /sys/kernel/debug/dri/0/wildcat_state > "$out/state.after"
dmesg > "$out/dmesg.after"
tail -n +"$(( $(wc -l < "$out/dmesg.before") + 1 ))" "$out/dmesg.after" > "$out/dmesg.delta"
if grep -aEi "engine wedged|DRAW rejected|ring drain timeout|WARNING:|Cheetah|error trap" "$out/dmesg.delta"; then
    echo "FAIL: the kernel logged a failure during the run"; exit 1
fi
awk "
    { ph[NR] = \$1; sg[NR] = \$2; va[NR] = \$3; n = NR }
    END {
        for (i = 1; i <= n; i++) { cnt[ph[i]]++; if (va[i] != \"valid=1\") inval[ph[i]]++;
            key = ph[i] SUBSEP sg[i]; if (!(key in seen)) { seen[key] = 1; dist[ph[i]]++ } }
        for (i = 2; i < n; i++)
            if (ph[i-1] == ph[i] && ph[i+1] == ph[i] && sg[i] != sg[i-1] && sg[i-1] == sg[i+1]) {
                single[ph[i]]++; if (shown[ph[i]]++ < 5) ex[ph[i]] = ex[ph[i]] \" \" sg[i-1] \">\" sg[i] }
        split(\"idle1 hog idle2\", order, \" \")
        for (k = 1; k <= 3; k++) { p = order[k]
            printf \"%-6s samples %5d  distinct %3d  singletons %4d  invalid %d %s\\n\", p, cnt[p], dist[p], single[p], inval[p], ex[p] }
    }" "$out/samples.txt" | tee "$out/summary.txt"
