#!/bin/sh
# q3perf.sh -- q3presentbench command prefix for a whole-process perf profile.
set -eu

: "${Q3_PERF_DATA:?set Q3_PERF_DATA to the output perf.data path}"
exec perf record -q -F 99 -g -o "$Q3_PERF_DATA" -- "$@"
