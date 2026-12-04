#!/bin/sh
# Собирает hitbox_fix_mm.dll для Windows-сервера на компьютере с Linux: python3 с ziglang (pip install ziglang), cmake, ninja.
# Запуск: tools/zig-win32/build.sh [папка сборки]; файл появится в <папка сборки>/bin/hitbox_fix_mm_i386.dll
set -e
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../.." && pwd)
out=${1:-$src/build-win32}
mkdir -p "$out/shim"
out=$(cd "$out" && pwd)

# исходники подключают Windows.h и SDKDDKVer.h, а в mingw эти файлы в нижнем регистре
inc=$(python3 -c 'import ziglang, os; print(os.path.dirname(ziglang.__file__))')/lib/libc/include/any-windows-any
ln -sf "$inc/windows.h" "$out/shim/Windows.h"
ln -sf "$inc/sdkddkver.h" "$out/shim/SDKDDKVer.h"

# hbf-x86.def экспортирует GiveFnptrsToDll без декорирования, под этим именем его ищет metamod
cmake -S "$src" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$here/toolchain.cmake" \
  -DCMAKE_C_FLAGS="-Wno-date-time" \
  -DCMAKE_CXX_FLAGS="-Wno-date-time -I$out/shim" \
  -DCMAKE_SHARED_LINKER_FLAGS="-lws2_32 -lpsapi -ldbghelp $here/hbf-x86.def"
cmake --build "$out"
