@echo off
rem OpenFG's first evaluations as Streamline's DLSS-FG makes them through Nvngx_OpenFG (Pragmata): the list closed after
rem every frame, with a cold and a warm pipeline cache, on a native list and on OptiScaler's CommandListProxy, with the
rem D3D12 debug layer. Needs an RX 9000 / RX 7000 and no game running.
rem   tools\test-openfg-sl-close.cmd <folder with OpenFgRuntime.dll and openfg\> <nvngx_dlssg.dll>
rem The same through OptiScaler's NGX FrameGeneration (proxy hooks, RestoreComputeSignature): tests\openfg_ngx_sl_smoke.cpp,
rem built with /Iexternal\nvngx_dlss_sdk and run in a folder with OptiScaler.dll as dxgi.dll (see its header).
setlocal EnableDelayedExpansion
cd /d "%~dp0.."
if "%~2"=="" (echo usage: %~nx0 ^<runtime stage^> ^<nvngx_dlssg.dll^> & exit /b 2)
set "OUT=exports\openfg-sl-close"
if not exist "%OUT%" mkdir "%OUT%"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 tests\openfg_sl_close_smoke.cpp /Fe"%OUT%\openfg_sl_close_smoke.exe" /Fo"%OUT%\openfg_sl_close_smoke.obj" >nul || exit /b 1
set "FAILED=0"
set "OFG_SL_DEBUG=1"
for %%L in (native proxy) do (
  set "ARGS="
  if "%%L"=="proxy" set "ARGS=--proxy"
  if exist "%OUT%\cache-%%L" rmdir /s /q "%OUT%\cache-%%L"
  for %%C in (cold warm) do (
    "%OUT%\openfg_sl_close_smoke.exe" "%~1" "%~2" "%OUT%\cache-%%L" 40 !ARGS! > "%OUT%\%%L-%%C.txt" 2> "%OUT%\%%L-%%C.err"
    set "RESULT=!errorlevel!"
    findstr /c:"Close()" "%OUT%\%%L-%%C.txt"
    echo %%L list, %%C cache: exit !RESULT!
    if not !RESULT!==0 set "FAILED=1"
  )
)
if "%FAILED%"=="0" (echo ALL PASSED) else (echo SOME FAILED)
exit /b %FAILED%
