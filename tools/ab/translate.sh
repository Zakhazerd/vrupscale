#!/bin/sh
# tools/ab/translate.sh <dxgi.dll> <dir>: the app's translation end to end, without SteamVR and
# without the internet. Windows only (MSYS2 / Git Bash): it reads with Windows' English OCR.
#   - test/fake_compositor.cpp shows signs with text through that DLL (test/text_scene.inc): two
#     signs, the second one changed, none, the signs again, and Ctrl+F11 "pressed" (translation off);
#   - build/vrupscale.exe reads and "translates" them, with test/stub/openvr_stub.c standing in for
#     SteamVR and test/fake_deepl.py for DeepL (it answers a text in capitals between << >>);
#   - tools/ab/translate_check.py compares what the app sent, drew and placed with the scene.
# Needs build/vrupscale.exe, build/selftest.exe (build.sh, tools/ab/build-test.sh), a C compiler for
# the stub (CC, as build.sh) and Python 3 (PYTHON). FACTOR=1.3 upscales the scene (default 1.0),
# SECONDS_ON=n the length (default 36), VRUPSCALE_TEST_DEFERRED=1 draws through command lists,
# HEAD="x y z yaw" puts the head elsewhere (metres, degrees to the left; default "0 1.6 0 0").
# VRUPSCALE_TEST_TEXT_SCENE=unsteady shows signs that read differently from capture to capture;
# VRUPSCALE_TEST_TEXT_SCENE=turning shows signs that stand still while the head swings (SWING="degrees
# ms", default "8 2500"; a game frame every FRAME_MS, default 45): the labels must stand still too,
# placed with the pose each captured frame was rendered with. RECORDS=late: the stub hands out a
# frame's record a frame late. POSE=guess|after|counted|before|compositor: [translate] poseFrame.
# CB=map (default; update, offset, copy, ring, hidden: the table of frames copied from a buffer the DLL doesn't see
# written, as in the headset, which it then reads back from the GPU for the captures): the compositor's own record of each frame is in its distortion
# shader's constant buffers at the eye draws, the DLL reads it at each capture and the app places the
# texts with it; CB=0: no such buffers, and the app finds the frames' poses among SteamVR's records.
# CB_LATE=1 (the turning scene): the buffers are a frame off, which the app must find out.
# RAW="x y z yaw": the stub's raw tracking space, and the buffers' poses are in it.
# ALPHA=1 (the first scene): depth in the pictures' alpha and [temporal] depth=alpha, with a right
# eye's picture that tells the distances wrongly: the app must take them from the alpha.
# SET="section.key=value;..." adds settings to the run's settings file (upscale.mode=fsr).
set -u
. "$(dirname "$0")/common.sh"
[ $# -ge 2 ] || { sed -n '2,12p' "$0"; exit 2; }
[ "$VU_NATIVE" = 1 ] || { echo "translate.sh runs on Windows only (it needs Windows' text recognition)"; exit 2; }
# The app runs as one instance: with a vrupscale.exe already open, the test's copy would quit at once.
if tasklist //FI "IMAGENAME eq vrupscale.exe" //NH 2>/dev/null | grep -qi "vrupscale.exe"; then
  echo "vrupscale.exe is open: close it first (the app runs as one instance, so the test's copy would quit at once)"
  exit 2
fi
CC=${CC:-x86_64-w64-mingw32-gcc-win32}
PYTHON=${PYTHON:-python3}
FACTOR=${FACTOR:-1.0}
LEN=${SECONDS_ON:-36}
HEAD=${HEAD:-0 1.6 0 0}
APP=$VU_ROOT/build/vrupscale.exe
[ -f "$APP" ] || { echo "no $APP: run build.sh first" >&2; exit 1; }
# the stub's head: still, but for the turning scene, where it swings as the scene's does (by the clock)
export STUB_TURN=0 STUB_HEAD="$HEAD"
export VRUPSCALE_TEST_TEXT_CB="${CB:-map}" VRUPSCALE_TEST_TEXT_CB_LATE="${CB_LATE:-0}"
unset STUB_SWING STUB_RECORDS_LATE STUB_RAW
[ -n "${RAW:-}" ] && export STUB_RAW="$RAW"
if [ "${VRUPSCALE_TEST_TEXT_SCENE:-}" = turning ]; then
  grep -q STUB_SWING "$VU_ROOT/test/stub/openvr_stub.c" || { echo "the turning scene needs the stub's swinging head (STUB_SWING), which test/stub/openvr_stub.c doesn't have"; exit 2; }
  export STUB_SWING="${SWING:-8 2500}" STUB_FRAME_MS="${FRAME_MS:-45}"
  [ "${RECORDS:-}" = late ] && export STUB_RECORDS_LATE=1
fi
POSESET=${POSE:+;translate.poseFrame=$POSE}${SET:+;$SET}
if [ "${ALPHA:-}" = 1 ]; then
  export VRUPSCALE_TEST_TEXT_ALPHA=1
  POSESET="$POSESET;temporal.depth=alpha"
else
  unset VRUPSCALE_TEST_TEXT_ALPHA
fi
D=$2
ab_prepare "$1" "$D"
D=$(cd "$D" && pwd)
mkdir -p "$D/pics"
$CC -O1 -shared -o "$D/openvr_stub.dll" "$VU_ROOT/test/stub/openvr_stub.c" -static-libgcc || exit 1
: > "$D/steamvr.flag"

PORT=$((20000 + $$ % 20000))
KEY=00000000-test-test-test-000000000000:fx   # (not a real key: it only ever goes to the stand-in)
CH="Local\\vrupscale.control.test.translate.$$"
$PYTHON "$VU_ROOT/test/fake_deepl.py" $PORT "$(ab_winpath "$D")\\deepl.log" &
DEEPL=$!

export VRUPSCALE_CONTROL="$CH" VRUPSCALE_TEST_SERVE=$LEN VRUPSCALE_TEST_SERVE_TEXT=1
export VRUPSCALE_TEST_SERVE_SET="upscale.upscaleFactor=$FACTOR;translate.enabled=1;translate.source=en-US;translate.target=ja;translate.deeplKey=$KEY;translate.captureSize=1024;app.checkUpdates=0;app.manageResolution=0$POSESET"
ab_exe "$D" 180 &
COMP=$!
i=0
while [ $i -lt 120 ] && ! grep -q "serving text" "$D/out.txt" 2>/dev/null; do sleep 0.25; i=$((i + 1)); done
grep -q "serving text" "$D/out.txt" 2>/dev/null || { echo "the compositor stand-in didn't start:"; tail -5 "$D/out.txt"; kill $DEEPL 2>/dev/null; exit 1; }

(
  export VRUPSCALE_TEST_OPENVR="$(ab_winpath "$D/openvr_stub.dll")" VRUPSCALE_TEST_STEAMVR_FLAG="$(ab_winpath "$D/steamvr.flag")"
  export STUB_LOG="$(ab_winpath "$D")\\stub.log" STUB_LOG_TIME=1 STUB_DUMP_DIR="$(ab_winpath "$D/pics")" STUB_QUIT_FILE="$(ab_winpath "$D")\\quit"
  export STUB_OVERLAY_HIDDEN=1 VRUPSCALE_DEEPL_URL="http://127.0.0.1:$PORT" VRUPSCALE_TRANSLATE_LOG="$(ab_winpath "$D")\\translate.log"
  "$APP" --settings "$(ab_winpath "$D")\\vrupscale.ini" --channel "$CH" --from-steamvr &
  app=$!
  cat "/proc/$app/winpid" > "$D/app.pid" 2>/dev/null   # (its Windows process id, for the cleanup below)
  wait $app
  echo "app exit $?" >> "$D/out.txt"
) &
APPSH=$!
wait $COMP
: > "$D/quit"   # "SteamVR" asks the app to quit
i=0
while [ $i -lt 80 ] && ! grep -q "app exit" "$D/out.txt"; do sleep 0.25; i=$((i + 1)); done
if ! grep -q "app exit" "$D/out.txt"; then   # (only the test's own copy: never another vrupscale.exe)
  echo "the app didn't close when asked"
  [ -s "$D/app.pid" ] && taskkill //F //PID "$(cat "$D/app.pid")" > /dev/null 2>&1
fi
wait $APPSH 2>/dev/null
kill $DEEPL 2>/dev/null
RECORDS="${RECORDS:-}" POSE="${POSE:-}" $PYTHON "$VU_ROOT/tools/ab/translate_check.py" "$D" "$KEY" $HEAD
