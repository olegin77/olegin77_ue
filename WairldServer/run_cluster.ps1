# run_cluster.ps1 — launch a NxN shardnode cluster and collect output.
# Usage:  .\run_cluster.ps1 [-CellsPerAxis 2] [-EntitiesPerCell 500] [-Seconds 12]
#
# This is the human-friendly wrapper; the C++ shardcluster mode does the same
# thing in-process via CreateProcess (no PowerShell dependency required).
param(
    [int]$CellsPerAxis    = 2,
    [int]$EntitiesPerCell = 500,
    [int]$Seconds         = 12
)

$exe = Join-Path $PSScriptRoot "WairldServer.exe"
if (-not (Test-Path $exe)) {
    Write-Error "WairldServer.exe not found at $exe — build first."
    exit 1
}

$numNodes  = $CellsPerAxis * $CellsPerAxis
$logDir    = Join-Path $PSScriptRoot "cluster_logs"
New-Item -ItemType Directory -Force -Path $logDir | Out-Null

Write-Host "=== WairldServer shardcluster ==="
Write-Host "  grid        : ${CellsPerAxis}x${CellsPerAxis} = $numNodes nodes"
Write-Host "  entities    : $EntitiesPerCell per cell"
Write-Host "  duration    : ${Seconds}s"
Write-Host "  log dir     : $logDir"
Write-Host ""

$jobs = @()
for ($cy = 0; $cy -lt $CellsPerAxis; $cy++) {
    for ($cx = 0; $cx -lt $CellsPerAxis; $cx++) {
        $port    = 9000 + $cy * $CellsPerAxis + $cx
        $logFile = Join-Path $logDir "node_${cx}_${cy}.log"
        $args    = "shardnode $cx $cy $CellsPerAxis $EntitiesPerCell $Seconds"

        Write-Host "  spawning [$cx,$cy] port=$port -> $logFile"

        $proc = Start-Process -FilePath $exe `
                              -ArgumentList $args `
                              -RedirectStandardOutput $logFile `
                              -NoNewWindow `
                              -PassThru
        $jobs += [PSCustomObject]@{ Proc = $proc; CX = $cx; CY = $cy; Log = $logFile }
    }
}

Write-Host ""
Write-Host "All $numNodes nodes started.  Waiting ${Seconds}s + 3s grace..."
Start-Sleep -Seconds ($Seconds + 4)

# Collect any stragglers.
foreach ($j in $jobs) {
    if (-not $j.Proc.HasExited) {
        $j.Proc.WaitForExit(5000) | Out-Null
    }
}

Write-Host ""
Write-Host "=== Per-node results ==="
$totalMigSent = 0; $totalMigRecv = 0
$totalGhostSent = 0; $totalGhostRecv = 0
$totalBytesSent = 0; $totalBytesRecv = 0

foreach ($j in $jobs) {
    $log = Get-Content $j.Log -ErrorAction SilentlyContinue
    if (-not $log) { Write-Warning "  [$($j.CX),$($j.CY)] log empty"; continue }

    Write-Host ""
    Write-Host "--- Node [$($j.CX),$($j.CY)] ---"
    $log | ForEach-Object { Write-Host "  $_" }

    # Parse summary lines for aggregate totals.
    foreach ($line in $log) {
        if ($line -match "migrations sent:\s+(\d+)")      { $totalMigSent   += [long]$Matches[1] }
        if ($line -match "migrations recv:\s+(\d+)")      { $totalMigRecv   += [long]$Matches[1] }
        if ($line -match "ghosts sent \(total\):\s+(\d+)") { $totalGhostSent += [long]$Matches[1] }
        if ($line -match "ghosts recv \(total\):\s+(\d+)") { $totalGhostRecv += [long]$Matches[1] }
        if ($line -match "bytes sent:\s+(\d+)")            { $totalBytesSent += [long]$Matches[1] }
        if ($line -match "bytes recv:\s+(\d+)")            { $totalBytesRecv += [long]$Matches[1] }
    }
}

Write-Host ""
Write-Host "=== Cluster aggregate ==="
Write-Host "  total migrations sent : $totalMigSent"
Write-Host "  total migrations recv : $totalMigRecv"
Write-Host "  total ghosts sent     : $totalGhostSent"
Write-Host "  total ghosts recv     : $totalGhostRecv"
Write-Host "  total bytes sent      : $totalBytesSent"
Write-Host "  total bytes recv      : $totalBytesRecv"

if ($totalMigSent -gt 0 -and $totalMigRecv -gt 0) {
    Write-Host ""
    Write-Host "CROSS-PROCESS HANDOFF: PASS (sent=$totalMigSent recv=$totalMigRecv)"
} else {
    Write-Host ""
    Write-Host "CROSS-PROCESS HANDOFF: entities may not have crossed yet (try longer run or more entities)"
}

if ($totalGhostSent -gt 0 -and $totalGhostRecv -gt 0) {
    Write-Host "CROSS-PROCESS GHOST SYNC: PASS (sent=$totalGhostSent recv=$totalGhostRecv)"
} else {
    Write-Host "CROSS-PROCESS GHOST SYNC: no ghost traffic observed"
}
