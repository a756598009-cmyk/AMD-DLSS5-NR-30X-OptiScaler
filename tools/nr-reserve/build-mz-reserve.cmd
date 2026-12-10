@echo off
rem Builds mz_reserve.exe (the ReserveAtStart test against MochizukiNrRuntime.dll) into exports\nr-reserve.
setlocal
cd /d "%~dp0..\.."
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 -vcvars_ver=14.44 >nul || exit /b 1
if not exist exports\nr-reserve mkdir exports\nr-reserve
set "B=OptiScaler\dlssnr\backend"
cl /nologo /std:c++20 /EHsc /O2 /MT /W3 /D_CRT_SECURE_NO_WARNINGS /I "%B%\lmxxf_runtime" /I "%B%\mochizuki_runtime" tools\nr-reserve\mz_reserve.cpp /Fo"exports\nr-reserve\\" /Fe"exports\nr-reserve\mz_reserve.exe" /link d3d12.lib dxgi.lib || exit /b 1
echo BUILD_OK exports\nr-reserve\mz_reserve.exe
