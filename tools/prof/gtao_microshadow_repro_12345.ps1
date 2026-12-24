param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_v36_gtao_ms_12345_20261225'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Re-capture close-up of helmeted soldier face (Skin_MW4_T1_AR at 114.8,129.5,0.2) at 14:30:
# (ms=1,skin=1), (ms=1,skin=0), (ms=0,skin=1), plus Weapons & DarkBox quick sanity check.
# Remember: player camera Z = feet Z + ~1.6 m, so feet Z = 0.0 puts camera at eye level (~1.6 m).
$cmd = 'crymt_waitlevel;ai_SystemUpdate 0;e_particles 0;r_MotionBlur 0;c_shakeMult 0;crymt_gictl panel 0;' +
       '#g_localActor:EnablePhysics(false);#g_localActor.inventory:Destroy();crymt_wait 1;' +
       'e_time_of_day 14.5;cl_fov 42;crymt_gictl microshadow 1;crymt_gictl skinpbr 1;' +
       'goto 114.45 128.45 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=114.45,y=128.45,z=0.0},{x=-0.10,y=0,z=-0.32});crymt_wait 1;#g_localActor:SetAngles({x=-0.10,y=0,z=-0.32});' +
       'crymt_wait 3;crymt_capture 2;crymt_wait 1;' +
       'crymt_gictl skinpbr 0;crymt_wait 1;crymt_capture 2;crymt_wait 1;' +
       'crymt_gictl skinpbr 1;crymt_gictl microshadow 0;crymt_wait 1;crymt_capture 2;crymt_wait 1;' +
       'crymt_gictl skinpbr 0;crymt_gictl microshadow 0;crymt_wait 1;crymt_capture 2;crymt_wait 1;quit'

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test' `
    -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = '1'; CRYMT_CAPTURE_STREAM = '0'; CRYMT_GI_STARTTIME = '14.5' } `
    -Limit 240

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -like '*_w1_c1.ppm' } | Sort-Object Name)
Write-Host "New *_w1_c1.ppm captures: $($new.Count)"
$names = @('05_face_ms1_skin1.ppm','06_face_ms1_skin0.ppm','07_face_ms0_skin1.ppm','08_face_ms0_skin0.ppm')
for ($i = 0; $i -lt $new.Count; $i++) {
    $dst = if ($i -lt $names.Count) { $names[$i] } else { $new[$i].Name }
    Copy-Item $new[$i].FullName "$Out\$dst" -Force
    Write-Host "  $($new[$i].Name) -> $dst ($($new[$i].Length) B)"
}
