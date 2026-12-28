@echo off
rem Instances, devices and swapchains a Vulkan game makes, destroys and makes again with OpenFG on its present
rem ([FrameGen] OpenFGVulkanNative): builds tests\vulkan_lifecycle_smoke.cpp, stages it with the built OptiScaler.dll and
rem runs every case, "resize" once more with final-image NR when the stage folder has MochizukiNrRuntime.dll. The window
rem stays behind the others. Not part of the release set: it needs an RX 9000. [validate] adds the Khronos layer.
rem   tools\test-vulkan-lifecycle.cmd <runtime stage folder> <folder with amd_fidelityfx_vk.dll> <nvngx_dlssg.dll> [validate]
setlocal EnableDelayedExpansion
cd /d "%~dp0.."
if "%~3"=="" goto usage
set "OUT=exports\vulkan-lifecycle"
if not defined DLL set "DLL=exports\release-local\OptiScaler.dll"
if not defined CASES set "CASES=probe retired resize redevice probefirst second quit laterext ffxinput"
if not exist "%OUT%" mkdir "%OUT%"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
set "VSINSTALLDIR=%VS_ROOT%\"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /Iexternal\vulkan\include /Iexternal\FidelityFX-SDK\ffx-api\include\ffx_api tests\vulkan_lifecycle_smoke.cpp /Fe"%OUT%\vulkan_lifecycle_smoke.exe" /Fo"%OUT%\vulkan_lifecycle_smoke.obj" /link OptiScaler\library\vulkan\vulkan-1.lib user32.lib
if not %errorlevel%==0 exit /b 1
xcopy /e /i /y /d /q "%~1" "%OUT%" >nul || exit /b 1
copy /y "%DLL%" "%OUT%\OptiScaler.dll" >nul || exit /b 1
copy /y "%~2\amd_fidelityfx_vk.dll" "%OUT%\" >nul || exit /b 1
copy /y "%~3" "%OUT%\nvngx_dlssg.dll" >nul || exit /b 1
set "FAILED=0"
for %%C in (%CASES%) do call :run %%C fg false %~4
if exist "%~1\MochizukiNrRuntime.dll" call :run resize nr true %~4
if "%FAILED%"=="0" (echo ALL PASSED) else (echo SOME FAILED)
exit /b %FAILED%

:run
(
  echo [FrameGen]
  echo Enabled=true
  echo FGInput=upscaler
  echo FGOutput=openfg
  echo OpenFGFinalImage=true
  echo OpenFGVulkanFinalImage=true
  echo OpenFGVulkanNative=true
  echo OpenFGMultiplier=2
  echo [DlssNr]
  echo Enabled=%3
  echo PresentWithoutUpscaler=true
  echo NrBackend=mochizuki
  echo [Log]
  echo LogToFile=true
  echo LogLevel=2
) > "%OUT%\OptiScaler.ini"
del /q "%OUT%\OptiScaler.log" 2>nul
powershell -NoProfile -Command "$p = Start-Process -FilePath '%OUT%\vulkan_lifecycle_smoke.exe' -ArgumentList '%1 %2 %4' -WorkingDirectory '%OUT%' -NoNewWindow -PassThru; $null = $p.Handle; if (-not $p.WaitForExit(180000)) { $p.Kill(); Write-Output 'FAIL timeout'; exit 124 }; exit $p.ExitCode"
set "RESULT=%errorlevel%"
if exist "%OUT%\OptiScaler.log" copy /y "%OUT%\OptiScaler.log" "%OUT%\%1-%2.log" >nul
echo %1 %2 %4: exit %RESULT%
if not %RESULT%==0 set "FAILED=1"
exit /b 0

:usage
echo usage: %~nx0 ^<runtime stage folder^> ^<folder with amd_fidelityfx_vk.dll^> ^<nvngx_dlssg.dll^> [validate]
exit /b 2
