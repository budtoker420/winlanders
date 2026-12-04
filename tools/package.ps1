# Builds a shareable Winlanders release: release\Winlanders-v<version>\ and its .zip.
#
#   powershell -ExecutionPolicy Bypass -File tools\package.ps1 [-LlvmBin <dir>] [-LlvmLicense <LICENSE.TXT>]
#
# The release contains no game code: players' PCs build it from their own disc on first start
# (runtime/src/builder.cpp). Contents:
#   winlanders.exe, winlanders-highfps.exe   the runtime (build\, build-highfps\)
#   data\<key>\*.txt                         recompiler inputs: addresses and names, no game bytes
#   sdk\                                     headers + CRT stub the game code compiles against
#   toolchain\                               clang-cl.exe + lld-link.exe (LLVM, Apache-2.0 WITH LLVM-exception)
# The audit (tools\audit_release.py) must pass, or no zip is written.
param(
    [string]$LlvmBin = "",
    [string]$LlvmLicense = ""
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$v = Get-Content runtime\src\version.h | Select-String '#define WL_VERSION_(MAJOR|MINOR|PATCH) (\d+)' |
    ForEach-Object { $_.Matches[0].Groups[2].Value }
$version = $v -join "."
$name = "Winlanders-v$version"
$out = Join-Path $root "release\$name"

# The toolchain: an official LLVM install is preferred (its LICENSE.TXT ships with it).
if (-not $LlvmBin) {
    foreach ($c in @("$env:ProgramFiles\LLVM\bin")) { if (Test-Path "$c\clang-cl.exe") { $LlvmBin = $c; break } }
}
if (-not $LlvmBin) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vs = & $vswhere -latest -products * -property installationPath
        if ($vs -and (Test-Path "$vs\VC\Tools\Llvm\x64\bin\clang-cl.exe")) { $LlvmBin = "$vs\VC\Tools\Llvm\x64\bin" }
    }
}
if (-not $LlvmBin -or -not (Test-Path "$LlvmBin\clang-cl.exe") -or -not (Test-Path "$LlvmBin\lld-link.exe")) {
    throw "No LLVM toolchain found: pass -LlvmBin <folder with clang-cl.exe and lld-link.exe>."
}
if (-not $LlvmLicense) {
    foreach ($c in @("$LlvmBin\..\LICENSE.TXT", "$LlvmBin\LICENSE.TXT", "third_party\llvm\LICENSE.TXT")) { if (Test-Path $c) { $LlvmLicense = $c; break } }
}
if (-not $LlvmLicense -or -not (Test-Path $LlvmLicense)) {
    throw "LLVM's LICENSE.TXT must ship with clang-cl and lld-link: pass -LlvmLicense <path> (it is in an LLVM install folder, or llvm-project/LICENSE.TXT)."
}

foreach ($exe in @("build\winlanders.exe", "build-highfps\winlanders-highfps.exe")) {
    if (-not (Test-Path $exe)) { throw "$exe is missing: run tools\build.cmd and tools\build-highfps.cmd first." }
}

if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory -Force "$out\toolchain", "$out\sdk\include\ppc" | Out-Null

Copy-Item build\winlanders.exe, build-highfps\winlanders-highfps.exe $out
foreach ($key in @("ssa", "giants")) {
    New-Item -ItemType Directory -Force "$out\data\$key" | Out-Null
    foreach ($f in @("symbols", "names", "hooks", "overrides")) {
        if (Test-Path "games\$key\$f.txt") { Copy-Item "games\$key\$f.txt" "$out\data\$key\" }
    }
}
Copy-Item runtime\include\ppc\context.h, runtime\include\ppc\module.h, runtime\include\ppc\freestanding.h "$out\sdk\include\ppc\"
Copy-Item runtime\game_sdk\crt_stub.cpp "$out\sdk\"
Copy-Item "$LlvmBin\clang-cl.exe", "$LlvmBin\lld-link.exe" "$out\toolchain\"
Copy-Item $LlvmLicense "$out\toolchain\LLVM-LICENSE.TXT"

@"
Winlanders v$version
====================

Runs Skylanders: Spyro's Adventure (SSPP52) and Skylanders: Giants (SKYP52) for Wii natively on Windows.
Made entirely with Claude Code (https://claude.com/claude-code), Anthropic's AI coding tool.

This download contains no game code and no game data. Put your own disc image (.wbfs or .iso) next to
winlanders.exe and start it. On the first start with a disc, Winlanders reads the game's program from
your disc, recompiles it and builds game\<game>.dll with the compiler in the toolchain folder. That
takes a few minutes, once per game. Later starts go straight to the game.

Folders:
  data\        what the recompiler needs to know about each game's program (addresses and names of
               functions); it holds no part of the game itself
  sdk\         headers the recompiled code is compiled against
  toolchain\   clang-cl and lld-link from the LLVM project (Apache License 2.0 with LLVM Exceptions,
               see toolchain\LLVM-LICENSE.TXT)

Created by Winlanders, next to winlanders.exe: game\ (data and code built from your disc), cache\
(build files; a failed build leaves cache\<game>\build.log), nand\ (saves), figures\, winlanders.ini.
"@ | Set-Content -Encoding UTF8 "$out\README.txt"

Write-Host "auditing $out"
python tools\audit_release.py $out
if ($LASTEXITCODE -ne 0) { throw "The release audit failed: nothing was zipped." }

$zip = "$out.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
# The zip stores each file's local modification time: use a fixed one, so it says nothing about the build.
$fixed = Get-Date "2026-01-01T00:00:00"
# Files first, then folders from the deepest up: touching an item inside a folder updates the folder's time.
Get-ChildItem -Recurse $out | Sort-Object { $_.PSIsContainer }, { -$_.FullName.Length } |
    ForEach-Object { $_.LastWriteTime = $fixed; $_.CreationTime = $fixed }
# .NET's ZipFile, not Compress-Archive: entries keep the files' (fixed) times, where Compress-Archive stamps
# folder entries with the current time, and paths use "/" so every unzip tool reads them.
Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::CreateFromDirectory($out, $zip, [System.IO.Compression.CompressionLevel]::Optimal, $false)
python tools\audit_release.py $zip
if ($LASTEXITCODE -ne 0) { Remove-Item -Force $zip; throw "The release audit failed on the zip." }
Write-Host ("release: {0} ({1:N0} MB)" -f $zip, ((Get-Item $zip).Length / 1MB))
