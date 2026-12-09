param([switch]$SkipWarmup)
Set-Location D:\Games\Crysis-RE
. .\tools\prof\run_game.ps1

$dll = 'D:\Games\Crysis-RE\build\CryMT.dll'
$pak = 'D:\Games\Crysis-RE\logs\pak\Game\zzCryMT.pak'
$outRoot = 'D:\Games\Crysis-RE\logs\verify_waterfluid_v84_20261209'
$play = 'D:\Games\Crysis\CryMT\logs\play'
New-Item -ItemType Directory -Force $outRoot, "$outRoot\shots" | Out-Null

function Rad([double]$deg) { return [math]::Round($deg * [math]::PI / 180.0, 4) }
function MoveCmd([double]$x, [double]$y, [double]$z, [double]$pitchDeg, [double]$yawDeg) {
    $pt = Rad $pitchDeg
    $yw = Rad $yawDeg
    $f = [math]::Round($z - 1.2, 3)
    $a = "{x=$pt,y=0,z=$yw}"
    return "goto $x $y $f;crymt_wait 1;#g_gameRules.game:MovePlayer(g_localActor.id,{x=$x,y=$y,z=$f},$a);crymt_wait 1;#g_localActor:SetAngles($a)"
}

if (-not $SkipWarmup) {
    Write-Host "=== Warmup shader cache (island, 15s) ==="
    $wCmd = "crymt_waitlevel;r_MotionBlur 0;c_shakeMult 0;crymt_wait 2;" +
            (MoveCmd 1479 2718 101 -10 40) + ";crymt_wait 10;quit"
    $rw = Invoke-GameRun -Mode 'dlaa' -Gi '1' -Map 'island' -Commands $wCmd -Out "$outRoot\warmup" `
        -Dll $dll -Pak $pak -Width 2560 -Height 1440 -Limit 180 -GameArgs '+sys_spec 4'
    Write-Host "Warmup: $($rw | ConvertTo-Json -Compress)"
    if ($rw.ExitCode -ne 0) { throw "Warmup failed: $($rw.Problem)" }
}

# 1. Island night run (default waterFluid=1, 1st-person check + night shore)
Write-Host "=== Island night verification run (CRYMT_D3D12DEBUG=1) ==="
$beforeIN = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
$inOrder = @('fp_wf1', 'fp_dbg3', 'i1479_night_wf1')
$inCmd = "crymt_waitlevel;r_MotionBlur 0;c_shakeMult 0;crymt_wait 2;" +
         (MoveCmd 1488 2714 99.6 -12 40) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
         "crymt_gictl waterfluid 3;crymt_wait 2.5;crymt_capture 1;crymt_wait 1.5;" +
         "crymt_gictl waterfluid 1;#g_localActor:EnablePhysics(false);crymt_wait 1;" +
         (MoveCmd 1479 2718 101 -10 40) + ";crymt_wait 4;crymt_capture 1;crymt_wait 4;quit"

$rin = Invoke-GameRun -Mode 'dlaa' -Gi '1' -Map 'island' -Commands $inCmd -Out "$outRoot\island_night" `
    -Dll $dll -Pak $pak -Width 2560 -Height 1440 -Limit 240 -GameArgs '+sys_spec 4' `
    -Env @{CRYMT_D3D12DEBUG = '1'; CRYMT_MARKERS = '1'; CRYMT_GPUPASSES = '1'}
Write-Host "Island night: $($rin | ConvertTo-Json -Compress)"

$newIN = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $beforeIN -notcontains $_.Name })
$stampsIN = @($newIN | Where-Object { $_.Name -match '_w1_c1\.ppm$' } | ForEach-Object { $_.Name.Substring(0, 16) } | Sort-Object -Unique)
for ($k = 0; $k -lt [math]::Min($inOrder.Count, $stampsIN.Count); $k++) {
    $src = $newIN | Where-Object { $_.Name.StartsWith($stampsIN[$k]) -and $_.Name.EndsWith('_w1_c1.ppm') } | Select-Object -First 1
    if ($src) { Copy-Item $src.FullName "$outRoot\shots\$($inOrder[$k]).ppm" -Force }
}

# 2. Island day run (9:30 AM, top-down 64m check + sunlit shore & SSS)
Write-Host "=== Island day verification run (CRYMT_D3D12DEBUG=1, 9:30) ==="
$beforeID = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
$idOrder = @('top_wf1', 'top_t2', 'top_t4', 'top_wf2', 'i1479_wf1', 'i1479_wf0', 'i827_wf1', 'swash_t0', 'swash_t2', 'swash_t4', 'beach820_t0', 'beach820_t2', 'beach820_t4', 'shallow1197_wf1', 'cove1678_wf1', 'cove1678_turn1', 'cove1678_turn2', 'spit1573_wf1', 'i1589_t0', 'i1589_t2', 'i1589_t4', 'i1589_s04', 'i1589_s08', 'i1589_s12', 'i1524_t0', 'i1524_t2', 'pier_a', 'pier_b', 'pier_dbg3')
$idCmd = "crymt_waitlevel;r_MotionBlur 0;c_shakeMult 0;ai_IgnorePlayer 1;crymt_wait 2;#g_localActor:EnablePhysics(false);crymt_wait 1;" +
         (MoveCmd 1729 3130 125 -47 45) + ";crymt_wait 5;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
         "crymt_gictl waterfluid 2;crymt_wait 2.5;crymt_capture 1;crymt_wait 1.5;" +
         "crymt_gictl waterfluid 1;" + (MoveCmd 1479 2718 101 -10 40) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
         "crymt_gictl waterfluid 0;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
         "crymt_gictl waterfluid 1;" + (MoveCmd 827 2692 100.5 -10 50) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
         (MoveCmd 1469 2718 100 -25 40) + ";crymt_wait 5;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
         (MoveCmd 820 3008 101 -7 87) + ";crymt_wait 5;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
         (MoveCmd 1197 3137 101 -10 -54) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
         (MoveCmd 1678 2927 101 -12 17) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1;" +
         (MoveCmd 1678 2927 101 -12 -163) + ";crymt_wait 3;" +
         (MoveCmd 1678 2927 101 -12 17) + ";crymt_wait 0.4;crymt_capture 1;crymt_wait 1.5;crymt_capture 1;crymt_wait 1.5;" +
         (MoveCmd 1573 2117 102 -5 76) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
         (MoveCmd 1589 2113 101 -5 -76) + ";crymt_wait 4;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 2;crymt_capture 1;" +
         (MoveCmd 1589.4 2113 101 -5 -76) + ";crymt_wait 0.25;crymt_capture 1;" +
         (MoveCmd 1589.8 2113 101 -5 -76) + ";crymt_wait 0.25;crymt_capture 1;" +
         (MoveCmd 1590.2 2113 101 -5 -76) + ";crymt_wait 0.25;crymt_capture 1;crymt_wait 1.2;" +
         (MoveCmd 1524 2717 101 -2 64) + ";crymt_wait 4;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
         (MoveCmd 1571 3237 102 -23 -150) + ";crymt_wait 4;crymt_capture 1;crymt_wait 0.5;" +
         (MoveCmd 1569 3239 102 -23 -150) + ";crymt_wait 0.8;" +
         (MoveCmd 1571 3237 102 -23 -150) + ";crymt_wait 0.5;crymt_capture 1;crymt_wait 0.5;" +
         "crymt_gictl waterfluid 3;crymt_wait 1.5;crymt_capture 1;crymt_wait 0.5;crymt_gictl waterfluid 1;crymt_wait 4;quit"

$rid = Invoke-GameRun -Mode 'dlaa' -Gi '1' -Map 'island' -Commands $idCmd -Out "$outRoot\island_day" `
    -Dll $dll -Pak $pak -Width 2560 -Height 1440 -Limit 420 -GameArgs '+sys_spec 4' `
    -Env @{CRYMT_D3D12DEBUG = '1'; CRYMT_MARKERS = '1'; CRYMT_GPUPASSES = '1'; CRYMT_GI_STARTTIME = '9.5'}
Write-Host "Island day: $($rid | ConvertTo-Json -Compress)"

$newID = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $beforeID -notcontains $_.Name })
$stampsID = @($newID | Where-Object { $_.Name -match '_w1_c1\.ppm$' } | ForEach-Object { $_.Name.Substring(0, 16) } | Sort-Object -Unique)
for ($k = 0; $k -lt [math]::Min($idOrder.Count, $stampsID.Count); $k++) {
    $src = $newID | Where-Object { $_.Name.StartsWith($stampsID[$k]) -and $_.Name.EndsWith('_w1_c1.ppm') } | Select-Object -First 1
    if ($src) { Copy-Item $src.FullName "$outRoot\shots\$($idOrder[$k]).ppm" -Force }
}

# 3. Village run (default waterFluid=1, D3D12 debug + GPU markers + stats window + lake & mountain river)
Write-Host "=== Village verification run (CRYMT_D3D12DEBUG=1) ==="
$beforeVil = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
$vOrder = @('v1053_p6_wf1', 'v1053_p6_wf0', 'v1053_p6_dbg3', 'v1053_p55_wf1', 'splash_t0', 'splash_t1', 'v1059_yaw58_wf1', 'v1059_yaw58_wf0', 'v1050_edge', 'v1057_t0', 'v1057_t2', 'v1057_t4', 'v_sand_t0', 'v_sand_t2', 'v_sand_t4', 'v1061_wf1', 'v_lake_wf', 'v_river_t0', 'v_river_t2', 'v_pond_walk_t0', 'v_pond_walk_t1', 'v_pond_vanilla', 'v_creek_t0', 'v_creek_t1')
$vCmd = "crymt_waitlevel;r_MotionBlur 0;c_shakeMult 0;ai_IgnorePlayer 1;crymt_wait 2;#g_localActor:EnablePhysics(false);crymt_wait 1;" +
        (MoveCmd 1053 800 101 -6 45) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
        "crymt_gictl waterfluid 0;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
        "crymt_gictl waterfluid 3;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
        "crymt_gictl waterfluid 1;" + (MoveCmd 1053 800 101 -55 45) + ";crymt_wait 3;crymt_capture 1;crymt_wait 0.5;" +
        "+attack;crymt_wait 0.35;-attack;crymt_wait 0.35;crymt_capture 1;crymt_wait 1.5;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 1059 823 101 -8 58) + ";crymt_wait 4;crymt_statsreset;crymt_wait 6;crymt_capture 1;crymt_wait 1.5;" +
        "crymt_gictl waterfluid 0;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
        "crymt_gictl waterfluid 1;" + (MoveCmd 1050 821 101 -15 -26) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 1057 799 101 -12 17) + ";crymt_wait 4;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 1055 805 104 -46 -28) + ";crymt_wait 4;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 1061 860 101 -12 43) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 1392 1735 124 -8 -73) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 1500 1660 135 -10 -137) + ";crymt_wait 4;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 1399 1751 122 -16 -119) + ";crymt_wait 4;crymt_capture 1;crymt_wait 0.2;" +
        "#g_gameRules.game:MovePlayer(g_localActor.id,{x=1403.5,y=1748.5,z=120.2},{x=-0.2793,y=0,z=-2.0769});crymt_wait 0.25;" +
        "#g_gameRules.game:MovePlayer(g_localActor.id,{x=1404.5,y=1748.0,z=120.2},{x=-0.2793,y=0,z=-2.0769});crymt_wait 0.35;crymt_capture 1;crymt_wait 0.5;" +
        "crymt_gictl riverstyle 0;" + (MoveCmd 1399 1751 122 -16 -119) + ";crymt_wait 2;crymt_capture 1;crymt_wait 0.5;crymt_gictl riverstyle 1;" +
        (MoveCmd 1515 1645 134 -9 -127) + ";crymt_wait 4;crymt_capture 1;crymt_wait 0.2;" +
        "#g_gameRules.game:MovePlayer(g_localActor.id,{x=1518.5,y=1642.5,z=132.5},{x=-0.1571,y=0,z=-2.2166});crymt_wait 0.25;" +
        "#g_gameRules.game:MovePlayer(g_localActor.id,{x=1519.3,y=1641.9,z=132.5},{x=-0.1571,y=0,z=-2.2166});crymt_wait 0.35;crymt_capture 1;crymt_wait 3;quit"

$rv = Invoke-GameRun -Mode 'dlaa' -Gi '1' -Map 'village' -Commands $vCmd -Out "$outRoot\village" `
    -Dll $dll -Pak $pak -Width 2560 -Height 1440 -Limit 420 -GameArgs '+sys_spec 4' `
    -Env @{CRYMT_D3D12DEBUG = '1'; CRYMT_MARKERS = '1'; CRYMT_GPUPASSES = '1'}
Write-Host "Village: $($rv | ConvertTo-Json -Compress)"

$newV = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $beforeVil -notcontains $_.Name })
$stampsV = @($newV | Where-Object { $_.Name -match '_w1_c1\.ppm$' } | ForEach-Object { $_.Name.Substring(0, 16) } | Sort-Object -Unique)
for ($k = 0; $k -lt [math]::Min($vOrder.Count, $stampsV.Count); $k++) {
    $src = $newV | Where-Object { $_.Name.StartsWith($stampsV[$k]) -and $_.Name.EndsWith('_w1_c1.ppm') } | Select-Object -First 1
    if ($src) { Copy-Item $src.FullName "$outRoot\shots\$($vOrder[$k]).ppm" -Force }
}

# 4. Rescue run (river across-seam point + bridge/boat/pier + wading wake test on elevated 256x256 RiverFluid layer)
Write-Host "=== Rescue river verification run (CRYMT_D3D12DEBUG=1) ==="
$beforeRes = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
$rOrder = @('r_seg1_t0', 'r_seg1_t2', 'r_seg2', 'r_foam_rock', 'r_turn_t0', 'r_turn_t1', 'r_turn_t2', 'r_overlap', 'r_line_t0', 'r_line_t2', 'r_bridge_t0', 'r_bridge_t2', 'r_bridge_wf0', 'r_wade_t0', 'r_wade_t1')
$rCmd = "crymt_waitlevel;r_MotionBlur 0;c_shakeMult 0;ai_IgnorePlayer 1;crymt_wait 2;#g_localActor:EnablePhysics(false);crymt_wait 1;" +
        (MoveCmd 1787 1674 201 -26 -162) + ";crymt_wait 4;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 1779 1640 195 -21 -94) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 1887 1599 188 -13 57) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 2083 1625 185 -24 -43) + ";crymt_wait 4;crymt_capture 1;crymt_wait 0.4;" +
        (MoveCmd 2083 1625 185 -24 137) + ";crymt_wait 2.5;" +
        (MoveCmd 2083 1625 185 -24 -43) + ";crymt_wait 0.5;crymt_capture 1;crymt_wait 1.5;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 1505 2282 325 -58 1) + ";crymt_wait 4;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 2231 1594 187 -31 156) + ";crymt_wait 4;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
        (MoveCmd 1696 1918 196 -15 -169) + ";crymt_wait 4;crymt_statsreset;crymt_wait 4;crymt_capture 1;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
        "crymt_gictl waterfluid 0;crymt_wait 2;crymt_capture 1;crymt_wait 1.5;" +
        "crymt_gictl waterfluid 1;" + (MoveCmd 1695 1906 191.6 -35 -169) + ";crymt_wait 2;crymt_capture 1;crymt_wait 1;" +
        (MoveCmd 1693 1904 191.6 -35 -169) + ";crymt_wait 1.5;crymt_capture 1;crymt_wait 3;quit"

$rr = Invoke-GameRun -Mode 'dlaa' -Gi '1' -Map 'rescue' -Commands $rCmd -Out "$outRoot\rescue" `
    -Dll $dll -Pak $pak -Width 2560 -Height 1440 -Limit 420 -GameArgs '+sys_spec 4' `
    -Env @{CRYMT_D3D12DEBUG = '1'; CRYMT_MARKERS = '1'; CRYMT_GPUPASSES = '1'}
Write-Host "Rescue: $($rr | ConvertTo-Json -Compress)"

$newR = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $beforeRes -notcontains $_.Name })
$stampsR = @($newR | Where-Object { $_.Name -match '_w1_c1\.ppm$' } | ForEach-Object { $_.Name.Substring(0, 16) } | Sort-Object -Unique)
for ($k = 0; $k -lt [math]::Min($rOrder.Count, $stampsR.Count); $k++) {
    $src = $newR | Where-Object { $_.Name.StartsWith($stampsR[$k]) -and $_.Name.EndsWith('_w1_c1.ppm') } | Select-Object -First 1
    if ($src) { Copy-Item $src.FullName "$outRoot\shots\$($rOrder[$k]).ppm" -Force }
}

& "$PSScriptRoot\logs_trim.ps1" -Keep 2
