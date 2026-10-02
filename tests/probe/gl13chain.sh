#!/bin/sh
# gl13chain.sh -- one category exit, end to end, for the GL 1.3 Piglit closure
# brief (docs/16-testing-and-instruments.md section 16.9,
# section 3 step 6): gaterun.sh <tag>, then ONE full wildcat_gl13.py profile
# as <tag>, with a "=== DONE rc=N" sentinel at the end of its log.
#
#   start:  setsid nohup /root/wildcat/probe/gl13chain.sh <tag> \
#               >/dev/null 2>&1 </dev/null &
#   wait:   until grep -q '^=== DONE' /root/wildcat/chain-<tag>.log; do sleep 60; done
#   read:   /root/wildcat/gate-<tag>.log, /root/wildcat/piglit-results/<tag>/
#
# Detached on purpose: a gate is 6-20 minutes and the profile 13.5, and an ssh
# session that dies mid-run must not take the run with it.  Never wait on it
# with a `pgrep -f` whose pattern appears in your own remote command
# (00_COMMON.md section 5b) -- grep the sentinel instead.  It refuses to start
# if anything but Xorg holds /dev/dri/card0 or a gate, game or scene probe is
# running, because another session's run may be in flight on this blade.
set -u
TAG=${1:?usage: gl13chain.sh <tag>}
LOG=/root/wildcat/chain-$TAG.log
exec >"$LOG" 2>&1
echo "=== gl13chain $TAG start $(date -u +%FT%TZ)"
# One chain at a time.  A lock, not pgrep: a `$(pgrep -x gl13chain.sh)` sees
# its own command-substitution subshell, which inherits this script's comm,
# and refused the very first run that way.  Fd 9 is CLOSED for every child
# below -- the first c2 start was refused by the previous gate's still-running
# Xorg, which had inherited this very descriptor through gaterun's setsid
# (the same disease gaterun.sh documents for benchlock's lock fd).
exec 9>/var/lock/wildcat-gl13chain.lock
flock -n 9 || { echo "ABORT: another gl13chain.sh holds the lock"; echo "=== DONE rc=98"; exit 98; }
xpid=$(pgrep -x Xorg | head -1)
for p in $(fuser /dev/dri/card0 2>/dev/null); do
	[ "$p" = "$xpid" ] || {
		echo "ABORT: /dev/dri/card0 held by pid $p"; echo "=== DONE rc=99"; exit 99; }
done
for p in gaterun.sh ioquake3 yquake2 quake2 wc3dscene glwcscene; do
	pgrep -x "$p" >/dev/null && { echo "ABORT: $p running"; echo "=== DONE rc=98"; exit 98; }
done
sync
loaded_src=$(cat /sys/module/wildcat_kms/srcversion)
module_file=
for f in /root/wildcat/wildcat_kms.ko /root/work/wildcat_kms-wayland-xr24.ko \
	 "$(modinfo -n wildcat_kms 2>/dev/null)"; do
	[ -f "$f" ] || continue
	[ "$(modinfo -F srcversion "$f" 2>/dev/null)" = "$loaded_src" ] || continue
	module_file=$f
	break
done
gallium=$(find /root/mesa/b-wildcat/src/gallium/targets/dri -maxdepth 1 \
	-name 'libgallium-*.so' -type f 2>/dev/null | sort | tail -1)
if [ "${MESA_INSTALLED:-0}" = 1 ] || [ -z "$gallium" ]; then
	gallium=$(dpkg -L mesa-libgallium 2>/dev/null | grep '/libgallium-.*\.so$' | head -1)
fi
echo "module file:       ${module_file:-unknown} $(test -n "$module_file" && sha256sum "$module_file" | cut -c1-16)"
echo "loaded srcversion: $loaded_src"
echo "libgallium:        $gallium $(readelf -nW "$gallium" |
	grep -A1 'Build ID' | tr -d '\n' | sed 's/.*Build ID: //')"
echo "=== gate $TAG $(date -u +%FT%TZ)"
cd /root/wildcat/probe && ./gaterun.sh "$TAG" > "/root/wildcat/gate-$TAG.log" 2>&1 9>&-
grc=$?
echo "=== GATE DONE rc=$grc $(date -u +%FT%TZ)"
cat "/root/wildcat/gate-$TAG.log"
if [ "$grc" -ne 0 ]; then echo "=== DONE rc=$grc"; exit "$grc"; fi
sync
echo "=== piglit $TAG $(date -u +%FT%TZ)"
cd /root/wildcat/bench &&
	./benchlock.sh "/root/wildcat/bench/piglit_$TAG.log" \
		./piglitrun.sh tests/wildcat_gl13.py "$TAG" 9>&-
prc=$?
echo "=== PIGLIT DONE rc=$prc $(date -u +%FT%TZ)"
grep -E "^ *(pass|fail|crash|skip|dmesg-warn|dmesg-fail|timeout|incomplete):" \
	"/root/wildcat/piglit-results/$TAG/summary.txt"
echo "=== DONE rc=$prc"
