# Compiles the FidelityFX SDK's optical-flow shaders with dxc into the permutation headers
# ffx_opticalflow_shaderblobs.cpp includes; OptiScaler.vcxproj runs it before ClCompile on x64. Taken from the Magpie fork
# (SAOG0721/Magpie@3841698, scripts/Generate-FidelityFXOpticalFlowShaders.ps1, GPLv3), so the flow is
# compiled exactly as the reference build compiles it: cs_6_2, FP32, wave64 and 16-bit as aliases.
# -Spirv: the same sources as SPIR-V for the Vulkan backend (OpenFG_VkGuides), with the Vulkan SDK's dxc, plus the
# guide shaders of the D3D12 final image (densify taken from PresentExperimental.h) in opti_vk_guides_spirv.h.

param(
    [Parameter(Mandatory = $true)]
    [string]$SdkDirectory,
    [Parameter(Mandatory = $true)]
    [string]$OutputDirectory,
    [string]$DxcPath = '',
    [switch]$Spirv,
    # SPIR-V only: masked SAD that RADV/ACO turns into v_msad_u8. AMD's Windows Vulkan driver does not, and runs it
    # ~15% slower than the software SAD, so it is for the Linux builds.
    [switch]$VkMsad
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

$sdk = [System.IO.Path]::GetFullPath($SdkDirectory)
$output = [System.IO.Path]::GetFullPath($OutputDirectory)
if ($Spirv) {
    if (-not $env:VULKAN_SDK) { throw 'VULKAN_SDK is not set: the SPIR-V shaders need its dxc' }
    if (-not $DxcPath) { $DxcPath = Join-Path $env:VULKAN_SDK 'Bin\dxc.exe' }
    $SpirvDis = Join-Path $env:VULKAN_SDK 'Bin\spirv-dis.exe'
}
if (-not $DxcPath) {
    # vcvars names the SDK it found, which is not always under Program Files (x86).
    $kitRoot = if ($env:WindowsSdkDir) { $env:WindowsSdkDir } else { Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10' }
    $kitBin = Join-Path $kitRoot 'bin'
    $DxcPath = Get-ChildItem -LiteralPath $kitBin -Filter dxc.exe -Recurse -File |
        Where-Object { $_.FullName -match '\\x64\\dxc\.exe$' } |
        Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
}
if (-not (Test-Path -LiteralPath $DxcPath)) {
    throw "DXC was not found: $DxcPath"
}
New-Item -ItemType Directory -Force -Path $output | Out-Null

$passes = @(
    "ffx_opticalflow_compute_luminance_pyramid_pass",
    "ffx_opticalflow_compute_optical_flow_advanced_pass_v5",
    "ffx_opticalflow_compute_scd_divergence_pass",
    "ffx_opticalflow_filter_optical_flow_pass_v5",
    "ffx_opticalflow_generate_scd_histogram_pass",
    "ffx_opticalflow_prepare_luma_pass",
    "ffx_opticalflow_scale_optical_flow_advanced_pass_v5"
)

function Write-IfChanged([string]$path, [string]$content) {
    if ([System.IO.File]::Exists($path) -and
        [System.IO.File]::ReadAllText($path) -ceq $content) { return }
    [System.IO.File]::WriteAllText($path, $content, [System.Text.UTF8Encoding]::new($false))
}

function Get-Sha256([string]$path) {
    $algorithm = [System.Security.Cryptography.SHA256]::Create()
    $stream = [System.IO.File]::OpenRead($path)
    try { return [BitConverter]::ToString($algorithm.ComputeHash($stream)).Replace('-', '') }
    finally { $stream.Dispose(); $algorithm.Dispose() }
}

# Hash the generator (including its compiler options), SDK includes, and the
# actual compiler/runtime. Timestamps alone miss restored or switched SDKs.
$inputs = @($PSCommandPath, $DxcPath)
$guides = Join-Path $PSScriptRoot '..\OptiScaler\dlssnr\amd\PresentExperimental.h'
if ($Spirv) { $inputs += $guides }
foreach ($dll in @('dxcompiler.dll', 'dxil.dll')) {
    $path = Join-Path (Split-Path $DxcPath) $dll
    if (Test-Path -LiteralPath $path) { $inputs += $path }
}
foreach ($directory in @('Kits\FidelityFX\api\internal\gpu',
    'Kits\FidelityFX\framegeneration\fsr3\include\gpu',
    'Kits\FidelityFX\framegeneration\fsr3\internal\shaders')) {
    $inputs += Get-ChildItem -LiteralPath (Join-Path $sdk $directory) -File -Recurse |
        Select-Object -ExpandProperty FullName
}
$fingerprintText = ($inputs | Sort-Object -Unique | ForEach-Object {
    "$_|$(Get-Sha256 $_)"
}) -join "`n"
$fingerprintText += "`nVkMsad=$VkMsad"
$hasher = [System.Security.Cryptography.SHA256]::Create()
try {
    $fingerprint = [Convert]::ToBase64String($hasher.ComputeHash(
        [System.Text.Encoding]::UTF8.GetBytes($fingerprintText)))
} finally { $hasher.Dispose() }
$stampPath = Join-Path $output 'generation.json'
if (Test-Path -LiteralPath $stampPath) {
    try {
        $stamp = Get-Content -LiteralPath $stampPath -Raw | ConvertFrom-Json
        $current = $stamp.fingerprint -ceq $fingerprint -and $stamp.outputs.Count -eq $(if ($Spirv) { 29 } else { 28 })
        foreach ($item in $stamp.outputs) {
            $path = Join-Path $output $item.name
            if (-not (Test-Path -LiteralPath $path) -or
                (Get-Sha256 $path) -cne $item.hash) {
                $current = $false
                break
            }
        }
        if ($current) {
            Write-Host 'FidelityFX Optical Flow shader headers are up to date.'
            exit 0
        }
    } catch { # Missing/incompatible stamp: regenerate and commit a new one below.
    }
}

function Get-ResourceMetadata([string]$assemblyPath) {
    $lines = Get-Content -LiteralPath $assemblyPath
    $start = [Array]::FindIndex($lines, [Predicate[string]]{
        param($line) $line -eq "; Resource Bindings:"
    })
    if ($start -lt 0) { throw "DXC reflection table is missing: $assemblyPath" }

    $groups = @{
        cb = [System.Collections.Generic.List[object]]::new()
        srvTexture = [System.Collections.Generic.List[object]]::new()
        uavTexture = [System.Collections.Generic.List[object]]::new()
        srvBuffer = [System.Collections.Generic.List[object]]::new()
        uavBuffer = [System.Collections.Generic.List[object]]::new()
        sampler = [System.Collections.Generic.List[object]]::new()
    }
    for ($i = $start + 4; $i -lt $lines.Count; ++$i) {
        $line = $lines[$i]
        if ($line -eq ";") { break }
        if ($line -notmatch '^;\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s+\S+\s+(\S+)\s+(\d+)\s*$') {
            continue
        }
        $name = $Matches[1]
        $type = $Matches[2]
        $dimension = $Matches[4]
        $bind = $Matches[5]
        $count = [int]$Matches[6]
        if ($bind -notmatch '^(cb|[tus])(\d+)(?:,space(\d+))?$') {
            throw "Unknown HLSL binding '$bind' in $assemblyPath"
        }
        $prefix = $Matches[1]
        $binding = [int]$Matches[2]
        $space = if ($Matches[3]) { [int]$Matches[3] } else { 0 }
        $item = [pscustomobject]@{
            Name = $name; Binding = $binding; Count = $count; Space = $space
        }
        if ($prefix -eq 'cb') { $groups.cb.Add($item); continue }
        if ($prefix -eq 's') { $groups.sampler.Add($item); continue }
        $isBuffer = $dimension -eq 'buf' -or $dimension -eq 'r/o'
        if ($prefix -eq 't') {
            if ($isBuffer) { $groups.srvBuffer.Add($item) }
            else { $groups.srvTexture.Add($item) }
        } elseif ($prefix -eq 'u') {
            if ($isBuffer) { $groups.uavBuffer.Add($item) }
            else { $groups.uavTexture.Add($item) }
        }
    }
    return $groups
}

# SPIR-V bindings: b at 0, t from 32, u from 64 (one descriptor set, as the FidelityFX Vulkan backend builds it)
$SpirvShifts = @('-fvk-t-shift', '32', '0', '-fvk-u-shift', '64', '0')
function Get-SpirvMetadata([string]$spv) {
    $names = @{}
    $bindings = @()
    foreach ($line in (& $SpirvDis $spv)) {
        if ($line -match '^\s*OpName (%\S+) "(.+)"$') { $names[$Matches[1]] = $Matches[2] }
        elseif ($line -match '^\s*OpDecorate (%\S+) Binding (\d+)$') {
            $bindings += [pscustomobject]@{ Id = $Matches[1]; Binding = [int]$Matches[2] }
        }
    }
    $groups = @{}
    foreach ($kind in @('cb','srvTexture','uavTexture','srvBuffer','uavBuffer','sampler')) {
        $groups[$kind] = [System.Collections.Generic.List[object]]::new()
    }
    foreach ($b in ($bindings | Sort-Object Binding)) {
        $kind = if ($b.Binding -lt 32) { 'cb' } elseif ($b.Binding -lt 64) { 'srvTexture' } else { 'uavTexture' }
        $groups[$kind].Add([pscustomobject]@{ Name = $names[$b.Id]; Binding = $b.Binding; Count = 1; Space = 0 })
    }
    return $groups
}

function Format-ByteArray([byte[]]$bytes) {
    $parts = for ($i = 0; $i -lt $bytes.Length; ++$i) {
        if (($i % 20) -eq 0) { "`n    0x{0:x2}" -f $bytes[$i] }
        else { " 0x{0:x2}" -f $bytes[$i] }
    }
    return (($parts -join ',') + "`n")
}

function Format-ResourceArrays([string]$prefix, $items) {
    if ($items.Count -eq 0) { return "" }
    $names = ($items | ForEach-Object { '"' + $_.Name + '"' }) -join ', '
    $bindings = ($items | ForEach-Object { $_.Binding }) -join ', '
    $counts = ($items | ForEach-Object { $_.Count }) -join ', '
    $spaces = ($items | ForEach-Object { $_.Space }) -join ', '
    return @"
static const char* ${prefix}Names[] = { $names };
static const uint32_t ${prefix}Bindings[] = { $bindings };
static const uint32_t ${prefix}Counts[] = { $counts };
static const uint32_t ${prefix}Spaces[] = { $spaces };
"@
}

if ($Spirv) {
    # A SPIR-V storage image states its format, from the HLSL type unless told: the SDK's uint UAVs on R8_UINT and
    # int2 UAVs on R16G16_SINT get theirs here, on a copy of its shader headers (D3D12 typed UAVs need none).
    # (the headers include api\internal\gpu by relative paths, so both keep their place in the copy)
    foreach ($directory in @('Kits\FidelityFX\api\internal\gpu', 'Kits\FidelityFX\framegeneration\fsr3\include\gpu')) {
        $copyDir = Join-Path $output "sdk\$directory"
        New-Item -ItemType Directory -Force -Path $copyDir | Out-Null
        Copy-Item -Recurse -Force (Join-Path $sdk "$directory\*") $copyDir
    }
    $patchedGpu = Join-Path $output 'sdk\Kits\FidelityFX\framegeneration\fsr3\include\gpu'
    $callbacks = Join-Path $patchedGpu 'opticalflow\ffx_opticalflow_callbacks_hlsl.h'
    $text = [System.IO.File]::ReadAllText($callbacks)
    $text = [regex]::Replace($text, '((?:globallycoherent\s+)?RWTexture2D<FfxUInt32>\s+rw_optical_flow_input(?:_level_\d)?\s)',
        '[[vk::image_format("r8ui")]] $1')
    $text = [regex]::Replace($text, '(RWTexture2D<FfxInt32x2>\s+rw_optical_flow(?:_next_level)?\s)',
        '[[vk::image_format("rg16i")]] $1')
    if (([regex]::Matches($text, 'vk::image_format')).Count -ne 9) { throw 'Optical Flow UAV declarations changed' }
    # SPIR-V has no msad4 and dxc's emulation shifts the source bytes the wrong way. Each masked SAD is spelled the
    # way vkd3d-proton spells DXIL's Msad (byte extract, ref == 0 test, iabs, select, the four summed, then the
    # accumulator), the pattern Mesa's nir_opt_algebraic turns into msad_4x8, v_msad_u8 on RADV/ACO.
    $msad = @'
[[vk::ext_instruction(/* OpBitFieldUExtract */ 203)]] FfxUInt32 OptiUbfe(FfxUInt32 base, FfxUInt32 offset, FfxUInt32 count);
FfxUInt32 OptiMsadByte(FfxUInt32 r, FfxUInt32 s, FfxUInt32 i)
{
    FfxUInt32 a = OptiUbfe(r, i * 8u, 8u), b = OptiUbfe(s, i * 8u, 8u);
    return select(a == 0u, 0u, FfxUInt32(abs(FfxInt32(a) - FfxInt32(b))));
}
FfxUInt32 OptiMsad(FfxUInt32 r, FfxUInt32 s)
{
    return OptiMsadByte(r, s, 0u) + OptiMsadByte(r, s, 1u) + OptiMsadByte(r, s, 2u) + OptiMsadByte(r, s, 3u);
}
FfxUInt32x4 OptiMsad4(FfxUInt32 r, FfxUInt32x2 s, FfxUInt32x4 acc)
{
    return FfxUInt32x4(OptiMsad(r, s.x), OptiMsad(r, (s.x >> 8u) | (s.y << 24u)),
                       OptiMsad(r, (s.x >> 16u) | (s.y << 16u)), OptiMsad(r, (s.x >> 24u) | (s.y << 8u))) + acc;
}
#define msad4 OptiMsad4

'@
    $include = '#include "opticalflow/ffx_opticalflow_common.h"'
    if (-not $text.Contains($include)) { throw 'Optical Flow common include changed' }
    if ($VkMsad) { $text = $text.Replace($include, $msad + $include) }
    [System.IO.File]::WriteAllText($callbacks, $text)
}

foreach ($pass in $passes) {
    $compiled = @()
    for ($hdr = 0; $hdr -le 1; ++$hdr) {
        $dxil = Join-Path $output "$pass.$hdr.dxil"
        $assembly = Join-Path $output "$pass.$hdr.asm"
        $shader = Join-Path $sdk "Kits\FidelityFX\framegeneration\fsr3\internal\shaders\$pass.hlsl"
        $arguments = @(
            '-E', 'CS', '-T', 'cs_6_2', '-O3',
            '-D', 'FFX_GPU=1',
            '-D', 'FFX_IMPLICIT_SHADER_REGISTER_BINDING_HLSL=0',
            '-D', 'FFX_HLSL=1',
            '-D', 'FFX_OPTICALFLOW_EMBED_ROOTSIG=0',
            '-D', "FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=$hdr",
            '-D', 'FFX_HALF=0', '-D', 'FFX_HLSL_SM=62',
            '-I', (Join-Path $sdk 'Kits\FidelityFX\api\internal\gpu'),
            '-I', (Join-Path $sdk 'Kits\FidelityFX\framegeneration\fsr3\include\gpu'),
            '-Fo', $dxil, '-Fc', $assembly, $shader
        )
        if ($Spirv) {
            # Vulkan quad ops in compute would need compute shader derivatives on the game's device; SPD's LDS path
            # makes the same averages. The patched headers come first (below).
            $arguments = @('-spirv', '-fspv-target-env=vulkan1.1', '-I', $patchedGpu) + $SpirvShifts +
                @('-D', 'FFX_SPD_NO_WAVE_OPERATIONS=1') + ($arguments | Where-Object { $_ -ne '-Fc' -and $_ -ne $assembly })
        }
        if (-not $Spirv -or $VkMsad) {
            # Defined (empty) so the SDK keeps msad4 on, as its wave64 build does; the wave size stays as it was.
            $arguments = @('-D', 'FFX_PREFER_WAVE64=') + $arguments
        }
        & $DxcPath @arguments
        if ($LASTEXITCODE -ne 0) { throw "DXC failed for $pass HDR=$hdr" }
        $compiled += [pscustomobject]@{
            Bytes = [System.IO.File]::ReadAllBytes($dxil)
            Resources = if ($Spirv) { Get-SpirvMetadata $dxil } else { Get-ResourceMetadata $assembly }
        }
    }

    foreach ($suffix in @('', '_wave64', '_16bit', '_wave64_16bit')) {
        $symbol = "$pass$suffix"
        $header = Join-Path $output "$symbol`_permutations.h"
        if ($suffix) {
            # The adapter compiles FP32 once. Satisfy the SDK's lookup names
            # with aliases, without pretending these are optimized variants.
            $alias = @"
#pragma once
#include "${pass}_permutations.h"
using ${symbol}_PermutationKey = ${pass}_PermutationKey;
using ${symbol}_PermutationInfo = ${pass}_PermutationInfo;
static constexpr auto& g_${symbol}_IndirectionTable = g_${pass}_IndirectionTable;
static constexpr auto& g_${symbol}_PermutationInfo = g_${pass}_PermutationInfo;
"@
            Write-IfChanged $header $alias
            continue
        }
        $body = @"
#pragma once
#include <stdint.h>

typedef union ${symbol}_PermutationKey {
    struct { uint32_t FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT : 1; };
    uint32_t index;
} ${symbol}_PermutationKey;

typedef struct ${symbol}_PermutationInfo {
    const uint8_t* blobData; uint32_t blobSize; const char* entryName;
    uint32_t numConstantBuffers, numSRVTextures, numUAVTextures;
    uint32_t numSRVBuffers, numUAVBuffers, numSamplers;
    uint32_t numRTAccelerationStructures;
    const char** constantBufferNames; const uint32_t* constantBufferBindings;
    const uint32_t* constantBufferCounts; const uint32_t* constantBufferSpaces;
    const char** srvTextureNames; const uint32_t* srvTextureBindings;
    const uint32_t* srvTextureCounts; const uint32_t* srvTextureSpaces;
    const char** uavTextureNames; const uint32_t* uavTextureBindings;
    const uint32_t* uavTextureCounts; const uint32_t* uavTextureSpaces;
    const char** srvBufferNames; const uint32_t* srvBufferBindings;
    const uint32_t* srvBufferCounts; const uint32_t* srvBufferSpaces;
    const char** uavBufferNames; const uint32_t* uavBufferBindings;
    const uint32_t* uavBufferCounts; const uint32_t* uavBufferSpaces;
    const char** samplerNames; const uint32_t* samplerBindings;
    const uint32_t* samplerCounts; const uint32_t* samplerSpaces;
    const char** rtAccelerationStructureNames;
    const uint32_t* rtAccelerationStructureBindings;
    const uint32_t* rtAccelerationStructureCounts;
    const uint32_t* rtAccelerationStructureSpaces;
} ${symbol}_PermutationInfo;

"@
        for ($hdr = 0; $hdr -le 1; ++$hdr) {
            $resources = $compiled[$hdr].Resources
            $prefix = "${symbol}_$hdr"
            $body += "static const uint8_t ${prefix}Blob[] = {" +
                (Format-ByteArray $compiled[$hdr].Bytes) + "};`n"
            foreach ($kind in @('cb','srvTexture','uavTexture','srvBuffer','uavBuffer','sampler')) {
                $body += Format-ResourceArrays "${prefix}$kind" $resources[$kind]
            }
        }
        $body += "static const int32_t g_${symbol}_IndirectionTable[] = { 0, 1 };`n"
        $body += "static const ${symbol}_PermutationInfo g_${symbol}_PermutationInfo[] = {`n"
        for ($hdr = 0; $hdr -le 1; ++$hdr) {
            $resources = $compiled[$hdr].Resources
            $prefix = "${symbol}_$hdr"
            $ptr = { param($kind, $field) if ($resources[$kind].Count) { "${prefix}${kind}$field" } else { "nullptr" } }
            $body += "    { ${prefix}Blob, sizeof(${prefix}Blob), `"CS`", "
            $body += "$($resources.cb.Count), $($resources.srvTexture.Count), $($resources.uavTexture.Count), "
            $body += "$($resources.srvBuffer.Count), $($resources.uavBuffer.Count), $($resources.sampler.Count), 0, "
            foreach ($kind in @('cb','srvTexture','uavTexture','srvBuffer','uavBuffer','sampler')) {
                $body += "$( & $ptr $kind 'Names'), $( & $ptr $kind 'Bindings'), "
                $body += "$( & $ptr $kind 'Counts'), $( & $ptr $kind 'Spaces'), "
            }
            $body += "nullptr, nullptr, nullptr, nullptr },`n"
        }
        $body += "};`n"
        Write-IfChanged $header $body
    }
}

if ($Spirv) {
    # The final image's guide shaders as Vulkan compute: densify exactly as PresentExperimental.h has it, its root
    # constants as push constants; flowInput is the D3D12 compose shader's copy into RGBA8.
    $source = [System.IO.File]::ReadAllText($guides)
    $densify = [regex]::Match($source, 'const char\* shader = R"\((Texture2D<int2>[\s\S]*?)\)";').Groups[1].Value
    $cbuffer = 'cbuffer C:register(b0){uint w,h,useDepth,hold;}'
    if (-not $densify.Contains($cbuffer)) { throw 'Optical Flow densify shader not found in PresentExperimental.h' }
    $densify = 'struct C{uint w,h,useDepth,hold;};[[vk::push_constant]] C c;' + "`n" +
        $densify.Replace($cbuffer, "`n" + '#define w c.w' + "`n" + '#define h c.h' + "`n" + '#define useDepth c.useDepth' +
            "`n" + '#define hold c.hold' + "`n").Replace('RWTexture2D<float2> dst', '[[vk::image_format("rg16f")]] RWTexture2D<float2> dst')
    $copy = 'struct C{uint w,h;};[[vk::push_constant]] C c; Texture2D<float4> src:register(t0);' +
        '[[vk::image_format("rgba8")]] RWTexture2D<float4> dst:register(u0); [numthreads(8,8,1)] void main(uint3 ' +
        'p:SV_DispatchThreadID){if(p.x<c.w&&p.y<c.h)dst[p.xy]=src.Load(int3(p.xy,0));}'
    $body = "#pragma once`n#include <stdint.h>`n"
    foreach ($item in @(@{ Name = 'densify'; Text = $densify }, @{ Name = 'copy'; Text = $copy })) {
        $hlsl = Join-Path $output "opti_vk_$($item.Name).hlsl"
        $spv = Join-Path $output "opti_vk_$($item.Name).spv"
        [System.IO.File]::WriteAllText($hlsl, $item.Text)
        & $DxcPath -spirv '-fspv-target-env=vulkan1.1' @SpirvShifts -E main -T cs_6_2 -O3 -Fo $spv $hlsl
        if ($LASTEXITCODE -ne 0) { throw "DXC failed for $($item.Name)" }
        $body += "static const uint8_t g_optiVk_$($item.Name)[] = {" + (Format-ByteArray ([System.IO.File]::ReadAllBytes($spv))) + "};`n"
    }
    Write-IfChanged (Join-Path $output 'opti_vk_guides_spirv.h') $body
}

$generated = foreach ($pass in $passes) {
    foreach ($suffix in @('', '_wave64', '_16bit', '_wave64_16bit')) {
        $name = "$pass$suffix`_permutations.h"
        @{ name = $name; hash = (Get-Sha256 (Join-Path $output $name)) }
    }
}
if ($Spirv) { $generated += @{ name = 'opti_vk_guides_spirv.h'; hash = (Get-Sha256 (Join-Path $output 'opti_vk_guides_spirv.h')) } }
Write-IfChanged $stampPath (@{ fingerprint = $fingerprint; outputs = @($generated) } | ConvertTo-Json -Depth 4)

Write-Host "Generated FidelityFX Optical Flow $(if ($Spirv) { 'SPIR-V' } else { 'DXIL' }) headers in $output"
