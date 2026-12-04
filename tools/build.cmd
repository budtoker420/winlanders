@echo off
rem Developer build: recompiler -> runtime (winlanders.exe) -> game DLLs from your own disc, when available.
rem
rem The game code is never part of this repository. For each game, ppcrecomp reads main.dol from
rem games\<module>\main.dol or, if that is missing, from game\<GAMEID>\sys\main.dol, which winlanders.exe
rem extracts from your disc image on its first start. Games without a main.dol are skipped: winlanders.exe
rem then builds their DLL itself on first start (runtime/src/builder.cpp), exactly as for players.
rem Recompiler inputs (ours, no game bytes): games\<module>\symbols.txt, names.txt, hooks.txt, overrides.txt.
setlocal enabledelayedexpansion
cd /d "%~dp0.."
if not exist build\build.ninja (
  call tools\dev.cmd cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang-cl || exit /b 1
)
call tools\dev.cmd cmake --build build --target ppcrecomp || exit /b 1
for %%P in (ssa:SSPP52 giants:SKYP52) do (
  for /f "tokens=1,2 delims=:" %%A in ("%%P") do (
    set "DOL="
    if exist games\%%A\main.dol set "DOL=games\%%A\main.dol"
    if not defined DOL if exist game\%%B\sys\main.dol set "DOL=game\%%B\sys\main.dol"
    if defined DOL (
      echo === %%A from !DOL!
      build\ppcrecomp.exe --module %%A --dol !DOL! --symbols games\%%A\symbols.txt --names games\%%A\names.txt ^
        --overrides games\%%A\overrides.txt --hooks games\%%A\hooks.txt --out generated\%%A --report generated\%%A\recomp_report.txt || exit /b 1
    ) else (
      echo === %%A: no main.dol yet ^(winlanders.exe builds this game on first start with its disc^)
    )
  )
)
call tools\dev.cmd cmake -S . -B build >nul || exit /b 1
rem The runtime exe plus the developer game DLLs (game\ssa.dll, game\giants.dll), built as players build them.
call tools\dev.cmd cmake --build build || exit /b 1
