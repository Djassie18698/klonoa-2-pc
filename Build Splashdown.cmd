@echo off
rem Builds the PC port from your own disc image. Drag your .iso onto this file, or start it and type the path.
rem It needs Git for Windows (for bash): https://git-scm.com/download/win
setlocal
cd /d "%~dp0"
set "ISO=%~1"
if "%ISO%"=="" set /p "ISO=Path of your Splashdown: Rides Gone Wild disc image (.iso): "
set "ISO=%ISO:"=%"
if not exist "%ISO%" echo Cannot find "%ISO%". & pause & exit /b 1
set "BASH="
if exist "%ProgramFiles%\Git\bin\bash.exe" set "BASH=%ProgramFiles%\Git\bin\bash.exe"
if not defined BASH if exist "%LocalAppData%\Programs\Git\bin\bash.exe" set "BASH=%LocalAppData%\Programs\Git\bin\bash.exe"
if not defined BASH for %%B in (bash.exe) do if not "%%~$PATH:B"=="" set "BASH=%%~$PATH:B"
if not defined BASH echo Git for Windows was not found. Install it from https://git-scm.com/download/win and start this file again. & pause & exit /b 1
"%BASH%" scripts/splashdown.sh "%ISO%"
if errorlevel 1 echo. & echo The build stopped with an error. The lines above say where.
pause
