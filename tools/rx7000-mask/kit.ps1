# OpenNR RX 7000 ViT attention kit (rdna3-mask): run by run-test.bat. Everything goes into ..\result, zipped beside
# run-test.bat. All runs use the driver's compiler (no ACO):
#    nat = the native ViT attention body (what 0.6.10 runs below 1706x960 without ACO), the speed baseline
#    old = the matrix body as 0.6.10 ships it (g_vitattncm), forced at every size
#    fix = the same body with the partial last key chunk written without a matrix chosen between a load and zeros,
#          forced at every size
#    v16 = fix with the GEMMs that read their weight records through a 16-byte view (variants\v16, swapped into
#          shaders-rdna3 for that set only; variants\ship puts the shipped ones back): same values, fewer loads
# Then the driver's own machine code (VK_AMD_shader_info) of the kernels, both bodies and the v16 GEMMs, for reading.
# Sizes with an RX 9070 XT reference are scored against it; the others against this card's own nat run. Every
# old/fix/v16 run 1 is also compared with nat's, and v16's with fix's (the same math: it should be identical).
# Our own testing only: KIT_FORCE_RDNA3=1 runs the RDNA3 network on any card, KIT_QUICK=1 two sizes,
# KIT_QUIET=1 opens no Explorer at the end.
$ErrorActionPreference = 'Continue'
$ProgressPreference = 'SilentlyContinue'
[Threading.Thread]::CurrentThread.CurrentCulture = [Globalization.CultureInfo]::InvariantCulture
$files = $PSScriptRoot
$kit = Split-Path $files -Parent
$result = Join-Path $kit 'result'
$work = Join-Path $files 'work'
$stamp = Get-Date -Format 'yyyy-MM-dd-HHmm'
Set-Location -LiteralPath $files
foreach ($d in $result, $work, (Join-Path $work 'ref')) {
    if (Test-Path -LiteralPath $d) { Remove-Item -LiteralPath $d -Recurse -Force }
    New-Item -ItemType Directory -Path $d | Out-Null
}
Get-ChildItem -LiteralPath $files -Recurse -Include *.exe, *.dll | Unblock-File -ErrorAction SilentlyContinue
$shipped = Join-Path $files 'dlssnr-amd\shaders-rdna3'
function Swap($from) { Copy-Item -Path (Join-Path $files "variants\$from\*.spv") -Destination $shipped -Force }
Swap 'ship'
New-Item -ItemType Directory -Path (Join-Path $work 'nat'), (Join-Path $work 'fix') | Out-Null
Start-Transcript -LiteralPath (Join-Path $result 'console.txt') | Out-Null
$summary = New-Object System.Collections.Generic.List[string]
$short = New-Object System.Collections.Generic.List[string]
$t0 = Get-Date
function Line($s) { $summary.Add($s); Write-Host "  $s" }
$quick = $env:KIT_QUICK -eq '1'
$forced = $env:KIT_FORCE_RDNA3 -eq '1'
$frames = 40
$Pics = @(
    @{ name = '1152x648'; w = 1152; h = 648; ref = 'img_small_1152x648' },
    @{ name = '1280x720'; w = 1280; h = 720; ref = 'img_small_1280x720' },
    @{ name = '1706x960'; w = 1706; h = 960; ref = $null },
    @{ name = '1920x1080'; w = 1920; h = 1080; ref = 'img_small_1920x1080' },
    @{ name = '3840x2160'; w = 3840; h = 2160; ref = $null })
if ($quick) { $Pics = @($Pics[1], $Pics[3]) }

function Run($exe, $arguments, $out, $minutes) {
    try {
        $p = Start-Process -FilePath (Join-Path $files $exe) -ArgumentList $arguments -WorkingDirectory $files -NoNewWindow `
            -PassThru -RedirectStandardOutput $out -RedirectStandardError "$out.err" -ErrorAction Stop
    } catch {
        Set-Content -LiteralPath $out -Value "$exe did not start: $($_.Exception.Message)"
        return 'NOSTART'
    }
    $null = $p.Handle
    if (-not $p.WaitForExit($minutes * 60000)) {
        try { $p.Kill() } catch {}
        return 'TIMEOUT'
    }
    $p.WaitForExit()
    $err = "$out.err"
    if ((Test-Path -LiteralPath $err) -and (Get-Item -LiteralPath $err).Length -gt 0) {
        Add-Content -LiteralPath $out -Value "`n--- stderr ---"
        Get-Content -LiteralPath $err | Add-Content -LiteralPath $out
    }
    Remove-Item -LiteralPath $err -ErrorAction SilentlyContinue
    return $p.ExitCode
}
function Sha256($path) {
    $s = [IO.File]::OpenRead($path)
    try { -join ([Security.Cryptography.SHA256]::Create().ComputeHash($s) | ForEach-Object { $_.ToString('x2') }) }
    finally { $s.Dispose() }
}
function Hex($code) { if ($code -is [int]) { '0x{0:X8}' -f $code } else { "$code" } }
function First($path, $pattern) {
    if (-not (Test-Path -LiteralPath $path)) { return $null }
    Get-Content -LiteralPath $path | Where-Object { $_ -match $pattern } | Select-Object -First 1
}
function SetEnv($vars) { foreach ($k in $vars.Keys) { Set-Item -Path "Env:$k" -Value $vars[$k] } }
function ClearEnv($vars) { foreach ($k in $vars.Keys) { Remove-Item -Path "Env:$k" -ErrorAction SilentlyContinue } }

Write-Host ''
Write-Host 'OpenNR RX 7000 ViT attention kit. This takes about 20 to 30 minutes. Please do not close this window.'
Write-Host ''

Write-Host '[1/5] System and Vulkan...'
$sys = Join-Path $result 'system.txt'
$code = Run 'vkprobe.exe' 'probe' $sys 10
$sysText = if (Test-Path -LiteralPath $sys) { Get-Content -LiteralPath $sys } else { @() }
$sysText | Where-Object { $_ -match '^(windows:|amd software:)' } | ForEach-Object { Line "INFO $_" }
$amd = $sysText | Where-Object { $_ -match '^vulkan device \d+: .*vendor 1002' } | Select-Object -First 1
if ($amd) { Line "INFO $amd" }
if ($code -ne 0) { Line "FAIL vkprobe exit $(Hex $code)" }

Write-Host '[2/5] The model (about 110 MB, unless it is already in files\dlssnr-amd)...'
$m = @{ name = 'dlssnr-small.bin'; size = 113917248; sha = '7e966e2639dbec6596aa0bac3b8761137d2c40ca8cb4aca30df7ca10043c6e33';
        url = 'https://huggingface.co/datasets/zmodelerlover/amd-nr/resolve/main/mochizuki/model-small-1/dlssnr-small.bin' }
try { [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12 } catch {}
$dst = Join-Path $files "dlssnr-amd\$($m.name)"
$model = $false
for ($try = 0; $try -lt 3 -and -not $model; ++$try) {
    if (-not (Test-Path -LiteralPath $dst) -or (Get-Item -LiteralPath $dst).Length -ne $m.size) {
        if ($try -eq 0 -and (Test-Path -LiteralPath $dst)) { Remove-Item -LiteralPath $dst -Force }
        $part = "$dst.part"
        Remove-Item -LiteralPath $part -ErrorAction SilentlyContinue
        try {
            if ($try -lt 2) { Invoke-WebRequest -Uri $m.url -OutFile $part -UseBasicParsing -TimeoutSec 600 }
            else { Start-BitsTransfer -Source $m.url -Destination $part -ErrorAction Stop }
            Move-Item -LiteralPath $part -Destination $dst -Force
        } catch { Write-Host "    download of $($m.name) failed: $($_.Exception.Message)" }
    }
    if (Test-Path -LiteralPath $dst) {
        if ((Sha256 $dst) -eq $m.sha) { $model = $true } else { Remove-Item -LiteralPath $dst -Force }
    }
}
if ($model) { Line "PASS model $($m.name): SHA-256 verified" } else { Line "FAIL model $($m.name): could not be downloaded and verified" }

$baseEnv = @{ NR_STEP_TIMES = '20' }
if ($forced) { $baseEnv.MZ_FORCE_RDNA3 = '1'; $baseEnv.MZ_RDNA3_CHECK = '0'; Line 'INFO KIT_FORCE_RDNA3=1: the RDNA3 network is forced, its checks skipped' }
foreach ($k in 'MZ_FORCE_RDNA3', 'MZ_RDNA3_CHECK', 'DLSSNR_MODEL', 'E2E_FLAGS', 'E2E_PAN', 'E2E_CREATE_FLAGS', 'MZ_STAGE_DUMP',
               'MZ_KCAP', 'MZ_SEQ', 'MZ_ONE_QUEUE', 'NR_RDNA3_SYNC', 'NR_RDNA3_ATTN', 'NR_RDNA3_VITATTN', 'NR_RDNA3_VITATTN_COOP_MIN',
               'NR_TCHAIN', 'NR_STEP_TIMES', 'NR_RDNA3_PERSIST', 'NR_ACO_DIR', 'NR_ACO_NATIVE_KERNELS', 'NR_ACO_CACHE', 'NR_ACO_SHELL_DIR') {
    Remove-Item "Env:$k" -ErrorAction SilentlyContinue
}
foreach ($f in 'pipeline-rdna3.cache', 'pipeline.cache', 'prewarm', 'build.pending', 'build.failed', 'rdna3-check.txt', 'aco-cache') {
    Remove-Item -LiteralPath (Join-Path $files "dlssnr-amd\$f") -Recurse -Force -ErrorAction SilentlyContinue
}

$script:first = $true
$script:notRdna3 = $false
function E2E($tag, $w, $h, $vars, $dir) {
    $r = @{ ok = $false; why = ''; net = '?'; ms = ''; build = ''; bin = "work\$tag.bin"; steps = @{}; vit = '' }
    if (-not $model) { $r.why = 'no model'; return $r }
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    $log = Join-Path $files 'mochizuki_nr.log'
    Remove-Item -LiteralPath $log, (Join-Path $files $r.bin) -ErrorAction SilentlyContinue
    $all = @{ E2E_W = "$w"; E2E_H = "$h"; E2E_FLAGS = '0' }
    foreach ($k in $baseEnv.Keys) { $all[$k] = $baseEnv[$k] }
    foreach ($k in $vars.Keys) { $all[$k] = $vars[$k] }
    SetEnv $all
    $out = Join-Path $dir "harness_$tag.txt"
    $code = Run 'mz_e2e.exe' ".\k\MochizukiNrRuntime.dll . test.png $($r.bin) $frames 1" $out $(if ($script:first) { 40 } else { 20 })
    ClearEnv $all
    $script:first = $false
    if (Test-Path -LiteralPath $log) { Copy-Item -LiteralPath $log -Destination (Join-Path $dir "log_$tag.txt") }
    $lt = if (Test-Path -LiteralPath $log) { Get-Content -LiteralPath $log } else { @() }
    $net = $lt | Where-Object { $_ -match '\[mochizuki\] the (RDNA3|FP8) network' } | Select-Object -First 1
    $r.net = if ($net -match 'RDNA3') { 'RDNA3' } elseif ($net -match 'FP8') { 'FP8' } else { '?' }
    $v = $lt | Where-Object { $_ -match '\[nr\] RDNA3 vitattn: ' } | Select-Object -Last 1
    if ($v -match 'vitattn: (.*)$') { $r.vit = $(if ($Matches[1] -match 'variants\\(\w+)\\') { "$($Matches[1]) body" } else { $Matches[1] -replace ', \d+ tokens', '' }) }
    foreach ($l in $lt) {
        if ($l -match '\[nr\]\s+(g_\S+?)(\.spv)?\s+(\d+) x\s+([\d.]+) ms a frame') {
            $k = $Matches[1] -replace '^g_', ''
            if ($k -eq 'vitattncm') { $k = 'vitattn' }
            $r.steps[$k] = [double]$Matches[4]
        }
    }
    $status = First $out '^status: '
    if ($status -match 'network ([\d.]+) ms') { $r.ms = $Matches[1] }
    $ready = First $out '^ready after '
    if ($ready -match 'ready after ([\d.]+) s') { $r.build = "ready in $($Matches[1]) s" }
    if ($code -ne 0) {
        $why = First $out 'FAIL'
        if ($code -eq 'TIMEOUT') { $why = 'timed out' } elseif (-not $why) { $why = "exit $(Hex $code)" }
        $off = $lt | Where-Object { $_ -match 'RDNA3 network off|crash|build failed' } | Select-Object -Last 1
        $r.why = "$why$(if ($off) { " | $off" })"
        return $r
    }
    $r.ok = $true
    return $r
}
function RunsDiff($a, $b, $w, $h, $out) {
    $null = Run 'compare.exe' "--bins $a $b $w $h" $out 5
    $l = First $out '^RUNS '
    if ($l -match '^RUNS identical') { return 'identical' }
    if ($l -match 'psnr (\S+) dB.*differing pixels in (.*)$') { return "differ ($($Matches[1]) dB, pixels $($Matches[2]))" }
    return 'not compared'
}
function Score($bin, $c, $out) {
    if ($c.ref) {
        $null = Run 'compare.exe' "$bin $($c.w) $($c.h) reference\$($c.ref)" $out 5
        $l = First $out '^COMPARE '
        if ($l -match 'psnr (\S+) dB \(worst area (\S+)\), nan/inf (\d+)') {
            return @{ psnr = $(if ($Matches[1] -eq 'inf') { 999.0 } else { [double]$Matches[1] }); text = "$($Matches[1]) dB"; bad = [int]$Matches[3]; min = 40 }
        }
        return @{ psnr = -1.0; text = 'no comparison'; bad = 0; min = 40 }
    }
    $own = "work\ref\$($c.name).bin"
    if (-not (Test-Path -LiteralPath (Join-Path $files $own))) { return @{ psnr = -1.0; text = 'no nat run to compare'; bad = 0; min = 45 } }
    $d = RunsDiff $own $bin $c.w $c.h $out
    if ($d -eq 'identical') { return @{ psnr = 999.0; text = 'same as nat'; bad = 0; min = 45 } }
    if ($d -match '\((\S+) dB') { return @{ psnr = [double]$Matches[1]; text = "$($Matches[1]) dB vs nat"; bad = 0; min = 45 } }
    return @{ psnr = -1.0; text = $d; bad = 0; min = 45 }
}

$good = @{}; $vary = @{}; $msAll = @{}; $steps = @{}; $sameFix = @{}
function RunSet($set, $pics, $runs) {
    $tag = $set.tag
    $good[$tag] = @(); $vary[$tag] = @(); $msAll[$tag] = @{}; $steps[$tag] = @{}
    foreach ($c in $pics) {
        $name = $c.name
        Write-Host "    $name ..."
        $dir = Join-Path $result "runs\$tag\$name"
        $scores = @(); $fails = @(); $info = $null; $ms = @(); $st = @{}; $cross = @()
        for ($k = 1; $k -le $runs; ++$k) {
            $r = E2E "$tag.$name.r$k" $c.w $c.h $set.vars $dir
            if ($r.net -eq 'FP8' -and -not $forced) { $script:notRdna3 = $true; break }
            if (-not $r.ok) { $fails += "run $k failed: $($r.why)"; continue }
            if (-not $info) { $info = $r }
            if ($r.ms) { $ms += [double]$r.ms }
            foreach ($kk in $r.steps.Keys) { if (-not $st.ContainsKey($kk)) { $st[$kk] = @() }; $st[$kk] += $r.steps[$kk] }
            if ($tag -eq 'nat' -and $k -eq 1 -and -not $c.ref) { Copy-Item -LiteralPath (Join-Path $files $r.bin) -Destination (Join-Path $files "work\ref\$name.bin") }
            if ($k -eq 1 -and $tag -in 'nat', 'fix') { Copy-Item -LiteralPath (Join-Path $files $r.bin) -Destination (Join-Path $files "work\$tag\$name.bin") }
            if ($k -eq 1) {
                foreach ($o in $(if ($tag -eq 'v16') { 'nat', 'fix' } elseif ($tag -ne 'nat') { , 'nat' } else { @() })) {
                    if (Test-Path -LiteralPath (Join-Path $files "work\$o\$name.bin")) {
                        $cross += "vs $o " + (RunsDiff "work\$o\$name.bin" $r.bin $c.w $c.h (Join-Path $dir "vs_$o.txt"))
                    }
                }
            }
            $scores += Score $r.bin $c (Join-Path $dir "compare_r$k.txt")
        }
        if ($script:notRdna3) { return }
        $diffs = @()
        for ($k = 2; $k -le $runs; ++$k) {
            $a = "work\$tag.$name.r1.bin"; $b = "work\$tag.$name.r$k.bin"
            if ((Test-Path -LiteralPath (Join-Path $files $a)) -and (Test-Path -LiteralPath (Join-Path $files $b))) {
                $diffs += "r1-r${k}: " + (RunsDiff $a $b $c.w $c.h (Join-Path $dir "runs_r1_r$k.txt"))
            }
        }
        Remove-Item -Path (Join-Path $files "work\$tag.$name.r*.bin") -ErrorAction SilentlyContinue
        $varies = @($diffs | Where-Object { $_ -notmatch 'identical$' }).Count -gt 0
        $okAll = $scores.Count -eq $runs -and @($scores | Where-Object { $_.psnr -lt $_.min -or $_.bad -gt 0 }).Count -eq 0
        $verdict = if ($fails.Count) { 'FAIL' } elseif ($okAll -and -not $varies) { 'GOOD' } else { 'BAD ' }
        if ($verdict -eq 'GOOD') { $good[$tag] += $name }
        if ($varies) { $vary[$tag] += $name }
        if ($ms.Count) { $msAll[$tag][$name] = ($ms | Measure-Object -Average).Average }
        foreach ($kk in $st.Keys) { $steps[$tag]["$name|$kk"] = ($st[$kk] | Measure-Object -Average).Average }
        $vit = if ($st.ContainsKey('vitattn')) { ", vitattn $((($st['vitattn'] | Measure-Object -Average).Average).ToString('0.000')) ms" } else { '' }
        $extra = if ($info) { "$($info.net), $($info.vit), network ms $(($ms | ForEach-Object { $_.ToString('0.00') }) -join ' / ')$vit, first $($info.build)" } else { '' }
        Line ("{0} {1,-4} {2,-9}: {3}; runs {4}; {5}{6}" -f $verdict, $tag, $name, (($scores | ForEach-Object { $_.text }) -join ' / '),
              $(if ($diffs.Count) { $diffs -join ', ' } else { '-' }), $(if ($cross.Count) { ($cross -join ', ') + '; ' } else { '' }), $extra)
        if ($tag -eq 'v16') { $sameFix[$name] = @($cross | Where-Object { $_ -match '^vs fix identical' }).Count -eq 1 }
        foreach ($f in $fails) { Line "     $f" }
    }
}

$sets = @(
    @{ tag = 'nat'; what = 'native ViT attention'; vars = @{ NR_RDNA3_VITATTN = 'native' }; runs = 1 },
    @{ tag = 'old'; what = 'matrix ViT attention as 0.6.10 ships it'; vars = @{ NR_RDNA3_VITATTN = (Join-Path $files 'variants\old\g_vitattncm.spv') }; runs = 2 },
    @{ tag = 'fix'; what = 'matrix ViT attention, fixed'; vars = @{ NR_RDNA3_VITATTN = (Join-Path $files 'variants\fix\g_vitattncm.spv') }; runs = 2 },
    @{ tag = 'v16'; what = 'fixed, with the 16-byte weight loads'; vars = @{ NR_RDNA3_VITATTN = (Join-Path $files 'variants\fix\g_vitattncm.spv') }; runs = 2; swap = 'v16' })
$step = 0
if ($model) {
    foreach ($set in $sets) {
        ++$step
        Write-Host "[3/5] Pictures ($step/$($sets.Count)), $($set.what): $($Pics.Count) sizes x $($set.runs) runs..."
        if ($set.swap) { Swap $set.swap }
        try { RunSet $set $Pics $set.runs } finally { if ($set.swap) { Swap 'ship' } }
        if ($script:notRdna3) { Line 'SKIPPED the pictures: this card picked the FP8 network (not an RX 7000)'; break }
    }
}
$csv = New-Object System.Collections.Generic.List[string]
$csv.Add('set,size,kernel,ms')
foreach ($t in 'nat', 'old', 'fix', 'v16') {
    if (-not $steps.ContainsKey($t)) { continue }
    foreach ($k in ($steps[$t].Keys | Sort-Object)) { $p = $k -split '\|'; $csv.Add("$t,$($p[0]),$($p[1]),$($steps[$t][$k].ToString('0.0000', [Globalization.CultureInfo]::InvariantCulture))") }
}
Set-Content -LiteralPath (Join-Path $result 'kernel-times.csv') -Value $csv

# The driver's machine code (VK_AMD_shader_info) of the two ViT attention bodies and of the kernels ACO runs faster,
# for reading; the large kernels take the driver a minute or more each.
Write-Host '[4/5] The driver''s machine code for some of the kernels (5 to 10 minutes)...'
$isa = Join-Path $result 'isa'
New-Item -ItemType Directory -Path $isa | Out-Null
$spv = @('attn', 'ffwd3', 'fswin32nh', 'fswinfusedup64', 'gemmproj', 'gemmprojc', 'gemmprojt', 'gemmvact',
         'gemmvqkvs', 'vitattn') | ForEach-Object { "dlssnr-amd\shaders-rdna3\g_$_.spv" }
$code = Run 'isadump.exe' ("--out `"$isa`" " + ($spv -join ' ')) (Join-Path $result 'isa-shipped.txt') 30
$n = @(Get-ChildItem -LiteralPath $isa -Filter '*.isa').Count
$want = $spv.Count
foreach ($b in 'old', 'fix', 'v16') {
    $d = Join-Path $isa $b
    New-Item -ItemType Directory -Path $d | Out-Null
    $list = @(Get-ChildItem -LiteralPath (Join-Path $files "variants\$b") -Filter '*.spv' | ForEach-Object { "variants\$b\$($_.Name)" })
    $want += $list.Count
    $null = Run 'isadump.exe' ("--out `"$d`" " + ($list -join ' ')) (Join-Path $result "isa-$b.txt") 10
    $n += @(Get-ChildItem -LiteralPath $d -Filter '*.isa').Count
}
$dev = First (Join-Path $result 'isa-shipped.txt') '^# '
Line ("{0} driver machine code: {1} of {2} kernels{3}" -f $(if ($n -eq $want) { 'PASS' } else { 'FAIL' }), $n, $want,
      $(if ($dev) { " ($($dev.Substring(2)))" } else { " (isadump exit $(Hex $code))" }))

Write-Host '[5/5] Writing the result...'
if ($script:notRdna3) { $short.Add('This card did not take the RX 7000 network, so the pictures were skipped. Please tell us which card this is.') }
else {
    foreach ($t in 'nat', 'old', 'fix', 'v16') {
        if (-not $good.ContainsKey($t)) { continue }
        $ms = ($msAll[$t].Keys | Sort-Object { [int]($_ -split 'x')[-1] } | ForEach-Object { "$_ $($msAll[$t][$_].ToString('0.00'))" }) -join ', '
        $short.Add(("{0,-4}: right and steady at: {1}; changes run to run: {2}; network ms: {3}" -f $t,
                    $(if ($good[$t].Count) { $good[$t] -join ', ' } else { 'none' }), $(if ($vary[$t].Count) { $vary[$t] -join ', ' } else { 'none' }), $ms))
    }
    if ($sameFix.Count) {
        $off = @($sameFix.Keys | Where-Object { -not $sameFix[$_] })
        $short.Add("v16 the same picture as fix: $(if ($off.Count) { "NO at $($off -join ', ')" } else { 'yes, at every size' })")
    }
}
$head = @("OpenNR RX 7000 ViT attention kit, $((Get-Date).ToString('yyyy-MM-dd HH:mm')), $([int]((Get-Date) - $t0).TotalMinutes) min", '',
          'IN SHORT') + ($short | ForEach-Object { "  $_" }) + @('', 'DETAILS')
$tail = @('', 'How to read this: nat = native ViT attention; old = the matrix ViT attention as 0.6.10 ships it; fix = the same',
          'matrix body with its last, partly filled key block fixed; v16 = fix with 16-byte weight loads in the GEMMs (same',
          'values: "vs fix identical" expected). All by the driver''s compiler, forced at every size.',
          'GOOD = every run 40 dB or more from the RX 9070 XT (sizes without a reference: 45 dB or more from this card''s nat',
          'run) and the two runs identical. network ms = the network''s GPU time a frame. kernel-times.csv: each kernel''s GPU ms',
          'a frame. isa\: the driver''s machine code of each kernel (isa\old, isa\fix: the two matrix bodies; isa\v16: the',
          'GEMMs with 16-byte loads). Raw logs in runs\.')
Set-Content -LiteralPath (Join-Path $result 'SUMMARY.txt') -Value ($head + $summary + $tail)
Stop-Transcript | Out-Null
Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
$zip = Join-Path $kit "OpenNR-RX7000-mask-result-$stamp.zip"
Remove-Item -LiteralPath $zip -ErrorAction SilentlyContinue
try {
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    $za = [IO.Compression.ZipFile]::Open($zip, [IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($f in Get-ChildItem -LiteralPath $result -Recurse -File) {
            $rel = $f.FullName.Substring($result.Length + 1).Replace('\', '/')
            $null = [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($za, $f.FullName, $rel, [IO.Compression.CompressionLevel]::Optimal)
        }
    } finally { $za.Dispose() }
} catch { Write-Host "zip: $($_.Exception.Message)"; Remove-Item -LiteralPath $zip -ErrorAction SilentlyContinue }
Write-Host ''
if (Test-Path -LiteralPath $zip) {
    Write-Host 'Done. Please send this file:' -ForegroundColor Green
    Write-Host "  $zip" -ForegroundColor Green
    if (-not $env:KIT_QUIET) { Start-Process explorer.exe -ArgumentList "/select,`"$zip`"" }
} else {
    Write-Host 'Done, but the zip could not be made. Please zip and send the folder:' -ForegroundColor Yellow
    Write-Host "  $result" -ForegroundColor Yellow
}
