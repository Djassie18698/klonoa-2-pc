@echo off
rem Starts the game that "Build Splashdown.cmd" built. PS2_GS=pcsx2 before starting gives the other renderer,
rem PS2_SCALE=2 or 4 another resolution. Saves are in games\splashdown2\saves.
setlocal
cd /d "%~dp0"
set "G=games\splashdown2"
if not exist build\native-splashdown2\ps2run.exe echo The game is not built yet. Drag your disc image onto "Build Splashdown.cmd" first. & pause & exit /b 1
if not defined PS2_GS set "PS2_GS=native"
if not defined PS2_SCALE set "PS2_SCALE=3"
set "ELF=%G%\disc\SLUS_206.86"
if exist "%G%\patched\SLUS_206.86" set "ELF=%G%\patched\SLUS_206.86"
set "PATCH="
if exist "%G%\patches.txt" set "PATCH=--patches %G%\patches.txt"
start "" build\native-splashdown2\ps2run.exe "%ELF%" --disc "%G%\disc.iso" --window --game-dir "%G%" --memcard "%G%\card.ps2" --widescreen %PATCH% %*
