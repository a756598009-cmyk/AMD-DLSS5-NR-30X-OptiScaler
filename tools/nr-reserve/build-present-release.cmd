@echo off
rem Builds nr_present_release_smoke.exe (NR without upscaling hands its mochizuki network to the upscaler path) into
rem exports\nr-reserve. Run it in a folder with OptiScaler.dll as dxgi.dll, OptiScaler.ini, MochizukiNrRuntime.dll
rem and dlssnr-amd\.
setlocal
cd /d "%~dp0..\.."
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 -vcvars_ver=14.44 >nul || exit /b 1
if not exist exports\nr-reserve mkdir exports\nr-reserve
cl /nologo /std:c++20 /EHsc /O2 /MT /W3 /D_CRT_SECURE_NO_WARNINGS /I external\nvngx_dlss_sdk tests\nr_present_release_smoke.cpp /Fo"exports\nr-reserve\\" /Fe"exports\nr-reserve\nr_present_release_smoke.exe" || exit /b 1
echo BUILD_OK exports\nr-reserve\nr_present_release_smoke.exe
