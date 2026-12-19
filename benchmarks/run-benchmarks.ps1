<#
.SYNOPSIS
  Time GlowLang against CPython on the cross-language benchmarks.

.DESCRIPTION
  Runs each benchmark in benchmarks\cross (and benchmarks\workloads) with
  GlowLang and with Python, -Runs times each, and reports the median wall
  time of the whole process (startup + compile + run). Both programs must
  print the same output, otherwise the row is marked MISMATCH: a fast wrong
  answer is not a result. Writes a Markdown table to -Report so the numbers
  in the docs always come from this script, never from hand edits.

  Where Windows has the "Energy Meter" counters (the CPU's RAPL counters,
  on most Intel and AMD machines), it also reports the energy one pass of
  each program's work takes. Each program repeats its work BENCH_REPEAT
  times in one process; the script doubles that until a run takes at least
  2 seconds, so the work, not the start of the process, is what draws the
  power. The counter covers the whole CPU package, idle draw and other
  programs included, so each program runs back to back for at least 10
  seconds, and the package's idle draw, read for 5 seconds just before and
  just after, is taken off. This is done twice. When the two results differ
  by more than 15%, or the idle readings around either differ enough to move
  its result by more than 10%, other programs changed the draw meanwhile and
  the row says "unsteady" rather than show a number: close them and run
  again.

.EXAMPLE
  .\benchmarks\run-benchmarks.ps1 -Binary bin\glowlang.exe
#>
param(
    [string] $Binary = 'bin\glowlang.exe',
    [string] $Python = 'python',
    [int] $Runs = 5,
    [string] $Report = 'benchmarks\RESULTS.md'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
$exe = (Resolve-Path $Binary).Path

$cases = @(
    @{ Name = 'Fibonacci (sum fib 0..29)'; Glow = 'benchmarks\cross\fib.glow';      Py = 'benchmarks\cross\fib.py' },
    @{ Name = 'Loop (1M additions)';        Glow = 'benchmarks\cross\loop.glow';     Py = 'benchmarks\cross\loop.py' },
    @{ Name = 'Ackermann(3, 8)';            Glow = 'benchmarks\cross\ack.glow';      Py = 'benchmarks\cross\ack.py' },
    @{ Name = 'N-Queens (N=10, objects)';   Glow = 'benchmarks\cross\nq.glow';       Py = 'benchmarks\cross\nq.py' },
    @{ Name = 'Dijkstra (1000 nodes)';      Glow = 'benchmarks\cross\dijkstra.glow'; Py = 'benchmarks\cross\dijkstra.py' },
    @{ Name = 'Lists + dict (1M push, 200k keys)'; Glow = 'benchmarks\workloads\collections.glow'; Py = 'benchmarks\workloads\collections.py' },
    @{ Name = 'Strings (200k concat + split)'; Glow = 'benchmarks\workloads\strings.glow'; Py = 'benchmarks\workloads\strings.py' }
)

# The CPU package's energy counter, in picowatt-hours, or none.
$energy = $null
try {
    $energy = [Diagnostics.PerformanceCounter]::new('Energy Meter', 'Energy', 'RAPL_Package0_PKG')
    [void]$energy.RawValue
} catch { $energy = $null }
$pWhToJ = 3.6e-9
$idleWatts = @()

# The package's draw in watts over 5 idle seconds.
function Get-IdleWatts {
    $e0 = $energy.RawValue; $sw = [Diagnostics.Stopwatch]::StartNew()
    Start-Sleep -Seconds 5
    return ($energy.RawValue - $e0) * $pWhToJ / $sw.Elapsed.TotalSeconds
}

# Joules one run of the command takes above idle: runs it back to back for
# at least 10 seconds, between two idle readings. The idle draw during the
# batch is only known to lie between those readings, so half their
# difference over the batch is how far the result can be off. None when
# that is more than 10% of the result, or the result is not above zero:
# something else drew power meanwhile.
function Measure-Batch([string]$cmd, [string[]]$argv) {
    $before = Get-IdleWatts
    $n = 0
    $e0 = $energy.RawValue; $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt 10) {
        & $cmd @argv *> $null
        $n++
    }
    $sw.Stop()
    $used = ($energy.RawValue - $e0) * $pWhToJ
    $after = Get-IdleWatts
    $idle = ($before + $after) / 2
    $script:idleWatts += $before, $after
    $j = ($used - $idle * $sw.Elapsed.TotalSeconds) / $n
    $err = [Math]::Abs($before - $after) / 2 * $sw.Elapsed.TotalSeconds / $n
    if ($j -le 0 -or $err -gt 0.10 * $j) { return $null }
    return $j
}

# Joules for one pass of the work: two batches' mean, divided by the
# BENCH_REPEAT that makes a run last 2 seconds. None when either batch is
# unsteady or they differ by more than 15%.
function Measure-Energy([string]$cmd, [string[]]$argv) {
    $reps = 1
    try {
        while ($true) {
            $env:BENCH_REPEAT = $reps
            $sw = [Diagnostics.Stopwatch]::StartNew()
            & $cmd @argv *> $null
            if ($sw.Elapsed.TotalSeconds -ge 2 -or $reps -ge 4096) { break }
            $reps *= 2
        }
        $a = Measure-Batch $cmd $argv
        $b = Measure-Batch $cmd $argv
    } finally {
        Remove-Item Env:BENCH_REPEAT -ErrorAction SilentlyContinue
    }
    if ($null -eq $a -or $null -eq $b) { return $null }
    $mean = ($a + $b) / 2
    if ([Math]::Abs($a - $b) -gt 0.15 * $mean) { return $null }
    return $mean / $reps
}

function Get-Median($values) {
    $sorted = $values | Sort-Object
    return $sorted[[int][Math]::Floor($sorted.Count / 2)]
}

function Measure-Run([string]$file, [string]$cmd, [string[]]$argv) {
    $times = @(); $out = $null
    for ($i = 0; $i -lt $Runs; $i++) {
        $sw = [Diagnostics.Stopwatch]::StartNew()
        $o = & $cmd @argv 2>&1 | Out-String
        $sw.Stop()
        if ($LASTEXITCODE -ne 0) { throw "$cmd $argv exited with $LASTEXITCODE`n$o" }
        $times += $sw.Elapsed.TotalMilliseconds
        $out = $o.Trim()
    }
    $j = if ($energy) { Measure-Energy $cmd $argv } else { $null }
    return @{ Median = Get-Median $times; Joules = $j; Output = $out }
}

$rows = @()
foreach ($c in $cases) {
    if (-not (Test-Path $c.Glow) -or -not (Test-Path $c.Py)) { continue }
    $g = Measure-Run $c.Glow $exe @('run', $c.Glow)
    $p = Measure-Run $c.Py $Python @($c.Py)
    $same = ($g.Output -replace "`r", '') -eq ($p.Output -replace "`r", '')
    $ratio = $p.Median / $g.Median
    $row = [ordered]@{
        Benchmark = $c.Name
        GlowLang  = ('{0:N0} ms' -f $g.Median)
        Python    = ('{0:N0} ms' -f $p.Median)
        Speedup   = if ($same) { ('{0:N2}x' -f $ratio) } else { 'MISMATCH' }
    }
    if ($energy) {
        $row.GlowLangJ = if ($null -ne $g.Joules) { '{0:N2} J' -f $g.Joules } else { 'unsteady' }
        $row.PythonJ   = if ($null -ne $p.Joules) { '{0:N2} J' -f $p.Joules } else { 'unsteady' }
        $row.Saving    = if (-not $same) { 'MISMATCH' } elseif ($null -eq $g.Joules -or $null -eq $p.Joules) { '-' } else { '{0:N2}x' -f ($p.Joules / $g.Joules) }
    }
    $rows += [pscustomobject]$row
}
$rows | Format-Table -AutoSize | Out-String | Write-Host

$pyVer = (& $Python --version 2>&1) -join ' '
$cpu = (Get-CimInstance Win32_Processor | Select-Object -First 1).Name.Trim()
$commit = (git rev-parse --short HEAD 2>$null)
$glowVer = (& $exe --version 2>&1) -join ' '
$md = @("# Benchmark results", "",
        "Generated by ``benchmarks/run-benchmarks.ps1`` (median of $Runs runs, whole-process wall time including startup).",
        "", "- Machine: $cpu", "- GlowLang: ``$Binary``, $glowVer (commit $commit + working tree)", "- Python: $pyVer")
if ($energy) {
    $idleSorted = $idleWatts | Sort-Object
    $md += ('- Energy: one pass of the work (each run repeats it until the run lasts 2 seconds), from the CPU package''s energy (RAPL, Windows "Energy Meter") over two batches of at least 10 seconds of back-to-back runs that agreed within 15%, less the idle draw read around them ({0:N1} to {1:N1} W)' -f $idleSorted[0], $idleSorted[-1])
    $md += "", "| Benchmark | GlowLang | Python | Python time / GlowLang time | GlowLang energy | Python energy | Python energy / GlowLang energy |", "|---|---:|---:|---:|---:|---:|---:|"
    foreach ($r in $rows) { $md += "| $($r.Benchmark) | $($r.GlowLang) | $($r.Python) | $($r.Speedup) | $($r.GlowLangJ) | $($r.PythonJ) | $($r.Saving) |" }
} else {
    $md += "", "| Benchmark | GlowLang | Python | Python time / GlowLang time |", "|---|---:|---:|---:|"
    foreach ($r in $rows) { $md += "| $($r.Benchmark) | $($r.GlowLang) | $($r.Python) | $($r.Speedup) |" }
}
$md += ""
$md += "A value above 1 means GlowLang finished faster (or used less energy). Both languages must print identical output for a row to count."
Set-Content -Path $Report -Value $md -Encoding utf8
Write-Host "Wrote $Report"
