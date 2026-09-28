#!/bin/sh
# bqs_leakwatch.sh -- sample what can accumulate inside one long B.QS session,
# every INTERVAL seconds, until B.QS exits.
#
#   usage: bqs_leakwatch.sh <out-file> [interval]
#
# Columns: time, B.QS RSS and peak RSS (KiB), its open descriptors and
# threads, Xwayland's RSS, the texture pool in use (bytes), and the kernel's
# Shmem (GEM buffers are shmem) and Slab (KiB).  A value that only grows across
# a session that keeps opening and closing windows is the leak.
#
# Reads /proc, the sysfs pool counter (a software counter under dma_mutex) and
# /proc/meminfo only -- never a debugfs file that reads the card's registers,
# because this runs for hours and may outlive a wedge.
set -u
out=${1:?output file}
interval=${2:-30}
pool=/sys/class/drm/card0/device/mem_info_vram_used

rss() { awk -v k="$2" '$1 == k":" {print $2}' "/proc/$1/status" 2>/dev/null; }

bqs=$(pgrep -x bqs | head -1)
[ -n "$bqs" ] || { echo "no bqs running"; exit 1; }
printf '%-8s %9s %9s %5s %4s %9s %11s %8s %8s\n' time bqs_rss bqs_hwm fds thr xwl_rss pool_bytes shmem slab > "$out"
while kill -0 "$bqs" 2>/dev/null; do
	xwl=$(pgrep -x Xwayland | head -1)
	printf '%-8s %9s %9s %5s %4s %9s %11s %8s %8s\n' "$(date +%H:%M:%S)" \
		"$(rss "$bqs" VmRSS)" "$(rss "$bqs" VmHWM)" \
		"$(ls "/proc/$bqs/fd" 2>/dev/null | wc -l)" \
		"$(ls "/proc/$bqs/task" 2>/dev/null | wc -l)" \
		"$( [ -n "$xwl" ] && rss "$xwl" VmRSS || echo -)" \
		"$(cat "$pool" 2>/dev/null || echo -)" \
		"$(awk '$1 == "Shmem:" {print $2}' /proc/meminfo)" \
		"$(awk '$1 == "Slab:" {print $2}' /proc/meminfo)" >> "$out"
	sleep "$interval"
done
echo "bqs $bqs exited at $(date +%H:%M:%S)" >> "$out"
