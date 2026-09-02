#!/bin/sh
# modreload.sh -- reload /root/wildcat/wildcat_kms.ko the way the gate would:
# X down (waiting for the process, not an interval), sync, rmmod, insmod with the
# production parameters, sync, perf symbols, X up (the gate's exact XCMD and
# library paths), screen pinned.  Refuses while any client or bench lock holder
# is alive.  The DDX is the INSTALLED xorg-video-wildcat in /usr/lib64/xorg/modules,
# the same file a config-less Xorg loads; the config only pins the mode/options.  Bogdan's rule: sync before anything that can wedge the box.
#
#   usage: modreload.sh [insmod params...]     default: indirect_exec=1
set -e
KO=/root/wildcat/wildcat_kms.ko
PARAMS=${*:-indirect_exec=1}
XCMD='Xorg :1 -config /root/wildcat/xorg.conf.1024x768 -modulepath /usr/lib64/xorg/modules -logfile /var/log/Xorg.1.log -noreset vt7'
XGBM_BACKENDS_PATH=/root/mesa/b-wildcat/src/gbm/backends/dri
XLD_LIBRARY_PATH=/root/mesa/b-wildcat/src/gbm:/root/mesa/b-wildcat/src/gallium/targets/dri:/root/mesa/b-wildcat/src/glx:/root/mesa/b-wildcat/src/egl
XLIBGL_DRIVERS_PATH=/root/mesa/b-wildcat/src/gallium/targets/dril

for p in ioquake3 quake2 perf glxgears piglit matrix_square_r planet_asteroid glwcscene glwcpace; do
	pgrep -x "$p" >/dev/null && { echo "REFUSED: $p is running"; exit 1; }
done
flock -n /var/lock/wildcat-bench.lock true || { echo "REFUSED: the bench lock is held"; exit 1; }

echo "### module now: $(cat /sys/module/wildcat_kms/srcversion 2>/dev/null || echo none); file: $(modinfo -F srcversion $KO)"
sync
pkill -x Xorg 2>/dev/null || true
n=0
while pgrep -x Xorg >/dev/null 2>&1; do
	n=$((n + 1)); [ $n -gt 60 ] && { echo "### Xorg did not exit after 30 s"; exit 1; }
	sleep 0.5
done
sleep 2
sync
if lsmod | grep -q "^wildcat_kms"; then
	rmmod wildcat_kms || { echo "### rmmod failed"; exit 1; }
	sync; sleep 1
fi
# shellcheck disable=SC2086
insmod $KO $PARAMS || { echo "### insmod failed"; dmesg | tail -5; exit 1; }
sync; sleep 1
dmesg | tail -4 | cut -c1-140
perf buildid-cache --add $KO 2>/dev/null || true
echo "### module loaded: $(cat /sys/module/wildcat_kms/srcversion) ($PARAMS)"
# shellcheck disable=SC2086
GBM_BACKENDS_PATH=$XGBM_BACKENDS_PATH LD_LIBRARY_PATH=$XLD_LIBRARY_PATH \
LIBGL_DRIVERS_PATH=$XLIBGL_DRIVERS_PATH setsid $XCMD >/dev/null 2>&1 3>&- 4>&- 5>&- </dev/null &
n=0
while ! pgrep -x Xorg >/dev/null; do
	n=$((n + 1)); [ $n -gt 30 ] && { echo "### X failed to start"; exit 1; }
	sleep 1
done
sleep 4
DISPLAY=:1 xset s off s noblank >/dev/null 2>&1 || true
/root/wildcat/bench/screenmode.sh || true
grep -E "^(ring_full|swap_async)" /sys/kernel/debug/dri/0/wildcat_state 2>/dev/null || true
echo "### reload done"
