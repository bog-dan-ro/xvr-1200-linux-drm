#!/bin/sh
# Controlled, exclusive dual-head gate. Restore default topology on every
# healthy exit. A wedge stops here: save RAM logs and reboot, never reload.
set -eu
if [ "${BENCHLOCK_HELD:-}" != 1 ]; then
	exec env BENCHLOCK_HELD=1 flock -n /var/lock/wildcat-bench.lock "$0" "$@"
fi
KO=/root/wildcat/wildcat_kms.ko
PARAMS='indirect_exec=1 present_copy=1 zs_readback_explicit=1 target_switch_queued=1'
healthy() {
	python3 - <<'PY'
from pathlib import Path
s=Path('/sys/kernel/debug/dri/0/wildcat_health').read_text()
assert 'wedged 0\n' in s and 'recovering 0\n' in s, s
PY
}
for name in Xorg bqs weston ioquake3 quake2 piglit perf; do
	if pgrep -x "$name" >/dev/null; then
		echo "REFUSED: $name is running"
		exit 1
	fi
done
healthy
if [ "$(cat /sys/module/wildcat_kms/parameters/dual_head)" != N ]; then
	echo 'REFUSED: start from the normal single-head development runtime'
	exit 1
fi
restore() {
	rc=$?
	trap - EXIT INT TERM
	if [ -d /sys/module/wildcat_kms ]; then
		if ! healthy; then
			sync
			dmesg > "/tmp/dualhead-wedged-${1:-run}.dmesg"
			echo 'STOP: wedged; no hardware diagnostics or reload. Save serial and reboot.'
			exit 1
		fi
		sync
		rmmod wildcat_kms || exit 1
	fi
	# shellcheck disable=SC2086
	insmod "$KO" $PARAMS dual_head=0 || exit 1
	healthy || exit 1
	[ "$(cat /sys/module/wildcat_kms/parameters/dual_head)" = N ] || exit 1
	sync
	exit "$rc"
}
trap restore EXIT
trap 'exit 1' INT TERM
sync
rmmod wildcat_kms
# shellcheck disable=SC2086
insmod "$KO" $PARAMS dual_head=1
healthy
[ "$(cat /sys/module/wildcat_kms/parameters/dual_head)" = Y ]
/root/wildcat/wcdual
healthy
echo 'PASS: dual head; returning to default off'
