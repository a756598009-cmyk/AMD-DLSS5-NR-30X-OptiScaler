@echo off
setlocal
cd /d "%~dp0.."

echo ==========================================
echo OpenNR OptiScaler V21 / 0.7.2 - VS2022 MSVC v143
echo ==========================================

rem Locate Visual Studio
if not defined VS_ROOT (
    for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
)

if not defined VS_ROOT (
    echo FAIL: Visual Studio C++ tools not found
    exit /b 1
)

set "VSINSTALLDIR=%VS_ROOT%\"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"

echo VS_ROOT=%VS_ROOT%

rem Initialize MSVC environment, use installed default toolset
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64
if errorlevel 1 exit /b 1

echo.
echo === Checking MSVC ===
where cl
if errorlevel 1 exit /b 1
cl /Bv

echo.
echo === Building OptiScaler Release x64 with v143 ===

if not exist "exports\release-local" mkdir "exports\release-local"

set "LINK=/DEBUG:FULL /PDBALTPATH:%%_PDB%% /MAP"

"%VS_ROOT%\MSBuild\Current\Bin\MSBuild.exe" "OptiScaler\OptiScaler.vcxproj" /m:4 /t:Build /p:Configuration=Release /p:Platform=x64 /p:PlatformToolset=v143 /p:PostBuildEventUseInBuild=false /p:SolutionDir="%CD%/" /p:OutDir="%CD%/exports/release-local/" /p:IntDir="%CD%/exports/release-local/obj/" /v:minimal /nologo /fl /flp:logfile=%CD%\exports\release-local\build-v143.log;verbosity=normal

if errorlevel 1 (
    echo.
    echo BUILD_FAILED - See exports\release-local\build-v143.log
    exit /b 1
)

if not exist "exports\release-local\OptiScaler.dll" (
    echo FAIL: OptiScaler.dll not produced
    exit /b 1
)

echo.
echo BUILD_OK exports\release-local\OptiScaler.dll
exit /b 0
