@echo off
rem NR switched on during the game: the lists it made before, native, record in two halves from their next Reset on
rem (tests\lmxxf_live_lists.cpp), without and with the D3D12 debug layer (Graphics Tools). On
rem Windows' software adapter (WARP): no GPU. Needs x64 MSVC cl.
setlocal
cd /d "%~dp0.."
set "OUT=exports\live-lists"
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /std:c++20 /EHsc /O2 /W4 /utf-8 /IOptiScaler\include tests\lmxxf_live_lists.cpp /Fe"%OUT%\lmxxf_live_lists.exe" /Fo"%OUT%\lmxxf_live_lists.obj" /link d3d12.lib dxgi.lib dxguid.lib uuid.lib OptiScaler\library\detours\detours.lib || exit /b 1
if "%1"=="build" exit /b 0
"%OUT%\lmxxf_live_lists.exe" warp || exit /b 1
"%OUT%\lmxxf_live_lists.exe" warp debug || exit /b 1
