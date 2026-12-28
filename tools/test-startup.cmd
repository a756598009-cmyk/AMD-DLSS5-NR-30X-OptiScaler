@echo off
rem The first seconds of a game with OptiScaler: builds tests\startup_smoke.cpp and runs it with the built OptiScaler.dll.
rem   tools\test-startup.cmd <folder with D3D12_OptiScaler> [OptiScaler.dll]
rem The D3D12Core.dll there must be newer than the one of Windows, or Windows keeps its own and "packed" fails.
setlocal
cd /d "%~dp0.."
set "DLL=%~2"
if "%DLL%"=="" set "DLL=exports\release-local\OptiScaler.dll"
set "OUT=exports\startup"
if exist "%OUT%" rd /s /q "%OUT%"
mkdir "%OUT%"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
set "VSINSTALLDIR=%VS_ROOT%\"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 tests\startup_smoke.cpp /Fe"%OUT%\startup_smoke.exe" /Fo"%OUT%\startup_smoke.obj" dxgi.lib version.lib || exit /b 1
xcopy /y /i /e /q "%~1\D3D12_OptiScaler" "%OUT%\D3D12_OptiScaler" >nul || exit /b 1
copy /y "%DLL%" "%OUT%\dxgi.dll" >nul || exit /b 1
(
  echo [FSR]
  echo FsrAgilitySDKUpgrade=true
  echo [Hotfix]
  echo CheckForUpdate=false
  echo [Log]
  echo LogToFile=true
  echo LogLevel=2
) > "%OUT%\OptiScaler.ini"
set "FAILED=0"
pushd "%OUT%"
call :run packed 5
(
  echo [Hotfix]
  echo CheckForUpdate=false
  echo [Log]
  echo LogToFile=true
  echo LogLevel=2
) > OptiScaler.ini
call :run race 60
copy /y dxgi.dll version.dll >nul
call :run copies 5
popd
if "%FAILED%"=="0" (echo ALL PASSED) else (echo SOME FAILED)
exit /b %FAILED%
:run
set "BAD=0"
for /l %%K in (1,1,%2) do (
  .\startup_smoke.exe %1 > %1.txt 2>&1
  if errorlevel 1 (set /a BAD+=1 >nul & copy /y OptiScaler.log %1-failed.log >nul)
  if not errorlevel 0 (set /a BAD+=1 >nul & copy /y OptiScaler.log %1-failed.log >nul)
)
findstr /b "OK FAILED CRASH" %1.txt
echo == %1: %BAD% of %2 failed
if not "%BAD%"=="0" set "FAILED=1"
exit /b 0
