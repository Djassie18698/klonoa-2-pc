#!/bin/sh
# Builds the sound engine (libsd2snd.a), the offline player (replay.exe) and the comparison tool (compare.exe) with the portable
# clang of the recompiler project. Output: I:\Recomps\ps2-native-recomp\build\agent-sound\proto\build (or the folder given).
#   sh build.sh [output folder]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
P=/i/Recomps/ps2-native-recomp/tools/portable
export PATH="$P/llvm-mingw/bin:$PATH"
OUT=${1:-/i/Recomps/ps2-native-recomp/build/agent-sound/proto/build}
mkdir -p "$OUT"
FLAGS="-std=c++20 -O2 -g -Wall -Wextra -Wpedantic -Wno-gnu-anonymous-struct"
INC="$HERE/include"
for f in mixer driver; do
  clang++ $FLAGS -I "$INC" -c "$HERE/src/$f.cpp" -o "$OUT/$f.o"
done
rm -f "$OUT/libsd2snd.a"
llvm-ar rcs "$OUT/libsd2snd.a" "$OUT/mixer.o" "$OUT/driver.o"
clang++ $FLAGS -I "$INC" "$HERE/tools/replay.cpp" "$OUT/libsd2snd.a" -static -o "$OUT/replay.exe"
clang++ $FLAGS -I "$INC" "$HERE/tools/compare.cpp" -static -o "$OUT/compare.exe"
clang++ $FLAGS -I "$INC" "$HERE/tools/selftest.cpp" "$OUT/libsd2snd.a" -static -o "$OUT/selftest.exe"
echo "built in $OUT"
