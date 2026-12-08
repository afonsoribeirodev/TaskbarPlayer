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

if not exist build mkdir build
windres -i res\app.rc -o build\app.o --include-dir=res || exit /b 1
g++ -std=c++17 -O2 -Wall -municode -mwindows -static -static-libgcc -static-libstdc++ ^
  src\main.cpp build\app.o -o build\TaskbarPlayer.exe ^
  -lgdiplus -lruntimeobject -lshcore -lcomctl32 -lshell32 -lole32 -loleaut32 -luuid ^
  -luser32 -lgdi32 -ladvapi32 || exit /b 1
strip build\TaskbarPlayer.exe
echo Built build\TaskbarPlayer.exe
