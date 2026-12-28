@echo off
rem junctions.cmd on <checkout> [FidelityFX SDK 2.4] | off: the submodules under external\ as junctions to another
rem checkout's (same commits), FidelityFX-SDK-v2.4 to that folder, by default the checkout's too, for a build in this
rem worktree. Run "off" before any git command.
set "SRC=%~f2"
set "FFX=%~f3"
if "%~3"=="" set "FFX=%~f2\external\FidelityFX-SDK-v2.4"
if /i "%1"=="on" if not exist "%~f2\external\spdlog" echo pass the checkout to link to& exit /b 1
cd /d "%~dp0..\.."
for %%n in (FidelityFX-SDK FidelityFX-SDK-v2 magic_enum nvapi simpleini spdlog unordered_dense vulkan xess) do (
  if exist "external\%%n" rmdir "external\%%n"
  if /i "%1"=="on" (mklink /J "external\%%n" "%SRC%\external\%%n" >nul) else (mkdir "external\%%n")
)
if exist "external\FidelityFX-SDK-v2.4" rmdir "external\FidelityFX-SDK-v2.4"
if /i "%1"=="on" (mklink /J "external\FidelityFX-SDK-v2.4" "%FFX%" >nul) else (mkdir "external\FidelityFX-SDK-v2.4")
