#!/bin/sh
# xup.sh -- start X on :1 the way gaterun.sh's x_up does (dev Mesa, fds 3-5
# closed, a real connection required, DPMS and the saver off), for a Piglit
# run after a gate that ended with X down.
pgrep -x Xorg >/dev/null && exit 0
n=0
while pgrep -x bqs >/dev/null; do n=$((n + 1)); [ $n -gt 40 ] && { echo "B.QS still running"; exit 1; }; sleep 0.5; done
sleep 3
XMODULES=${WILDCAT_XORG_MODULE_PATH:-/usr/lib/xorg/modules}
XCMD="Xorg :1 -modulepath $XMODULES -logfile /var/log/Xorg.1.log -noreset vt7"
B=/root/mesa/b-wildcat
GBM_BACKENDS_PATH=$B/src/gbm/backends/dri \
LD_LIBRARY_PATH=$B/src/gbm:$B/src/gallium/targets/dri:$B/src/glx:$B/src/egl \
LIBGL_DRIVERS_PATH=$B/src/gallium/targets/dril \
	setsid $XCMD >/dev/null 2>&1 3>&- 4>&- 5>&- &
n=0
while ! DISPLAY=:1 timeout 5 xset q >/dev/null 2>&1; do
	n=$((n + 1)); [ $n -gt 40 ] && { echo "X never accepted a connection"; exit 1; }; sleep 1
done
DISPLAY=:1 xset s off s noblank -dpms
sleep 4
echo "X up"
