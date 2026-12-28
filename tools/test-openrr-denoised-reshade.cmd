@echo off
rem mochizuki on OpenRR's denoised image with ReShade loaded by OptiScaler ([Plugins] LoadReshade=true): builds
rem tests\openrr_compiler_smoke.cpp and runs it three times on one scene: NrOnDenoised=off, display, and display with
rem ReShade, each for the same frames of the scene once the network (and in the display runs mochizuki) runs. Passes
rem when the NR ran in both display runs: the log's last word on it is not a refusal, and the output differs from the
rem off run's. Whether the output with ReShade is the one without it is only printed: OpenRR's part repeats from run
rem to run, mochizuki's on top of it in some runs only.
rem d3d12.dll is delay-loaded, as in a game that loads it after OptiScaler: OptiScaler's device hook then sits over
rem ReShade's and the split proxy wraps ReShade's list. Needs an RX 9000.
rem   tools\test-openrr-denoised-reshade.cmd <OptiScaler build dir> <OpenRR stage> <nvngx_dlssd.dll> <mochizuki stage>
rem                                          <ReShade dir> <scene dir> <out dir> [scene frames = 48]
rem OptiScaler build dir: OptiScaler.dll + OptiScaler.pdb. OpenRR stage: OpenNrRrRuntime.dll + opennr-rr\. mochizuki
rem stage: MochizukiNrRuntime.dll + dlssnr-amd\ with its model. ReShade dir: ReShade64.dll (6.7 or newer) + ReShade.ini.
setlocal EnableDelayedExpansion
cd /d "%~dp0.."
if "%~7"=="" goto usage
set "OUT=%~7"
set "END=%~8"
if not defined END set "END=48"
if not exist "%OUT%" mkdir "%OUT%"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /Iexternal\nvngx_dlss_sdk tests\openrr_compiler_smoke.cpp /Fe"%OUT%\openrr_compiler_smoke.exe" /Fo"%OUT%\openrr_compiler_smoke.obj" /link /DELAYLOAD:d3d12.dll delayimp.lib
if not %errorlevel%==0 exit /b 1
set "FAILED=0"
for %%C in (off display reshade) do (
  set "DIR=%OUT%\%%C"
  if not exist "!DIR!" mkdir "!DIR!"
  del /q "!DIR!\*.log" "!DIR!\*.txt" "!DIR!\ReShade*" 2>nul
  copy /y "%~1\OptiScaler.dll" "!DIR!\" >nul || exit /b 1
  copy /y "%~1\OptiScaler.pdb" "!DIR!\" >nul || exit /b 1
  copy /y "%OUT%\openrr_compiler_smoke.exe" "!DIR!\" >nul || exit /b 1
  copy /y "%~2\OpenNrRrRuntime.dll" "!DIR!\" >nul || exit /b 1
  xcopy /e /i /y /d /q "%~2\opennr-rr" "!DIR!\opennr-rr" >nul || exit /b 1
  copy /y "%~3" "!DIR!\opennr-rr\nvngx_dlssd.dll" >nul || exit /b 1
  copy /y "%~4\MochizukiNrRuntime.dll" "!DIR!\" >nul || exit /b 1
  xcopy /e /i /y /d /q "%~4\dlssnr-amd" "!DIR!\dlssnr-amd" >nul || exit /b 1
  set "MODE=display"
  set "RESHADE=false"
  set "NR=1"
  if %%C==off (
    set "MODE=off"
    set "NR=0"
  )
  if %%C==reshade (
    set "RESHADE=true"
    copy /y "%~5\ReShade64.dll" "!DIR!\" >nul || exit /b 1
    copy /y "%~5\ReShade.ini" "!DIR!\" >nul || exit /b 1
  )
  (
    echo [OpenNR-RR]
    echo Enabled=true
    echo NrOnDenoised=!MODE!
    echo [DlssNr]
    echo Enabled=true
    echo NrBackend=mochizuki
    echo [Plugins]
    echo LoadReshade=!RESHADE!
    echo [Log]
    echo LogToFile=true
    echo LogLevel=2
  ) > "!DIR!\OptiScaler.ini"
  pushd "!DIR!"
  .\openrr_compiler_smoke.exe "%~6" - 24 2000 0 0 0 %END% !NR! > out.txt 2>&1
  set "RESULT=!errorlevel!"
  popd
  set "HASH_%%C=none"
  for /f "tokens=8" %%H in ('findstr /c:"output hash" "!DIR!\out.txt"') do set "HASH_%%C=%%H"
  set "NR_%%C=runs"
  for /f "delims=" %%L in ('findstr /c:"mochizuki on the denoised image" "!DIR!\OptiScaler.log"') do set "LINE=%%L"
  if defined LINE if not "!LINE:is not running=!"=="!LINE!" set "NR_%%C=not running"
  set "LINE="
  echo %%C: exit !RESULT!, output !HASH_%%C!, NR on the denoised image: !NR_%%C!
  if not !RESULT!==0 set "FAILED=1"
  if not %%C==off if not "!NR_%%C!"=="runs" (
    set "FAILED=1"
    findstr /c:"is not running" /c:"rawInterfaceEscaped" "!DIR!\OptiScaler.log"
  )
)
if exist "%OUT%\reshade\ReShade.log" (echo ReShade wrote its log) else (
  echo FAIL: no ReShade.log, ReShade did not load
  set "FAILED=1"
)
if %FAILED%==1 goto done
if "%HASH_display%"=="%HASH_off%" (
  echo FAIL: the display run's output is the off run's, the NR changed nothing
  set "FAILED=1"
)
if "%HASH_reshade%"=="%HASH_off%" (
  echo FAIL: with ReShade the output is the off run's, the NR changed nothing
  set "FAILED=1"
)
if "%HASH_reshade%"=="%HASH_display%" (echo with ReShade: the same output as without it) else (
  echo with ReShade: not the same bits as without it, which mochizuki's output is not from run to run either
)
:done
if %FAILED%==0 (echo PASS) else (echo FAIL)
exit /b %FAILED%
:usage
echo usage: tools\test-openrr-denoised-reshade.cmd ^<OptiScaler build dir^> ^<OpenRR stage^> ^<nvngx_dlssd.dll^> ^<mochizuki stage^> ^<ReShade dir^> ^<scene dir^> ^<out dir^> [scene frames]
exit /b 2
