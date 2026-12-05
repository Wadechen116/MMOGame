@echo off
setlocal
cd /d "%~dp0"
set "MMO_VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%MMO_VSWHERE%" (
  echo Visual Studio Installer vswhere.exe was not found.
  exit /b 1
)
for /f "usebackq tokens=*" %%I in (`"%MMO_VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "MMO_VS_ROOT=%%I"
set "MMO_CMAKE=%MMO_VS_ROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if not exist "%MMO_CMAKE%" (
  echo Install the Visual Studio C++ CMake tools component.
  exit /b 1
)
"%MMO_CMAKE%" -S . -B build-cmake-win -A x64
if errorlevel 1 exit /b %errorlevel%
"%MMO_CMAKE%" --build build-cmake-win --config Debug --parallel
if errorlevel 1 exit /b %errorlevel%
"%MMO_CMAKE%" --build build-cmake-win --config Debug --target RUN_TESTS
exit /b %errorlevel%
