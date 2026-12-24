param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_v35_glass_12345_20261225',
    [string]$Time = '14.5'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Spawn minimal Glass repro stand on clean 12345 (each Lua call needs its own '#' because CRYMT_TESTCMD splits on ';'):
# 1) Asian_ltv vehicle with Glass windshield/windows
# 2) Refractive Glass panel (harbor_control_center_Glass.cgf, %REFRACTION_MAP) + Barrel_black.cgf in front (bgDepth < glassDepth)
$spawnCmd = '#System.SpawnEntity({class="BasicEntity",name="crymt_repro_glass_panel",position={x=130.5,y=118.5,z=1.5},orientation={x=0,y=0,z=0},properties={object_Model="Objects/Library/Architecture/Harbour/Control_Center/harbor_control_center_Glass.cgf"}});' +
            '#System.SpawnEntity({class="BasicEntity",name="crymt_repro_fg_barrel",position={x=130.5,y=116.8,z=0.0},properties={object_Model="Objects/Library/Storage/Barrels/Barrel_black.cgf"}});' +
            '#System.SpawnEntity({class="BasicEntity",name="crymt_repro_ltv",position={x=125.0,y=118.5,z=0.1},orientation={x=0,y=0,z=-0.5},properties={object_Model="Objects/Vehicles/LTV/asian_LTV.cgf"}});' +
            '#System.SpawnEntity({class="BasicEntity",name="crymt_repro_bottle",position={x=128.5,y=116.5,z=1.0},properties={object_Model="Objects/Library/Props/Gasstation/water_bottle_a.cgf"}});'

$cmd = "crymt_waitlevel;e_particles 0;r_MotionBlur 0;c_shakeMult 0;cl_fov 90;e_time_of_day $Time;$spawnCmd" +
       'crymt_wait 1;#g_localActor:EnablePhysics(false);' +
       'goto 127.8 112.5 0.6;#g_gameRules.game:MovePlayer(g_localActor.id,{x=127.8,y=112.5,z=0.6},{x=-0.06,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.06,y=0,z=0});' +
       'crymt_wait 4;crymt_capture 1;crymt_wait 2;' +
       'goto 130.5 114.2 0.35;#g_gameRules.game:MovePlayer(g_localActor.id,{x=130.5,y=114.2,z=0.35},{x=-0.05,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.05,y=0,z=0});' +
       'crymt_wait 3;crymt_capture 1;crymt_wait 2;quit'

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test +r_ShadersAsyncCompiling 0' `
    -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = '1'; CRYMT_CAPTURE_STREAM = '0'; CRYMT_MVSEQ = '1'; CRYMT_GI_STARTTIME = $Time } `
    -Limit 420

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name } | Sort-Object Name)
Write-Host "New capture files: $($new.Count)"
foreach ($f in $new) {
    Copy-Item $f.FullName "$Out\$($f.Name)" -Force
    Write-Host "  $($f.Name) ($($f.Length) B)"
}
