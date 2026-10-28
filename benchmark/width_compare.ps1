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
# 4. Calls benchmark\s4_gate.ps1 -Threshold 10 -BaseLabel 32x8 -Markdown over the json.
# -DeskCheckOnly stops after step 2 (exit 0 quiet, 3 loud).
param(
    [string]$Out = (Join-Path $PSScriptRoot '..\test-results\width-compare'),
    [int]$Rounds = 3,
    [int]$Reps = 5,
    [string]$Filter = '^BM_(CreateEntities|CreateEntitiesBatch|AddRemoveByID|IterateSingleComponent|IterateTwoComponents|IterateFiveComponents|GetComponent|Storage_RandomGet_.*|AddComponents|RemoveComponents|CommandBufferAddRemove|ForEachChild|ForEachDescendant)(/|$)',
    [int]$DeskCheckSec = 60,
    [double]$MaxForeignCpu = 10,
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

function Get-BuildProcs { @(Get-Process cl, link, MSBuild -ErrorAction SilentlyContinue) }

# ---- build (BelowNormal, /m:2, /nr:false; same pattern as scripts/build.ps1's desk-friendly form) ----
function Invoke-Low([string]$exe, [string[]]$argList) {
    $p = Start-Process -FilePath $exe -ArgumentList $argList -NoNewWindow -PassThru
    $null = $p.Handle; $p.PriorityClass = 'BelowNormal'; $p.WaitForExit()
    if ($p.ExitCode -ne 0) { throw "$exe failed with exit code $($p.ExitCode)" }
}
function Build-Variant([string[]]$premakeExtra) {
    $lock = @{}
    foreach ($l in Get-Content "$root\scripts\premake.lock") { if ($l -match '^\s*(#|$)') { continue }; $k, $v = $l -split '\s+', 2; $lock[$k] = $v.Trim() }
    $premake = "$root\.tools\premake\$($lock['version'])\premake5.exe"
    if (-not (Test-Path $premake)) { throw "premake not found at $premake; run scripts\build.ps1 once to fetch it" }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vsv = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationVersion
    $action = if ([int]($vsv.Split('.')[0]) -ge 18) { 'vs2026' } else { 'vs2022' }
    $msbuild = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1
    Push-Location $root
    try {
        Invoke-Low $premake (@($action) + $premakeExtra)
        $sln = if ($action -eq 'vs2026' -and (Test-Path 'Astra.slnx')) { 'Astra.slnx' } else { 'Astra.sln' }
        Invoke-Low $msbuild @($sln, '/p:Configuration=Release', '/m:2', '/p:CL_MPCount=1', '/nologo', '/v:minimal', '/nr:false', '/t:Astra\AstraBenchmark')
    } finally { Pop-Location }
}

# ---- desk check ----
$cpuSamples = New-Object System.Collections.Generic.List[double]
$ts = Get-Date
for ($i = 0; $i -lt $DeskCheckSec; ++$i) {
    $cpuSamples.Add([double](Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 1).CounterSamples[0].CookedValue)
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

# ---- build both variants, each to its own bin folder ----
$cfgDir = Join-Path $root 'bin\Release-windows-x86_64'
$exeBranch = Join-Path $cfgDir 'AstraBenchmark\AstraBenchmark.exe'
$exeBase = Join-Path $cfgDir 'AstraBenchmark-w32x8\AstraBenchmark.exe'
if (-not $SkipBuild) {
    Build-Variant @('--entity-width=32x8')
    Build-Variant @()
}
foreach ($e in $exeBase, $exeBranch) { if (-not (Test-Path $e)) { throw "missing $e" } }

# ---- measure ----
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
            while (-not $p.HasExited) {
                $c = @(Get-Process cl, link -ErrorAction SilentlyContinue).Count; if ($c -gt $peak) { $peak = $c }
                $tot = (Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 1 -ErrorAction SilentlyContinue).CounterSamples[0].CookedValue
                try { $p.Refresh(); $own = $p.TotalProcessorTime } catch { break }
                $now = Get-Date; $dt = ($now - $prevT).TotalSeconds
                if ($dt -gt 0 -and $null -ne $tot) { $fs.Add([math]::Max(0, $tot - ($own - $prevOwn).TotalSeconds / $dt / $Cores * 100)) }
                $prevOwn = $own; $prevT = $now
            }
            $p.WaitForExit()
            $fmean = if ($fs.Count) { ($fs | Measure-Object -Average).Average } else { 0 }
            $fmax = if ($fs.Count) { ($fs | Measure-Object -Maximum).Maximum } else { 0 }
            $loud = ($peak -gt 0 -or $fmean -gt $MaxForeignCpu)
            '  {0} round {1} try {2} start {3:s} exit={4} cl/link-peak={5} foreign-cpu-mean/max={6:N0}/{7:N0}{8}' -f $l, $r, $try, $t0, $p.ExitCode, $peak, $fmean, $fmax, $(if ($loud) { ' LOUD' } else { '' }) | Tee-Object -FilePath $log -Append
            if ($p.ExitCode -ne 0) { throw "$l round $r exited $($p.ExitCode)" }
            if (-not $loud) { break }
            if ($try -eq 1) { # wait (up to 10 min) for the desk to quiet before the redo
                $tw = Get-Date
                do { Start-Sleep 15 } while ((@(Get-BuildProcs).Count -gt 0) -and ((Get-Date) - $tw).TotalSeconds -lt 600)
            }
        }
    }
}

# ---- compare (information only: the exit code is not a gate) ----
& (Join-Path $PSScriptRoot 's4_gate.ps1') -Dir $Out -Threshold 10 -BaseLabel 32x8 -Markdown
'gate exit {0} (information only)' -f $LASTEXITCODE | Tee-Object -FilePath $log -Append
exit 0
