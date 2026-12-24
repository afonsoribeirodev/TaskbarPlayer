@echo off
setlocal
cd /d "%~dp0"

rem Find g++: on PATH, or the WinLibs package installed by winget.
where g++ >nul 2>nul
if errorlevel 1 (
  for /d %%D in ("%LOCALAPPDATA%\Microsoft\WinGet\Packages\BrechtSanders.WinLibs*") do (
    if exist "%%D\mingw64\bin\g++.exe" set "PATH=%%D\mingw64\bin;%PATH%"
  )
)
where g++ >nul 2>nul
if errorlevel 1 (
  echo g++ not found. Install it with:  winget install BrechtSanders.WinLibs.POSIX.UCRT
  exit /b 1
)

rem The version lives in one place: the VERSION file (x.y.z). Releases are tagged vx.y.z.
set /p VER=<VERSION
set "VERC=%VER:.=,%"
if not exist build mkdir build
> build\version.h (
  echo #pragma once
  echo #define APP_VERSION "%VER%"
  echo #define APP_VERSION_RC %VERC%,0
)

if exist build\TaskbarPlayer.exe del build\TaskbarPlayer.exe || exit /b 1
windres -i res\app.rc -o build\app.o --include-dir=res --include-dir=build || exit /b 1
g++ -std=c++17 -O2 -Wall %EXTRA% -municode -mwindows -static -static-libgcc -static-libstdc++ -Ibuild ^
  src\main.cpp src\update.cpp src\spotify.cpp src\volume.cpp build\app.o -o build\TaskbarPlayer.exe ^
  -lgdiplus -lruntimeobject -lshcore -lcomctl32 -lshell32 -lole32 -loleaut32 -luuid ^
  -lwinhttp -lbcrypt -lcrypt32 -lws2_32 -luser32 -lgdi32 -ladvapi32 2>&1 | findstr /v /c:"multiple non-default manifests"
if not exist build\TaskbarPlayer.exe exit /b 1
strip build\TaskbarPlayer.exe
echo Built build\TaskbarPlayer.exe %VER%

rem Installer, when Inno Setup 6 is available (winget install JRSoftware.InnoSetup).
set "ISCC="
for %%P in ("%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe" "%ProgramFiles(x86)%\Inno Setup 6\ISCC.exe" "%ProgramFiles%\Inno Setup 6\ISCC.exe") do (
  if not defined ISCC if exist "%%~P" set "ISCC=%%~P"
)
if not defined ISCC (
  echo Inno Setup not found: installer skipped.
  exit /b 0
)
"%ISCC%" /Q /DAppVersion=%VER% installer\TaskbarPlayer.iss || exit /b 1
echo Built build\TaskbarPlayer-Setup.exe %VER%
