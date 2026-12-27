#!/usr/bin/env bash
# Builds the PC port of Splashdown: Rides Gone Wild from a disc image you own, in one go:
#   bash scripts/splashdown.sh /path/to/your/disc.iso [--tour]
# It checks that the image is the US disc (SLUS-20686), installs the build tools the first time, takes the disc's files
# out into games/splashdown2/files, translates the game's code and builds build/native-splashdown2/ps2run.exe. "Play Splashdown.cmd" starts it.
# --tour (or SPLASHDOWN_TOUR=1): the game also plays by itself, a race and then a tour of the courses, to find and build in the vector
# programs they use. The port has native code for all of them, so only a run with that code off (PS2_VU1_NATIVE=0) is faster for it.
# Nothing of the game is in this repository: everything it builds comes from your image and stays on your PC.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$here")"
cd "$ROOT"
[ $# -ge 1 ] || { echo "usage: bash scripts/splashdown.sh <your disc image: .iso, .bin/.cue, .chd, .zip or .7z>" >&2; exit 2; }
iso="$1"
tour="${SPLASHDOWN_TOUR:-0}"; [ "${2:-}" != --tour ] || tour=1
[ -f "$iso" ] || { echo "$iso: no such file" >&2; exit 1; }
name=splashdown2
game="games/$name"

add_tools() {
  local portable="$ROOT/tools/portable"
  if [ -f "$portable/llvm-mingw/bin/clang++.exe" ] && [[ ":$PATH:" != *":$portable/llvm-mingw/bin:"* ]]; then
    PATH="$PATH:$portable/llvm-mingw/bin:$portable/cmake/bin:$portable/ninja:$portable/python"; export PATH
  fi
}
step() { echo; echo "== $*"; }

step "1/6 build tools"
add_tools
if [ ! -x build/tools/eerecomp ] && [ ! -x build/tools/eerecomp.exe ]; then bash scripts/setup.sh --native-only; add_tools; else echo "already there"; fi
py=python; command -v python >/dev/null 2>&1 || py=python3

step "2/6 checking the disc"
check="build/splashdown-check"; rm -rf "$check"; mkdir -p "$check"
case "${iso,,}" in
  *.iso)
    "$py" -I scripts/disc.py extract "$iso" "$check" SYSTEM.CNF > /dev/null || { echo "This file is not a PS2 disc image." >&2; exit 1; }
    if ! grep -q 'SLUS_206\.86' "$check/SYSTEM.CNF"; then
      echo "This is not the US disc of Splashdown: Rides Gone Wild (SLUS-20686). Its SYSTEM.CNF says:" >&2; cat "$check/SYSTEM.CNF" >&2
      echo "Other versions of the game are not supported yet: the native code is tied to this one program." >&2; exit 1
    fi
    echo "SLUS-20686, the US disc" ;;
  *) echo "not a plain .iso, port.sh unpacks it and the program is checked when the game starts" ;;
esac

step "3/6 widescreen patch"
pnach=()
if "$py" -I scripts/pnach.py fetch "$iso" --out build/pnach > "$check/pnach.log" 2>&1; then
  file=$(ls build/pnach/SLUS-20686_*.pnach 2>/dev/null | head -1 || true)
  if [ -n "$file" ]; then pnach=(--pnach "$file" --pnach-section "Widescreen 16:9"); echo "using $file"; fi
fi
[ ${#pnach[@]} -gt 0 ] || echo "no patch file found (no internet?), building without it: the picture is 4:3 stretched to 16:9"

step "4/6 translating and building"
if [ "$tour" = 0 ]; then
  bash scripts/port.sh "$name" "$iso" --native-only --widescreen "${pnach[@]}" --no-explore
else
echo "the game plays by itself a few times, without a window; this takes a while"
# The presses: through the intro and title, down to ARCADE, through the menus into a race, then the throttle held.
presses=(--press 300:start)
for f in 600 900 1200 1500 1800 2100; do presses+=(--press "$f:cross"); done
presses+=(--press 3300:down:4 --press 3340:down:4)
for ((f = 3400; f < 5200; f += 150)); do presses+=(--press "$f:cross:5"); done
presses+=(--press 5300:cross:3000)
# (its own empty save folder: with a save the menu starts on another entry and the presses would not reach a race)
rm -rf build/splashdown-saves
PS2_NATIVE_SAVES="$ROOT/build/splashdown-saves" PS2_NATIVE=-files bash scripts/port.sh "$name" "$iso" --native-only --widescreen "${pnach[@]}" --frames 8400 --rounds 4 "${presses[@]}"
fi

step "5/6 taking the disc's files out for the native file loader"
image="$iso"; [ -f "$game/disc.iso" ] && image="$game/disc.iso"
if [ -d "$game/files/layer0" ]; then echo "already there"; else "$py" scripts/extract_disc.py extract "$image" "$game/files" | tail -2; fi

step "6/6 a tour of the other courses, to build in their vector programs (about 15 minutes)"
# One race is not the game: the other courses, the stadiums and the split screen bring over a hundred vector programs more.
# The tour rides a few events that have them all between them, then what it found is built in.
if [ "$tour" = 0 ]; then
  echo "skipped, the port has native code for them (--tour runs it)"
else
  # twice: the start of eight events, then, with that built in, whole laps of the worlds for what comes later on a course
  for part in start laps; do
    if bash scripts/splashdown_tour.sh "$iso" "$part"; then
      PS2_NATIVE=-files bash scripts/port.sh "$name" "$iso" --native-only --widescreen "${pnach[@]}" --no-explore
    fi
  done
fi

echo
echo "Done. Start the game with \"Play Splashdown.cmd\" in $ROOT"
