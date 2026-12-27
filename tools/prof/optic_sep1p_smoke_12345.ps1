param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_optic_sep1p_12345_20261227'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Smoke test for separated World / 1P OpticScope path with D3D12DEBUG=1 (hip-fire check only; RMB ADS visual check is done live by the user).
$cmd = 'crymt_waitlevel;ai_SystemUpdate 0;e_particles 0;r_MotionBlur 0;c_shakeMult 0;crymt_gictl panel 0;' +
       '#g_localActor:EnablePhysics(false);' +
       'e_time_of_day 16.0;crymt_gictl opticcopy 1;cl_fov 70;crymt_wait 1;' +
       'goto 123.0 120.0 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=123.0,y=120.0,z=0.0},{x=-0.05,y=0,z=0.45});crymt_wait 1;' +
       '#g_localActor.inventory:Destroy();crymt_wait 1;' +
       '#ItemSystem.GiveItem("M4A1",g_localActor.id,true);#ItemSystem.GiveItem("M4Scope",g_localActor.id,false);crymt_wait 2;' +
       '#local w=g_localActor.inventory:GetCurrentItem() if w and w.weapon then w.weapon:AttachAccessory("M4Scope",true,true) end;crymt_wait 8;' +
       'crymt_capture 1;crymt_wait 2;' +
       'crymt_gictl opticcopy 0;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       '#g_localActor.inventory:Destroy();crymt_wait 1;' +
       '#ItemSystem.GiveItem("M4A1",g_localActor.id,true);#ItemSystem.GiveItem("M4Hybrid",g_localActor.id,false);crymt_wait 2;' +
       '#local w=g_localActor.inventory:GetCurrentItem() if w and w.weapon then w.weapon:AttachAccessory("M4Hybrid",true,true) end;crymt_wait 2;' +
       'crymt_gictl opticcopy 1;crymt_wait 8;crymt_capture 1;crymt_wait 2;' +
       'crymt_gictl opticcopy 0;crymt_wait 2;quit'

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test' `
    -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = '1'; CRYMT_CAPTURE_STREAM = '0'; CRYMT_GI_STARTTIME = '16.0' } `
    -Limit 240

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -like '*_w1_c1.ppm' } | Sort-Object Name)
Write-Host "New *_w1_c1.ppm captures: $($new.Count)"
$names = @('01_m4scope_sep1.ppm', '02_m4scope_sep0.ppm', '03_m4hybrid_sep1.ppm')
for ($i = 0; $i -lt $new.Count; $i++) {
    $dst = if ($i -lt $names.Count) { $names[$i] } else { $new[$i].Name }
    Copy-Item $new[$i].FullName "$Out\$dst" -Force
    Write-Host "  $($new[$i].Name) -> $dst ($($new[$i].Length) B)"
}

$created = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name })
if ($created.Count -gt 0) {
    $listFile = Join-Path $Out 'play_files_removed.txt'
    $created | ForEach-Object { $_.Name } | Out-File -FilePath $listFile -Encoding utf8
    $created | Remove-Item -Force -ErrorAction SilentlyContinue
    Write-Host "Cleaned $($created.Count) temporary capture files from $play"
}
