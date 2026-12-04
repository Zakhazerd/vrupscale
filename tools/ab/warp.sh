#!/bin/sh
# tools/ab/warp.sh <dxgi.dll> <outdir> ["settings for A and B"] ["more for B", default depthWarp=1; none: nothing]:
# the warp scene (test/warp_test.inc): the pose scene's room at every refresh of a 75 Hz headset, a game at 45 fps,
# SteamVR's turn applied to what the eye draws sampled, against the truth at each refresh's display pose. Prints per
# region the refreshes that show a frame again and the first showings, steadiness, the worst 1% of the pixels, and what
# the DLL's warp did. A and B both need depth=alpha|headModel=pose for the warp (the default A settings).
#   MOVE="x y z" (cm/s), SWAY (cm, 0.5 Hz), TURN (deg/s), STICK (deg/s), WALK (cm/s), OBJV (cm/s), all as on a 2740 px
#   headset; HZ=75 FPS=45 REFRESHES=60 DEPTH_BITS=8 CB=map (update, offset, copy, ring, hidden: the table of frames read
#   on the GPU; none: no poses); NODEPTH=all|edge|toggle (alpha 255, no depth: every frame, a band round the picture, game
#   frames 8 to 15; near: 254 everywhere); TEXTURES=3 (an eye's last three frames at t0..t2); W=640 H=640 FACTOR=1.3;
#   with VRUPSCALE_TEST_DEFERRED=1: CB_LATCH=1 (cb3 written on the immediate context after the draw is recorded, as SteamVR
#   latches the headset's pose late; 2: an early version of it at the recording), CB_VR=1 (the table's ids as SteamVR's
#   below the display's rate: a frame shown again is the fallback's); EARLY=1 (with TEXTURES=3: a game frame's pixels are
#   in its texture a refresh before the table lists it and it is first shown; 2: the table lists it at that refresh too,
#   for a later one: its index names it and the shader takes the fallback, the frame on show; EARLY_LEAD=n refreshes);
#   CB_PLANE=d (m: SteamVR's warp at one plane, not turning only), CB1=init (cb1 made with its bytes and never written,
#   one for both eyes, as SteamVR's: the DLL reads it from the GPU)
# More, read by the harness itself (test/warp_test.inc's header lists them): VRUPSCALE_TEST_SEED, _TREMOR, _SHARPNESS, _OBJZ,
# _GAZE=1 (the temporal area follows a gaze that wanders over the picture).
set -u
. "$(dirname "$0")/common.sh"
[ $# -ge 2 ] || { sed -n '2,19p' "$0"; exit 2; }
D=$2
ab_prepare "$1" "$D"
export VRUPSCALE_TEST_ONLY=warp VRUPSCALE_TEST_MOVE="${MOVE:-0 0 0}" VRUPSCALE_TEST_SWAY=${SWAY:-0} VRUPSCALE_TEST_TURN=${TURN:-0} \
  VRUPSCALE_TEST_STICK=${STICK:-0} VRUPSCALE_TEST_WALK=${WALK:-0} VRUPSCALE_TEST_OBJV=${OBJV:-0} VRUPSCALE_TEST_HZ=${HZ:-75} \
  VRUPSCALE_TEST_FPS=${FPS:-45} VRUPSCALE_TEST_REFRESHES=${REFRESHES:-60} VRUPSCALE_TEST_DEPTH_BITS=${DEPTH_BITS:-8} \
  VRUPSCALE_TEST_CB=${CB:-map} VRUPSCALE_TEST_NODEPTH=${NODEPTH:-} VRUPSCALE_TEST_W=${W:-640} VRUPSCALE_TEST_H=${H:-640} VRUPSCALE_TEST_FACTOR=${FACTOR:-1.3} \
  VRUPSCALE_TEST_TEXTURES=${TEXTURES:-1} VRUPSCALE_TEST_CB_LATCH=${CB_LATCH:-0} VRUPSCALE_TEST_CB_VR=${CB_VR:-0} \
  VRUPSCALE_TEST_EARLY=${EARLY:-0} VRUPSCALE_TEST_EARLY_LEAD=${EARLY_LEAD:-1} VRUPSCALE_TEST_CB1=${CB1:-}
[ -n "${CB_PLANE:-}" ] && export VRUPSCALE_TEST_CB_PLANE=$CB_PLANE
export VRUPSCALE_TEST_EXTRA="$(printf '%s' "${3:-depth=alpha|headModel=pose|sharpHistory=1}" | tr '|' '\n')"
B=${4:-depthWarp=1}
[ "$B" = none ] && B=" "   # (a space: set, and nothing)
export VRUPSCALE_TEST_EXTRA2="$(printf '%s' "$B" | tr '|' '\n')"
# (UPSCALE="fxaa=after|sharpness=1": [upscale] lines for A and B; UPSCALE2: more for B)
export VRUPSCALE_TEST_UPSCALE="$(printf '%s' "${UPSCALE:-}" | tr '|' '\n')" VRUPSCALE_TEST_UPSCALE2="$(printf '%s' "${UPSCALE2:-}" | tr '|' '\n')"
ab_exe "$D" 3600
rc=$?
echo "exit $rc" >> "$D/out.txt"
sed -n '/^\[warp/,/^#warp,b/p' "$D/out.txt" | grep -v "^#warp"
grep "RESULT\|FAIL" "$D/out.txt"
exit $rc
