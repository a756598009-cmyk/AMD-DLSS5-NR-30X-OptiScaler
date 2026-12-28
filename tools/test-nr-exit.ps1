# The process ends in order after the NR ran, whatever its D3D12 objects hold: tests\nr_reset_smoke.cpp in its exit mode,
# with the stand-in runtime and person worker (no model), for each way out. Run tools\test-nr-reset.cmd's prompt (cl in
# the path). Needs an AMD GPU.
#   tools\test-nr-exit.ps1 [-Dll OptiScaler.dll] [-Rounds 2] [-Runner exe]
param([string]$Dll = 'exports\release-local\OptiScaler.dll', [int]$Rounds = 2, [string]$Runner = '')
Set-Location "$PSScriptRoot\.."
$out = "$PWD\exports\nr-exit"
New-Item -ItemType Directory -Force "$out\person-model" | Out-Null
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /Iexternal\nvngx_dlss_sdk tests\nr_reset_smoke.cpp /Fe"$out\nr_reset_smoke.exe" /Fo"$out\a.obj"
if ($LASTEXITCODE) { exit 1 }
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /LD tests\nr_reset_runtime.cpp /Fe"$out\MochizukiNrRuntime.dll" /Fo"$out\b.obj"
if ($LASTEXITCODE) { exit 1 }
cl /nologo /std:c++20 /EHsc /O2 /MT /utf-8 tests\person_worker_fixture.cpp /Fe"$out\person-model\person-worker.exe" /Fo"$out\c.obj"
if ($LASTEXITCODE) { exit 1 }
Copy-Item "$out\MochizukiNrRuntime.dll" "$out\LmxxfNrRuntime.dll"
Copy-Item $Dll "$out\dxgi.dll"
$cases = [ordered]@{
    plain       = 'NrBackend=mochizuki'
    foveation   = 'NrBackend=mochizuki', 'Foveation=2'
    stabilizer  = 'NrBackend=mochizuki', 'MochizukiStabilizerStrength=0.8'
    scenecut    = 'NrBackend=mochizuki', 'SceneCutReset=true'
    person      = 'NrBackend=mochizuki', 'NrPersonPartition=true', 'NrPersonStrength=0.5'
    composition = 'NrBackend=lmxxf', 'RenoComposition=true'
}
$failed = 0
foreach ($case in $cases.Keys) {
    foreach ($api in 'd3d12', 'd3d11') {
        foreach ($how in 'return', 'exitprocess', 'inflight', 'freelibrary') {
            if ($api -eq 'd3d11' -and $how -eq 'inflight') { continue }
            $codes = @()
            for ($r = 0; $r -lt $Rounds; ++$r) {
                (@('[Upscalers]', 'Dx12Upscaler=fsr22', 'Dx11Upscaler=fsr22_12', '[DlssNr]', 'Enabled=true',
                   'PresentWithoutUpscaler=false') + $cases[$case] + @('[Log]', 'LogToFile=true', 'LogLevel=1')) |
                    Set-Content "$out\OptiScaler.ini"
                Remove-Item "$out\OptiScaler.log" -ErrorAction Ignore
                $exe = if ($Runner) { $Runner } else { "$out\nr_reset_smoke.exe" }
                $arg = if ($Runner) { @("$out\nr_reset_smoke.exe") } else { @() }
                $p = Start-Process $exe ($arg + @($api, 'exit', $how)) -WorkingDirectory $out -NoNewWindow -PassThru `
                    -RedirectStandardOutput "$out\$case-$api-$how.txt" -RedirectStandardError "$out\$case-$api-$how.err"
                $null = $p.Handle
                if ($p.WaitForExit(60000)) { $codes += '{0:X}' -f $p.ExitCode } else { $p.Kill(); $codes += 'timeout' }
            }
            Copy-Item "$out\OptiScaler.log" "$out\$case-$api-$how.log" -ErrorAction Ignore
            $ok = -not ($codes | Where-Object { $_ -ne '0' })
            if (-not $ok) { ++$failed }
            "$(if ($ok) { 'PASS' } else { 'FAIL' }) $case, $api, $how`: exit $($codes -join ' ')"
        }
    }
}
if ($failed) { "$failed FAILED"; exit 1 }
'ALL PASSED'
