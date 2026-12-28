# OpenFG in 32-bit games: final-image NR on the 64-bit host (tools\dx9-x86) with FGOutput=openfg and
# OpenFGFinalImage=true, at each multiplier, through the D3D9 (plain and Ex), D3D11 and OpenGL proxies. OptiScaler64\
# gets what an installed folder holds (OptiScaler\, the NR runtime, OpenFgRuntime.dll and openfg\) and, in OptiScaler\
# as the installer lays it out, nvngx_dlssg.dll, which is deleted again after each run. Each run must pass its smoke
# program, show OpenFG generating M-1 frames per real one in OptiScaler.log (the pacer's five-second reports), no device
# removal, and no host left after the program (the host goes with the game's job).
# Needs an AMD GPU and a visible desktop; no GPU lock (nothing here is timed). The installed folder needs mochizuki's
# dlssnr-amd\ with its model files (the installer's), or the danielblnc runtime with -Backend daniel.
#   powershell -ExecutionPolicy Bypass -File tools\test-x86-openfg.ps1 -Installed <folder> -Dlssg <nvngx_dlssg.dll>
#     [-Backend mochizuki] [-Multipliers 2,4] [-Only dx9,dx9ex,vsync,look,dx11,gl] [-Seconds 30]
param(
    [Parameter(Mandatory)] [string]$Installed,
    [Parameter(Mandatory)] [string]$Dlssg,
    [string]$Backend = 'mochizuki',
    [string[]]$Multipliers = @(2, 4),
    [string[]]$Only = @(),
    [int]$Seconds = 30
)
$ErrorActionPreference = 'Stop'
$Only = @($Only | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$Multipliers = @($Multipliers | ForEach-Object { "$_" -split ',' } | Where-Object { $_ } | ForEach-Object { [int]$_ })
$root = Split-Path $PSScriptRoot -Parent
$opti = Join-Path $root 'exports\release-local\OptiScaler.dll'
$cases = [ordered]@{
    dx9   = @('exports\dx9-x86', 'dx9_x86_smoke.exe', @('--frames', "$($Seconds * 60)", '--work', '8', '--expect-bridged', '--expect-fg'), 'dx9-x86.log')
    dx9ex = @('exports\dx9-x86', 'dx9_x86_smoke.exe', @('--ex', '--frames', "$($Seconds * 60)", '--work', '8', '--expect-bridged', '--expect-fg'), 'dx9-x86.log')
    # The game asks for interval 1: the presents are held to the display's rate, so this one expects the display's rate
    # where M times the real rate is above it.
    vsync = @('exports\dx9-x86', 'dx9_x86_smoke.exe', @('--ex', '--vsync', '--frames', "$($Seconds * 60)", '--expect-bridged', '--expect-fg'), 'dx9-x86.log')
    # Every frame the screen shows for 6 s of a panning scene, generated ones included (Desktop Duplication): no rows of black.
    look  = @('exports\dx9-x86', 'dx9_x86_smoke.exe', @('--ex', '--pan', '8', '--size', '1600x900', '--frames', '900', '--work', '8', '--look-at', '400', '6', 'openfg-look', '--expect-bridged', '--expect-fg'), 'dx9-x86.log')
    dx11  = @('exports\dxgi-x86', 'dx11_x86_smoke.exe', @("$Seconds", 'create'), 'dxgi-x86.log')
    gl    = @('exports\gl-x86', 'gl_x86_smoke.exe', @("$Seconds"), 'opengl32-x86.log')
}

function Stage([string]$stage, [int]$m) {
    $h = Join-Path $stage 'OptiScaler64'
    New-Item -ItemType Directory -Force $h | Out-Null
    $built = Join-Path $root 'exports\dx9-x86\OptiScaler64\OptiScalerDx9Host.exe'
    if ($built -ne (Join-Path $h 'OptiScalerDx9Host.exe')) { Copy-Item $built $h -Force }
    Copy-Item $opti $h -Force
    foreach ($name in 'MochizukiNrRuntime.dll', 'dlssnr_amd_pass1.dll', 'dlssnr_on_amd_weights.bin', 'OpenFgRuntime.dll') {
        $from = Join-Path $Installed $name
        if (Test-Path $from) { Copy-Item $from $h -Force }
    }
    foreach ($dir in 'OptiScaler', 'dlssnr-amd', 'openfg') {
        $from = Join-Path $Installed $dir
        if (Test-Path $from) { Copy-Item $from $h -Recurse -Force }
    }
    # Where the installer puts it for a 32-bit game.
    Copy-Item $Dlssg (Join-Path $h 'OptiScaler\nvngx_dlssg.dll') -Force
    Set-Content -Path (Join-Path $h 'OptiScaler.ini') -Encoding ascii -Value @(
        '[Log]', 'LogToFile=true', 'LogLevel=2', '[Menu]', 'ShortcutKey=auto', 'DisableSplash=true',
        '[Hotfix]', 'CheckForUpdate=false',
        '[DlssNr]', 'Enabled=true', 'PresentWithoutUpscaler=true', "NrBackend=$Backend",
        '[FrameGen]', 'FGInput=upscaler', 'FGOutput=openfg', 'OpenFGFinalImage=true', "OpenFGMultiplier=$m")
    foreach ($log in 'OptiScaler.log', 'OptiScaler.previous.log', 'dx9-host.log', 'dx9-x86.log', 'dxgi-x86.log',
        'opengl32-x86.log', 'amd_presr.log') {
        Remove-Item (Join-Path $h $log) -ErrorAction SilentlyContinue
    }
    return $h
}

function Check([string]$h, [int]$m, [string]$proxyLog, [bool]$vsync) {
    $problems = @()
    $log = (Get-Content (Join-Path $h 'OptiScaler.log') -Raw -ErrorAction SilentlyContinue) +
        (Get-Content (Join-Path $h 'OptiScaler.previous.log') -Raw -ErrorAction SilentlyContinue)
    $hostLog = Get-Content (Join-Path $h 'dx9-host.log') -Raw -ErrorAction SilentlyContinue
    $timing = [regex]::Matches($log, 'OpenFG timing: .*count (\d+), .*\((\d+) frames, (\d+) interpolated\)')
    if (@($timing | Where-Object { [int]$_.Groups[1].Value -ne $m - 1 }).Count) { $problems += "OpenFG count is not $($m - 1)" }
    # The pacer's five-second reports: M-1 generated per real frame shown, in the last full window of the run.
    $pacer = [regex]::Matches($log, 'OpenFG pacer: last [0-9.]+ s: (\d+) presents/s \((\d+) real/s, (\d+) generated, (\d+) real shown, (\d+) real lost, (\d+) late\)')
    $full = @($pacer | Where-Object { [int]$_.Groups[4].Value -gt 20 -and $(if ($vsync) {
                [int]$_.Groups[1].Value -ge 0.9 * [Math]::Min($m * [int]$_.Groups[2].Value, $refresh) }
            else { [int]$_.Groups[3].Value -ge ($m - 1) * [int]$_.Groups[4].Value * 0.9 }) })
    if ($full.Count -lt 2) { $problems += "fewer than two pacer reports with $($m - 1) generated per real frame" }
    if (@($pacer | Where-Object { [int]$_.Groups[5].Value -gt 0 }).Count) { $problems += 'real frames lost' }
    foreach ($bad in 'DEVICE_HUNG', '887A0005', 'Device removed', 'device was removed', 'has not generated') {
        if ($log.Contains($bad)) { $problems += "OptiScaler.log: $bad" }
    }
    if ($hostLog -match 'device lost') { $problems += 'the host lost its device' }
    if (-not ((Get-Content (Join-Path $h $proxyLog) -Raw -ErrorAction SilentlyContinue) -match 'first frame presented by the host')) {
        $problems += 'the proxy logged no host frame'
    }
    $last = if ($timing.Count) { $timing[$timing.Count - 1].Value } else { '' }
    $rates = ($pacer | Select-Object -Last 3 | ForEach-Object { "$($_.Groups[1].Value)/$($_.Groups[2].Value) lost $($_.Groups[5].Value) late $($_.Groups[6].Value)" }) -join '; '
    return @($problems, $last, $rates)
}

& cmd /c (Join-Path $root 'tools\build-dx9-x86.cmd') | Select-Object -Last 1
if ($LASTEXITCODE) { exit 2 }
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
$cl = 'set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer" && call "{0}\VC\Auxiliary\Build\vcvarsall.bat" x86 -vcvars_ver=14.44 >nul && cd /d "{1}" && ' -f $vs, $root +
    'cl /nologo /std:c++20 /EHsc /W3 /utf-8 /MD /O2 tests\dx11_x86_smoke.cpp /Feexports\dxgi-x86\dx11_x86_smoke.exe /Foexports\dxgi-x86\obj32\dx11_x86_smoke.obj /link d3d11.lib user32.lib gdi32.lib >nul && ' +
    'cl /nologo /std:c++20 /EHsc /W3 /utf-8 /MD /O2 tests\gl_x86_smoke.cpp /Feexports\gl-x86\gl_x86_smoke.exe /Foexports\gl-x86\obj32\gl_x86_smoke.obj /link opengl32.lib user32.lib gdi32.lib >nul'
& cmd /c $cl
if ($LASTEXITCODE) { Write-Host 'FAIL building the x86 smoke programs'; exit 2 }

$refresh = [int](Get-CimInstance Win32_VideoController | Where-Object { $_.CurrentRefreshRate } |
        Select-Object -First 1).CurrentRefreshRate
$results = [ordered]@{}
foreach ($name in $cases.Keys) {
    if ($Only.Count -and $Only -notcontains $name) { continue }
    $stageRel, $exe, $arguments, $proxyLog = $cases[$name]
    $stage = Join-Path $root $stageRel
    foreach ($m in $Multipliers) {
        $h = Stage $stage $m
        $out = Join-Path $stage "openfg-$name-$m.out.txt"
        $p = Start-Process -FilePath (Join-Path $stage $exe) -ArgumentList $arguments -WorkingDirectory $stage -PassThru -NoNewWindow -RedirectStandardOutput $out
        $null = $p.Handle
        if (-not $p.WaitForExit(($Seconds + 90) * 1000)) { $p.Kill() }
        # Only this stage's host: other runs may have their own.
        $mine = { Get-Process OptiScalerDx9Host -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$h\*" } }
        $exited = [Diagnostics.Stopwatch]::StartNew()
        while ((& $mine) -and $exited.Elapsed.TotalSeconds -lt 60) { Start-Sleep -Milliseconds 250 }
        $gone = $exited.Elapsed.TotalSeconds
        $problems, $last, $rates = Check $h $m $proxyLog ($name -eq 'vsync')
        if (-not $p.HasExited) { $problems += 'the program hung and was ended' }
        elseif ($p.ExitCode) { $problems += "exit $($p.ExitCode): " + ((Select-String -Path $out -Pattern '^FAIL' | ForEach-Object { $_.Line }) -join ', ') }
        if (& $mine) {
            $problems += 'a host was still running 60 s after the program'
            & $mine | Stop-Process -Force
        }
        foreach ($log in Get-ChildItem $h -Filter *.log) { try { Copy-Item $log.FullName (Join-Path $stage "openfg-$name-$m.$($log.Name)") -Force } catch { } }
        $results["$name ${m}X"] = if ($problems.Count) { 'FAIL (' + ($problems -join '; ') + ')' } else { 'PASS' }
        Write-Host "== $name ${m}X: $($results["$name ${m}X"])"
        Write-Host ("   host gone {0:N1} s after the program; $last" -f $gone)
        if ($rates) { Write-Host "   pacer presents/real per s: $rates" }
        Remove-Item (Join-Path $h 'OptiScaler\nvngx_dlssg.dll') -Force -ErrorAction SilentlyContinue
    }
}
$failed = @($results.Values | Where-Object { $_ -notlike 'PASS*' }).Count
$results.GetEnumerator() | ForEach-Object { Write-Host ('{0,-10} {1}' -f $_.Key, $_.Value) }
exit [int]($failed -ne 0)
