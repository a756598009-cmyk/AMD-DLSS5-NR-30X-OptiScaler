@echo off
rem The upscaler on a thread with little stack (UNCHARTED: Legacy of Thieves calls it from 192 KiB job fibers): builds
rem tests\ngx_stack_smoke.cpp, stages it with the built OptiScaler.dll as dxgi.dll and the runtimes of an installed
rem OptiScaler folder, and runs each upscaler on fibers of several sizes.
rem   tools\test-ngx-stack.cmd <OptiScaler runtime folder> [OptiScaler.dll]
setlocal
cd /d "%~dp0.."
set "DLL=%~2"
if "%DLL%"=="" set "DLL=exports\release-local\OptiScaler.dll"
set "OUT=exports\ngx-stack"
if not exist "%OUT%" mkdir "%OUT%"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
set "VSINSTALLDIR=%VS_ROOT%\"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /Iexternal\nvngx_dlss_sdk tests\ngx_stack_smoke.cpp /Fe"%OUT%\ngx_stack_smoke.exe" /Fo"%OUT%\ngx_stack_smoke.obj" || exit /b 1
xcopy /y /i /e /q "%~1" "%OUT%\OptiScaler" >nul || exit /b 1
copy /y "%DLL%" "%OUT%\dxgi.dll" >nul || exit /b 1
set "FAILED=0"
for %%U in (ffx xess fsr22 fsr21) do call :run sr %%U
call :run rr fsr-rr
if "%FAILED%"=="0" (echo ALL PASSED) else (echo SOME FAILED)
exit /b %FAILED%
:run
(
  echo [Upscalers]
  if "%1"=="sr" echo Dx12Upscaler=%2
  if "%1"=="rr" echo RRUpscaler=%2
  echo [DlssNr]
  echo Enabled=false
  echo [OpenNR-RR]
  echo Enabled=false
  echo [Log]
  echo LogToFile=true
  echo LogLevel=2
) > "%OUT%\OptiScaler.ini"
pushd "%OUT%"
for %%K in (4096 192 128 64) do (
  echo == %2, %%K KiB
  ngx_stack_smoke.exe %1 %%K
  if errorlevel 1 set "FAILED=1"
  if not errorlevel 0 set "FAILED=1"
  copy /y OptiScaler.log %2-%%K.log >nul
)
popd
exit /b 0
