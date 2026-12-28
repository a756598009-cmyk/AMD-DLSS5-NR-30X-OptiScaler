@echo off
rem The final image's guides on Vulkan (OpenFG_VkGuides) against the D3D12 ones: builds tests\vulkan_guides_compare.cpp
rem with FidelityFX Optical Flow twice, SDK 2.3 for D3D12 as OptiScaler.vcxproj builds it and SDK 2.4's Vulkan backend
rem with the same shaders as SPIR-V (gen_ffx_opticalflow.ps1 -Spirv, VULKAN_SDK's dxc), and runs it on R8G8B8A8 and
rem B8G8R8A8 sources with the Vulkan validation layer. No window; needs a GPU with D3D12 and Vulkan.
rem   tools\test-vulkan-guides.cmd [output folder]
setlocal EnableDelayedExpansion
cd /d "%~dp0.."
set "OUT=%~1"
if not defined OUT set "OUT=exports\vulkan-guides"
if not defined VULKAN_SDK (echo FAIL: VULKAN_SDK is not set & exit /b 1)
if not exist "%OUT%\obj-dx12" mkdir "%OUT%\obj-dx12"
if not exist "%OUT%\obj-vk" mkdir "%OUT%\obj-vk"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
set "VSINSTALLDIR=%VS_ROOT%\"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
set "V2=external\FidelityFX-SDK-v2.3\Kits\FidelityFX"
set "V24=external\FidelityFX-SDK-v2.4\Kits\FidelityFX"
powershell -NoProfile -ExecutionPolicy Bypass -File tools\gen_ffx_opticalflow.ps1 -SdkDirectory external\FidelityFX-SDK-v2.3 -OutputDirectory "%OUT%\ffx-of" || exit /b 1
powershell -NoProfile -ExecutionPolicy Bypass -File tools\gen_ffx_opticalflow.ps1 -SdkDirectory external\FidelityFX-SDK-v2.3 -OutputDirectory "%OUT%\ffx-of-vk" -Spirv || exit /b 1
rem the D3D12 set: OptiScaler.vcxproj's ClCompile of the SDK 2.3 files, same names
cl /nologo /c /std:c++20 /EHsc /O2 /D_WINDOWS /DNDEBUG /DNOMINMAX /DTIF=OptiFfxTIF /DflushBarriers=OptiFfxFlushBarriers /DgetDX12ResourcePtr=OptiFfxGetDX12ResourcePtr /DffxGetCommandListDX12=OptiFfxGetCommandListDX12 /DffxGetDeviceDX12=OptiFfxGetDeviceDX12 /DffxGetResourceDX12=OptiFfxGetResourceDX12 /DffxAssertReport=OptiFfxAssertReport /DffxAssertSetPrintingCallback=OptiFfxAssertSetPrintingCallback /DffxSafeReleasePipeline=OptiFfxSafeReleasePipeline /DffxSafeReleaseCopyResource=OptiFfxSafeReleaseCopyResource /DffxSafeReleaseResource=OptiFfxSafeReleaseResource /DffxOpticalflowContextCreate=OptiFfxOpticalflowContextCreate /DffxOpticalflowContextDestroy=OptiFfxOpticalflowContextDestroy /DffxOpticalflowContextDispatch=OptiFfxOpticalflowContextDispatch /DffxOpticalflowContextGetGpuMemoryUsage=OptiFfxOpticalflowContextGetGpuMemoryUsage /DffxOpticalflowGetGpuMemoryUsage=OptiFfxOpticalflowGetGpuMemoryUsage /DffxOpticalflowGetSharedResourceDescriptions=OptiFfxOpticalflowGetSharedResourceDescriptions /DffxOpticalflowResourceIsNull=OptiFfxOpticalflowResourceIsNull /DopticalflowGetPermutationBlobByIndex=OptiFfxOpticalflowGetPermutationBlobByIndex /DopticalflowIsWave64=OptiFfxOpticalflowIsWave64 /I%V2%\api\include /I%V2%\api\internal /I%V2%\backend\dx12 /I%V2%\framegeneration\fsr3\include /I%V2%\framegeneration\fsr3\internal /Iexternal\FidelityFX-SDK\sdk\libs\pix /I"%OUT%\ffx-of" /Fo"%OUT%\obj-dx12\\" %V2%\api\internal\ffx_assert.cpp %V2%\api\internal\ffx_message.cpp %V2%\api\internal\ffx_object_management.cpp %V2%\backend\dx12\ffx_backends_dx12.cpp %V2%\backend\dx12\ffx_dx12.cpp %V2%\framegeneration\fsr3\internal\ffx_opticalflow.cpp %V2%\framegeneration\fsr3\internal\ffx_opticalflow_shaderblobs.cpp >"%OUT%\build.log" || (type "%OUT%\build.log" & exit /b 1)
rem the Vulkan set, as OptiScaler.vcxproj builds it
cl /nologo /c /std:c++20 /EHsc /O2 /D_WINDOWS /DNDEBUG /DNOMINMAX /FIOpenFG_VkFfxNames.h /IOptiScaler\framegen\openfg /IOptiScaler\framegen\openfg\vkffx /Iexternal\vulkan\include /I%V24%\api\include /I%V24%\api\internal /I%V24%\backend\vk /I%V24%\framegeneration\fsr3\include /I%V24%\framegeneration\fsr3\internal /I"%OUT%\ffx-of-vk" /Fo"%OUT%\obj-vk\\" %V24%\api\internal\ffx_assert.cpp %V24%\api\internal\ffx_object_management.cpp %V24%\backend\vk\ffx_vk.cpp %V24%\framegeneration\fsr3\internal\ffx_opticalflow.cpp %V24%\framegeneration\fsr3\internal\ffx_opticalflow_shaderblobs.cpp OptiScaler\framegen\openfg\OpenFG_VkGuides.cpp >>"%OUT%\build.log" || (type "%OUT%\build.log" & exit /b 1)
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /Iexternal\vulkan\include /I%V2%\api\include /I%V2%\api\internal /I%V2%\backend\dx12 /I%V2%\framegeneration\fsr3\include tests\vulkan_guides_compare.cpp "%OUT%\obj-dx12\*.obj" "%OUT%\obj-vk\*.obj" /Fe"%OUT%\vulkan_guides_compare.exe" /Fo"%OUT%\vulkan_guides_compare.obj" /link OptiScaler\library\vulkan\vulkan-1.lib d3d12.lib dxgi.lib d3dcompiler.lib dxguid.lib >>"%OUT%\build.log" || (type "%OUT%\build.log" & exit /b 1)
set "FAILED=0"
for %%M in (rgba bgra) do (
  set "ARG="
  if "%%M"=="bgra" set "ARG=bgra"
  "%OUT%\vulkan_guides_compare.exe" OptiScaler\dlssnr\amd\PresentExperimental.h !ARG! validate > "%OUT%\%%M.txt" 2>&1
  set "RESULT=!errorlevel!"
  echo %%M: exit !RESULT!, report %OUT%\%%M.txt
  if not !RESULT!==0 set "FAILED=1"
)
if "%FAILED%"=="0" (echo ALL PASSED) else (echo SOME FAILED)
exit /b %FAILED%
