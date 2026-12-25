param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_v38_voxspec_mirrorfix_12345_20261225'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Step 2 mirror fix A/B (matssrvoxel 1 vs 0 + envground 1 vs 0) at 14:30 on 12345 (2560x1440, DLAA + GI, D3D12DEBUG=1, GPUPASSES=1):
# Uses crymt_capture 1 (single-frame capture) to stay well within the time limit under D3D12DEBUG=1.
# Capture order matches the command order:
#   1-2: 1P weapon inside PBR_DarkBox (lamp OFF) - vox 1 vs 0
#   3-4: 1P weapon in open sun - vox 1 vs 0
#   5-6: Open PBR_Calibration_Stand (no weapon) - vox 1 vs 0
#   7:   Open PBR_Calibration_Stand with envground=1 (then reset to 0)
#   8-9: Close-up 1.45 m directly in front of PBRCal_Sphere_Chrome (123.6, 128.5, 0.0) - vox 1 vs 0
#   10-11: Close-up 1.45 m directly in front of PBRCal_Sphere_GlossPlastic (121.2, 128.5, 0.0) - vox 1 vs 0
#   12-13: PBR_DarkBox spheres (lamp OFF, no weapon) - vox 1 vs 0
$cmd = 'crymt_waitlevel;ai_SystemUpdate 0;e_particles 0;r_MotionBlur 0;c_shakeMult 0;crymt_gictl panel 0;' +
       '#g_localActor:EnablePhysics(false);' +
       '#local l=System.GetEntityByName("DarkBox_PointLight") if l then l:Hide(1) end;' +
       '#if not g_localActor.inventory:GetCurrentItem() then ItemSystem.GiveItem("SCAR",g_localActor.id,true) end;' +
       'e_time_of_day 14.5;cl_fov 75;crymt_wait 1;' +
       'goto 134.5 130.8 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=134.5,y=130.8,z=0.0},{x=-0.12,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.12,y=0,z=0});' +
       'crymt_gictl matssrvoxel 1;crymt_gictl envground 0;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl matssrvoxel 0;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       'goto 123.0 120.0 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=123.0,y=120.0,z=0.0},{x=-0.12,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.12,y=0,z=0});' +
       'crymt_gictl matssrvoxel 1;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl matssrvoxel 0;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       '#g_localActor.inventory:Destroy();crymt_wait 1;' +
       'cl_fov 90;goto 123.0 122.5 0.6;#g_gameRules.game:MovePlayer(g_localActor.id,{x=123.0,y=122.5,z=0.6},{x=-0.1762,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.1762,y=0,z=0});' +
       'crymt_gictl matssrvoxel 1;crymt_gictl envground 0;crymt_wait 8;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl matssrvoxel 0;crymt_wait 8;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl matssrvoxel 1;crymt_gictl envground 1;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl envground 0;' +
       'cl_fov 65;goto 123.6 127.05 -0.45;#g_gameRules.game:MovePlayer(g_localActor.id,{x=123.6,y=127.05,z=-0.45},{x=-0.16,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.16,y=0,z=0});' +
       'crymt_gictl matssrvoxel 1;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl matssrvoxel 0;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       'cl_fov 65;goto 121.2 127.05 -0.45;#g_gameRules.game:MovePlayer(g_localActor.id,{x=121.2,y=127.05,z=-0.45},{x=-0.16,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.16,y=0,z=0});' +
       'crymt_gictl matssrvoxel 1;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl matssrvoxel 0;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       'cl_fov 45;goto 134.5 129.3 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=134.5,y=129.3,z=0.0},{x=-0.28,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.28,y=0,z=0});' +
       'crymt_gictl matssrvoxel 1;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl matssrvoxel 0;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl matssrvoxel 1;crymt_wait 1;quit'

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test' `
    -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = '1'; CRYMT_MARKERS = '1'; CRYMT_GPUPASSES = '1'; CRYMT_CAPTURE_STREAM = '0'; CRYMT_GI_STARTTIME = '14.5' } `
    -Limit 260

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -like '*_w1_c1.ppm' } | Sort-Object Name)
Write-Host "New *_w1_c1.ppm captures: $($new.Count)"
$names = @(
    '07_wpn_darkbox_vox1.ppm',
    '08_wpn_darkbox_vox0.ppm',
    '09_wpn_sun_vox1.ppm',
    '10_wpn_sun_vox0.ppm',
    '01_stand_vox1.ppm',
    '02_stand_vox0.ppm',
    '11_stand_gnd1.ppm',
    '03_chrome_close_vox1.ppm',
    '04_chrome_close_vox0.ppm',
    '12_gloss_close_vox1.ppm',
    '13_gloss_close_vox0.ppm',
    '05_darkbox_vox1.ppm',
    '06_darkbox_vox0.ppm'
)
for ($i = 0; $i -lt $new.Count; $i++) {
    $dst = if ($i -lt $names.Count) { $names[$i] } else { $new[$i].Name }
    Copy-Item $new[$i].FullName "$Out\$dst" -Force
    Write-Host "  $($new[$i].Name) -> $dst ($($new[$i].Length) B)"
}
