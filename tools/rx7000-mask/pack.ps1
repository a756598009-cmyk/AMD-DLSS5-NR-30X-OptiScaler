# pack.ps1 <confirm kit laid out (...\OpenNR-RX7000-confirm\files)> <runtime build dir> <old g_vitattncm.spv> <isadump.exe> <out dir> <v16 shaders-rdna3>
# Lays the RX 7000 ViT attention kit out in <out dir>\OpenNR-RX7000-mask and zips it. From the confirm kit: mz_e2e,
# compare, vkprobe, test.png, the RX 9070 XT references of the small model at 648p, 720p and 1080p, and the list of
# shaders-rdna3 modules the network builds (the same names are taken from the build). From the build:
# MochizukiNrRuntime.dll (k\), shaders\renodx and those shaders-rdna3 modules, whose g_vitattncm.spv is the fixed
# body (variants\fix); <old g_vitattncm.spv> is 0.6.10's (variants\old). <v16 shaders-rdna3>: the RDNA3 set built with
# NR_B_V16=1; the modules where it differs go in variants\v16, the build's own ones in variants\ship. No model: the kit
# downloads it.
param([string]$confirm, [string]$build, [string]$old, [string]$isadump, [string]$out, [string]$v16)
$ErrorActionPreference = 'Stop'
$kit = Join-Path $out 'OpenNR-RX7000-mask'
$f = Join-Path $kit 'files'
if (Test-Path -LiteralPath $kit) { Remove-Item -LiteralPath $kit -Recurse -Force }
New-Item -ItemType Directory -Force -Path "$f\k", "$f\reference", "$f\dlssnr-amd\shaders", "$f\variants\old", "$f\variants\fix", "$f\variants\v16", "$f\variants\ship" | Out-Null
Copy-Item "$build\MochizukiNrRuntime.dll" "$f\k\"
Copy-Item -Recurse "$build\dlssnr-amd\shaders\renodx" "$f\dlssnr-amd\shaders\renodx"
$src = (Resolve-Path -LiteralPath "$build\dlssnr-amd\shaders-rdna3").Path
$names = (Resolve-Path -LiteralPath "$confirm\dlssnr-amd\shaders-rdna3").Path
foreach ($x in Get-ChildItem -LiteralPath $names -Recurse -File) {
    $rel = $x.FullName.Substring($names.Length + 1)
    $to = Join-Path "$f\dlssnr-amd\shaders-rdna3" $rel
    New-Item -ItemType Directory -Force -Path (Split-Path $to) | Out-Null
    Copy-Item -LiteralPath (Join-Path $src $rel) -Destination $to
}
Copy-Item "$src\g_vitattncm.spv" "$f\variants\fix\"
Copy-Item $old "$f\variants\old\g_vitattncm.spv"
foreach ($x in Get-ChildItem -LiteralPath $v16 -Filter 'g_*.spv') {
    $own = Join-Path "$f\dlssnr-amd\shaders-rdna3" $x.Name
    if ((Test-Path -LiteralPath $own) -and (Get-FileHash $own).Hash -ne (Get-FileHash $x.FullName).Hash) {
        Copy-Item -LiteralPath $x.FullName "$f\variants\v16\"
        Copy-Item -LiteralPath $own "$f\variants\ship\"
    }
}
foreach ($s in 'records', 'shaders') {
    New-Item -ItemType Directory -Force -Path "$f\dlssnr-amd\aco\$s" | Out-Null
    Set-Content -LiteralPath "$f\dlssnr-amd\aco\$s\README.txt" -Value 'Empty on purpose: this kit runs the driver''s compiler only.'
}
Copy-Item "$confirm\mz_e2e.exe", "$confirm\compare.exe", "$confirm\vkprobe.exe", "$confirm\test.png", $isadump "$f\"
foreach ($s in '1152x648', '1280x720', '1920x1080') { Copy-Item "$confirm\reference\img_small_${s}_*.jxr" "$f\reference\" }
Copy-Item "$PSScriptRoot\kit.ps1" "$f\"
Copy-Item "$PSScriptRoot\run-test.bat", "$PSScriptRoot\README.txt" "$kit\"
$zip = Join-Path $out 'OpenNR-RX7000-mask.zip'
Remove-Item -LiteralPath $zip -ErrorAction SilentlyContinue
Compress-Archive -Path $kit -DestinationPath $zip -CompressionLevel Optimal
$h = (Get-FileHash -Algorithm SHA256 $zip).Hash
Set-Content -LiteralPath "$zip.sha256.txt" -Value "$h  OpenNR-RX7000-mask.zip"
"$zip $((Get-Item $zip).Length) $h"
