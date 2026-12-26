#!/bin/sh
# Builds the sound engine (libsd2snd.a), the offline player (replay.exe) and the comparison tool (compare.exe) with the portable
# clang of the recompiler project. Not part of the game build (CMake compiles src/ into ps2run).
#   sh build.sh [output folder]      (default: build/sd2snd-tools of this source tree)
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
P="$HERE/../../../tools/portable"
export PATH="$P/llvm-mingw/bin:$PATH"
OUT=${1:-$HERE/../../../build/sd2snd-tools}
mkdir -p "$OUT"
FLAGS="-std=c++20 -O2 -g -Wall -Wextra -Wpedantic -Wno-gnu-anonymous-struct"
INC="$HERE/include"
for f in echo mixer driver; do
  clang++ $FLAGS -I "$INC" -c "$HERE/src/$f.cpp" -o "$OUT/$f.o"
done
rm -f "$OUT/libsd2snd.a"
llvm-ar rcs "$OUT/libsd2snd.a" "$OUT/echo.o" "$OUT/mixer.o" "$OUT/driver.o"
clang++ $FLAGS -I "$INC" "$HERE/tools/replay.cpp" "$OUT/libsd2snd.a" -static -o "$OUT/replay.exe"
clang++ $FLAGS -I "$INC" "$HERE/tools/compare.cpp" -static -o "$OUT/compare.exe"
clang++ $FLAGS -I "$INC" "$HERE/tools/selftest.cpp" "$OUT/libsd2snd.a" -static -o "$OUT/selftest.exe"
echo "built in $OUT"
