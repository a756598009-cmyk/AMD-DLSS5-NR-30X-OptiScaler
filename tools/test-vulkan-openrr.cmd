@echo off
rem OpenRR on a Vulkan game's device through OptiScaler's hooks: builds tests\openrr_ngx_vk_smoke.cpp, stages it with the
rem built OptiScaler.dll, an OpenRR runtime stage (OpenNrRrRuntime.dll + opennr-rr\) and nvngx_dlssd.dll, and runs it on
rem a scene from OpenNR-Denoiser's scenes_out with both device chains (v12, game). Needs an RX 9000 / RX 7000.
rem   tools\test-vulkan-openrr.cmd <OptiScaler.dll> <runtime stage> <nvngx_dlssd.dll> <scene dir> <frames> <out dir>
setlocal EnableDelayedExpansion
cd /d "%~dp0.."
if "%~6"=="" goto usage
set "OUT=%~6"
if not exist "%OUT%" mkdir "%OUT%"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /Iexternal\vulkan\include /Iexternal\nvngx_dlss_sdk /Iexternal\nlohmann tests\openrr_ngx_vk_smoke.cpp /Fe"%OUT%\openrr_ngx_vk_smoke.exe" /Fo"%OUT%\openrr_ngx_vk_smoke.obj" /link OptiScaler\library\vulkan\vulkan-1.lib user32.lib
if not %errorlevel%==0 exit /b 1
set "FAILED=0"
for %%C in (v12 game) do (
  set "DIR=%OUT%\%%C"
  if not exist "!DIR!\frames" mkdir "!DIR!\frames"
  del /q "!DIR!\*.log" "!DIR!\frames\*" 2>nul
  copy /y "%~1" "!DIR!\OptiScaler.dll" >nul || exit /b 1
  copy /y "%OUT%\openrr_ngx_vk_smoke.exe" "!DIR!\" >nul || exit /b 1
  copy /y "%~2\OpenNrRrRuntime.dll" "!DIR!\" >nul || exit /b 1
  xcopy /e /i /y /d /q "%~2\opennr-rr" "!DIR!\opennr-rr" >nul || exit /b 1
  copy /y "%~3" "!DIR!\nvngx_dlssd.dll" >nul || exit /b 1
  (
    echo [OpenNR-RR]
    echo Enabled=true
    echo [Log]
    echo LogToFile=true
    echo LogLevel=2
  ) > "!DIR!\OptiScaler.ini"
  pushd "!DIR!"
  .\openrr_ngx_vk_smoke.exe "%~4" %~5 frames %%C
  set "RESULT=!errorlevel!"
  popd
  echo %%C: exit !RESULT!, log !DIR!\OptiScaler.log
  if not !RESULT!==0 set "FAILED=1"
)
exit /b %FAILED%
:usage
echo usage: tools\test-vulkan-openrr.cmd ^<OptiScaler.dll^> ^<runtime stage^> ^<nvngx_dlssd.dll^> ^<scene dir^> ^<frames^> ^<out dir^>
exit /b 2
