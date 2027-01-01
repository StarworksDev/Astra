# Entity-width A/B (lane step 1, design R6): the 32x8 handle vs the 64x32 default. INFORMATION, not a gate.
#
#   powershell -NoProfile -File benchmark\width_compare.ps1 [-Out <dir>] [-Rounds 3] [-Reps 5] [-SkipBuild]
#
# 1. Builds AstraBenchmark Release twice, each into its own folder (BelowNormal priority, msbuild /m:2 /nr:false):
#      bin\Release-<..>\AstraBenchmark\            default 64/32  -> branch_<r>.json
#      bin\Release-<..>\AstraBenchmark-w32x8\      --entity-width=32x8 -> base_<r>.json
#    Never builds while a run is in progress; never run it with a build of yours going.
# 2. Desk check: samples total CPU for -DeskCheckSec (60) seconds; if the mean exceeds -MaxForeignCpu (10 %)
#    or a cl/link/MSBuild from another tree is alive, it exits 3 (NOT MEASURED) unless -Force.
# 3. Runs the rows of interest for -Rounds alternating rounds (order flips per round), each leg sampling FOREIGN
#    CPU = total CPU % minus the benchmark process's own share (its CPU-time delta / wall delta / logical cores),
#    once a second. A leg whose mean exceeds -MaxForeignCpu, or that saw cl/link, is marked LOUD in run.log
#    and redone once after the desk quiets.
#    A leg STILL loud after its redo is recorded: a CONTAMINATED block is printed above the table, saved in
#    <Out>\table.md, and the script exits 4 "unjudgeable window" (the table is then not to be trusted).
# 4. Calls benchmark\s4_gate.ps1 -Threshold 10 -BaseLabel 32x8 -Markdown over the json; the table is also saved
#    to <Out>\table.md.
# Stale files: once the desk check passes, base_*/branch_* json/txt/err and table.md in <Out> are DELETED, so s4_gate
#    never mixes files from an earlier or aborted run (run.log is kept and appended; it is UTF-16 on PS 5.1).
# Exit codes: 0 measured clean, 3 desk loud (not measured), 4 a leg was still loud after its redo.
# Test-only knobs: -LegLoudCpu (per-leg LOUD threshold, default = -MaxForeignCpu; -1 forces every leg LOUD),
#    -RedoWaitSec (max wait before a redo, default 600).
# -DeskCheckOnly stops after step 2 (exit 0 quiet, 3 loud).
param(
    [string]$Out = (Join-Path $PSScriptRoot '..\test-results\width-compare'),
    [int]$Rounds = 3,
    [int]$Reps = 5,
    [string]$Filter = '^BM_(CreateEntities|CreateEntitiesBatch|AddRemoveByID|IterateSingleComponent|IterateTwoComponents|IterateFiveComponents|GetComponent|Storage_RandomGet_.*|AddComponents|RemoveComponents|CommandBufferAddRemove|ForEachChild|ForEachDescendant)(/|$)',
    [int]$DeskCheckSec = 60,
    [double]$MaxForeignCpu = 10,
    [double]$LegLoudCpu = $MaxForeignCpu,
    [int]$RedoWaitSec = 600,
    [int]$Cores = [Environment]::ProcessorCount,
    [switch]$SkipBuild,
    [switch]$DeskCheckOnly,
    [switch]$Force
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$log = Join-Path $Out 'run.log'

# One total-CPU sample; throws (never returns $null) so a counter failure cannot be indexed as an empty result.
# The counter now and then fails one sample ("negative denominator"); that sample is retried, up to 3 times.
function Get-TotalCpu {
    for ($try = 1; ; ++$try) {
        try {
            $c = Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 1 -ErrorAction Stop
            return [double]$c.CounterSamples[0].CookedValue
        } catch {
            if ($try -ge 3) { throw }
        }
    }
}
function Get-BuildProcs { @(Get-Process cl, link, MSBuild -ErrorAction SilentlyContinue) }

# ---- build (BelowNormal, /m:2, /nr:false; same pattern as the SDD's build-low.ps1) ----
function Invoke-Low([string]$exe, [string[]]$argList) {
    $p = Start-Process -FilePath $exe -ArgumentList $argList -NoNewWindow -PassThru
    $null = $p.Handle; $p.PriorityClass = 'BelowNormal'; $p.WaitForExit()
    if ($p.ExitCode -ne 0) { throw "$exe failed with exit code $($p.ExitCode)" }
}
function Get-Tools {
    $lock = @{}
    foreach ($l in Get-Content "$root\scripts\premake.lock") { if ($l -match '^\s*(#|$)') { continue }; $k, $v = $l -split '\s+', 2; $lock[$k] = $v.Trim() }
    $premake = "$root\.tools\premake\$($lock['version'])\premake5.exe"
    if (-not (Test-Path $premake)) { throw "premake not found at $premake; run scripts\build.ps1 once to fetch it" }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vsv = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationVersion
    $action = if ([int]($vsv.Split('.')[0]) -ge 18) { 'vs2026' } else { 'vs2022' }
    $msbuild = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1
    return @{ premake = $premake; msbuild = $msbuild; action = $action }
}
function Build-Variant([string[]]$premakeExtra) {
    $t = Get-Tools; $action = $t.action
    Push-Location $root
    try {
        Invoke-Low $t.premake (@($action) + $premakeExtra)
        $sln = if ($action -eq 'vs2026' -and (Test-Path 'Astra.slnx')) { 'Astra.slnx' } else { 'Astra.sln' }
        Invoke-Low $t.msbuild @($sln, '/p:Configuration=Release', '/m:2', '/p:CL_MPCount=1', '/nologo', '/v:minimal', '/nr:false', '/t:Astra\AstraBenchmark')
    } finally { Pop-Location }
}

# ---- desk check ----
$cpuSamples = New-Object System.Collections.Generic.List[double]
$ts = Get-Date
for ($i = 0; $i -lt $DeskCheckSec; ++$i) {
    $cpuSamples.Add((Get-TotalCpu))
}
$deskMean = ($cpuSamples | Measure-Object -Average).Average
$deskMax = ($cpuSamples | Measure-Object -Maximum).Maximum
$bp = Get-BuildProcs
$line = 'desk check {0:s} {1}s: foreign-cpu-mean/max={2:N1}/{3:N1} build-procs={4}' -f $ts, $DeskCheckSec, $deskMean, $deskMax, (($bp | ForEach-Object { $_.ProcessName }) -join ',')
$line | Tee-Object -FilePath $log -Append
if (($deskMean -gt $MaxForeignCpu -or $bp.Count -gt 0) -and -not $Force) {
    'NOT MEASURED: desk loud ({0:s}, foreign CPU {1:N1} %, {2} build process(es))' -f $ts, $deskMean, $bp.Count | Tee-Object -FilePath $log -Append
    exit 3
}
if ($DeskCheckOnly) { exit 0 }

# fresh run: never let s4_gate see files from an earlier or aborted run
Get-ChildItem $Out -File | Where-Object { $_.Name -match '^(base|branch)_\d+\.(json|txt|err)$' -or $_.Name -eq 'table.md' } | ForEach-Object { Remove-Item $_.FullName -Force; 'removed stale {0}' -f $_.Name | Tee-Object -FilePath $log -Append }

# ---- build both variants, each to its own bin folder ----
$cfgDir = Join-Path $root 'bin\Release-windows-x86_64'
$exeBranch = Join-Path $cfgDir 'AstraBenchmark\AstraBenchmark.exe'
$exeBase = Join-Path $cfgDir 'AstraBenchmark-w32x8\AstraBenchmark.exe'
if (-not $SkipBuild) {
    try {
        Build-Variant @('--entity-width=32x8')
        Build-Variant @()
    } catch {
        # leave the generated IDE project in the default (64/32) state, not 32x8
        $t = Get-Tools; Push-Location $root
        try { Invoke-Low $t.premake @($t.action) } catch { Write-Warning "premake restore failed: $_" } finally { Pop-Location }
        throw
    }
} else {
    $since = (git -C $root log -1 --format=%cI -- include benchmark premake5.lua 2>$null)
    if ($since) {
        $ct = [datetimeoffset]::Parse($since).LocalDateTime
        foreach ($e in $exeBase, $exeBranch) {
            if ((Test-Path $e) -and (Get-Item $e).LastWriteTime -lt $ct) { Write-Warning "$e is older than the last commit touching include/ or benchmark/ ($ct): rebuild, do not -SkipBuild" }
        }
    }
}
foreach ($e in $exeBase, $exeBranch) { if (-not (Test-Path $e)) { throw "missing $e" } }

# ---- measure ----
$stillLoud = New-Object System.Collections.Generic.List[string]
$paths = @{ base = $exeBase; branch = $exeBranch }
for ($r = 1; $r -le $Rounds; ++$r) {
    $order = if ($r % 2 -eq 1) { 'base', 'branch' } else { 'branch', 'base' }
    foreach ($l in $order) {
        $json = Join-Path $Out ("{0}_{1}.json" -f $l, $r)
        $a = @("--benchmark_filter=$Filter", "--benchmark_repetitions=$Reps", "--benchmark_out=$json", '--benchmark_out_format=json')
        for ($try = 1; $try -le 2; ++$try) {
            $t0 = Get-Date
            $p = Start-Process -FilePath $paths[$l] -ArgumentList $a -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $Out ("{0}_{1}.txt" -f $l, $r)) -RedirectStandardError (Join-Path $Out ("{0}_{1}.err" -f $l, $r))
            $null = $p.Handle
            $peak = 0; $fs = New-Object System.Collections.Generic.List[double]
            $prevOwn = [TimeSpan]::Zero; $prevT = Get-Date
            try {
                while (-not $p.HasExited) {
                    $c = @(Get-Process cl, link -ErrorAction SilentlyContinue).Count; if ($c -gt $peak) { $peak = $c }
                    $tot = Get-TotalCpu
                    try { $p.Refresh(); $own = $p.TotalProcessorTime } catch { break }
                    $now = Get-Date; $dt = ($now - $prevT).TotalSeconds
                    if ($dt -gt 0) { $fs.Add([math]::Max(0, $tot - ($own - $prevOwn).TotalSeconds / $dt / $Cores * 100)) }
                    $prevOwn = $own; $prevT = $now
                }
            } catch {
                if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
                throw "sampling failed during $l round ${r}: $_ (benchmark process stopped)"
            }
            $p.WaitForExit()
            $fmean = if ($fs.Count) { ($fs | Measure-Object -Average).Average } else { 0 }
            $fmax = if ($fs.Count) { ($fs | Measure-Object -Maximum).Maximum } else { 0 }
            $loud = ($peak -gt 0 -or $fmean -gt $LegLoudCpu)
            '  {0} round {1} try {2} start {3:s} exit={4} cl/link-peak={5} foreign-cpu-mean/max={6:N0}/{7:N0}{8}' -f $l, $r, $try, $t0, $p.ExitCode, $peak, $fmean, $fmax, $(if ($loud) { ' LOUD' } else { '' }) | Tee-Object -FilePath $log -Append
            if ($p.ExitCode -ne 0) { throw "$l round $r exited $($p.ExitCode)" }
            if (-not $loud) { break }
            if ($try -eq 1) { # wait (up to -RedoWaitSec) for BOTH build processes and CPU load to clear before the redo
                $tw = Get-Date
                do {
                    Start-Sleep 5
                    $busy = (@(Get-BuildProcs).Count -gt 0) -or ((Get-TotalCpu) -gt $LegLoudCpu)
                } while ($busy -and ((Get-Date) - $tw).TotalSeconds -lt $RedoWaitSec)
            } else {
                $stillLoud.Add(('{0} round {1} (foreign CPU mean {2:N0} %, cl/link peak {3})' -f $l, $r, $fmean, $peak))
            }
        }
    }
}

# ---- compare (information only: the exit code is not a gate) ----
$tableMd = Join-Path $Out 'table.md'
$hdr = @()
if ($stillLoud.Count -gt 0) {
    $hdr += '**CONTAMINATED: unjudgeable window.** These legs were still LOUD after their redo; the table below is NOT to be trusted:'
    $hdr += ($stillLoud | ForEach-Object { "- $_" })
    $hdr += ''
}
$hdr | ForEach-Object { Write-Host $_ }
$gate = @(& (Join-Path $PSScriptRoot 's4_gate.ps1') -Dir $Out -Threshold 10 -BaseLabel 32x8 -Markdown | ForEach-Object { "$_" })
$gateExit = $LASTEXITCODE
$gate | ForEach-Object { Write-Host $_ }
# table.md: ONE encoding (UTF-8, no BOM) written in a single call; Out-File/Tee-Object -Append differ between PS 5.1 and 7.
[System.IO.File]::WriteAllLines($tableMd, [string[]](@($hdr) + $gate), (New-Object System.Text.UTF8Encoding($false)))
'gate exit {0} (information only)' -f $gateExit | Tee-Object -FilePath $log -Append
if ($stillLoud.Count -gt 0) { 'UNJUDGEABLE WINDOW: {0} leg(s) still loud after redo; table.md marked CONTAMINATED' -f $stillLoud.Count | Tee-Object -FilePath $log -Append; exit 4 }
exit 0
