#!/bin/sh
# tools/ab/warp.sh <dxgi.dll> <outdir> ["settings for A and B"] ["more for B", default depthWarp=1; none: nothing]:
# the warp scene (test/warp_test.inc): the pose scene's room at every refresh of a 75 Hz headset, a game at 45 fps,
# SteamVR's turn applied to what the eye draws sampled, against the truth at each refresh's display pose. Prints per
# region the refreshes that show a frame again and the first showings, steadiness, the worst 1% of the pixels, and what
# the DLL's warp did. A and B both need depth=alpha|headModel=pose for the warp (the default A settings).
#   MOVE="x y z" (cm/s), SWAY (cm, 0.5 Hz), TURN (deg/s), STICK (deg/s), WALK (cm/s), OBJV (cm/s), all as on a 2740 px
#   headset; HZ=75 FPS=45 REFRESHES=60 DEPTH_BITS=8 CB=map (update, offset, copy, ring, hidden: the table of frames read
#   on the GPU; none: no poses); NODEPTH=all|edge|toggle (alpha 255, no depth: every frame, a band round the picture, game
#   frames 8 to 15); TEXTURES=3 (an eye's last three frames bound at t0..t2, as SteamVR binds them); W=640 H=640 FACTOR=1.3
# More, read by the harness itself (test/warp_test.inc's header lists them): VRUPSCALE_TEST_SEED, _TREMOR, _SHARPNESS.
set -u
. "$(dirname "$0")/common.sh"
[ $# -ge 2 ] || { sed -n '2,12p' "$0"; exit 2; }
D=$2
ab_prepare "$1" "$D"
export VRUPSCALE_TEST_ONLY=warp VRUPSCALE_TEST_MOVE="${MOVE:-0 0 0}" VRUPSCALE_TEST_SWAY=${SWAY:-0} VRUPSCALE_TEST_TURN=${TURN:-0} \
  VRUPSCALE_TEST_STICK=${STICK:-0} VRUPSCALE_TEST_WALK=${WALK:-0} VRUPSCALE_TEST_OBJV=${OBJV:-0} VRUPSCALE_TEST_HZ=${HZ:-75} \
  VRUPSCALE_TEST_FPS=${FPS:-45} VRUPSCALE_TEST_REFRESHES=${REFRESHES:-60} VRUPSCALE_TEST_DEPTH_BITS=${DEPTH_BITS:-8} \
  VRUPSCALE_TEST_CB=${CB:-map} VRUPSCALE_TEST_NODEPTH=${NODEPTH:-} VRUPSCALE_TEST_W=${W:-640} VRUPSCALE_TEST_H=${H:-640} VRUPSCALE_TEST_FACTOR=${FACTOR:-1.3} \
  VRUPSCALE_TEST_TEXTURES=${TEXTURES:-1}
export VRUPSCALE_TEST_EXTRA="$(printf '%s' "${3:-depth=alpha|headModel=pose|sharpHistory=1}" | tr '|' '\n')"
B=${4:-depthWarp=1}
[ "$B" = none ] && B=" "   # (a space: set, and nothing)
export VRUPSCALE_TEST_EXTRA2="$(printf '%s' "$B" | tr '|' '\n')"
ab_exe "$D" 3600
rc=$?
echo "exit $rc" >> "$D/out.txt"
sed -n '/^\[warp/,/^#warp,b/p' "$D/out.txt" | grep -v "^#warp"
grep "RESULT\|FAIL" "$D/out.txt"
exit $rc
