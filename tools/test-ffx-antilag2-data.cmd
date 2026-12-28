@echo off
rem AMD's presenter thread against the Anti-Lag 2 private data of the swapchain (tests\ffx_antilag2_data_race.cpp).
rem WARP, hidden window, no GPU work.
rem   tools\test-ffx-antilag2-data.cmd [seconds]
setlocal
cd /d "%~dp0.."
set "OUT=exports\ffx-antilag2-data"
set "FFX=external\FidelityFX-SDK-v2.4\Kits\FidelityFX"
if not exist "%OUT%" mkdir "%OUT%"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /I"%FFX%\api\include" /I"%FFX%\framegeneration\include" tests\ffx_antilag2_data_race.cpp /Fe"%OUT%\ffx_antilag2_data_race.exe" /Fo"%OUT%\ffx_antilag2_data_race.obj" /link user32.lib d3d12.lib dxgi.lib >"%OUT%\build.log" || (type "%OUT%\build.log" & exit /b 1)
set "SECONDS=%~1"
if "%SECONDS%"=="" set "SECONDS=10"
set "FAILED=0"
for %%M in ("" "toggle" "pacer" "pacer toggle" "game" "pacer game") do (
  echo once %%~M
  "%OUT%\ffx_antilag2_data_race.exe" "%FFX%\signedbin\amd_fidelityfx_framegeneration_dx12.dll" once %SECONDS% %%~M || set "FAILED=1"
)
if "%FAILED%"=="0" (echo ALL PASSED) else (echo SOME FAILED)
exit /b %FAILED%
