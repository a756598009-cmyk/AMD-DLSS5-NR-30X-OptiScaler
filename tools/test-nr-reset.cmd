@echo off
rem The game's history resets and the NR's network: builds tests\nr_reset_smoke.cpp and its stand-in for the mochizuki
rem runtime (tests\nr_reset_runtime.cpp, no model, no network), stages them with the built OptiScaler.dll as dxgi.dll and
rem runs the test on D3D12 and D3D11 (FSR 2.2 w/Dx12), NR before and after the upscaler, and on Vulkan
rem (tests\vulkan_seam_smoke.cpp reset). live: the game starts with NR off and it is switched on later (needs
rem OptiScaler.pdb beside the DLL). Needs an AMD GPU.
rem   tools\test-nr-reset.cmd [OptiScaler.dll]
rem Set BOIL=0.95 first to run them with the boiling filter on.
setlocal
cd /d "%~dp0.."
set "DLL=%~1"
if "%DLL%"=="" set "DLL=exports\release-local\OptiScaler.dll"
set "OUT=exports\nr-reset"
if not exist "%OUT%\vk" mkdir "%OUT%\vk"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
set "VSINSTALLDIR=%VS_ROOT%\"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /Iexternal\nvngx_dlss_sdk tests\nr_reset_smoke.cpp /Fe"%OUT%\nr_reset_smoke.exe" /Fo"%OUT%\nr_reset_smoke.obj" || exit /b 1
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /LD tests\nr_reset_runtime.cpp /Fe"%OUT%\MochizukiNrRuntime.dll" /Fo"%OUT%\nr_reset_runtime.obj" || exit /b 1
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /Iexternal\vulkan\include /Iexternal\nvngx_dlss_sdk tests\vulkan_seam_smoke.cpp /Fe"%OUT%\vk\vulkan_seam_smoke.exe" /Fo"%OUT%\vulkan_seam_smoke.obj" /link OptiScaler\library\vulkan\vulkan-1.lib user32.lib || exit /b 1
copy /y "%DLL%" "%OUT%\vk\OptiScaler.dll" >nul || exit /b 1
copy /y "%OUT%\MochizukiNrRuntime.dll" "%OUT%\vk\" >nul || exit /b 1
copy /y "%DLL%" "%OUT%\dxgi.dll" >nul || exit /b 1
set "FAILED=0"
for %%P in (auto after) do for %%A in (d3d12 d3d11) do call :run %%A %%P false true
for %%P in (auto after) do for %%A in (d3d12 d3d11) do call :run %%A %%P true true cut
copy /y "%DLL:.dll=.pdb%" "%OUT%\" >nul || exit /b 1
for %%P in (auto after) do for %%A in (d3d12 d3d11) do call :run %%A %%P false false live
call :vulkan true
copy /y "%DLL:.dll=.pdb%" "%OUT%\vk\" >nul || exit /b 1
call :vulkan false live
if "%FAILED%"=="0" (echo ALL PASSED) else (echo SOME FAILED)
exit /b %FAILED%
:run
(
  echo [Upscalers]
  echo Dx12Upscaler=fsr22
  echo Dx11Upscaler=fsr22_12
  echo [DlssNr]
  echo Enabled=%4
  echo NrBackend=mochizuki
  echo MochizukiPlacement=%2
  echo PresentWithoutUpscaler=false
  echo SceneCutReset=%3
  if defined BOIL echo MochizukiBoilFilter=%BOIL%
  echo [Log]
  echo LogToFile=true
  echo LogLevel=1
) > "%OUT%\OptiScaler.ini"
del /q "%OUT%\OptiScaler.log" 2>nul
echo === %1, MochizukiPlacement=%2 %5
pushd "%OUT%"
.\nr_reset_smoke.exe %1 %5
if not "%errorlevel%"=="0" set "FAILED=1"
popd
copy /y "%OUT%\OptiScaler.log" "%OUT%\%1-%2%5.log" >nul 2>nul
exit /b 0
:vulkan
(
  echo [Upscalers]
  echo VulkanUpscaler=fsr22
  echo [DlssNr]
  echo Enabled=%1
  echo NrBackend=mochizuki
  echo [Log]
  echo LogToFile=true
  echo LogLevel=1
) > "%OUT%\vk\OptiScaler.ini"
del /q "%OUT%\vk\OptiScaler.log" 2>nul
echo === vulkan %2
pushd "%OUT%\vk"
.\vulkan_seam_smoke.exe reset %2
if not "%errorlevel%"=="0" set "FAILED=1"
popd
exit /b 0
