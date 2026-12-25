param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_v39_gtao_ms_12345_20261225'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Verify Part 1 (v39) at 16:00 with "GTAO ONLY (SSAO OFF)" (leafao 3):
# 1-2: 1P .pbr weapon (AK74 + AKReflex) in open sun (16:00, yaw facing sun-lit side) - microshadow 1 (MICRO+GTAO) vs 0 (OFF)
# 3-4: 1P stock weapon (SCAR) in open sun (16:00) - microshadow 1 vs 0
# 5-6: PBR_DarkBox swatches (Gray18_PBR & AO50_PBR, lamp OFF) - microshadow 1 vs 0
# 7-8: Close-up helmeted soldier face (Skin_MW4_T1_AR at 114.8,129.5,0.2) - microshadow 1 vs 0
$cmd = 'crymt_waitlevel;ai_SystemUpdate 0;e_particles 0;r_MotionBlur 0;c_shakeMult 0;crymt_gictl panel 0;' +
       '#g_localActor:EnablePhysics(false);' +
       '#local l=System.GetEntityByName("DarkBox_PointLight") if l then l:Hide(1) end;' +
       'e_time_of_day 16.0;crymt_gictl leafao 3;crymt_gictl skinpbr 1;cl_fov 75;crymt_wait 1;' +
       '#g_localActor.inventory:Destroy();crymt_wait 1;' +
       '#ItemSystem.GiveItem("AK74",g_localActor.id,true);#ItemSystem.GiveItem("AKReflex",g_localActor.id,false);crymt_wait 1;' +
       '#local w=g_localActor.inventory:GetCurrentItem(); if w and w.weapon then w.weapon:AttachAccessory("AKReflex",true,true) end;crymt_wait 2;' +
       'goto 123.0 120.0 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=123.0,y=120.0,z=0.0},{x=-0.08,y=0,z=0.45});crymt_wait 1;#g_localActor:SetAngles({x=-0.08,y=0,z=0.45});' +
       'crymt_gictl microshadow 1;crymt_wait 5;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl microshadow 0;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       '#g_localActor.inventory:Destroy();crymt_wait 1;' +
       '#ItemSystem.GiveItem("SCAR",g_localActor.id,true);crymt_wait 2;' +
       'crymt_gictl microshadow 1;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl microshadow 0;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       '#g_localActor.inventory:Destroy();crymt_wait 1;' +
       'cl_fov 45;goto 134.5 129.3 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=134.5,y=129.3,z=0.0},{x=-0.28,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.28,y=0,z=0});' +
       'crymt_gictl microshadow 1;crymt_wait 5;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl microshadow 0;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'cl_fov 42;goto 114.45 128.45 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=114.45,y=128.45,z=0.0},{x=-0.10,y=0,z=-0.32});crymt_wait 1;#g_localActor:SetAngles({x=-0.10,y=0,z=-0.32});' +
       'crymt_gictl microshadow 1;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl microshadow 0;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl microshadow 1;crymt_wait 1;quit'

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test' `
    -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = '1'; CRYMT_CAPTURE_STREAM = '0'; CRYMT_GI_STARTTIME = '16.0' } `
    -Limit 240

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -like '*_w1_c1.ppm' } | Sort-Object Name)
Write-Host "New *_w1_c1.ppm captures: $($new.Count)"
$names = @(
    '01_wpn_ak74_ms1.ppm',
    '02_wpn_ak74_ms0.ppm',
    '03_wpn_scar_ms1.ppm',
    '04_wpn_scar_ms0.ppm',
    '05_darkbox_ms1.ppm',
    '06_darkbox_ms0.ppm',
    '07_face_ms1.ppm',
    '08_face_ms0.ppm'
)
for ($i = 0; $i -lt $new.Count; $i++) {
    $dst = if ($i -lt $names.Count) { $names[$i] } else { $new[$i].Name }
    Copy-Item $new[$i].FullName "$Out\$dst" -Force
    Write-Host "  $($new[$i].Name) -> $dst ($($new[$i].Length) B)"
}
