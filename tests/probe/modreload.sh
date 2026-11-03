#!/bin/sh
# modreload.sh -- reload /root/wildcat/wildcat_kms.ko the way the gate would:
# X down (waiting for the process, not an interval), sync, rmmod, insmod with the
# production parameters, sync, perf symbols, X up (the gate's exact XCMD and
# library paths), screen pinned.  Refuses while any client or bench lock holder
# is alive.  The DDX is the INSTALLED xorg-video-wildcat, which a config-less
# Xorg picks on its own.  Rule: sync before anything that can wedge the box.
#
# XCMD and the library paths below must stay byte-identical to gaterun.sh's.
# They drifted once and it cost a session: this script kept Gentoo's
# /usr/lib64/xorg/modules and a -config file after the move to Debian, so every
# reload reported "reload done" while Xorg had already died with "no screens
# found", and every X-up arm then failed with "cannot open display".
#
#   usage: modreload.sh [insmod params...]     default: indirect_exec=1
set -e
KO=/root/wildcat/wildcat_kms.ko
PARAMS=${*:-indirect_exec=1}
XMODULES=${WILDCAT_XORG_MODULE_PATH:-/usr/lib/xorg/modules}
XCMD="Xorg :1 -modulepath $XMODULES -logfile /var/log/Xorg.1.log -noreset vt7"
XGBM_BACKENDS_PATH=/root/mesa/b-wildcat/src/gbm/backends/dri
XLD_LIBRARY_PATH=/root/mesa/b-wildcat/src/gbm:/root/mesa/b-wildcat/src/gallium/targets/dri:/root/mesa/b-wildcat/src/glx:/root/mesa/b-wildcat/src/egl
XLIBGL_DRIVERS_PATH=/root/mesa/b-wildcat/src/gallium/targets/dril

for p in ioquake3 quake2 perf glxgears piglit matrix_square_r planet_asteroid glwcscene glwcpace; do
	pgrep -x "$p" >/dev/null && { echo "REFUSED: $p is running"; exit 1; }
done

# Never reload onto a wedged engine.  A wedge poisons the aperture until PCI
# RST#, so the next probe's first MMIO is an unrecoverable panic -- which is
# exactly how an unattended A/B loop turned one wedge into a dead machine.  The
# driver refuses by itself now (the config-space breadcrumb survives teardown),
# but this loop must not get that far: a panic here costs the whole run and the
# evidence with it.
if dmesg | grep -q "engine wedged"; then
	echo "REFUSED: the engine is wedged -- only a PHYSICAL POWER CYCLE recovers."
	dmesg | grep -m2 -E "ring drain timeout|engine wedged"
	exit 1
fi
flock -n /var/lock/wildcat-bench.lock true || { echo "REFUSED: the bench lock is held"; exit 1; }

# Serial logging off, always.  This console is 9600 baud: a single WARN backtrace
# is ~2 s of printk, which wrecks any timing taken across it and is a suspected
# route into the ring wedge (findings/phase4_memory_dma/
# ring_wedge_nextcb_equals_curcb_2026-09-19.md).  The boot command line keeps
# ignore_loglevel on purpose, to preserve early Oops capture; this turns it off for
# the working session only, and says so rather than leaving it to memory.
echo N > /sys/module/printk/parameters/ignore_loglevel 2>/dev/null || true
dmesg -n 1 2>/dev/null || true
echo "### serial logging off for this session (ignore_loglevel=N, console level 1)"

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
# Point X at a local Mesa build only when there is one, exactly as gaterun.sh
# does; against the installed Debian Mesa those paths are empty directories and
# the AIGLX provider silently falls back.
# shellcheck disable=SC2086
if [ "${MESA_INSTALLED:-0}" != 1 ] && [ -d /root/mesa/b-wildcat/meson-private ]; then
	GBM_BACKENDS_PATH=$XGBM_BACKENDS_PATH LD_LIBRARY_PATH=$XLD_LIBRARY_PATH \
	LIBGL_DRIVERS_PATH=$XLIBGL_DRIVERS_PATH \
	setsid $XCMD >/dev/null 2>&1 3>&- 4>&- 5>&- </dev/null &
else
	setsid $XCMD >/dev/null 2>&1 3>&- 4>&- 5>&- </dev/null &
fi
n=0
while ! pgrep -x Xorg >/dev/null; do
	n=$((n + 1)); [ $n -gt 30 ] && { echo "### X failed to start"; exit 1; }
	sleep 1
done
sleep 4
# pgrep sees the process before the server is usable, and it can still die on
# its own after that -- which is exactly how the stale module path stayed
# invisible.  Fail here instead of handing the caller a dead display.
if ! DISPLAY=:1 xdpyinfo >/dev/null 2>&1; then
	echo "### X started but :1 is not usable -- see /var/log/Xorg.1.log"
	tail -5 /var/log/Xorg.1.log 2>/dev/null
	exit 1
fi
DISPLAY=:1 xset s off s noblank >/dev/null 2>&1 || true
/root/wildcat/bench/screenmode.sh || true
grep -E "^(ring_full|swap_async)" /sys/kernel/debug/dri/0/wildcat_state 2>/dev/null || true
echo "### reload done"
