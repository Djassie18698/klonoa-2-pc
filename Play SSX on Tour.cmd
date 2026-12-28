@echo off
rem Starts SSX on Tour (SLUS-21278) as built by scripts\port.sh ssxtour <iso>.
rem PS2_SCALE=2..6 picks another resolution, PS2_GS=native the Direct3D 11 renderer made for Splashdown (too slow for 60 fps races here). Add --fullscreen for full screen.
rem Saves are on the memory card file games\ssxtour\card.ps2.
setlocal
cd /d "%~dp0"
set "G=games\ssxtour"
if not exist build\native-ssxtour\ps2run.exe echo The game is not built yet: run scripts\port.sh ssxtour ^<your iso^> --native-only --no-explore --widescreen first. & pause & exit /b 1
if not defined PS2_GS set "PS2_GS=pcsx2"
if not defined PS2_SCALE set "PS2_SCALE=3"
rem The game loads part of its code while it runs; the runner compiles that in memory. PS2_LIVE_CXX=none keeps it from also
rem starting a C++ compiler in the background for it (that took minutes and kept the program alive after closing).
if not defined PS2_LIVE_CXX set "PS2_LIVE_CXX=none"
rem 16:9: the port sets the game's own Display option to Widescreen (assets\ssxtour\widescreen.txt). For 4:3 remove --widescreen below.
rem The game never offers to format a memory card, so a new card file starts formatted.
set "PS2_MC_FORMAT_NEW=1"
start "" build\native-ssxtour\ps2run.exe "%G%\patched\SLUS_212.78" --disc "%G%\disc.iso" --window --game-dir "%G%" --memcard "%G%\card.ps2" --widescreen --widescreen-patches assets\ssxtour\widescreen.txt --patches "%G%\patches.txt" %*
