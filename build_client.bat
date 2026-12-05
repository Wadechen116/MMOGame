@echo off
setlocal
cd /d "%~dp0"
set "MMO_VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%MMO_VSWHERE%" (
  echo Visual Studio Installer vswhere.exe was not found.
  exit /b 1
)
for /f "usebackq tokens=*" %%I in (`"%MMO_VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "MMO_VS_ROOT=%%I"
for /f "usebackq tokens=1 delims=." %%I in (`"%MMO_VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationVersion`) do set "MMO_VS_MAJOR=%%I"
set "MMO_TOOLSET=v143"
if "%MMO_VS_MAJOR%"=="18" set "MMO_TOOLSET=v145"
if not "%~1"=="" set "MMO_TOOLSET=%~1"
if not exist "%MMO_VS_ROOT%\MSBuild\Current\Bin\MSBuild.exe" (
  echo Visual Studio C++ build tools were not found.
  exit /b 1
)
"%MMO_VS_ROOT%\MSBuild\Current\Bin\MSBuild.exe" MMOGame.sln /p:Configuration=Debug /p:Platform=x64 /p:PlatformToolset=%MMO_TOOLSET% /t:MMOGameClient /v:minimal /nologo
exit /b %errorlevel%
