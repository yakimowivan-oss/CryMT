param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_v53_skinpbr_faces'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Exact console-safe commands (no semicolons inside Lua '#' commands!).
# On 12345.cry, Skin_Vanilla_NK stands at (113.0, 129.5, 0.15) facing +X.
# Spawned Wang (111.2, 129.5, 0.15) and Kyle (109.4, 129.5, 0.15) rotated by pi to face -Y (towards camera).
function FacePair([double]$cx, [double]$cy, [double]$cz, [double]$pitch, [double]$yaw) {
    $scx = $cx.ToString('0.00', [Globalization.CultureInfo]::InvariantCulture)
    $scy = $cy.ToString('0.00', [Globalization.CultureInfo]::InvariantCulture)
    $scz = $cz.ToString('0.00', [Globalization.CultureInfo]::InvariantCulture)
    $sp = $pitch.ToString('0.00', [Globalization.CultureInfo]::InvariantCulture)
    $sy = $yaw.ToString('0.00', [Globalization.CultureInfo]::InvariantCulture)
    return "goto $scx $scy $scz;" +
           "#g_gameRules.game:MovePlayer(g_localActor.id,{x=$scx,y=$scy,z=$scz},{x=$sp,y=0,z=$sy});" +
           "#g_localActor:SetAngles({x=$sp,y=0,z=$sy});" +
           "crymt_gictl skinpbr 0;crymt_wait 2;crymt_capture 1;crymt_wait 1;" +
           "crymt_gictl skinpbr 1;crymt_wait 2;crymt_capture 1;crymt_wait 1;"
}

$parts = @(
    'crymt_waitlevel;ai_SystemUpdate 0;e_particles 0;r_MotionBlur 0;c_shakeMult 0;crymt_gictl panel 0;',
    'crymt_gictl skintrans 50;cl_fov 32;#g_localActor:EnablePhysics(false);',
    '#local l=System.GetEntityByName("DarkBox_PointLight") if l then l:Hide(1) end;',
    '#g_localActor.inventory:Destroy();crymt_wait 1;',
    '#local e=System.SpawnEntity({class=[[BasicEntity]],position={x=111.2,y=129.5,z=0.15},name=[[Test_Wang]]}) if e then e:LoadCharacter(0,[[Objects/Characters/Human/Asian/MW4_NK/mw4_nk_t1_ar4.cdf]]) e:SetAngles({x=0,y=0,z=3.14159}) end;',
    '#local e=System.SpawnEntity({class=[[BasicEntity]],position={x=109.4,y=129.5,z=0.15},name=[[Test_Kyle]]}) if e then e:LoadCharacter(0,[[Objects/Characters/Human/US/MW4_Kyle/mw4_kyle_fp3p.cdf]]) e:SetAngles({x=0,y=0,z=3.14159}) end;',
    'crymt_wait 3;'
)

$meta = @()
$times = @(
    @{ tag = '1030'; tod = '10.50' },
    @{ tag = '1359'; tod = '13.98' },
    @{ tag = '1644'; tod = '16.73' }
)
# Close-up face shots (~0.85m from face, FOV 32)
$chars = @(
    # Skin_Vanilla_NK at (113.0, 129.5) facing +X -> camera at (113.95, 129.5) looking -X (yaw=+pi/2)
    @{ name = 'vanilla'; cx = 113.95; cy = 129.50; cz = 0.08; pitch = 0.00; yaw = 1.571 },
    # Wang at (111.2, 129.5) facing -Y -> camera at (111.20, 128.55) looking +Y (yaw=0)
    @{ name = 'wang';    cx = 111.20; cy = 128.55; cz = 0.05; pitch = 0.02; yaw = 0.000 },
    # Kyle at (109.4, 129.5) facing -Y -> camera at (109.40, 128.55) looking +Y (yaw=0)
    @{ name = 'kyle';    cx = 109.40; cy = 128.55; cz = 0.05; pitch = 0.02; yaw = 0.000 }
)

foreach ($t in $times) {
    $parts += "e_time_of_day $($t.tod);crymt_wait 2;"
    foreach ($ch in $chars) {
        $parts += (FacePair $ch.cx $ch.cy $ch.cz $ch.pitch $ch.yaw)
        $meta += "$($t.tag)_$($ch.name)_skin0.ppm"
        $meta += "$($t.tag)_$($ch.name)_skin1.ppm"
    }
}
$parts += 'crymt_gictl skinpbr 1;crymt_wait 1;quit'
$cmd = $parts -join ''
Write-Host "Command length: $($cmd.Length) chars, expected captures: $($meta.Count)"

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test' `
    -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = '0'; CRYMT_CAPTURE_STREAM = '0'; CRYMT_GI_STARTTIME = '10.50' } `
    -Limit 240

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -like '*_w1_c1.ppm' } | Sort-Object Name)
Write-Host "New *_w1_c1.ppm captures: $($new.Count)"
for ($i = 0; $i -lt $new.Count; $i++) {
    $dst = if ($i -lt $meta.Count) { $meta[$i] } else { $new[$i].Name }
    Copy-Item $new[$i].FullName "$Out\$dst" -Force
    Write-Host "  $($new[$i].Name) -> $dst ($($new[$i].Length) B)"
}
