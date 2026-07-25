# PSO/memory warm-up sweep: flies the editor/simulate camera through every configured city
# teleport destination (DefaultGame.ini [WairldNetTeleports]), dwelling at each so World Partition
# streams the cells and materials/PSOs compile. Progress -> D:\Unreal_claude\_bridge\sweep_log.txt
#
# 2026-07-23 fix: was driving the camera via mcp.ps1 (native MCP :8000 over HTTP) - that channel
# hangs/times out unpredictably (confirmed: all 19 calls timed out in a perf_gate.ps1 run, camera
# never moved, sweep silently measured nothing). Switched to the console_bridge.py file-queue
# (in-process python exec on the live editor), proven reliable all night for the same job.
$ErrorActionPreference = "Continue"
$log   = "D:\Unreal_claude\_bridge\sweep_log.txt"
$queue = "D:\Unreal_claude\_bridge\queue.txt"

$dests = @(
    @{n="Loca Street";      x=320382.5;  y=-180666.1; z=-0.0},
    @{n="Port Heaven";      x=145777.0;  y=-171203.1; z=0.8},
    @{n="Mount Panorama";   x=142565.3;  y=-17315.2;  z=7924.7},
    @{n="Factory";          x=187880.5;  y=-205867.2; z=1176.5},
    @{n="ERMES street";     x=-36936.6;  y=-43934.8;  z=23.4},
    @{n="Starfish casino";  x=-60996.8;  y=2935.5;    z=25.1},
    @{n="Avenue motors";    x=-3362.7;   y=-32176.9;  z=88.8},
    @{n="Painter";          x=-58340.5;  y=-61323.7;  z=64.6},
    @{n="Gold apart";       x=-94906.6;  y=19375.2;   z=23.4},
    @{n="Gold resort";      x=37824.7;   y=-31531.2;  z=25.1},
    @{n="White avenue";     x=-95637.2;  y=-163712.8; z=25.1},
    @{n="Shopping mall";    x=-113701.3; y=-207507.4; z=48.5},
    @{n="Cream Villa";      x=61278.2;   y=16130.7;   z=68.0},
    @{n="Bank";             x=-63271.3;  y=-169788.8; z=48.5},
    @{n="School";           x=-31259.6;  y=25552.7;   z=25.1},
    @{n="Room w companion"; x=-45587.4;  y=10131.9;   z=25.1},
    @{n="Bowling";          x=-2497.0;   y=-9997.0;   z=25.1},
    @{n="Night Club";       x=-35465.6;  y=-69591.4;  z=61.4},
    @{n="SkylineRestaurant";x=-68470.5;  y=48010.0;   z=25.1}
)

Add-Content $log "[$(Get-Date -Format HH:mm:ss)] SWEEP START: $($dests.Count) destinations, dwell 12s"
$i = 0
foreach ($d in $dests) {
    $i++
    # camera 250cm above the point, pitched down 15 deg, yaw cycling for variety (position is what
    # drives WP streaming - rotation is cosmetic only).
    $z = [double]$d.z + 250.0
    $yaw = 45 * ($i % 8)
    $py = "py:ues=unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem); ues.set_level_viewport_camera_info(unreal.Vector($($d.x),$($d.y),$z), unreal.Rotator(pitch=-15.0, yaw=$yaw, roll=0.0))"
    Set-Content -Path $queue -Value $py -Encoding utf8
    Start-Sleep -Seconds 12
    Add-Content $log "[$(Get-Date -Format HH:mm:ss)] [$i/$($dests.Count)] $($d.n) -> queued"
}
Add-Content $log "[$(Get-Date -Format HH:mm:ss)] SWEEP DONE"
