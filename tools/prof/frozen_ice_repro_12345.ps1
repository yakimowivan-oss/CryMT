param(
    [string]$Out = 'D:\Games\Crysis-RE\logs\verify_v37_frozen_ice_12345_20261225'
)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

New-Item -ItemType Directory -Force $Out | Out-Null
$tempPak = Join-Path $Out 'repro_frozen_pbr_mtls.pak'

# Build a tiny stored zip (no data descriptors, no asset files touched on disk) with two test .mtl files referencing
# MW4Test's existing .pbr textures (cal_sphere_anodized_diff/ddn/spec.dds -> triggers _ra.dds & True PBR v2):
# 1) crymt_pbr_frozen_dyn.mtl: Shader="Illum" (.pbr) + <Layer Name="Frozenlayerwip" NoDraw="0"> for dynamic FreezeEntity
# 2) crymt_pbr_frozen_static.mtl: Shader="Frozenlayerwip" (!%_RT_SAMPLE4 static branch) over the same .pbr diffuse texture
$pyPak = Join-Path $Out 'make_temp_pak.py'
[IO.File]::WriteAllText($pyPak, @'
import sys, zipfile

dyn_mtl = """<Material MtlFlags="256">
 <SubMaterials>
  <Material Name="cal_mat" MtlFlags="128" Shader="Illum" GenMask="285214864" SurfaceType="mat_default" Diffuse="0.5,0.5,0.5" Specular="0.5,0.5,0.5" Emissive="0,0,0" Shininess="1024" Opacity="1">
   <Textures>
    <Texture Map="Diffuse" File="objects/test/pbr_calibration/textures/cal_sphere_anodized_diff.dds"/>
    <Texture Map="Normalmap" File="objects/test/pbr_calibration/textures/cal_sphere_anodized_ddn.dds"/>
    <Texture Map="Specular" File="objects/test/pbr_calibration/textures/cal_sphere_anodized_spec.dds"/>
    <Texture Map="Environment" File="textures/cubemaps/beach_blur.dds"/>
   </Textures>
   <PublicParams EnvMapAmount="0.7" FresnelScale="1" FresnelBias="0.04"/>
   <MaterialLayers>
    <Layer Name="Frozenlayerwip" NoDraw="0">
     <PublicParams VariationTilling="1" TillingU="1" TillingV="1" ReflectionAmount="0.24" TopSnowAmount="1" TintColor="1,1,1"/>
    </Layer>
   </MaterialLayers>
  </Material>
 </SubMaterials>
</Material>
"""

stat_mtl = """<Material MtlFlags="256">
 <SubMaterials>
  <Material Name="cal_mat" MtlFlags="128" Shader="Frozenlayerwip" GenMask="268435456" SurfaceType="mat_ice" Diffuse="0.5,0.5,0.5" Specular="0.5,0.5,0.5" Emissive="0,0,0" Shininess="40" Opacity="1">
   <Textures>
    <Texture Map="Diffuse" File="objects/test/pbr_calibration/textures/cal_sphere_anodized_diff.dds"/>
    <Texture Map="Normalmap" File="objects/test/pbr_calibration/textures/cal_sphere_anodized_ddn.dds"/>
   </Textures>
   <PublicParams VariationTilling="1" TillingU="1" TillingV="1" ReflectionAmount="0.24" TopSnowAmount="1" TintColor="1,1,1"/>
  </Material>
 </SubMaterials>
</Material>
"""

with zipfile.ZipFile(sys.argv[1], "w", compression=zipfile.ZIP_STORED, allowZip64=False) as z:
    for arcname, text in (
        ("Objects/Test/PBR_Calibration/crymt_pbr_frozen_dyn.mtl", dyn_mtl),
        ("Objects/Test/PBR_Calibration/crymt_pbr_frozen_static.mtl", stat_mtl),
    ):
        zi = zipfile.ZipInfo(arcname, date_time=(2026, 12, 25, 0, 0, 0))
        zi.compress_type = zipfile.ZIP_STORED
        zi.flag_bits = 0
        zi.extra = b""
        zi.external_attr = 0
        z.writestr(zi, text.replace("\n", "\r\n").encode("ascii"))
'@)
python -I $pyPak $tempPak
if ($LASTEXITCODE -ne 0) { throw "failed to build $tempPak" }

$play = 'D:\Games\Crysis\CryMT\logs\play'
$before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })

# Stand A (open sun at y=118.2): Ice floe + cleft, dynamic frozen vanilla box, dynamic frozen .pbr sphere, static frozen .pbr sphere.
# Stand B (inside PBR_DarkBox at y=132.0 under DarkBox_Roof): same 4 object types tested with lamp ON/OFF, GI ON/OFF, day (14:30) + night (22:30).
$spawnOpen =
    '#local e=System.SpawnEntity({class="BasicEntity",name="repro_open_floe",position={x=119.9,y=118.5,z=0.15},properties={object_Model="Objects/Natural/Ice/generic_floe_01.cgf"}}) if e then e:SetScale(0.28) end;' +
    '#local e=System.SpawnEntity({class="BasicEntity",name="repro_open_cleft",position={x=120.7,y=118.0,z=0.05},properties={object_Model="Objects/Natural/Ice/cleft/cleft_small_a.cgf"}}) if e then e:SetScale(0.45) end;' +
    '#local e=System.SpawnEntity({class="BasicEntity",name="repro_open_dynbox",position={x=122.0,y=118.0,z=0.0},properties={object_Model="Objects/Library/Storage/military/army_box_metal.cgf"}}) if e then g_gameRules.game:FreezeEntity(e.id,true,false) end;' +
    '#local e=System.SpawnEntity({class="BasicEntity",name="repro_open_pbrdyn",position={x=123.3,y=118.0,z=0.45},properties={object_Model="objects/test/pbr_calibration/pbr_sphere.cgf"}}) if e then e:SetMaterial("Objects/Test/PBR_Calibration/crymt_pbr_frozen_dyn") g_gameRules.game:FreezeEntity(e.id,true,false) end;' +
    '#local e=System.SpawnEntity({class="BasicEntity",name="repro_open_pbrstat",position={x=124.5,y=118.0,z=0.45},properties={object_Model="objects/test/pbr_calibration/pbr_sphere.cgf"}}) if e then e:SetMaterial("Objects/Test/PBR_Calibration/crymt_pbr_frozen_static") end;'

$spawnBox =
    '#local e=System.SpawnEntity({class="BasicEntity",name="repro_box_floe",position={x=133.2,y=132.3,z=0.15},properties={object_Model="Objects/Natural/Ice/generic_floe_01.cgf"}}) if e then e:SetScale(0.20) end;' +
    '#local e=System.SpawnEntity({class="BasicEntity",name="repro_box_cleft",position={x=133.3,y=131.8,z=0.05},properties={object_Model="Objects/Natural/Ice/cleft/cleft_small_a.cgf"}}) if e then e:SetScale(0.38) end;' +
    '#local e=System.SpawnEntity({class="BasicEntity",name="repro_box_dynbox",position={x=134.2,y=131.9,z=0.0},properties={object_Model="Objects/Library/Storage/military/army_box_metal.cgf"}}) if e then e:SetScale(0.75) g_gameRules.game:FreezeEntity(e.id,true,false) end;' +
    '#local e=System.SpawnEntity({class="BasicEntity",name="repro_box_pbrdyn",position={x=135.1,y=131.9,z=0.38},properties={object_Model="objects/test/pbr_calibration/pbr_sphere.cgf"}}) if e then e:SetScale(0.72) e:SetMaterial("Objects/Test/PBR_Calibration/crymt_pbr_frozen_dyn") g_gameRules.game:FreezeEntity(e.id,true,false) end;' +
    '#local e=System.SpawnEntity({class="BasicEntity",name="repro_box_pbrstat",position={x=135.9,y=131.9,z=0.38},properties={object_Model="objects/test/pbr_calibration/pbr_sphere.cgf"}}) if e then e:SetScale(0.72) e:SetMaterial("Objects/Test/PBR_Calibration/crymt_pbr_frozen_static") end;'

$cmd = 'crymt_waitlevel;ai_SystemUpdate 0;e_particles 0;r_MotionBlur 0;c_shakeMult 0;crymt_gictl panel 0;' +
       '#g_localActor:EnablePhysics(false);#g_localActor.inventory:Destroy();crymt_wait 1;' +
       'e_time_of_day 14.5;' + $spawnOpen + $spawnBox + 'crymt_wait 2;' +
       'cl_fov 65;crymt_gictl gi 1;' +
       'goto 122.3 114.2 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=122.3,y=114.2,z=0.0},{x=-0.16,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.16,y=0,z=0});' +
       'crymt_wait 4;crymt_capture 2;crymt_wait 1;' +
       'crymt_gictl gi 0;crymt_wait 3;crymt_capture 2;crymt_wait 1;' +
       'crymt_gictl gi 1;cl_fov 60;' +
       'goto 134.5 128.8 0.0;#g_gameRules.game:MovePlayer(g_localActor.id,{x=134.5,y=128.8,z=0.0},{x=-0.26,y=0,z=0});crymt_wait 1;#g_localActor:SetAngles({x=-0.26,y=0,z=0});' +
       'crymt_wait 4;crymt_capture 2;crymt_wait 1;' +
       '#local l=System.GetEntityByName("DarkBox_PointLight") if l then l:Hide(1) end;crymt_wait 4;crymt_capture 2;crymt_wait 1;' +
       'crymt_gictl gi 0;crymt_wait 3;crymt_capture 2;crymt_wait 1;' +
       'crymt_gictl gi 1;e_time_of_day 22.5;crymt_wait 4;crymt_capture 2;crymt_wait 1;' +
       '#local l=System.GetEntityByName("DarkBox_PointLight") if l then l:Hide(0) end;crymt_wait 4;crymt_capture 2;crymt_wait 1;quit'

$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
    -GameArgs '-mod MW4Test +r_ShadersAsyncCompiling 0' `
    -Pak $tempPak -Commands $cmd -Out $Out `
    -Env @{ CRYMT_D3D12DEBUG = '1'; CRYMT_CAPTURE_STREAM = '0'; CRYMT_GI_STARTTIME = '-1' } `
    -Limit 360

$r | Format-List

$new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -like '*_w1_c1.ppm' } | Sort-Object Name)
Write-Host "New *_w1_c1.ppm captures: $($new.Count)"
$names = @(
    '01_open_day_gi1.ppm',
    '02_open_day_gi0.ppm',
    '03_darkbox_lamp_on_day_gi1.ppm',
    '04_darkbox_nolamp_day_gi1.ppm',
    '05_darkbox_nolamp_day_gi0.ppm',
    '06_darkbox_nolamp_night_gi1.ppm',
    '07_darkbox_lamp_on_night_gi1.ppm'
)
for ($i = 0; $i -lt $new.Count; $i++) {
    $dst = if ($i -lt $names.Count) { $names[$i] } else { $new[$i].Name }
    Copy-Item $new[$i].FullName "$Out\$dst" -Force
    Write-Host "  $($new[$i].Name) -> $dst ($($new[$i].Length) B)"
}
