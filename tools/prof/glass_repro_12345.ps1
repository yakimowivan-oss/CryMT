param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_v40_glass_12345_20261225',
    [string]$Time = '14.5'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Spawn minimal Glass repro stand on clean 12345 (each Lua call needs its own '#' because CRYMT_TESTCMD splits on ';'):
# 1) Outdoor Asian_LTV windshield + refractive Glass panel (harbor_control_center_Glass.cgf, %REFRACTION_MAP) + Barrel_black.cgf in front (bgDepth < glassDepth)
# 2) Indoor Glass panel + bottle inside shadowed PBR_DarkBox (x=134.5, y=130.6, z=0.45, lamp OFF): compare GI=1 (voxel sun=0 + 3D GI dimmed env) vs GI=0
# 3) 1P optic lens (%_RT_NEAREST + %REFRACTION_MAP + %GLOSS_MAP + %ENVIRONMENT_MAP): AK74 + AKReflex zoomed ADS
$spawnCmd = '#System.SpawnEntity({class="BasicEntity",name="crymt_repro_glass_panel",position={x=130.5,y=118.5,z=1.5},orientation={x=0,y=0,z=0},properties={object_Model="Objects/Library/Architecture/Harbour/Control_Center/harbor_control_center_Glass.cgf"}});' +
            '#System.SpawnEntity({class="BasicEntity",name="crymt_repro_fg_barrel",position={x=130.5,y=116.8,z=0.0},properties={object_Model="Objects/Library/Storage/Barrels/Barrel_black.cgf"}});' +
            '#System.SpawnEntity({class="BasicEntity",name="crymt_repro_ltv",position={x=125.0,y=118.5,z=0.1},orientation={x=0,y=0,z=-0.5},properties={object_Model="Objects/Vehicles/LTV/asian_LTV.cgf"}});' +
            '#System.SpawnEntity({class="BasicEntity",name="crymt_repro_bottle",position={x=128.5,y=116.5,z=1.0},properties={object_Model="Objects/Library/Props/Gasstation/water_bottle_a.cgf"}});' +
            '#System.SpawnEntity({class="BasicEntity",name="crymt_repro_darkbox_glass",position={x=134.5,y=131.0,z=0.35},orientation={x=0,y=-1,z=0},properties={object_Model="Objects/Library/Architecture/Harbour/Control_Center/harbor_control_center_Glass.cgf"}});' +
            '#System.SpawnEntity({class="BasicEntity",name="crymt_repro_darkbox_bottle",position={x=133.9,y=130.5,z=0.55},properties={object_Model="Objects/Library/Props/Gasstation/water_bottle_a.cgf"}});'

$cmd = "crymt_waitlevel;ai_SystemUpdate 0;e_particles 0;r_MotionBlur 0;c_shakeMult 0;crymt_gictl panel 0;cl_fov 90;e_time_of_day $Time;$spawnCmd" +
       '#local l=System.GetEntityByName("DarkBox_PointLight") if l then l:Hide(1) end;' +
       '#g_localActor:EnablePhysics(false);#g_localActor.inventory:Destroy();crymt_wait 1;' +
       'goto 127.8 112.5 0.6;#g_gameRules.game:MovePlayer(g_localActor.id,{x=127.8,y=112.5,z=0.6},{x=-0.06,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.06,y=0,z=0});' +
       'crymt_gictl gi 1;crymt_wait 5;crymt_capture 1;crymt_wait 1;' +
       'goto 130.5 114.2 0.35;#g_gameRules.game:MovePlayer(g_localActor.id,{x=130.5,y=114.2,z=0.35},{x=-0.05,y=0,z=0});crymt_wait 1;#g_gameRules.game:MovePlayer(g_localActor.id,{x=130.5,y=114.2,z=0.35},{x=-0.05,y=0,z=0});#g_localActor:SetAngles({x=-0.05,y=0,z=0});' +
       'crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'cl_fov 55;goto 134.5 129.1 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=134.5,y=129.1,z=0.0},{x=-0.18,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.18,y=0,z=0});' +
       'crymt_gictl gi 1;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl gi 0;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl gi 1;crymt_wait 3;' +
       'cl_fov 70;#ItemSystem.GiveItem("AK74",g_localActor.id,true);#ItemSystem.GiveItem("AKReflex",g_localActor.id,false);crymt_wait 1;' +
       '#local w=g_localActor.inventory:GetCurrentItem() if w and w.weapon then w.weapon:AttachAccessory("AKReflex",true,true) w.weapon:StartZoom(g_localActor.id,1) end;' +
       'goto 130.5 115.2 0.35;#g_gameRules.game:MovePlayer(g_localActor.id,{x=130.5,y=115.2,z=0.35},{x=-0.04,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.04,y=0,z=0});' +
       'crymt_wait 4;crymt_capture 1;crymt_wait 1;quit'

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test' `
    -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = '1'; CRYMT_CAPTURE_STREAM = '0'; CRYMT_GI_STARTTIME = $Time } `
    -Limit 240

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -like '*_w1_c1.ppm' } | Sort-Object Name)
Write-Host "New *_w1_c1.ppm captures: $($new.Count)"
$names = @(
    '01_outdoor_ltv_glass.ppm',
    '02_outdoor_refr_barrel.ppm',
    '03_darkbox_glass_gi1.ppm',
    '04_darkbox_glass_gi0.ppm',
    '05_1p_reflex_lens.ppm'
)
for ($i = 0; $i -lt $new.Count; $i++) {
    $dst = if ($i -lt $names.Count) { $names[$i] } else { $new[$i].Name }
    Copy-Item $new[$i].FullName "$Out\$dst" -Force
    Write-Host "  $($new[$i].Name) -> $dst ($($new[$i].Length) B)"
}
