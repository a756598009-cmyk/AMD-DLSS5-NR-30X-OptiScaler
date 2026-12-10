@echo off
rem OpenFG in a D3D11 game with an upscaler (FG Output OpenFG on the D3D11 -> D3D12 bridge): builds tests\dx11_openfg_smoke.cpp, stages it with
rem the built OptiScaler.dll as dxgi.dll, OpenFgRuntime.dll and its openfg\ folder, the FidelityFX D3D12 DLLs and
rem nvngx_dlssg.dll, and runs it at 2X (the FSR FG swapchain) and 4X (OpenFG's pacer under it), FG Input upscaler,
rem FSR 2.2 on D3D11, each a window for 2 x <seconds> with a resize between. Not part of the release set: it needs an AMD GPU and opens a
rem window.
rem   tools\test-dx11-openfg.cmd <runtime stage folder> <folder with amd_fidelityfx_*_dx12.dll> <nvngx_dlssg.dll> [seconds]
setlocal EnableDelayedExpansion
cd /d "%~dp0.."
if "%~3"=="" goto usage
set "SECONDS=%~4"
if not defined SECONDS set "SECONDS=12"
set "OUT=exports\dx11-openfg"
set "DLL=exports\release-local\OptiScaler.dll"
if not exist "%OUT%" mkdir "%OUT%"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
set "VSINSTALLDIR=%VS_ROOT%\"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /Iexternal\nvngx_dlss_sdk tests\dx11_openfg_smoke.cpp /Fe"%OUT%\dx11_openfg_smoke.exe" /Fo"%OUT%\dx11_openfg_smoke.obj" /link /DELAYLOAD:d3d11.dll /DELAYLOAD:dxgi.dll delayimp.lib d3d11.lib dxgi.lib user32.lib
if not %errorlevel%==0 exit /b 1
set "FAILED=0"
for %%M in (2 4) do (
  set "DIR=%OUT%\%%M"
  if not exist "!DIR!" mkdir "!DIR!"
  del /q "!DIR!\*.log" 2>nul
  copy /y "%DLL%" "!DIR!\dxgi.dll" >nul || exit /b 1
  copy /y "%OUT%\dx11_openfg_smoke.exe" "!DIR!\" >nul || exit /b 1
  copy /y "%~1\OpenFgRuntime.dll" "!DIR!\" >nul || exit /b 1
  xcopy /e /i /y /d /q "%~1\openfg" "!DIR!\openfg" >nul || exit /b 1
  copy /y "%~2\amd_fidelityfx_*_dx12.dll" "!DIR!\" >nul || exit /b 1
  copy /y "%~3" "!DIR!\nvngx_dlssg.dll" >nul || exit /b 1
  (
    echo [Upscalers]
    echo Dx11Upscaler=fsr22
    echo [FrameGen]
    echo FGInput=upscaler
    echo FGOutput=openfg
    echo OpenFGMultiplier=%%M
    echo [Log]
    echo LogToFile=true
    echo LogLevel=2
  ) > "!DIR!\OptiScaler.ini"
  powershell -NoProfile -Command "$p = Start-Process -FilePath '!DIR!\dx11_openfg_smoke.exe' -ArgumentList '%%M %SECONDS%' -WorkingDirectory '!DIR!' -NoNewWindow -PassThru; $null = $p.Handle; if (-not $p.WaitForExit(300000)) { $p.Kill(); Write-Output 'FAIL timeout'; exit 124 }; exit $p.ExitCode"
  set "RESULT=!errorlevel!"
  echo OpenFGMultiplier=%%M: exit !RESULT!, log !DIR!\OptiScaler.log
  if not !RESULT!==0 set "FAILED=1"
)
if "%FAILED%"=="0" (echo ALL PASSED) else (echo SOME FAILED)
exit /b %FAILED%

:usage
echo usage: %~nx0 ^<runtime stage folder^> ^<folder with amd_fidelityfx_*_dx12.dll^> ^<nvngx_dlssg.dll^> [seconds]
exit /b 2
