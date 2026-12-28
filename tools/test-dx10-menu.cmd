@echo off
rem OptiScaler's menu over a D3D10 game while NR is switched off and on: builds and runs tests\dx10_menu_smoke.cpp with the
rem built OptiScaler as dxgi.dll. Needs a GPU, no NR runtime; its window is on a desktop of its own.
rem   tools\test-dx10-menu.cmd
setlocal
cd /d "%~dp0.."
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath 2^>nul`) do set "VS_ROOT=%%I"
if not defined VS_ROOT if exist "%ProgramFiles%\Microsoft Visual Studio\18\Community\VC" set "VS_ROOT=%ProgramFiles%\Microsoft Visual Studio\18\Community"
if not defined OPTI_BUILD set "OPTI_BUILD=exports\release-local"
set "OUT=%CD%\exports\dx10-menu"
if not exist "%OUT%" mkdir "%OUT%"
copy /y "%OPTI_BUILD%\OptiScaler.dll" "%OUT%\dxgi.dll" >nul || exit /b 2
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 -vcvars_ver=14.44 >nul || exit /b 2
cl /nologo /std:c++20 /EHsc /O2 /MT /W3 /utf-8 /DUNICODE /D_UNICODE tests\dx10_menu_smoke.cpp /Fe"%OUT%\dx10_menu_smoke.exe" /Fo"%OUT%\\" /link d3d10.lib user32.lib || exit /b 2
"%OUT%\dx10_menu_smoke.exe"
exit /b %errorlevel%
