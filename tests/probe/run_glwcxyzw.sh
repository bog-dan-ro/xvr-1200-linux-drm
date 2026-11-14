#!/bin/sh
# X up; run under benchlock/gaterun. A new tag preserves every image and log.
set -eu
tag=${1:?tag}
out=/root/work/glwcxyzw-$tag
mkdir "$out"
mesa_run=${MESA_RUN:-/root/wildcat/bench/mesa-run.sh}
export DISPLAY=${DISPLAY:-:1}
for arm in native vertex-control software; do
	case $arm in
		native) native=1; xyzw=1 ;;
		vertex-control) native=1; xyzw=0 ;;
		software) native=0; xyzw=0 ;;
	esac
	WILDCAT_NATIVE=$native WILDCAT_XYZW=$xyzw WILDCAT_TRACE=0 \
		"$mesa_run" /root/wildcat/probe/glwcxyzw "$out/$arm" > "$out/$arm.log" 2>&1
	grep -aq 'PASS: all XYZW cases captured' "$out/$arm.log"
done
grep -aE 'native homogeneous XYZW: 9 draws$' "$out/native.log"
if grep -aqE 'DRAW rejected|softpipe divert|DROPPED.*[=][1-9]' "$out/native.log"; then
	echo 'FAIL: XYZW native run dropped or diverted work'
	exit 1
fi
python3 /root/wildcat/tests/probe/compare_glwcxyzw.py "$out/native" \
	"$out/vertex-control" "$out/software"
echo "PASS: native XYZW pixels/depth and both controls ($out)"
