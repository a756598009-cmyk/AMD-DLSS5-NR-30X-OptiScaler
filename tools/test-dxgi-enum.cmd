@echo off
rem The adapter list a game reads through OptiScaler as dxgi.dll ends with null, as DXGI's. No GPU work, no window.
rem It needs an x64 MSVC developer environment.   tools\test-dxgi-enum.cmd
setlocal
cd /d "%~dp0.."
set "OUT=exports\dxgi-enum"
if not defined OPTI_BUILD set "OPTI_BUILD=exports\release-local"
if not exist "%OUT%" mkdir "%OUT%"
copy /y "%OPTI_BUILD%\OptiScaler.dll" "%OUT%\dxgi.dll" >nul || exit /b 2
copy /y OptiScaler.ini "%OUT%\" >nul || exit /b 2
cl /nologo /std:c++20 /EHsc /W3 /utf-8 /MD /O2 tests\dxgi_enum_smoke.cpp /Fe"%OUT%\dxgi_enum_smoke.exe" /Fo"%OUT%\dxgi_enum_smoke.obj"
if not %errorlevel%==0 exit /b 2
"%OUT%\dxgi_enum_smoke.exe"
exit /b %errorlevel%
