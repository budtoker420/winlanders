@echo off
rem High-FPS variant: same pipeline as build.cmd, separate build directory and exe
rem (build-highfps\winlanders-highfps.exe). The normal build is unaffected.
setlocal
cd /d "%~dp0.."
call tools\build.cmd || exit /b 1
if not exist build-highfps\build.ninja (
  call tools\dev.cmd cmake -S . -B build-highfps -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang-cl -DWINLANDERS_HIGHFPS=ON || exit /b 1
)
call tools\dev.cmd cmake -S . -B build-highfps -DWINLANDERS_HIGHFPS=ON >nul || exit /b 1
call tools\dev.cmd cmake --build build-highfps --target winlanders || exit /b 1
