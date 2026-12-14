@echo off
rem Builds the extension into project\addons\godot_streaming\bin (Windows x64, MSVC).
rem Requires: Visual Studio 2022+ with C++, and FFmpeg in third_party\ffmpeg (bash tools/fetch_ffmpeg.sh).
rem   build.bat                 build (configures the first time)
rem   build.bat --target gs_unit_tests   (any cmake --build argument)
setlocal EnableDelayedExpansion
rem (delayed expansion: the ")" of "Program Files (x86)" would end the for clause)
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"!VSWHERE!" -latest -products * -property installationPath`) do set "VSROOT=%%i"
if not defined VSROOT (
  echo No Visual Studio found
  exit /b 1
)
call "%VSROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul || exit /b 1
set PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%
cd /d "%~dp0"
if not exist third_party\ffmpeg\include\libavcodec\avcodec.h (
  echo No FFmpeg: run "bash tools/fetch_ffmpeg.sh" first
  exit /b 1
)
if not exist build\build.ninja (
  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo || exit /b 1
)
cmake --build build %* || exit /b 1
