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
rem The game loads part of its code while it runs; that code is translated once and kept in games\ssxtour\ee-live.
rem -O0 skips the second, optimised build of it, which took minutes per start and kept the program alive after closing.
if not defined PS2_EE_LIVE_OPT set "PS2_EE_LIVE_OPT=-O0"
start "" build\native-ssxtour\ps2run.exe "%G%\disc\SLUS_212.78" --disc "%G%\disc.iso" --window --game-dir "%G%" --memcard "%G%\card.ps2" --widescreen %*
