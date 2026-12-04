#!/bin/sh
# tools/ab/pose.sh <dxgi.dll> <outdir> ["extra [temporal] settings for A and B"] ["more for B", default depth=alpha; none: nothing]:
# the pose scene, a room in 3D seen through a Bigscreen Beyond 2e's projection with the head turning and
# moving as in VR (test/pose_test.inc), through FSR 1, temporal with the first settings (A) and with both (B;
# where both set a key, B's own wins); prints the table per region (room, panels, edges, revealed, object,
# steadiness, the two eyes) and the motion per cell of eye 0 against the true motion.
#   TURN=0.5 (degrees per frame), PARALLAX=0.3 (cm per frame sideways), STICK=0 (degrees per frame turned
#   with the stick), MEASURE=1 (centred part measured), POSES=0 (1: the head poses go to the DLL),
#   POSE_LAG=0 (1: one frame late), POSE_RACE=0 (each frame's pose a frame late with this chance),
#   CB= (map, update, offset, copy, ring or hidden (cb2 copied from a buffer written past the DLL): SteamVR's distortion shader's constant buffers at the eye draws, for
#   [temporal] poseSource; CB_FALLBACK=1 its table's index stale, CB_TRANSPOSE=1 its matrices transposed; with
#   VRUPSCALE_TEST_DEFERRED=1: CB_LATCH=1 cb3 written on the immediate context after the draw is recorded, as SteamVR
#   latches the headset's pose late (2: an early version of it at the recording), CB_VR=1 the table's ids as SteamVR's
#   below the display's rate),
#   WINDOW=1 (SteamVR's VR View first: both eyes over a window before the eye draws; 2: in the first eye draw's
#   command list), NODEPTH=all|edge|toggle (alpha 255, no depth: every frame, a band round the picture, frames 8 to 15; near: 254 everywhere);
#   W=640 H=640 FACTOR=1.3 FRAMES=24; UPSCALE="fxaa=after|sharpness=1" ([upscale] lines for A and B), UPSCALE2 (more for B);
#   DEV2=1 (the DLL's stats lines every second, then the whole scene once more on a device made anew: POSE's counts in
#   the stats lines must be counts, each device's own); BACKDROP=1 (a texture of SteamVR's own, not an eye's, over a
#   whole target before each frame: with frames in B's settings, it must keep none)
# More, read by the harness itself (test/pose_test.inc's header lists them): VRUPSCALE_TEST_SEED, _TREMOR,
# _SHARPNESS, _IPD, _JITTER (with _JITTER_N, _JITTER_MODE), _DUMP, _IDEAL (the reference), _EXPORT / _EVAL / _NORUN
# (other upscalers), _OVERRIDES / _ORACLE (variants of the DLL's shaders and the truth: tools/ab/oracle.sh),
# _GAZE=1 (the temporal area follows a gaze that wanders over the picture), _POSE_PAUSE=1 (with POSES=1: none sent while
# the DLL says the compositor's poses serve, as the app does since 2026-12-03), _CB_BREAK=n (the compositor's refused from
# B's frame n on).
set -u
. "$(dirname "$0")/common.sh"
[ $# -ge 2 ] || { sed -n '2,26p' "$0"; exit 2; }
D=$2
ab_prepare "$1" "$D"
export VRUPSCALE_TEST_ONLY=pose VRUPSCALE_TEST_TURN=${TURN:-0.5} VRUPSCALE_TEST_PARALLAX=${PARALLAX:-0.3} \
  VRUPSCALE_TEST_STICK=${STICK:-0} VRUPSCALE_TEST_MEASURE=${MEASURE:-1} VRUPSCALE_TEST_POSES=${POSES:-0} \
  VRUPSCALE_TEST_POSE_LAG=${POSE_LAG:-0} VRUPSCALE_TEST_POSE_RACE=${POSE_RACE:-0} VRUPSCALE_TEST_CB=${CB:-} \
  VRUPSCALE_TEST_CB_FALLBACK=${CB_FALLBACK:-0} VRUPSCALE_TEST_CB_TRANSPOSE=${CB_TRANSPOSE:-0} \
  VRUPSCALE_TEST_CB_LATCH=${CB_LATCH:-0} VRUPSCALE_TEST_CB_VR=${CB_VR:-0} \
  VRUPSCALE_TEST_POSE_WINDOW=${WINDOW:-0} VRUPSCALE_TEST_NODEPTH=${NODEPTH:-} VRUPSCALE_TEST_W=${W:-640} \
  VRUPSCALE_TEST_H=${H:-640} VRUPSCALE_TEST_FACTOR=${FACTOR:-1.3} VRUPSCALE_TEST_FRAMES=${FRAMES:-24} \
  VRUPSCALE_TEST_DEV2=${DEV2:-0} VRUPSCALE_TEST_BACKDROP=${BACKDROP:-0}
export VRUPSCALE_TEST_EXTRA="$(printf '%s' "${3:-}" | tr '|' '\n')"
B=${4:-depth=alpha}
[ "$B" = none ] && B=" "   # (a space: set, and nothing)
export VRUPSCALE_TEST_EXTRA2="$(printf '%s' "$B" | tr '|' '\n')"
export VRUPSCALE_TEST_UPSCALE="$(printf '%s' "${UPSCALE:-}" | tr '|' '\n')" VRUPSCALE_TEST_UPSCALE2="$(printf '%s' "${UPSCALE2:-}" | tr '|' '\n')"
ab_exe "$D" 3600
rc=$?
echo "exit $rc" >> "$D/out.txt"
sed -n '/^\[pose/,/^#pose/p' "$D/out.txt" | grep -v "^#pose"
grep "reference\|RESULT\|FAIL" "$D/out.txt"
exit $rc
