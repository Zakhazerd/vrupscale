#!/bin/sh
# tools/ab/speech.sh <dir>: the app's captions for speech end to end, without SteamVR, without the speech
# runtime and its model, and without the internet. Windows only (MSYS2 / Git Bash).
#   - a sound file stands in for the game's sound (VRUPSCALE_SPEECH_WAV): a tone, nine seconds of silence,
#     a tone again;
#   - test/fake_speech.py stands in for the speech runtime: it "hears" a short conversation in that sound
#     (tools/ab/speech_check.py has its script), test/fake_deepl.py for DeepL (it answers a text in capitals
#     between << >>), and test/stub/openvr_stub.c for SteamVR;
#   - build/vrupscale.exe listens, has the sentences translated and shows the caption bar;
#   - tools/ab/speech_check.py compares what the app sent, asked and showed with the script.
# Needs build/vrupscale.exe (build.sh), a C compiler for the stub (CC, as build.sh) and Python 3 (PYTHON).
# Put <dir> on C: (see translate.sh). Like translate.sh it refuses to start while a vrupscale.exe is open.
set -u
. "$(dirname "$0")/common.sh"
[ $# -ge 1 ] || { sed -n '2,13p' "$0"; exit 2; }
[ "$VU_NATIVE" = 1 ] || { echo "speech.sh runs on Windows only"; exit 2; }
if tasklist //FI "IMAGENAME eq vrupscale.exe" //NH 2>/dev/null | grep -qi "vrupscale.exe"; then
  echo "vrupscale.exe is open: close it first (the app runs as one instance, so the test's copy would quit at once)"
  exit 2
fi
CC=${CC:-x86_64-w64-mingw32-gcc-win32}
PYTHON=${PYTHON:-python3}
APP=$VU_ROOT/build/vrupscale.exe
[ -f "$APP" ] || { echo "no $APP: run build.sh first" >&2; exit 1; }
rm -rf "$1" && mkdir -p "$1/pics"
D=$(cd "$1" && pwd)
$CC -O1 -shared -o "$D/openvr_stub.dll" "$VU_ROOT/test/stub/openvr_stub.c" -static-libgcc || exit 1
: > "$D/steamvr.flag"
$PYTHON "$VU_ROOT/tools/ab/speech_check.py" --make "$D" || exit 1   # the sound file and the stand-in's script

DEEPL_PORT=$((20000 + $$ % 20000))
SPEECH_PORT=$((DEEPL_PORT + 1))
KEY=00000000-test-test-test-000000000000:fx   # (not a real key: it only ever goes to the stand-in)
CH="Local\\vrupscale.control.test.speech.$$"
$PYTHON "$VU_ROOT/test/fake_deepl.py" $DEEPL_PORT "$(ab_winpath "$D")\\deepl.log" &
DEEPL=$!
$PYTHON "$VU_ROOT/test/fake_speech.py" $SPEECH_PORT "$(ab_winpath "$D")\\speech_server.log" "$(ab_winpath "$D")\\script.json" &
SPEECH=$!
printf '[upscale]\r\nenabled=0\r\n[app]\r\ncheckUpdates=0\r\nmanageResolution=0\r\n[translate]\r\nenabled=0\r\nsource=en-US\r\ntarget=ja\r\ndeeplKey=%s\r\n[speech]\r\nenabled=1\r\n' "$KEY" > "$D/vrupscale.ini"
i=0
while [ $i -lt 40 ] && ! grep -q listening "$D/speech_server.log" 2>/dev/null; do sleep 0.25; i=$((i + 1)); done

(
  export VRUPSCALE_TEST_OPENVR="$(ab_winpath "$D/openvr_stub.dll")" VRUPSCALE_TEST_STEAMVR_FLAG="$(ab_winpath "$D/steamvr.flag")"
  export STUB_LOG="$(ab_winpath "$D")\\stub.log" STUB_LOG_TIME=1 STUB_DUMP_DIR="$(ab_winpath "$D/pics")" STUB_QUIT_FILE="$(ab_winpath "$D")\\quit"
  export STUB_OVERLAY_HIDDEN=1 VRUPSCALE_DEEPL_URL="http://127.0.0.1:$DEEPL_PORT" VRUPSCALE_SPEECH_URL="ws://127.0.0.1:$SPEECH_PORT"
  export VRUPSCALE_SPEECH_WAV="$(ab_winpath "$D")\\sound.wav" VRUPSCALE_SPEECH_LOG="$(ab_winpath "$D")\\speech.log"
  "$APP" --settings "$(ab_winpath "$D")\\vrupscale.ini" --channel "$CH" --from-steamvr &
  app=$!
  cat "/proc/$app/winpid" > "$D/app.pid" 2>/dev/null   # (its Windows process id, for the cleanup below)
  wait $app
  echo "app exit $?" >> "$D/out.txt"
) &
APPSH=$!
sleep ${SECONDS_ON:-31}
: > "$D/quit"   # "SteamVR" asks the app to quit
i=0
while [ $i -lt 80 ] && ! grep -q "app exit" "$D/out.txt" 2>/dev/null; do sleep 0.25; i=$((i + 1)); done
if ! grep -q "app exit" "$D/out.txt" 2>/dev/null; then   # (only the test's own copy: never another vrupscale.exe)
  echo "the app didn't close when asked"
  [ -s "$D/app.pid" ] && taskkill //F //PID "$(cat "$D/app.pid")" > /dev/null 2>&1
fi
wait $APPSH 2>/dev/null
kill $DEEPL $SPEECH 2>/dev/null
$PYTHON "$VU_ROOT/tools/ab/speech_check.py" "$D" "$KEY"
