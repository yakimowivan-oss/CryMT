param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_v41_glass_12345_20261225',
    [string]$Time = '14.5'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

New-Item -ItemType Directory -Force $Out | Out-Null
$tempPak = Join-Path $Out 'repro_frosted_glass_mtls.pak'

# Build a clean stored-ZIP (no data descriptors, no asset files touched on disk) with 4 test .mtl files under virtual path
# Objects/Test/PBR_Calibration/ (not present in Mods\MW4Test, so SetMaterial reads them from Game\zzzCryMTtest.pak):
# 1) crymt_frosted_panel.mtl (FrostedAmount=0.85, FrostedDepthRange=0.06, Opacity=1)
# 2) crymt_sharp_panel.mtl   (FrostedAmount=0.0,  FrostedDepthRange=0.06, Opacity=1)
# 3) crymt_frosted_hk417.mtl (m15 & m18 converted from Illum Opacity=0.42 -> Glass %REFRACTION_MAP FrostedAmount=0.85, Range=0.06)
# 4) crymt_sharp_hk417.mtl   (same as #3, FrostedAmount=0.0)
$pyPak = Join-Path $Out 'make_temp_pak.py'
[IO.File]::WriteAllText($pyPak, @'
import re, sys, zipfile

frosted_panel = """<Material MtlFlags="2048" Shader="Glass" GenMask="268435728" SurfaceType="mat_glass_thin" Diffuse="0.75,0.75,0.75" Specular="0.2,0.2,0.2" Emissive="0,0,0" Shininess="10" Opacity="1">
 <Textures>
  <Texture Map="Diffuse" File="objects/library/architecture/harbour/control_center/harbor_control_center_glass.tif">
   <TexMod />
  </Texture>
  <Texture Map="Environment" File="textures/cubemaps/camera_river_cubemap.dds">
   <TexMod />
  </Texture>
 </Textures>
 <PublicParams TintAmount="0.75" InsideTintAmount="0.178" ReflectionAmount="0.079" InsideReflectionAmount="0.079" RefrBumpScale="0.1" DebugUVScale="64" FresnelBias="0.059" BackLightScale="0.35" FilterColor="0.65,0.65,0.65" FrostedAmount="0.85" FrostedDepthRange="0.25"/>
 <MaterialLayers />
</Material>
"""

sharp_panel = frosted_panel.replace('FrostedAmount="0.85"', 'FrostedAmount="0.0"')

hk417_src = open(r"D:\Games\Crysis\Mods\MW4Test\Game\Objects\Weapons\US\HK417\hk417.mtl", "r", encoding="utf-8", errors="replace").read()

def patch_mag_submtl(xml_text, name, frosted_amt):
    pat = re.compile(rf'(<Material Name="{name}"\s+[^>]*>)(.*?)(</Material>)', re.S)
    def repl(m):
        body = m.group(2)
        tex_m = re.search(r'<Textures>.*?</Textures>', body, re.S)
        tex_xml = tex_m.group(0) if tex_m else '<Textures />'
        return (
            f'<Material Name="{name}" MtlFlags="2176" Shader="Glass" GenMask="268440851" '
            f'SurfaceType="mat_plastic" Diffuse="0.88,0.85,0.80" Specular="0.35,0.35,0.35" '
            f'Emissive="0,0,0" Shininess="40" Opacity="1">\n'
            f'   {tex_xml}\n'
            f'   <PublicParams TintAmount="0.75" RefrBumpScale="0.06" ReflectionAmount="0.35" '
            f'FresnelBias="0.08" FresnelScale="1" BackLightScale="0.5" FilterColor="0.78,0.75,0.70" '
            f'FrostedAmount="{frosted_amt}" FrostedDepthRange="0.06"/>\n'
            f'  </Material>'
        )
    out, n = pat.subn(repl, xml_text, count=1)
    if n != 1:
        raise RuntimeError(f"submaterial {name} not found in hk417.mtl")
    return out

hk417_frosted = patch_mag_submtl(patch_mag_submtl(hk417_src, "m15", "0.85"), "m18", "0.85")
hk417_sharp = patch_mag_submtl(patch_mag_submtl(hk417_src, "m15", "0.0"), "m18", "0.0")

with zipfile.ZipFile(sys.argv[1], "w", compression=zipfile.ZIP_STORED, allowZip64=False) as z:
    for arcname, text in (
        ("Objects/Test/PBR_Calibration/crymt_frosted_panel.mtl", frosted_panel),
        ("Objects/Test/PBR_Calibration/crymt_sharp_panel.mtl", sharp_panel),
        ("Objects/Test/PBR_Calibration/crymt_frosted_hk417.mtl", hk417_frosted),
        ("Objects/Test/PBR_Calibration/crymt_sharp_hk417.mtl", hk417_sharp),
    ):
        zi = zipfile.ZipInfo(arcname, date_time=(2026, 12, 25, 0, 0, 0))
        zi.compress_type = zipfile.ZIP_STORED
        zi.flag_bits = 0
        zi.extra = b""
        zi.external_attr = 0
        z.writestr(zi, text.replace("\r\n", "\n").replace("\n", "\r\n").encode("ascii"))
'@)
python -I $pyPak $tempPak
if ($LASTEXITCODE -ne 0) { throw "failed to build $tempPak" }

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Frames 01..05 keep the exact v40 coordinates/objects/timings (default FrostedAmount=0.0 -> 1:1 parity check).
# Frames 06..10 test FrostedAmount=0.85, FrostedDepthRange=0.06 vs FrostedAmount=0.0:
#   06/07: outdoor Glass panel + foreground Barrel_black (depth-cutoff check against barrel leak)
#   08/09: scaled HK417 smoked polymer mag (hk417_mag2.cgf) with brass rounds inside + small foreground blocker
#   10:    1P HK417 (%_RT_NEAREST) with frosted mag material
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
       'crymt_gictl gi 1;crymt_wait 10;crymt_capture 1;crymt_wait 1;' +
       'goto 130.5 114.2 0.35;#g_gameRules.game:MovePlayer(g_localActor.id,{x=130.5,y=114.2,z=0.35},{x=-0.05,y=0,z=0});crymt_wait 1;#g_gameRules.game:MovePlayer(g_localActor.id,{x=130.5,y=114.2,z=0.35},{x=-0.05,y=0,z=0});#g_localActor:SetAngles({x=-0.05,y=0,z=0});' +
       'crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'cl_fov 55;goto 134.5 129.1 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=134.5,y=129.1,z=0.0},{x=-0.18,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.18,y=0,z=0});' +
       'crymt_gictl gi 1;crymt_wait 6;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl gi 0;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'crymt_gictl gi 1;crymt_wait 3;' +
       'cl_fov 70;#ItemSystem.GiveItem("AK74",g_localActor.id,true);#ItemSystem.GiveItem("AKReflex",g_localActor.id,false);crymt_wait 1;' +
       '#local w=g_localActor.inventory:GetCurrentItem() if w and w.weapon then w.weapon:AttachAccessory("AKReflex",true,true) w.weapon:StartZoom(g_localActor.id,1) end;' +
       'goto 130.5 115.2 0.35;#g_gameRules.game:MovePlayer(g_localActor.id,{x=130.5,y=115.2,z=0.35},{x=-0.04,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.04,y=0,z=0});' +
       'crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       '#g_localActor.inventory:Destroy();crymt_wait 1;' +
       'cl_fov 90;goto 130.5 114.2 0.35;#g_gameRules.game:MovePlayer(g_localActor.id,{x=130.5,y=114.2,z=0.35},{x=-0.05,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.05,y=0,z=0});' +
       '#local e=System.GetEntityByName("crymt_repro_glass_panel") if e then e:SetMaterial("Objects/Test/PBR_Calibration/crymt_frosted_panel") end;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       '#local e=System.GetEntityByName("crymt_repro_glass_panel") if e then e:SetMaterial("Objects/Test/PBR_Calibration/crymt_sharp_panel") end;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       '#local m=System.SpawnEntity({class="BasicEntity",name="crymt_repro_hk417_mag",position={x=128.0,y=114.7,z=1.22},orientation={x=0.1,y=0,z=0.35},properties={object_Model="Objects/Weapons/US/HK417/hk417_mag2.cgf"}}) if m then m:SetScale(3.0) m:SetMaterial("Objects/Test/PBR_Calibration/crymt_frosted_hk417") end;' +
       'cl_fov 35;goto 128.0 113.6 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=128.0,y=113.6,z=0.0},{x=-0.04,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.04,y=0,z=0});' +
       'crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       '#local m=System.GetEntityByName("crymt_repro_hk417_mag") if m then m:SetMaterial("Objects/Test/PBR_Calibration/crymt_sharp_hk417") end;crymt_wait 4;crymt_capture 1;crymt_wait 1;' +
       'cl_fov 70;#ItemSystem.GiveItem("HK417",g_localActor.id,true);crymt_wait 2;' +
       '#local w=g_localActor.inventory:GetCurrentItem() if w then w:SetMaterial("Objects/Test/PBR_Calibration/crymt_frosted_hk417") end;' +
       'goto 130.5 115.2 0.35;#g_gameRules.game:MovePlayer(g_localActor.id,{x=130.5,y=115.2,z=0.35},{x=-0.04,y=0,z=0.45});crymt_wait 1;#g_localActor:SetAngles({x=-0.04,y=0,z=0.45});' +
       'crymt_wait 4;crymt_capture 1;crymt_wait 1;quit'

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test' `
    -Pak $tempPak -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = '1'; CRYMT_CAPTURE_STREAM = '0'; CRYMT_GI_STARTTIME = $Time } `
    -Limit 360

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -like '*_w1_c1.ppm' } | Sort-Object Name)
Write-Host "New *_w1_c1.ppm captures: $($new.Count)"
$names = @(
    '01_outdoor_ltv_glass.ppm',
    '02_outdoor_refr_barrel.ppm',
    '03_darkbox_glass_gi1.ppm',
    '04_darkbox_glass_gi0.ppm',
    '05_1p_reflex_lens.ppm',
    '06_outdoor_frosted_barrel.ppm',
    '07_outdoor_sharp_opac1_barrel.ppm',
    '08_hk417_mag_frosted.ppm',
    '09_hk417_mag_sharp.ppm',
    '10_1p_hk417_frosted.ppm'
)
for ($i = 0; $i -lt $new.Count; $i++) {
    $dst = if ($i -lt $names.Count) { $names[$i] } else { $new[$i].Name }
    Copy-Item $new[$i].FullName "$Out\$dst" -Force
    Write-Host "  $($new[$i].Name) -> $dst ($($new[$i].Length) B)"
}
