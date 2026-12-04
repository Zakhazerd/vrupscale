#!/bin/sh
# tools/ab/depth.sh <dxgi.dll> <outdir> ["extra [temporal] settings, '|' between lines"]: depth from alpha.
# The depth scene (panels at several distances in front of the world, the head moving sideways as
# well as turning, inverse depth in the eye texture's alpha) through FSR 1, temporal, and temporal with
# [temporal] depth=alpha; prints the table per region (far, near, edges, revealed, object, steadiness).
#   PARALLAX=1 (sideways head movement scale: 5 is about walking); MOTION=1 (turning scale);
#   W=400 H=440 FACTOR=1.3 FRAMES=24; VRUPSCALE_TEST_SEED (the head's path, 777) is read by the harness itself
set -u
. "$(dirname "$0")/common.sh"
[ $# -ge 2 ] || { sed -n '2,7p' "$0"; exit 2; }
D=$2
ab_prepare "$1" "$D"
export VRUPSCALE_TEST_ONLY=depth VRUPSCALE_TEST_PARALLAX=${PARALLAX:-1} VRUPSCALE_TEST_MOTION=${MOTION:-1} \
  VRUPSCALE_TEST_W=${W:-400} VRUPSCALE_TEST_H=${H:-440} VRUPSCALE_TEST_FACTOR=${FACTOR:-1.3} VRUPSCALE_TEST_FRAMES=${FRAMES:-24}
export VRUPSCALE_TEST_EXTRA="$(printf '%s' "${3:-}" | tr '|' '\n')"
ab_exe "$D" 3600
rc=$?
echo "exit $rc" >> "$D/out.txt"
grep -A10 "^\[depth" "$D/out.txt"
grep "RESULT\|FAIL" "$D/out.txt"
exit $rc
