@echo off
rem The queue RTSS's D3D11On12 device gets. No GPU work, no visible window.
rem It needs an x64 MSVC developer environment.   tools\test-rtss-queue.cmd
setlocal
cd /d "%~dp0.."
if not defined OUT set "OUT=exports\rtss-queue"
if not defined OPTI_BUILD set "OPTI_BUILD=exports\release-local"
if not exist "%OUT%" mkdir "%OUT%"
copy /y "%OPTI_BUILD%\OptiScaler.dll" "%OUT%\dxgi.dll" >nul || exit /b 2
copy /y OptiScaler.ini "%OUT%\" >nul || exit /b 2
echo.>"%OUT%\empty.cpp"
cl /nologo /LD "%OUT%\empty.cpp" /Fe"%OUT%\RTSSHooks64.dll" /Fo"%OUT%\empty.obj" /link /NOENTRY || exit /b 2
cl /nologo /std:c++20 /EHsc /W3 /utf-8 /MD /O2 tests\dx12_rtss_queue_smoke.cpp /Fe"%OUT%\smoke.exe" /Fo"%OUT%\smoke.obj" /link dxgi.lib d3d12.lib user32.lib
if not %errorlevel%==0 exit /b 2
"%OUT%\smoke.exe"
exit /b %errorlevel%
