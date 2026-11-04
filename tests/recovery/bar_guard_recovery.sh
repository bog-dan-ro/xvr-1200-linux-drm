#!/bin/bash
# Lab-only recovery-review4 sequence with the three BAR submission oracles.
# Run after modreload has started X once, with auto_recover=1 nofbdev=1.
set -eu
tag=${1:-h13-bar-guards}
out=/root/wildcat/$tag
src=/root/work/drm-wildcat-h13
health=/sys/kernel/debug/dri/0/wildcat_health
mkdir -p "$out"
cd /root/wildcat
fail() { dmesg > "$out/dmesg.failure"; sync; exit 1; }
test "$(cat /sys/module/wildcat_kms/parameters/auto_recover)" = Y
test "$(cat /sys/module/wildcat_kms/parameters/nofbdev)" = 1
pkill -x Xorg || true
for ((i=0; i<60; i++)); do
	pgrep -x Xorg >/dev/null || break
	sleep 0.5
done
pgrep -x Xorg >/dev/null && fail
dmesg -n 5
dmesg > "$out/dmesg.before"
gcc -shared -fPIC -O2 -Wall -Wextra -I/usr/include/libdrm \
	-o "$out/wc_busmaster_fault.so" "$src/tests/recovery/wc_busmaster_fault.c" -ldl
gcc -O2 -Wall -Wextra -I/usr/include/libdrm \
	-o "$out/wc_recovery_hold" "$src/tests/recovery/wc_recovery_hold.c" -ldrm
for t in wc2dupload wc3dtest wc2dtest; do
	sync
	timeout 120 ./$t > "$out/healthy-$t.log" 2>&1 || fail
done
/root/wildcat/probe/wcfbgrab-word "$out/healthy.ppm" 1920x1080
for t in wc2dupload wc3dtest wc2dtest; do
	case $t in wc2dupload) op=upload;; wc3dtest) op=submit;; *) op=2d;; esac
	mkfifo "$out/$t.fifo"
	exec 3<>"$out/$t.fifo"
	"$out/wc_recovery_hold" <&3 > "$out/$t-holder.log" 2>&1 &
	holder=$!
	for ((i=0; i<100; i++)); do
		grep -q READY "$out/$t-holder.log" && break
		sleep 0.1
	done
	grep -q READY "$out/$t-holder.log" || fail
	sync
	set +e
	WC_FAULT_OP=$op LD_PRELOAD="$out/wc_busmaster_fault.so" \
		timeout 120 ./$t > "$out/fault-$t.log" 2>&1
	rc=$?
	set -e
	echo "$t fault exit $rc"
	test "$rc" = 1 || fail
	grep -q 'FAULT: bus mastering disabled' "$out/fault-$t.log" || fail
	grep -q 'BAR left alone' "$out/fault-$t.log" || fail
	cat "$health" > "$out/$t-health.wedged"
	grep -q '^wedged 1' "$out/$t-health.wedged" || fail
	if /root/wildcat/probe/wcfbgrab-word "$out/forbidden-$t.ppm" 1920x1080 \
		> "$out/fault-$t-wcfbgrab.log" 2>&1; then fail; fi
	grep -q 'BAR left alone' "$out/fault-$t-wcfbgrab.log" || fail
	printf '\n' >&3
	wait "$holder" || fail
	exec 3>&-
	for ((i=0; i<120; i++)); do
		state=$(cat "$health")
		if grep -q '^wedged 0' <<< "$state" && \
		   grep -q '^recovering 0' <<< "$state"; then break; fi
		sleep 0.5
	done
	grep -q '^wedged 0' <<< "$state" || fail
	grep -q '^recovering 0' <<< "$state" || fail
	printf '%s\n' "$state" > "$out/$t-health.recovered"
	for check in wc2dupload wc3dtest wc2dtest; do
		sync
		timeout 120 ./$check > "$out/recovered-$t-$check.log" 2>&1 || fail
	done
	echo "PASS $t: submit and standalone BAR guards, then recovered oracles"
done
dmesg > "$out/dmesg.after"
sync
touch "$out/done"
