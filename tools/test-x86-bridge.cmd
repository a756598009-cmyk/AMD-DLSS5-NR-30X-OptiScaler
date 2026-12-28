@echo off
rem The 32-bit bridge's logic without a GPU or a game: tests\x86_bridge_test.cpp (x86, the D3D9 proxy inside) and
rem tests\x86_host_test.cpp (x64, the host inside, on WARP), and the hidden window of the D3D11 frame generation
rem swapchain, tests\hidden_window_test.cpp. No window shows and no key is sent.
rem   tools\test-x86-bridge.cmd
setlocal
cd /d "%~dp0.."
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath 2^>nul`) do set "VS_ROOT=%%I"
if not defined VS_ROOT if exist "%ProgramFiles%\Microsoft Visual Studio\18\Community\VC" set "VS_ROOT=%ProgramFiles%\Microsoft Visual Studio\18\Community"
set "OUT=%CD%\exports\x86-bridge-test"
if not exist "%OUT%" mkdir "%OUT%"
set "FLAGS=/nologo /std:c++20 /EHsc /O2 /MT /W3 /utf-8 /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DUNICODE /D_UNICODE"
set "FAILED=0"
setlocal
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x86 -vcvars_ver=14.44 >nul || exit /b 2
cl %FLAGS% tests\x86_bridge_test.cpp /Fe"%OUT%\x86_bridge_test.exe" /Fo"%OUT%\\" /link dxgi.lib user32.lib dxguid.lib || exit /b 2
cl %FLAGS% tests\x86_resize_target_test.cpp /Fe"%OUT%\x86_resize_target_test.exe" /Fo"%OUT%\\" /link d3d11.lib dxgi.lib user32.lib dxguid.lib || exit /b 2
endlocal
setlocal
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 -vcvars_ver=14.44 >nul || exit /b 2
cl %FLAGS% tests\x86_host_test.cpp /Fe"%OUT%\x86_host_test.exe" /Fo"%OUT%\\" /link d3d11.lib dxgi.lib user32.lib || exit /b 2
cl %FLAGS% tests\hidden_window_test.cpp /Fe"%OUT%\hidden_window_test.exe" /Fo"%OUT%\\" /link d3d11.lib user32.lib || exit /b 2
endlocal
for %%T in (x86_bridge_test x86_resize_target_test x86_host_test hidden_window_test) do "%OUT%\%%T.exe" || set "FAILED=1"
exit /b %FAILED%
