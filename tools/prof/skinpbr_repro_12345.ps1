param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_v54_vanilla_1p',
    [string]$DebugLayer = '0'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Exact console-safe commands (no semicolons inside Lua '#' commands!).
# Spawns stock NK leader wearing a cap with asian_01_sss.dds at (111.0, 129.5, 0.15) facing -Y.
# Uses crymt_wait 2 between captures so synchronous 11 MB PPM writes do not trigger stall records.
function FaceTriple([double]$cx, [double]$cy, [double]$cz, [double]$pitch, [double]$yaw) {
    $scx = $cx.ToString('0.00', [Globalization.CultureInfo]::InvariantCulture)
    $scy = $cy.ToString('0.00', [Globalization.CultureInfo]::InvariantCulture)
    $scz = $cz.ToString('0.00', [Globalization.CultureInfo]::InvariantCulture)
    $sp = $pitch.ToString('0.00', [Globalization.CultureInfo]::InvariantCulture)
    $sy = $yaw.ToString('0.00', [Globalization.CultureInfo]::InvariantCulture)
    return "goto $scx $scy $scz;" +
           "#g_gameRules.game:MovePlayer(g_localActor.id,{x=$scx,y=$scy,z=$scz},{x=$sp,y=0,z=$sy});" +
           "#g_localActor:SetAngles({x=$sp,y=0,z=$sy});" +
           "crymt_gictl skinpbr 0;crymt_gictl skinssss 0;crymt_wait 2;crymt_capture 1;crymt_wait 2;" +
           "crymt_gictl skinpbr 1;crymt_gictl skinssss 0;crymt_wait 2;crymt_capture 1;crymt_wait 2;" +
           "crymt_gictl skinpbr 1;crymt_gictl skinssss 100;crymt_wait 2;crymt_capture 1;crymt_wait 2;"
}

$parts = @(
    'crymt_waitlevel;ai_SystemUpdate 0;e_particles 0;r_MotionBlur 0;c_shakeMult 0;crymt_gictl panel 0;',
    'crymt_gictl skintrans 50;cl_fov 32;#g_localActor:EnablePhysics(false);',
    '#local l=System.GetEntityByName("DarkBox_PointLight") if l then l:Hide(1) end;',
    '#local e=System.SpawnEntity({class=[[BasicEntity]],position={x=111.0,y=129.5,z=0.15},name=[[Test_VanillaNK]]}) if e then e:LoadCharacter(0,[[Objects/Characters/Human/Asian/NK_Soldier/nk_soldier_camp_camper_heavy_leader_01.cdf]]) e:SetAngles({x=0,y=0,z=3.14159}) end;',
    'crymt_wait 3;'
)

$meta = @()
# 1) 1P weapon/hands A/B (before destroying inventory) to verify CompositeOptic1P 1P SSSS
$parts += 'e_time_of_day 14.48;goto 116.00 126.00 0.20;crymt_gictl skinpbr 1;crymt_gictl skinssss 0;crymt_wait 3;crymt_capture 1;crymt_wait 2;'
$meta += '1p_arms_ssss0.ppm'
$parts += 'crymt_gictl skinpbr 1;crymt_gictl skinssss 100;crymt_wait 2;crymt_capture 1;crymt_wait 2;'
$meta += '1p_arms_ssss100.ppm'
$parts += '#g_localActor.inventory:Destroy();crymt_wait 1;'

$shots = @(
    # Vanilla NK 3/4 view (face + ear cavity + cap brim) at 14:29
    @{ tag = '1429_vnk'; tod = '14.48'; cx = 111.42; cy = 128.68; cz = 0.05; pitch = 0.02; yaw = 0.45 },
    # Vanilla NK front backlit under cap visor at 10:30
    @{ tag = '1030_vnk'; tod = '10.50'; cx = 111.00; cy = 128.55; cz = 0.05; pitch = 0.02; yaw = 0.00 }
)

foreach ($s in $shots) {
    $parts += "e_time_of_day $($s.tod);crymt_wait 4;"
    $parts += (FaceTriple $s.cx $s.cy $s.cz $s.pitch $s.yaw)
    $meta += "$($s.tag)_pbr0.ppm"
    $meta += "$($s.tag)_ssss0.ppm"
    $meta += "$($s.tag)_ssss100.ppm"
}
$parts += 'crymt_gictl skinpbr 1;crymt_gictl skinssss 100;crymt_wait 1;quit'
$cmd = $parts -join ''
Write-Host "Command length: $($cmd.Length) chars, expected captures: $($meta.Count)"

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test' `
    -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = $DebugLayer; CRYMT_CAPTURE_STREAM = '0'; CRYMT_GI_STARTTIME = '14.48' } `
    -Limit 240

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -like '*_w1_c1.ppm' } | Sort-Object Name)
Write-Host "New *_w1_c1.ppm captures: $($new.Count)"
for ($i = 0; $i -lt $new.Count; $i++) {
    $dst = if ($i -lt $meta.Count) { $meta[$i] } else { $new[$i].Name }
    Copy-Item $new[$i].FullName "$Out\$dst" -Force
    Write-Host "  $($new[$i].Name) -> $dst ($($new[$i].Length) B)"
}
