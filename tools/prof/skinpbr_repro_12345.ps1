param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_v55_full_audit',
    [string]$DebugLayer = '1'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Exact console-safe commands (no semicolons inside Lua '#' commands!).
# Tests real user models (Cap NK Grunt3, US Marine Grunt2 with red caucasian_01_SSS.dds, MW4 Kyle .pbr)
# AND all 5 D3D12 pipeline branches under CRYMT_D3D12DEBUG=1:
#   1) 1P arms opticCopy=1 (CompositeOptic1P)
#   2) 1P arms matssr=0 (m_skinSsssNullUav fix!)
#   3) 1P arms opticCopy=0 + matssr=1 (late 1P world pass)
#   4) 5 dynamic lights around Test_Kyle (ONE+ONE additive multi-light HumanSkin pass)
#   5) e_fog 0 fallback (SceneDone SSSS fallback)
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
    '#local e=System.SpawnEntity({class=[[BasicEntity]],position={x=111.0,y=129.5,z=0.15},name=[[Test_CapNK]]}) if e then e:LoadCharacter(0,[[objects/characters/human/asian/nk_soldier/nk_soldier_camp_cover_light_01.cdf]]) e:SetAngles({x=0,y=0,z=3.14159}) end;',
    '#local e=System.SpawnEntity({class=[[BasicEntity]],position={x=108.0,y=129.5,z=0.15},name=[[Test_Marine]]}) if e then e:LoadCharacter(0,[[objects/characters/human/us/marine/marine_01.cdf]]) e:SetAngles({x=0,y=0,z=3.14159}) end;',
    '#local e=System.SpawnEntity({class=[[BasicEntity]],position={x=105.0,y=129.5,z=0.15},name=[[Test_Kyle]]}) if e then e:LoadCharacter(0,[[Objects/Characters/Human/US/MW4_Kyle/mw4_kyle_fp3p.cdf]]) e:SetAngles({x=0,y=0,z=3.14159}) end;',
    'crymt_wait 3;'
)

$meta = @()
# 1) 1P opticCopy=1 (CompositeOptic1P)
$parts += 'e_time_of_day 14.48;goto 116.00 126.00 0.20;crymt_gictl opticcopy 1;crymt_gictl matssr 1;crymt_gictl skinpbr 1;crymt_gictl skinssss 100;crymt_wait 3;'
# 2) 1P matssr=0 (exercises m_skinSsssNullUav!)
$parts += 'crymt_gictl matssr 0;crymt_wait 2;'
# 3) 1P opticCopy=0 + matssr=1 (late 1P world pass)
$parts += 'crymt_gictl opticcopy 0;crymt_gictl matssr 1;crymt_wait 2;'
# Restore opticCopy=1
$parts += 'crymt_gictl opticcopy 1;crymt_wait 1;'
# 4) e_fog 0 fallback (SceneDone SSSS fallback)
$parts += 'e_fog 0;crymt_wait 2;e_fog 1;crymt_wait 1;'
# 5) Multi-light ONE+ONE additive pass on Test_Kyle (5 nearby dynamic lights)
$parts += 'goto 105.00 128.55 0.05;#g_gameRules.game:MovePlayer(g_localActor.id,{x=105.0,y=128.55,z=0.05},{x=0.02,y=0,z=0});'
$parts += '#local l=System.GetEntityByName("DarkBox_PointLight") if l then l:Hide(0) l:SetPos({x=105.0,y=128.8,z=1.7}) end;'
$parts += '#for i=1,5 do local l=System.SpawnEntity({class=[[Light]],position={x=104.2+i*0.35,y=128.7,z=1.55+((i%2)*0.25)},name=[[ML_]]..i}) if l then l:EnableLight(1) end end;'
$parts += 'crymt_wait 3;'
$parts += '#for i=1,5 do local l=System.GetEntityByName([[ML_]]..i) if l then System.RemoveEntity(l.id) end end;'
$parts += '#local l=System.GetEntityByName("DarkBox_PointLight") if l then l:Hide(1) end;'
$parts += '#g_localActor.inventory:Destroy();crymt_wait 2;'

# 6) Close-up A/B/C captures on Cap NK (Grunt3), US Marine (Grunt2), and Kyle (.pbr)
$shots = @(
    @{ tag = '1030_capnk';  tod = '10.50'; cx = 111.00; cy = 128.55; cz = 0.05; pitch = 0.02; yaw = 0.00 },
    @{ tag = '1429_capnk';  tod = '14.48'; cx = 111.42; cy = 128.68; cz = 0.05; pitch = 0.02; yaw = 0.45 },
    @{ tag = '1030_marine'; tod = '10.50'; cx = 108.00; cy = 128.55; cz = 0.05; pitch = 0.02; yaw = 0.00 },
    @{ tag = '1229_kyle';   tod = '12.48'; cx = 105.00; cy = 128.55; cz = 0.05; pitch = 0.02; yaw = 0.00 }
)

foreach ($s in $shots) {
    $parts += "e_time_of_day $($s.tod);crymt_wait 4;"
    $parts += (FaceTriple $s.cx $s.cy $s.cz $s.pitch $s.yaw)
    $meta += "$($s.tag)_pbr0.ppm"
    $meta += "$($s.tag)_ssss0.ppm"
    $meta += "$($s.tag)_ssss100.ppm"
}
$parts += 'crymt_gictl skinpbr 1;crymt_gictl skinssss 100;crymt_gictl opticcopy 1;crymt_gictl matssr 1;crymt_wait 1;quit'
$cmd = $parts -join ''
Write-Host "Command length: $($cmd.Length) chars, expected captures: $($meta.Count)"

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test' `
    -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = $DebugLayer; CRYMT_CAPTURE_STREAM = '0'; CRYMT_GI_STARTTIME = '10.50' } `
    -Limit 360

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -like '*_w1_c1.ppm' } | Sort-Object Name)
Write-Host "New *_w1_c1.ppm captures: $($new.Count)"
for ($i = 0; $i -lt $new.Count; $i++) {
    $dst = if ($i -lt $meta.Count) { $meta[$i] } else { $new[$i].Name }
    Copy-Item $new[$i].FullName "$Out\$dst" -Force
    Write-Host "  $($new[$i].Name) -> $dst ($($new[$i].Length) B)"
}
