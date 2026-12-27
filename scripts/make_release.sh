#!/usr/bin/env bash
# Makes the release download:  bash scripts/make_release.sh v0.97.0  ->  dist/Splashdown-Rides-Gone-Wild-v0.97.0-Windows-x64.zip
# It holds the committed sources the build on the player's PC needs, with recomplauncher.json at the top (RecompLauncher reads it there).
# Everything comes from "git archive HEAD", so nothing that is not committed can get in: no disc image, no built game, no saves.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
version="${1:-}"
[[ "$version" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]] || { echo "usage: bash scripts/make_release.sh v<major>.<minor>.<patch>" >&2; exit 2; }
zip="dist/Splashdown-Rides-Gone-Wild-$version-Windows-x64.zip"
# Left out: the app of ps2-native-recomp (Start.cmd, app/), which updates itself from the network, the browser build and the CI.
leave_out=(':(exclude)Start.cmd' ':(exclude)app' ':(exclude)server' ':(exclude)web' ':(exclude).github' ':(exclude).gitignore' ':(exclude).gitattributes')
mkdir -p dist
rm -f "$zip"
git archive --format=zip -9 -o "$zip" HEAD -- . "${leave_out[@]}"

files=$(git -c core.quotePath=false ls-tree -r --name-only HEAD -- | grep -v -E '^(Start\.cmd$|\.git|app/|server/|web/)')
for needed in recomplauncher.json Splashdown.cmd "Build Splashdown.cmd" "Play Splashdown.cmd" LICENSE NOTICE.txt README.md CMakeLists.txt scripts/launcher_prepare.ps1; do
  grep -qxF "$needed" <<< "$files" || { echo "$needed is not committed" >&2; rm -f "$zip"; exit 1; }
done
# what a game or a build leaves; assets/ has the port's own pictures
if bad=$(grep -i -E '\.(iso|chd|cso|bin|cue|img|elf|exe|dll|lib|a|o|obj|ps2|mcd|sav|state|inputs|pnach|wav|mp4|zip|7z)$|^(games|generated|build|dist|recompdata)/|/S[CL][A-Z]{2}_[0-9]{3}\.[0-9]{2}$' <<< "$files"); then
  echo "these files must not be in a release:" >&2; echo "$bad" >&2; rm -f "$zip"; exit 1
fi
if bad=$(grep -i -E '\.(png|jpe?g|gif|bmp|webp)$' <<< "$files" | grep -v '^assets/'); then
  echo "pictures outside assets/, check that they are not from the game:" >&2; echo "$bad" >&2; rm -f "$zip"; exit 1
fi
echo "$zip: $(wc -l <<< "$files") files, $(wc -c < "$zip") bytes"
