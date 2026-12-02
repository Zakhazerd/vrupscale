#!/bin/sh
# tools/ab/oracle.sh <dxgi.dll> <outdir> <bits> ["extra [temporal] settings"]: the pose scene (pose.sh) with the
# scene's truth in place of parts of the pipeline, to see what each part costs. A runs the DLL as it is, B the same
# settings with REFINE and ACCUM compiled with ORACLE=<bits> (shaders/temporal.hlsl; tools/ab/variant.sh) and the
# truth per output pixel from the harness:
#   1   each pixel's true motion in place of the estimated one (rated as any motion is)
#   3   and whether its point was seen last frame, in place of the motion's confidence
#   11  and history neither clipped to the frame's colours nor dropped for lying outside them
#   7, 15  as 3 and 11 with the game's camera jittered and the jitter known (set JITTER=1 JITTER_N=8: only B gets
#       the jittered frames; the truth is the unjittered camera's)
# Environment as pose.sh's (TURN, PARALLAX, POSES, W, H, FACTOR, FRAMES ...), and the harness's own, which both
# scripts pass through: VRUPSCALE_TEST_SEED, _TREMOR, _SHARPNESS, _IPD, _DUMP, _IDEAL (the reference: the last N
# frames put together with the true geometry, "8:0.3,16:0.3"; test/pose_test.inc lists them all).
# The compiler: as tools/shaders.sh (D3DCOMPILER=C:/Windows/System32/d3dcompiler_47.dll CXX=g++ on Windows).
set -u
[ $# -ge 3 ] || { sed -n '2,15p' "$0"; exit 2; }
HERE=$(dirname "$0")
D=$2
BITS=$3
V="$D.var"
rm -rf "$V"
L=""
for s in T_REFINE T_REFINE_G T_REFINE_H T_REFINE_G_H T_REFINE_D T_REFINE_G_D; do L="$L $s+ORACLE=$BITS"; done
for s in T_ACCUM T_ACCUML3 T_ACCUMD T_ACCUML3D; do for x in X0 X1 X2; do L="$L ${s}_$x+ORACLE=$BITS"; done; done
sh "$HERE/variant.sh" "$V" $L > "$V.log" 2>&1 || { cat "$V.log"; exit 1; }
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) VW=$(cygpath -w "$V") ;;
  *) VW=$(printf 'Z:%s' "$(readlink -f "$V" | sed 's#/#\\#g')") ;;
esac
export VRUPSCALE_TEST_OVERRIDES="$VW" VRUPSCALE_TEST_ORACLE=1
if [ "${JITTER:-0}" != 0 ]; then
  export VRUPSCALE_TEST_JITTER=$JITTER VRUPSCALE_TEST_JITTER_N=${JITTER_N:-8} VRUPSCALE_TEST_JITTER_MODE=cam
fi
sh "$HERE/pose.sh" "$1" "$D" "${4:-}" none
