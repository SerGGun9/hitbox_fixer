#!/bin/sh
# Builds hitbox_fix_mm.dll for Windows on Linux: python3 with ziglang (pip install ziglang), cmake, ninja.
# Usage: tools/zig-win32/build.sh [build dir]; the dll lands in <build dir>/bin/hitbox_fix_mm_i386.dll
set -e
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../.." && pwd)
out=${1:-$src/build-win32}
mkdir -p "$out/shim"
out=$(cd "$out" && pwd)

# the sources include Windows.h and SDKDDKVer.h, mingw ships them in lower case
inc=$(python3 -c 'import ziglang, os; print(os.path.dirname(ziglang.__file__))')/lib/libc/include/any-windows-any
ln -sf "$inc/windows.h" "$out/shim/Windows.h"
ln -sf "$inc/sdkddkver.h" "$out/shim/SDKDDKVer.h"

# hbf-x86.def exports GiveFnptrsToDll undecorated, as metamod looks it up
cmake -S "$src" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$here/toolchain.cmake" \
  -DCMAKE_C_FLAGS="-Wno-date-time" \
  -DCMAKE_CXX_FLAGS="-Wno-date-time -I$out/shim" \
  -DCMAKE_SHARED_LINKER_FLAGS="-lws2_32 -lpsapi -ldbghelp $here/hbf-x86.def"
cmake --build "$out"
