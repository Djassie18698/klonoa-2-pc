@echo off
rem Starts Klonoa 2 (USA, SLUS-20151) as built by scripts\port.sh klonoa2 <iso>.
rem PS2_SCALE=1..6 picks the resolution. Add --fullscreen for full screen. The picture is 16:9: F1 switches it to 4:3 and remembers it. Saves are in games\klonoa2\klonoa2.ps2.
setlocal
cd /d "%~dp0"
set "G=games\klonoa2"
if not exist build\native-klonoa2\ps2run.exe echo The game is not built yet: run scripts\port.sh klonoa2 ^<your iso^> --native-only first. & pause & exit /b 1
if not defined PS2_GS set "PS2_GS=pcsx2"
if not defined PS2_SCALE set "PS2_SCALE=3"
if not defined PS2_LIVE_CXX set "PS2_LIVE_CXX=none"
rem A new memory card file starts formatted.
set "PS2_MC_FORMAT_NEW=1"
rem The game reads only the D-pad: the left stick presses it too. Set to 0 to switch that off.
if not defined PS2_STICK_DPAD set "PS2_STICK_DPAD=1"
rem Vector programs not seen before are kept, so the next build compiles them too.
if not defined PS2_VU0_RECORD set "PS2_VU0_RECORD=%G%\vu0"
start "" build\native-klonoa2\ps2run.exe "%G%\disc\SLUS_201.51" --disc "%G%\disc.iso" --window --widescreen --game-dir "%G%" --memcard "%G%\klonoa2.ps2" %*
