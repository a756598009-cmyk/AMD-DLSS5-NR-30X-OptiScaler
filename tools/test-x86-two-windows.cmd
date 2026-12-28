@echo off
rem A 32-bit game with two windows, each with its own OpenGL context or D3D11 device (half: the first presents half
rem floats, which stay native on an HDR display): builds and runs
rem tests\x86_two_windows_smoke.cpp in the proxies' folders, which tools\build-dx9-x86.cmd fills. Needs a GPU; its windows
rem are on a desktop of their own. An empty DLL stands for OptiScaler, so no NR runs.
rem   tools\test-x86-two-windows.cmd [seconds]
setlocal
cd /d "%~dp0.."
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath 2^>nul`) do set "VS_ROOT=%%I"
if not defined VS_ROOT if exist "%ProgramFiles%\Microsoft Visual Studio\18\Community\VC" set "VS_ROOT=%ProgramFiles%\Microsoft Visual Studio\18\Community"
set "SECONDS=%~1"
if not defined SECONDS set "SECONDS=8"
set "OUT=%CD%\exports\x86-two-windows"
if not exist "%OUT%" mkdir "%OUT%"
setlocal
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 -vcvars_ver=14.44 >nul || exit /b 2
echo int empty; > "%OUT%\empty.cpp"
cl /nologo /LD "%OUT%\empty.cpp" /Fe"%OUT%\OptiScaler.dll" /Fo"%OUT%\\" || exit /b 2
endlocal
setlocal
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x86 -vcvars_ver=14.44 >nul || exit /b 2
cl /nologo /std:c++20 /EHsc /O2 /MT /W3 /utf-8 /DUNICODE /D_UNICODE tests\x86_two_windows_smoke.cpp /Fe"%OUT%\x86_two_windows_smoke.exe" /Fo"%OUT%\\" /link opengl32.lib d3d11.lib user32.lib gdi32.lib || exit /b 2
endlocal
set "FAILED=0"
for %%M in (gl dxgi half) do call :run %%M || set "FAILED=1"
exit /b %FAILED%

:run
set "DIR=%OUT%\%1"
if not exist "%DIR%\OptiScaler64" mkdir "%DIR%\OptiScaler64"
if "%1"=="gl" (copy /y exports\gl-x86\opengl32.dll "%DIR%" >nul) else copy /y exports\dxgi-x86\dxgi.dll "%DIR%" >nul
if errorlevel 1 exit /b 1
copy /y exports\dx9-x86\OptiScaler64\OptiScalerDx9Host.exe "%DIR%\OptiScaler64" >nul || exit /b 1
copy /y "%OUT%\OptiScaler.dll" "%DIR%\OptiScaler64" >nul
copy /y "%OUT%\x86_two_windows_smoke.exe" "%DIR%" >nul
"%DIR%\x86_two_windows_smoke.exe" %1 %SECONDS%
exit /b %errorlevel%
