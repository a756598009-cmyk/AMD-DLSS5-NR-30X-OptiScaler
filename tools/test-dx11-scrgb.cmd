@echo off
rem NR without upscaling on a half float back buffer (tests\dx11_scrgb_smoke.cpp), with a stand-in runtime and no model.
rem Needs an AMD GPU and exports\release-local\OptiScaler.dll (or the DLL given).
rem   tools\test-dx11-scrgb.cmd [OptiScaler.dll]
setlocal
cd /d "%~dp0.."
set "DLL=%~1"
if not defined DLL set "DLL=exports\release-local\OptiScaler.dll"
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath 2^>nul`) do set "VS_ROOT=%%I"
if not defined VS_ROOT if exist "%ProgramFiles%\Microsoft Visual Studio\18\Community\VC" set "VS_ROOT=%ProgramFiles%\Microsoft Visual Studio\18\Community"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 -vcvars_ver=14.44 >nul || exit /b 2
set "OUT=%CD%\exports\dx11-scrgb"
if not exist "%OUT%" mkdir "%OUT%"
copy /y "%DLL%" "%OUT%\dxgi.dll" >nul || exit /b 2
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 tests\dx11_scrgb_smoke.cpp /Fe"%OUT%\dx11_scrgb_smoke.exe" /Fo"%OUT%\a.obj" /link d3d11.lib dxgi.lib user32.lib || exit /b 2
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /LD tests\nr_reset_runtime.cpp /Fe"%OUT%\MochizukiNrRuntime.dll" /Fo"%OUT%\b.obj" || exit /b 2
set "FAILED=0"
for %%M in (rgba8 half) do call :run %%M
exit /b %FAILED%

:run
del "%OUT%\OptiScaler.log" 2>nul
(
  echo [DlssNr]
  echo Enabled=true
  echo PresentWithoutUpscaler=true
  echo NrBackend=mochizuki
  echo [Menu]
  echo DisableSplash=true
  echo [Log]
  echo LogToFile=true
  echo LogLevel=2
) > "%OUT%\OptiScaler.ini"
"%OUT%\dx11_scrgb_smoke.exe" %1 || set "FAILED=1"
copy /y "%OUT%\OptiScaler.log" "%OUT%\%1.log" >nul
exit /b
