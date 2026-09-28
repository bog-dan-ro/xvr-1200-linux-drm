#!/bin/sh
# For a human watching the glass: B.QS at 1920x1080 and a windowed 640x480
# Quake II timedemo, repeated LOOPS times.  Extra B.QS environment (the arm)
# is inherited from the caller, e.g. BQS_FULL_REPAINT=1.
set -eu
tag=${1:?tag}; loops=${LOOPS:-3}
out=/root/wildcat/blink-$tag
mkdir -p "$out/q2home"
export XDG_RUNTIME_DIR=/run/user/0 WAYLAND_DISPLAY=bqs-blink-watch
mesa=/root/wildcat/bench/mesa-run.sh
game_pid=; bqs_pid=
cleanup() {
    [ -z "$game_pid" ] || kill -TERM "$game_pid" 2>/dev/null || true
    [ -z "${extra_pid:-}" ] || kill -TERM -- "-$extra_pid" 2>/dev/null || true
    [ -z "${stress_pid:-}" ] || kill "$stress_pid" 2>/dev/null || true
    [ -z "${rec_pid:-}" ] || kill -INT "$rec_pid" 2>/dev/null || true
    [ -z "$bqs_pid" ] || kill -TERM "$bqs_pid" 2>/dev/null || true
    wait 2>/dev/null || true
}
trap cleanup EXIT
# Explicit tests, not `! cmd`: POSIX `set -e` ignores a negated command.
for p in bqs Xorg quake2 ioquake3; do
    if pgrep -x "$p" >/dev/null; then echo "FAIL: $p is running"; exit 1; fi
done
if dmesg | grep -q "engine wedged"; then
    echo "FAIL: the engine is wedged -- power cycle first"; exit 1
fi
env | grep -E "^BQS_" > "$out/arm.env" || true
cat /sys/kernel/debug/dri/0/wildcat_state > "$out/state.before"
sync
env ${BQS_MESA_ENV:-} QT_QPA_PLATFORM=offscreen BQS_PRESENT_TIMING=1 "$mesa" /root/src/B.QS/build/bqs --kms \
    --size 1920x1080 --wayland-socket-name "$WAYLAND_DISPLAY" > "$out/bqs.log" 2>&1 &
bqs_pid=$!
n=0
until grep -aq "B.QS output: 1920 x 1080" "$out/bqs.log"; do
    kill -0 "$bqs_pid"; n=$((n + 1)); [ "$n" -lt 80 ]; sleep 1
done
rec_pid=
if [ -n "${RECORD_TEXCOPY:-}" ]; then
    perf record -q -e ${RECORD_EVENTS:-probe_libgallium:wc_texcopy_ret__return} -p "$bqs_pid" \
        -o "$out/texcopy.data" > /dev/null 2>&1 &
    rec_pid=$!
fi
date +%s.%N > "$out/t0"
# SENSOR_STRESS=start:duration:period -- read the card LM75 through hwmon
# every `period` seconds for `duration` seconds, starting `start` seconds in.
stress_pid=
if [ -n "${SENSOR_STRESS:-}" ]; then
    s_start=$(echo "$SENSOR_STRESS" | cut -d: -f1)
    s_dur=$(echo "$SENSOR_STRESS" | cut -d: -f2)
    s_per=$(echo "$SENSOR_STRESS" | cut -d: -f3)
    (
        sleep "$s_start"
        date +%s.%N > "$out/stress.start"
        end=$(( $(date +%s) + s_dur )); reads=0
        while [ "$(date +%s)" -lt "$end" ]; do
            cat /sys/class/hwmon/hwmon0/temp1_input > /dev/null
            reads=$((reads + 1)); sleep "$s_per"
        done
        { date +%s.%N; echo "$reads reads"; } > "$out/stress.end"
    ) &
    stress_pid=$!
fi
i=0
while [ $i -lt $loops ]; do
    i=$((i + 1))
    echo "loop $i/$loops"
    # EXTRA_<i>: a command run in the B.QS session for the duration of loop i.
    extra_cmd=$(eval "echo \"\${EXTRA_$i:-}\"")
    extra_pid=
    if [ -n "$extra_cmd" ]; then
        echo "loop $i extra: $extra_cmd" >> "$out/extras.log"
        setsid sh -c "$extra_cmd" > "$out/extra-$i.log" 2>&1 &
        extra_pid=$!
    fi
    "$mesa" env WILDCAT_NATIVE=1 vblank_mode=0 SDL_VIDEODRIVER=wayland \
        SDL_VIDEO_WAYLAND_MODE_EMULATION=1 YQ2_ALLOW_ROOT=1 XDG_DATA_HOME="$out/q2home" \
        sh -c "cd /usr/lib/yamagi-quake2 && exec stdbuf -oL -eL ./quake2 \"\$@\"" sh \
        -datadir /usr/share/games/quake2 +set vid_renderer gl1 +set s_initsound 0 \
        +set r_mode -1 +set r_customwidth 640 +set r_customheight 480 \
        +set vid_fullscreen 0 +set gl_swapinterval 0 +set gl1_multitexture 1 \
        +set gl1_overbrightbits 0 +set timedemo 1 +demomap demo1.dm2 > "$out/q2-$i.log" 2>&1 &
    game_pid=$!
    n=0
    until grep -aqE "[1-9][0-9]* frames, [0-9.]+ seconds" "$out/q2-$i.log"; do
        kill -0 "$game_pid"; n=$((n + 1)); [ "$n" -lt 150 ]; sleep 1
    done
    kill -TERM "$game_pid"; wait "$game_pid" || true; game_pid=
    if [ -n "$extra_pid" ]; then
        kill -TERM -- "-$extra_pid" 2>/dev/null || kill -TERM "$extra_pid" 2>/dev/null || true
        wait "$extra_pid" 2>/dev/null || true
        extra_pid=
    fi
    grep -aoE "[1-9][0-9]* frames, [0-9.]+ seconds: [0-9.]+ fps" "$out/q2-$i.log"
    sleep 2
done
[ -z "$rec_pid" ] || { kill -INT "$rec_pid"; wait "$rec_pid" || true; }
cat /sys/kernel/debug/dri/0/wildcat_state > "$out/state.after"
dmesg | tail -20 > "$out/dmesg.tail"
if grep -aEi "engine wedged|DRAW rejected|ring drain timeout|WARNING:|Cheetah|error trap" "$out/dmesg.tail"; then
    echo "FAIL: the kernel logged a failure during the run"; exit 1
fi
echo "PASS: $loops windowed Quake II loops under B.QS"
