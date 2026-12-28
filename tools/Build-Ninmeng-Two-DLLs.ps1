$ErrorActionPreference = 'Stop'

# Run from the extracted OpenNR-OptiScaler-1.0.0-opennr source root.
$root = (Get-Location).Path
$project = Join-Path $root 'OptiScaler\OptiScaler.vcxproj'
$runtimeBuild = Join-Path $root 'tools\build-mochizuki-runtime.cmd'
$runtimeOut = Join-Path $root 'exports\mochizuki-runtime'
$runtimeDll = Join-Path $runtimeOut 'MochizukiNrRuntime.dll'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'

if (!(Test-Path $project)) { throw "Run this script from the OpenNR-OptiScaler-1.0.0-opennr source root: $root" }
if (!(Test-Path $runtimeBuild)) { throw "Missing Mochizuki runtime build script: $runtimeBuild" }
if (!(Test-Path $vswhere)) { throw "VS2022 vswhere.exe not found: $vswhere" }
if (!$env:VULKAN_SDK) { throw 'VULKAN_SDK is not set. Install Vulkan SDK 1.4.357 or newer.' }
if (!(Test-Path (Join-Path $env:VULKAN_SDK 'Include\vulkan\vulkan.h'))) { throw 'VULKAN_SDK include directory is incomplete.' }

$vs = & $vswhere -latest -products '*' -property installationPath
if (!$vs) { throw 'Visual Studio 2022 installation not found.' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$msbuild = Join-Path $vs 'MSBuild\Current\Bin\MSBuild.exe'
if (!(Test-Path $vcvars)) { throw "vcvars64.bat not found: $vcvars" }
if (!(Test-Path $msbuild)) { throw "MSBuild.exe not found: $msbuild" }

New-Item -ItemType Directory -Force -Path $runtimeOut | Out-Null
$logRoot = Join-Path $root 'build-logs'
New-Item -ItemType Directory -Force -Path $logRoot | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$runtimeLog = Join-Path $logRoot "MochizukiNrRuntime-$stamp.log"
$optiLog = Join-Path $logRoot "OptiScaler-$stamp.log"

Write-Host "[1/4] Building MochizukiNrRuntime.dll and NR shader assets..." -ForegroundColor Cyan
$runtimeCmdFile = Join-Path $env:TEMP "Build-MochizukiRuntime-$stamp.cmd"
@"
@echo off
call "$vcvars"
if errorlevel 1 exit /b %errorlevel%
call "$runtimeBuild" "$runtimeOut"
exit /b %errorlevel%
"@ | Set-Content -LiteralPath $runtimeCmdFile -Encoding ASCII
$cmdInvocation = '""{0}" > "{1}" 2>&1"' -f $runtimeCmdFile, $runtimeLog
& $env:ComSpec /d /c $cmdInvocation
$runtimeExit = $LASTEXITCODE
Write-Host "`n========== Mochizuki Runtime 构建日志 ==========" -ForegroundColor Cyan
if (Test-Path -LiteralPath $runtimeLog) { Get-Content -LiteralPath $runtimeLog } else { Write-Warning "Runtime log was not created." }
if ($runtimeExit -ne 0) { throw "Mochizuki runtime build failed (exit $runtimeExit). See $runtimeLog" }
if (!(Test-Path $runtimeDll)) { throw "Runtime build returned success but DLL is missing: $runtimeDll" }

Write-Host "[2/4] Checking runtime exports..." -ForegroundColor Cyan
$dumpbin = Join-Path $vs 'VC\Tools\MSVC'
$dumpbinExe = Get-ChildItem $dumpbin -Filter dumpbin.exe -Recurse -File | Where-Object { $_.FullName -match '\\Hostx64\\x64\\dumpbin.exe$' } | Select-Object -First 1 -ExpandProperty FullName
if (!$dumpbinExe) { throw 'dumpbin.exe not found in VS2022.' }
$exports = & $dumpbinExe /nologo /exports $runtimeDll
$required = @('LmxxfNrGetApi','MochizukiNrSetControls','MochizukiNrGetFeatures','MochizukiNrGetControlDefaults')
foreach ($name in $required) {
    if (($exports -join "`n") -notmatch [regex]::Escape($name)) { throw "Required Runtime export missing: $name" }
}
$exports | Out-File (Join-Path $logRoot "MochizukiNrRuntime-exports-$stamp.txt") -Encoding utf8

Write-Host "[3/4] Building OptiScaler.dll (Release x64)..." -ForegroundColor Cyan
$solutionDir = $root.TrimEnd('\') + '\'
& $msbuild $project /m /t:Build /p:Configuration=Release /p:Platform=x64 "/p:SolutionDir=$solutionDir" /v:minimal "/flp:logfile=$optiLog;verbosity=normal"
$optiExit = $LASTEXITCODE
if ($optiExit -ne 0) { throw "OptiScaler build failed (exit $optiExit). See $optiLog" }

$package = Join-Path $root 'x64\Release\a'
$optiDll = Join-Path $package 'OptiScaler.dll'
if (!(Test-Path $optiDll)) { throw "OptiScaler build returned success but packaged DLL is missing: $optiDll" }

Write-Host "[4/4] Staging the matching Runtime beside OptiScaler..." -ForegroundColor Cyan
Copy-Item -LiteralPath $runtimeDll -Destination (Join-Path $package 'MochizukiNrRuntime.dll') -Force
$runtimeAssets = Join-Path $runtimeOut 'dlssnr-amd'
if (!(Test-Path $runtimeAssets)) { throw "Runtime shader/assets directory missing: $runtimeAssets" }
$packageAssets = Join-Path $package 'dlssnr-amd'
if (Test-Path $packageAssets) { Remove-Item $packageAssets -Recurse -Force }
Copy-Item -LiteralPath $runtimeAssets -Destination $packageAssets -Recurse -Force

Write-Host "`nSUCCESS: both DLLs were built and staged." -ForegroundColor Green
Get-Item $optiDll,(Join-Path $package 'MochizukiNrRuntime.dll') | Select-Object FullName,Length,LastWriteTime | Format-Table -AutoSize
Write-Host "Package folder: $package"
Write-Host "Runtime export check: PASS"
Write-Host "Build logs: $logRoot"
