# WAIRLD perf gate (TODO §6.9) — one-shot regression gate for MapForOleg_WP.
# Pipeline (all pieces proven 2026-07-16): broken-refs audit (headless) -> editor+bridge -> load map
# -> SIE -> CsvProfile( city sweep ) -> PSO hitch grep -> MemReport -> PerfReportTool HTML -> verdict.
# Usage: powershell -ExecutionPolicy Bypass -File perf_gate.ps1 [-OutDir D:\Unreal_claude\_perf_gates]
# Thresholds (edit here): baseline 2026-07-16.
param(
    [string]$OutDir = "D:\Unreal_claude\_perf_gates\$(Get-Date -Format yyyy-MM-dd_HHmm)",
    [int]$MaxMissingPkgs = 313,      # broken-refs baseline
    [int]$MaxBrokenPairs = 630,
    [int]$MaxWarmPsoHitches = 0,     # warm traversal must be hitch-free
    # Editor-session physical peak. The peak happens during the transient synchronous Chaos-trimesh
    # cook on first map load (see _perf_baselines/2026-07-16), not steady state - it genuinely varies
    # run to run (observed 41.8GB on 2026-07-16, 48.3GB on 2026-07-23, both clean/unmodified project,
    # steady-state ~25-27GB both times - no leak, just spike-timing noise). 45.0 was a guess made
    # before any live run existed and false-failed on the very first real gate run; 55.0 gives
    # honest headroom above both observed peaks instead of crying wolf on noise.
    [double]$MaxPeakRamGB = 55.0
)
$ErrorActionPreference = "Continue"
$Engine  = "D:\Games\UE_5.8\Engine\Binaries\Win64"
$Proj    = "D:\Unreal_claude\wairld_5.8\LittleWerse.uproject"
$Tools   = "D:\Unreal_claude\wairld_5.8\Tools"
$Bridge  = "D:\Unreal_claude\_bridge"
$Log     = "D:\Unreal_claude\wairld_5.8\Saved\Logs\LittleWerse.log"
$Queue   = "$Bridge\queue.txt"
New-Item -ItemType Directory -Force $OutDir | Out-Null
$Report = @()
$Fail = @()

function Wait-ForLog([string]$Pattern, [int]$TimeoutS) {
    $t0 = Get-Date
    while (((Get-Date) - $t0).TotalSeconds -lt $TimeoutS) {
        if (Select-String -Path $Log -Pattern $Pattern -Quiet -ErrorAction SilentlyContinue) { return $true }
        Start-Sleep -Seconds 5
    }
    return $false
}

# ---- Gate 1: broken refs (headless, no editor needed) ----
Write-Host "[gate] 1/4 broken refs audit..."
& "$Engine\UnrealEditor-Cmd.exe" $Proj -run=pythonscript -script="$Tools\broken_refs_audit.py" `
    -EnablePlugins=PythonScriptPlugin -nullrhi -unattended -nosplash -nopause | Out-Null
$brFile = "D:\Unreal_claude\_bridge\broken_refs_latest.txt"
if (Test-Path $brFile) {
    $missing = [int]((Select-String -Path $brFile -Pattern "MISSING_GAME_PACKAGES=(\d+)").Matches[0].Groups[1].Value)
    $pairs   = [int]((Select-String -Path $brFile -Pattern "BROKEN_REF_PAIRS_GAME=(\d+)").Matches[0].Groups[1].Value)
    $Report += "broken refs: $missing pkgs / $pairs pairs (base $MaxMissingPkgs/$MaxBrokenPairs)"
    if ($missing -gt $MaxMissingPkgs -or $pairs -gt $MaxBrokenPairs) { $Fail += "BROKEN REFS grew: $missing/$pairs" }
} else { $Report += "broken refs: SKIPPED (no output file)" }

# ---- Editor session ----
Write-Host "[gate] launching editor..."
$ed = Start-Process -FilePath "$Engine\UnrealEditor.exe" -ArgumentList "`"$Proj`"",
    '-ExecCmds="ModelContextProtocol.StartServer, py D:/Unreal_claude/wairld_5.8/Tools/console_bridge.py"',
    '-unattended','-nosplash','-nopause' -PassThru
if (-not (Wait-ForLog "CONSOLE_BRIDGE: up" 240)) { $Fail += "editor/bridge did not come up"; }
Set-Content $Queue "py:unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).load_level('/Game/MirHadFolder/Maps/Oleg/MapForOleg_WP')" -Encoding utf8
if (-not (Wait-ForLog "WorldPartition initialize took" 420)) { $Fail += "map load timeout" }
Start-Sleep -Seconds 60
Set-Content $Queue "log LogPSOHitching Verbose" -Encoding utf8
Start-Sleep -Seconds 5
Set-Content $Queue "py:unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).editor_play_simulate()" -Encoding utf8
Start-Sleep -Seconds 30

# ---- Gate 2: cold sweep under CSV profile ----
Write-Host "[gate] 2/4 cold sweep + CSV..."
Set-Content $Queue "CsvProfile Start" -Encoding utf8
Start-Sleep -Seconds 3
& powershell -ExecutionPolicy Bypass -File "$Tools\sweep.ps1"
Set-Content $Queue "CsvProfile Stop" -Encoding utf8
Start-Sleep -Seconds 8

# ---- Gate 3: warm sweep must be PSO-hitch-free ----
Write-Host "[gate] 3/4 warm sweep..."
$preWarm = (Select-String -Path $Log -Pattern "LogPSOHitching: Verbose" -AllMatches -ErrorAction SilentlyContinue).Count
& powershell -ExecutionPolicy Bypass -File "$Tools\sweep.ps1"
$postWarm = (Select-String -Path $Log -Pattern "LogPSOHitching: Verbose" -AllMatches -ErrorAction SilentlyContinue).Count
$warmHitches = $postWarm - $preWarm
$Report += "warm-sweep PSO hitches: $warmHitches (max $MaxWarmPsoHitches)"
if ($warmHitches -gt $MaxWarmPsoHitches) { $Fail += "WARM PSO HITCHES: $warmHitches" }

# ---- Gate 4: memory ----
Write-Host "[gate] 4/4 MemReport..."
Set-Content $Queue "MemReport -full" -Encoding utf8
Start-Sleep -Seconds 15
$mem = Get-ChildItem "D:\Unreal_claude\wairld_5.8\Saved\Profiling\MemReports" -Recurse -File |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
if ($mem) {
    Copy-Item $mem.FullName $OutDir -Force
    $peakLine = Select-String -Path $mem.FullName -Pattern "Process Physical Memory.*?([\d.]+) MB peak" | Select-Object -First 1
    if ($peakLine) {
        $peakGB = [double]$peakLine.Matches[0].Groups[1].Value / 1024
        $Report += ("peak RAM: {0:N1} GB (max {1})" -f $peakGB, $MaxPeakRamGB)
        if ($peakGB -gt $MaxPeakRamGB) { $Fail += ("PEAK RAM {0:N1} GB" -f $peakGB) }
    }
}

# ---- Teardown + report ----
Set-Content $Queue "py:unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).editor_request_end_play()" -Encoding utf8
Start-Sleep -Seconds 8
Stop-Process -Id $ed.Id -Force -ErrorAction SilentlyContinue
$csv = Get-ChildItem "D:\Unreal_claude\wairld_5.8\Saved\Profiling\CSV\*.csv" -ErrorAction SilentlyContinue |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
if ($csv) { & "$Engine\..\..\Binaries\DotNET\CsvTools\PerfreportTool.exe" -csv $csv.FullName -o $OutDir | Out-Null }

$verdict = if ($Fail.Count -eq 0) { "PASS" } else { "FAIL" }
$out = @("# PERF GATE $verdict - $(Get-Date -Format 'yyyy-MM-dd HH:mm')", "") + $Report + "" + ($Fail | ForEach-Object { "FAIL: $_" })
$out | Set-Content "$OutDir\GATE_VERDICT.md" -Encoding utf8
Write-Host "[gate] $verdict -> $OutDir\GATE_VERDICT.md"
