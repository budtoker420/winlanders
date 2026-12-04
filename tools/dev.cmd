@echo off
rem Runs a command inside the Visual Studio x64 developer environment (found with vswhere; set WL_VCVARS to
rem the full path of vcvars64.bat to use another one).
rem   tools\dev.cmd cmake --build build
if defined WL_VCVARS goto run
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
  echo Visual Studio or its Build Tools were not found ^(no vswhere.exe^). See README.md, "Building".
  exit /b 1
)
for /f "usebackq delims=" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "WL_VCVARS=%%I\VC\Auxiliary\Build\vcvars64.bat"
:run
if not exist "%WL_VCVARS%" (
  echo vcvars64.bat not found: install the "Desktop development with C++" workload. See README.md, "Building".
  exit /b 1
)
call "%WL_VCVARS%" >nul || exit /b 1
%*
