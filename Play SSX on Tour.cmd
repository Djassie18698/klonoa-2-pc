@echo off
rem Starts SSX on Tour (SLUS-21278) as built by scripts\port.sh ssxtour <iso>.
rem PS2_SCALE=2..6 picks another resolution, PS2_GS=pcsx2 the other renderer. Add --fullscreen for full screen.
rem Saves are on the memory card file games\ssxtour\card.ps2.
setlocal
cd /d "%~dp0"
set "G=games\ssxtour"
if not exist build\native-ssxtour\ps2run.exe echo The game is not built yet: run scripts\port.sh ssxtour ^<your iso^> --native-only --no-explore --widescreen first. & pause & exit /b 1
if not defined PS2_GS set "PS2_GS=native"
if not defined PS2_SCALE set "PS2_SCALE=3"
rem The game loads part of its code while it runs; the runner compiles that in memory. PS2_LIVE_CXX=none keeps it from also
rem starting a C++ compiler in the background for it (that took minutes and kept the program alive after closing).
if not defined PS2_LIVE_CXX set "PS2_LIVE_CXX=none"
rem The picture is 4:3, like the game's own Display option at the start. For true 16:9: set Display to Widescreen in the game
rem (Extras, Options, Game Settings) and start this file with PS2_WIDE=1 set, or change the next line to set "WIDE=--widescreen".
set "WIDE="
if defined PS2_WIDE set "WIDE=--widescreen"
rem The game never offers to format a memory card, so a new card file starts formatted.
set "PS2_MC_FORMAT_NEW=1"
start "" build\native-ssxtour\ps2run.exe "%G%\disc\SLUS_212.78" --disc "%G%\disc.iso" --window --game-dir "%G%" --memcard "%G%\card.ps2" %WIDE% %*
