@echo off
rem tests\ngx_vk_smoke.cpp, no window: the FSR FG replacement behind NGX FrameGeneration on Vulkan clears
rem DLSSG.OutputDisableInterpolation and generates a frame; a flat colour keeps its red, green and blue through FSR 2.2
rem into every 10-bit format.
rem   tools\test-ngx-vk.cmd <folder with amd_fidelityfx_vk.dll>
setlocal EnableDelayedExpansion
cd /d "%~dp0.."
if "%~1"=="" (echo usage: %~nx0 ^<folder with amd_fidelityfx_vk.dll^> & exit /b 2)
set "OUT=exports\ngx-vk"
if not exist "%OUT%" mkdir "%OUT%"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
set "VSINSTALLDIR=%VS_ROOT%\"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /Iexternal\vulkan\include /Iexternal\nvngx_dlss_sdk tests\ngx_vk_smoke.cpp /Fe"%OUT%\ngx_vk_smoke.exe" /Fo"%OUT%\ngx_vk_smoke.obj" /link OptiScaler\library\vulkan\vulkan-1.lib || exit /b 1
copy /y "exports\release-local\OptiScaler.dll" "%OUT%\" >nul || exit /b 1
copy /y "%~1\amd_fidelityfx_vk.dll" "%OUT%\" >nul || exit /b 1
(
  echo [Upscalers]
  echo VulkanUpscaler=fsr22
  echo [FrameGen]
  echo FGInput=nvngxfg
  echo FGNvngxReplacement=ffx
  echo [Log]
  echo LogToFile=true
  echo LogLevel=2
) > "%OUT%\OptiScaler.ini"
set "FAILED=0"
cd /d "%OUT%"
for %%A in ("fg" "colour rgba16f a2b10" "colour rgba16f a2r10" "colour a2r10 rgba16f" "colour a2r10 a2r10") do (
  echo %%~A
  powershell -NoProfile -Command "$p = Start-Process -FilePath '.\ngx_vk_smoke.exe' -ArgumentList '%%~A' -NoNewWindow -PassThru; $null = $p.Handle; if (-not $p.WaitForExit(120000)) { $p.Kill(); Write-Output 'FAIL timeout'; exit 124 }; exit $p.ExitCode"
  if not !errorlevel!==0 set "FAILED=1"
)
if "%FAILED%"=="0" (echo ALL PASSED) else (echo SOME FAILED)
exit /b %FAILED%
