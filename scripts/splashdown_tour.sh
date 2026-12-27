#!/usr/bin/env bash
# A tour of the game by itself, for the build (scripts/splashdown.sh runs it after port.sh built the port once):
#   bash scripts/splashdown_tour.sh <image or games/splashdown2/disc.iso>          the first 40 seconds of eight events
#   bash scripts/splashdown_tour.sh <image or games/splashdown2/disc.iso> laps     a whole lap of seven worlds, for the rest;
# the laps come after a build with what the first tour found: with that interpreted they would take a quarter of an hour.
# port.sh's own exploring sees one race. Every other course brings vector programs of its own; a program that was not
# compiled in is interpreted, which costs speed, until the player's own PC compiles it (and that needs a compiler).
# So this unlocks everything with the game's own cheat code, starts the courses that between them were found to use
# every program the whole game was seen to use, and lets the port's driver (PS2_AUTOPILOT) ride for a while.
# The programs land in games/splashdown2/vu1, code that was missing in games/splashdown2/entries.txt; nothing else of
# the game folder is touched: the card and the save folder of the tour are its own.
# They take about 7 and 6 minutes with four runs at a time. A tour that fails costs speed, not the build: this ends with 0 whenever the port itself is there.
# SPLASHDOWN_TOUR_JOBS=<n>: runs at the same time (else a quarter of the processors, 1 to 4).
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
game=games/splashdown2
image="$game/disc.iso"; [ -f "$image" ] || image="${1:-}"
[ -f "$image" ] || { echo "usage: bash scripts/splashdown_tour.sh <your disc image>" >&2; exit 2; }
run=build/native-splashdown2/ps2run
[ -x "$run" ] || run="$run.exe"
[ -x "$run" ] || { echo "$run is not built yet" >&2; exit 1; }
elf="$game/disc/SLUS_206.86"; [ ! -f "$game/patched/SLUS_206.86" ] || elf="$game/patched/SLUS_206.86"
patches=(); [ ! -f "$game/patches.txt" ] || patches=(--patches "$game/patches.txt")
# with the disc's files taken out the game loads as fast as it does for a player; else from the image
files="${PS2_NATIVE_DISC:-$game/files}"; loader=1; [ -d "$files/layer0" ] || loader=-files
work=build/splashdown-tour; rm -rf "$work"; mkdir -p "$work" "$game/vu1" "$game/vu0"

# play <name> <frames> <arguments...>  (the native VU1 code is off: a program it draws for would not be noted, and it hands some calls back)
play() {
  local name=$1 frames=$2; shift 2
  mkdir -p "$work/$name/shots"
  PS2_THREADS=1 PS2_VU1_NATIVE=0 PS2_NATIVE="$loader" PS2_NATIVE_DISC="$files" PS2_NATIVE_SAVES="$work/$name/saves" PS2_VU_RECORD="$game/vu1" PS2_VU0_RECORD="$game/vu0" "$run" "$elf" --disc "$image" \
    --memcard "$work/$name/card.ps2" --misses "$work/$name/misses.txt" --widescreen "${patches[@]}" --no-record --frames "$frames" "$@" \
    --frames-dir "$work/$name/shots" --frame-every 300 > "$work/$name/log.txt" 2>&1 || echo "[tour] $name ended early, see $work/$name/log.txt"
}
# taps <first frame> <frames between> <letters u d l r>: the pad's arrows, one after the other
taps() {
  local at=$1 gap=$2 keys=$3 i name
  for ((i = 0; i < ${#keys}; i++)); do
    case ${keys:i:1} in u) name=up ;; d) name=down ;; l) name=left ;; *) name=right ;; esac
    printf ' --press %s:%s:4' $((at + i * gap)) $name
  done
}

before=$(ls "$game/vu1" | wc -l)
# To the main menu, the code (it has to be typed there), then into a menu and back with ARCADE under the cursor.
start=(--press 300:start)
for f in 600 900 1200 1500 1800 2100; do start+=(--press "$f:cross"); done
play menu 5402 "${start[@]}" $(taps 3600 40 ududlrlrldrurdlu) $(taps 4600 60 uu) --press 4800:cross --press 5060:triangle $(taps 5240 60 uu) --save-state "5400:$work/menu.state"
if [ ! -s "$work/menu.state" ]; then echo "[tour] did not get to the menu, skipped"; exit 0; fi

# course <name> <arrows in the Arcade menu> <frames>: one race of one player
course() {
  local name=$1 keys=$2 frames=$3 at presses=() f
  at=$((6420 + 60 * ${#keys} + 20))
  presses=(--press 5420:cross --press 5800:cross $(taps 6420 60 "$keys") --press "$at:cross")
  # the page of tips waits for a cross, and how late it comes differs from course to course; in the race cross is the gas
  for ((f = at + 500; f <= at + 3000; f += 100)); do presses+=(--press "$f:cross:5"); done
  PS2_AUTOPILOT=1 play "$name" $((at + 1300 + frames)) --load-state "$work/menu.state" "${presses[@]}"
  rode "$name"
}
# a race that came but still stands before its start has 0 to the finish
rode() {
  local last; last=$(grep '^.autopilot. player 1: frame' "$work/$1/log.txt" | tail -1)
  case $last in ''|*', 0 to the finish'*) echo "[tour] $1: no race came, see $work/$1/shots" ;; esac
}
# two players at the stadium Javelin; the second one's racer page is up from about frame 6200
versus() {
  PS2_AUTOPILOT=both play versus 9170 --load-state "$work/menu.state" --press p2:5420:circle --press 5460:down --press 5550:cross \
    --press 5850:cross --press p2:6400:cross --press 6850:down:4 --press 6910:right:4 --press 7010:cross
  rode versus
}

# the screen where the racer is chosen: another racer is drawn by programs no race uses
racers() { play racers 6100 --load-state "$work/menu.state" --press 5420:cross --press 5800:right:4 --press 5950:right:4; }

jobs=${SPLASHDOWN_TOUR_JOBS:-}
if [ -z "$jobs" ]; then
  jobs=$(( $(nproc 2>/dev/null || echo 4) / 4 )); [ "$jobs" -ge 1 ] || jobs=1; [ "$jobs" -le 4 ] || jobs=4
fi
next() { while [ "$(jobs -rp | wc -l)" -ge "$jobs" ]; do wait -n; done; }
if [ "${2:-}" = laps ]; then
  next; course polar ddrr 8700 &
  next; course downtown ddrrrr 8700 &
  next; course goldrush ddrrrrrr 8700 &
  next; course venetian ddrrrrrrr 8700 &
  next; course dino ddr 8700 &
  next; course cannonball ddrrr 8700 &
  next; course blackwater ddrrrrr 8700 &
else
  next; course polar ddrr 2400 &
  next; course downtown ddrrrr 2400 &
  next; versus &
  next; racers &
  next; course goldrush ddrrrrrr 2400 &
  next; course venetian ddrrrrrrr 2400 &
  next; course dino ddr 2400 &
  next; course depthcharge drdrrrrrrrr 2400 &
  next; course technical rrrdr 2400 &
fi
wait

# entry points of code that was not translated: port.sh takes them from the list the next time it translates
touch "$game/entries.txt"
cat "$work"/*/misses.txt 2>/dev/null | tr -s ' \t\r' '\n' | sed '/^$/d' | sort -u > "$work/misses.txt"
added=$(grep -vxFf "$game/entries.txt" "$work/misses.txt" | tee "$work/new.txt" | wc -l)
[ "$added" -eq 0 ] || cat "$work/new.txt" >> "$game/entries.txt"
echo "[tour] $(( $(ls "$game/vu1" | wc -l) - before )) new vector programs, $added new entry points"
rm -f "$work"/*.state
exit 0
