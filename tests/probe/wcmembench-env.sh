#!/bin/sh
# Isolate BAR0 from fbcon writes for wcmembench, then restore the console even
# when the benchmark fails or is interrupted.  Use this as the outer wrapper
# around benchlock.sh so console-switch messages precede its dmesg baseline.
set -eu

cursor=/sys/class/graphics/fbcon/cursor_blink
vt=/sys/class/vtconsole/vtcon1/bind
old_cursor=$(cat "$cursor")
old_vt=$(cat "$vt")

restore_console()
{
	printf '%s\n' "$old_vt" >"$vt"
	printf '%s\n' "$old_cursor" >"$cursor"
}

trap restore_console EXIT HUP INT TERM
printf '0\n' >"$cursor"
printf '0\n' >"$vt"
# Unbinding fbcon can leave its last shadow upload queued.  Let that drain
# before wcmembench snapshots BAR0, otherwise row one can change mid-compare.
sleep 2
"$@"
