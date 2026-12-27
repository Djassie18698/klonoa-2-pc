@echo off
rem The one program RecompLauncher starts (recomplauncher.json). Without a launcher, use "Build Splashdown.cmd" and "Play Splashdown.cmd".
rem   Splashdown.cmd --prepare --game=<disc image> --fetch-tools   builds the game from the player's copy: no window, no questions, "progress" lines
rem   Splashdown.cmd [--scale 1..4 or auto] [--renderer native or pcsx2] [--windowed or --fullscreen] [ps2run's own arguments]   plays it
rem RECOMPLAUNCHER_DATA (set by the launcher) is where saves, keys.ini, logs and caches go; else the same places as "Play Splashdown.cmd".
setlocal
cd /d "%~dp0"
if /i "%~1"=="--prepare" goto prepare

set "G=games\splashdown2"
set "EXE=build\native-splashdown2\ps2run.exe"
if not exist "%EXE%" goto notbuilt
if not exist "%G%\disc.iso" goto notbuilt
set "WINDOW=--window"
if /i "%RECOMPLAUNCHER_MODE%"=="bigpicture" set "WINDOW=--fullscreen"
set "REST="
:next
if "%~1"=="" goto play
if /i "%~1"=="--scale" set "PS2_SCALE=%~2"& shift & shift & goto next
if /i "%~1"=="--renderer" set "PS2_GS=%~2"& shift & shift & goto next
if /i "%~1"=="--windowed" set "WINDOW=--window"& shift & goto next
if /i "%~1"=="--fullscreen" set "WINDOW=--fullscreen"& shift & goto next
set REST=%REST% %1
shift
goto next

:play
if not defined PS2_GS set "PS2_GS=native"
if not defined PS2_SCALE set "PS2_SCALE=3"
set "DATA=%G%"
if not defined RECOMPLAUNCHER_DATA goto run
set "DATA=%RECOMPLAUNCHER_DATA%"
if not exist "%DATA%\" mkdir "%DATA%"
set "PS2_NATIVE_DISC=%CD%\%G%\files"
set "PS2_NATIVE_SAVES=%DATA%\saves"
set "PS2_GS_CACHE=%DATA%\cache\gs-cache"
set "PS2_VU_LIVE=%DATA%\cache\vu1-live"
set "PS2_IOP_LIVE=%DATA%\cache\iop-live"
set "PS2_EE_LIVE=%DATA%\cache\ee-live"
:run
set "ELF=%G%\disc\SLUS_206.86"
if exist "%G%\patched\SLUS_206.86" set "ELF=%G%\patched\SLUS_206.86"
set "PATCH="
if exist "%G%\patches.txt" set "PATCH=--patches %G%\patches.txt"
rem waits for the game, so the launcher knows when it closes and gets its exit code
start "" /wait "%EXE%" "%ELF%" --disc "%G%\disc.iso" %WINDOW% --game-dir "%DATA%" --memcard "%DATA%\card.ps2" --widescreen %PATCH% %REST%
exit /b %errorlevel%

:notbuilt
echo The game is not built yet. In RecompLauncher press Set Up; without it, drag your disc image onto "Build Splashdown.cmd".
if not defined RECOMPLAUNCHER pause
exit /b 20

:prepare
set "SPLASHDOWN_ISO="
set "SPLASHDOWN_FETCH="
:option
shift
if "%~1"=="" goto build
set "ARG=%~1"
if /i "%ARG:~0,7%"=="--game=" set "SPLASHDOWN_ISO=%ARG:~7%"
if /i "%ARG%"=="--fetch-tools" set "SPLASHDOWN_FETCH=1"
rem cmd.exe splits an unquoted --game=<file> at the =
if /i "%ARG%"=="--game" set "SPLASHDOWN_ISO=%~2"& shift
goto option
:build
rem a PSModulePath from PowerShell 7 would hide Windows PowerShell's own commands
set "PSModulePath="
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0scripts\launcher_prepare.ps1" <nul
exit /b %errorlevel%
