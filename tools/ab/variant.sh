#!/bin/sh
# tools/ab/variant.sh <out dir> NAME[+DEF=VALUE[;DEF=VALUE...]] ...: compiles variants of the DLL's compute shaders
# that are not in src/gen/shaders.bin, for the test harness: permutation NAME of src/permutations.h with more
# defines, into <out dir>/NAME.cso (tools/compile_variant.cpp). The harness gives every .cso in the folder that
# VRUPSCALE_TEST_OVERRIDES names to the DLL in place of its own shader (the pose scene's B run; see pose.sh).
#   sh tools/ab/variant.sh build/or3 "T_REFINE+ORACLE=3" "T_ACCUM_X1+ORACLE=3"
# The compiler: as tools/shaders.sh (D3DCOMPILER=C:/Windows/System32/d3dcompiler_47.dll on Windows; Wine on Linux).
set -eu
[ $# -ge 2 ] || { sed -n '2,8p' "$0"; exit 2; }
cd "$(dirname "$0")/../.."
OUT=$1
shift
CXX=${CXX:-x86_64-w64-mingw32-g++-win32}
mkdir -p build/shadertool "$OUT"
if [ ! -f build/shadertool/compile_variant.exe ] || [ tools/compile_variant.cpp -nt build/shadertool/compile_variant.exe ] ||
   [ src/permutations.h -nt build/shadertool/compile_variant.exe ]; then
  $CXX -O1 -std=c++17 -D__USE_MINGW_ANSI_STDIO=1 -Isrc tools/compile_variant.cpp -o build/shadertool/compile_variant.exe -static -s
fi
[ -f build/shadertool/d3dcompiler_47.dll ] || cp "${D3DCOMPILER:-tools/d3dcompiler_47.dll}" build/shadertool/
if [ "$(uname -s)" = "Linux" ]; then
  RUN="${WINE:-$(command -v wine64 || command -v wine || true)}"
  [ -n "$RUN" ] || { echo "no Wine: run tools/ab/setup-wine.sh" >&2; exit 1; }
  export WINEDEBUG=${WINEDEBUG:--all}
  [ -n "${WINEPREFIX:-}" ] || [ ! -d "$HOME/.cache/vrupscale/wine" ] || export WINEPREFIX="$HOME/.cache/vrupscale/wine"
  to_win() { printf 'Z:%s' "$(readlink -f "$1" | sed 's#/#\\#g')"; }
  $RUN build/shadertool/compile_variant.exe "$(to_win shaders)" "$(to_win third_party/ffx)" "$(to_win "$OUT")" "$@"
else
  build/shadertool/compile_variant.exe shaders third_party/ffx "$OUT" "$@"
fi
