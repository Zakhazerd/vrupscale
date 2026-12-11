#!/bin/sh
# tools/ab/relay.sh <dir>: the gaze the app hands the DLL, end to end in the real app, without SteamVR, VRChat or
# VRCFaceTracking: the VRCFaceTracking relay and SteamVR's own eye tracking. Windows only (MSYS2 / Git Bash). Loopback only.
#   - build/vrupscale.exe starts as SteamVR starts it (--from-steamvr), against test/stub/openvr_stub.c (with an eye
#     tracker: STUB_FOVEATION), with a settings file that has the relay on and two free ports;
#   - tools/ab/relay_check.py plays VRCFaceTracking (OSC to the relay's port: bundles with avatar eye parameters,
#     and VRChat's own eyelid address) and VRChat (a socket on the port the relay passes everything on to), and
#     makes the DLL's mapping for the app's gaze (the channel's name + .gaze) as the DLL makes it;
#   - it checks that every packet reaches "VRChat" as it was sent, that the eyes arrive in the mapping, that SteamVR's
#     gaze arrives there while the DLL looks for the app's gaze (never while the relay writes, and not at all while the
#     DLL doesn't look), and that the app closes when the stand-in for SteamVR quits: 7 checks.
# Needs build/vrupscale.exe (build.sh), a C compiler for the stub (CC, as build.sh) and Python 3 (PYTHON).
# Like translate.sh it refuses to start while a vrupscale.exe is open.
set -u
. "$(dirname "$0")/common.sh"
[ $# -ge 1 ] || { sed -n '2,13p' "$0"; exit 2; }
[ "$VU_NATIVE" = 1 ] || { echo "relay.sh runs on Windows only"; exit 2; }
if tasklist //FI "IMAGENAME eq vrupscale.exe" //NH 2>/dev/null | grep -qi "vrupscale.exe"; then
  echo "vrupscale.exe is open: close it first (the app runs as one instance, so the test's copy would quit at once)"
  exit 2
fi
CC=${CC:-x86_64-w64-mingw32-gcc-win32}
PYTHON=${PYTHON:-python3}
APP=$VU_ROOT/build/vrupscale.exe
[ -f "$APP" ] || { echo "no $APP: run build.sh first" >&2; exit 1; }
rm -rf "$1" && mkdir -p "$1"
D=$(cd "$1" && pwd)
$CC -O1 -shared -o "$D/openvr_stub.dll" "$VU_ROOT/test/stub/openvr_stub.c" -static-libgcc || exit 1
$PYTHON "$VU_ROOT/tools/ab/relay_check.py" "$(ab_winpath "$D")" "$(ab_winpath "$APP")" "$(ab_winpath "$D/openvr_stub.dll")"
