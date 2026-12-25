param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_1p_gtao_cavity_12345_20261226'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Single-session A/B comparison of 1P weapon GTAO cavity (r_SSAO 0 via leafao 3, 16:00 sun, static camera):
#   HK417: 01 new_a (32 mm, 95%), 02 new_b (temporal stability), 03 old (50 mm, 85%), 04 off (0%)
#   AK74 + AKReflex: 05 new (32 mm, 95%), 06 old (50 mm, 85%), 07 off (0%)
$cmd = 'crymt_waitlevel;ai_SystemUpdate 0;e_particles 0;r_MotionBlur 0;c_shakeMult 0;crymt_gictl panel 0;' +
       '#g_localActor:EnablePhysics(false);' +
       'e_time_of_day 16.0;crymt_gictl leafao 3;crymt_gictl skinpbr 1;cl_fov 70;crymt_wait 1;' +
       '#g_localActor.inventory:Destroy();crymt_wait 1;' +
       '#ItemSystem.GiveItem("HK417",g_localActor.id,true);crymt_wait 2;' +
       'goto 123.0 120.0 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=123.0,y=120.0,z=0.0},{x=-0.08,y=0,z=0.45});crymt_wait 1;#g_localActor:SetAngles({x=-0.08,y=0,z=0.45});' +
       'crymt_gictl gtao1pradius 32;crymt_gictl gtao1pstr 95;crymt_wait 6;crymt_capture 1;crymt_wait 3;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl gtao1pradius 50;crymt_gictl gtao1pstr 85;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl gtao1pstr 0;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       '#g_localActor.inventory:Destroy();crymt_wait 1;' +
       '#ItemSystem.GiveItem("AK74",g_localActor.id,true);#ItemSystem.GiveItem("AKReflex",g_localActor.id,false);crymt_wait 1;' +
       '#local w=g_localActor.inventory:GetCurrentItem() if w and w.weapon then w.weapon:AttachAccessory("AKReflex",true,true) end;crymt_wait 2;' +
       'crymt_gictl gtao1pradius 32;crymt_gictl gtao1pstr 95;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl gtao1pradius 50;crymt_gictl gtao1pstr 85;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl gtao1pstr 0;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl gtao1pradius -1;crymt_gictl gtao1pstr -1;crymt_wait 1;quit'

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test' `
    -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = '1'; CRYMT_CAPTURE_STREAM = '0'; CRYMT_GI_STARTTIME = '16.0' } `
    -Limit 240

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -like '*_w1_c1.ppm' } | Sort-Object Name)
Write-Host "New *_w1_c1.ppm captures: $($new.Count)"
$names = @(
    '01_hk417_new_a.ppm',
    '02_hk417_new_b.ppm',
    '03_hk417_old.ppm',
    '04_hk417_off.ppm',
    '05_ak74_new.ppm',
    '06_ak74_old.ppm',
    '07_ak74_off.ppm'
)
for ($i = 0; $i -lt $new.Count; $i++) {
    $dst = if ($i -lt $names.Count) { $names[$i] } else { $new[$i].Name }
    Copy-Item $new[$i].FullName "$Out\$dst" -Force
    Write-Host "  $($new[$i].Name) -> $dst ($($new[$i].Length) B)"
}

# Remove only files created by this run inside logs\play (do not touch anything else)
$created = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name })
if ($created.Count -gt 0) {
    $listFile = Join-Path $Out 'play_files_removed.txt'
    $created | ForEach-Object { $_.Name } | Out-File -FilePath $listFile -Encoding utf8
    $created | Remove-Item -Force -ErrorAction SilentlyContinue
    Write-Host "Cleaned $($created.Count) temporary capture files from $play"
}
