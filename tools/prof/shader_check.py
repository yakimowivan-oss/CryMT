"""Compiles an embedded HLSL shader of CryMT offline with fxc (the back end compiles them only at run time).
  python tools/prof/shader_check.py kGiShader trace filter motion ...   (entry points; cs_5_0 unless -t gives a target)
  python tools/prof/shader_check.py all                                 (every shader in src/crymt/shaders with its entries)
The shaders live in src/crymt/shaders/*.hlsl as C++ raw string literals (R"CRYMT( ... )CRYMT"), included by
D3D12Backend.cpp / BendSss.h; a constant still written inline in D3D12Backend.cpp is read from there.
Prints each entry's result and fxc's errors; exit code 1 when one fails."""
import os, re, subprocess, sys, tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
SRC = os.path.join(ROOT, 'src', 'crymt')
FXC = r'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe'

# Every shader, its entry points and target, as the back end compiles them.
ALL = {
    'kGiShader': (['trace', 'filter', 'motion', 'upsample', 'camera', 'exposure', 'sanitize', 'sanitizeOut', 'gtao', 'gtaoBlur',
                   'gtaoApply', 'pvolume', 'envmap', 'probes', 'skinBias1P'], 'cs_5_0'),
    'kVoxShader': (['update', 'view', 'downsample', 'light', 'roof', 'inject'], 'cs_5_0'),
    'kProbeViewShader': (['vsSphere', 'vsLine'], 'vs_5_0'),
    'kProbeViewShader ': (['psSphere', 'psLine'], 'ps_5_0'),
    'kVoxGeomShader': (['voxelize'], 'ps_5_0'),
    'kVfogShader': (['vfog', 'fogRays', 'fogRaysBlur', 'globalFogRays', 'globalFogRaysBlur'], 'cs_5_0'),
    'kWaterShadowShader': (['waterShadow'], 'cs_5_0'),
    'kOptic1pShader': (['vsMain'], 'vs_5_0'),
    'kOptic1pShader ': (['psMain'], 'ps_5_0'),
    'kOptic1pShader  ': (['optic1pLighting'], 'cs_5_0'),
    'kWaterFluidShader': (['initStep', 'fluxStep', 'heightStep', 'foamStep', 'build',
                          'jfaSeed', 'jfaStep', 'jfaResolve', 'jfaNorm',
                          'nsStep', 'nsDiv', 'nsJacobi', 'nsProject', 'foamAdvectFwd'], 'cs_5_0'),
    'kRiverFluidShader': (['riverInit', 'riverFlux', 'riverHeight', 'riverNsDiv', 'riverNsJacobi', 'riverNsProject',
                          'riverFoamAdvectFwd', 'riverFoamStep', 'riverBuild',
                          'riverJfaSeed', 'riverJfaStep', 'riverJfaResolve'], 'cs_5_0'),
    'kHizShader': (['hizInit', 'hizDown'], 'cs_5_0'),
    'kCubeShader': (['cubeDecode', 'cubeDown', 'cubePrefilter', 'cubeGiMean', 'cubeGi', 'cubeGiProbe', 'cubeData'], 'cs_5_0'),
    'kEnv2DShader': (['env2d'], 'cs_5_0'),
    'kPbrEmisBakeShader': (['main'], 'cs_5_0'),
    'kThumbDownscaleShader': (['main'], 'cs_5_0'),
    'kDepthAlignShader': (['AlignDepth'], 'cs_5_0'),
    'kBendSssShader': (['main', 'skinBlur'], 'cs_5_0'),
    'kNearSssShader': (['nearTrace', 'nearTemporal', 'nearAtrous'], 'cs_5_0'),
    'kWeaponDofShader': (['main'], 'cs_5_0'),
    'kMatSsrShader': (['ps'], 'ps_5_0'),  # its vs: -t vs_5_0
    'kMatSsrShader ': (['trace', 'resolve', 'temporal', 'voxSpec'], 'cs_5_0'),
    'kSsrBlurShader': (['downFirst', 'downNext', 'copyScene'], 'cs_5_0'),
    'kSsmsShader': (['prefilter', 'down', 'up', 'composite'], 'cs_5_0'),
    'kSkinSsssShader': (['ssssHoriz'], 'cs_5_0'),
    'kSkinSsssShader ': (['ssssVs'], 'vs_5_0'),
    'kSkinSsssShader  ': (['ssssVertPS', 'ssssClearPS'], 'ps_5_0'),
    'kTaaShader': (['main', 'sharpen'], 'cs_5_0'),
}

def extract(name):
    name = name.strip()
    for f in ('D3D12Backend.cpp', 'BendSss.h'):
        src = open(os.path.join(SRC, f), encoding='utf-8').read()
        m = re.search(r'const char\* const ' + re.escape(name) + r' =\s*#include "([^"]+)"', src)
        if m:
            text = open(os.path.join(SRC, m.group(1)), encoding='utf-8').read()
            return text[text.index('R"CRYMT(') + len('R"CRYMT('):text.rindex(')CRYMT"')] + '\n'
        m = re.search(r'const char\* const ' + re.escape(name) + r' = R"\((.*?)\n\)";', src, re.S)
        if m:
            return m.group(1) + '\n'
    sys.exit('no shader ' + name)

def check(name, entries, target):
    path = os.path.join(tempfile.gettempdir(), 'crymt_' + name + '.hlsl')
    open(path, 'w', encoding='utf-8').write(extract(name))
    bad = 0
    for e in entries:
        r = subprocess.run([FXC, '/nologo', '/T', target, '/E', e, '/O3', '/Fo', os.devnull, path], capture_output=True, text=True)
        errors = [l for l in (r.stdout + r.stderr).splitlines() if 'error' in l]
        print(('ok   ' if r.returncode == 0 else 'FAIL ') + name + ' ' + e)
        for l in errors[:8]:
            print('     ' + l.replace(path, name))
        bad += r.returncode != 0
    return bad

def check_fraglib_no_pcustom():
    """Forbids pCustom. inside fragLib.cfi patches in Settings.cpp (fragPassCustom differs per shader)."""
    path = os.path.join(SRC, 'settings', 'Settings.cpp')
    src = open(path, encoding='utf-8').read()

    # Collect C++ string constants (raw R"(...)" and adjacent "..." literals) named k*.
    consts = {}
    for m in re.finditer(r'const\s+char\s*\*\s*(?:const\s+)?(k\w+)\s*=\s*R"([A-Z0-9_]*)\((.*?)\)\2";', src, re.S):
        consts[m.group(1)] = m.group(3)

    def read_call_end(text, open_paren):
        i = open_paren + 1
        depth = 1
        n = len(text)
        while i < n and depth > 0:
            ch = text[i]
            if ch == '/' and i + 1 < n and text[i + 1] == '/':
                nl = text.find('\n', i)
                i = n if nl < 0 else nl + 1
                continue
            if ch == '/' and i + 1 < n and text[i + 1] == '*':
                end = text.find('*/', i + 2)
                i = n if end < 0 else end + 2
                continue
            if ch == 'R' and i + 1 < n and text[i + 1] == '"':
                lp = text.find('(', i + 2)
                if lp > i + 1:
                    delim = text[i + 2:lp]
                    end = text.find(')' + delim + '"', lp + 1)
                    i = n if end < 0 else end + len(delim) + 2
                    continue
            if ch == '"':
                i += 1
                while i < n and text[i] != '"':
                    if text[i] == '\\':
                        i += 1
                    i += 1
                i += 1
                continue
            if ch == '(':
                depth += 1
            elif ch == ')':
                depth -= 1
            i += 1
        return i

    bad = 0
    pat = re.compile(r'\bpCustom\.')
    pat_defined = re.compile(r'\bdefined\s*\(')
    for m in re.finditer(r'\bReplace\s*\(\s*frag\s*,', src):
        end = read_call_end(src, m.start() + m.group(0).find('('))
        call = src[m.start():end]
        line = src.count('\n', 0, m.start()) + 1
        if pat.search(call):
            print(f'FAIL fragLib pCustom in Settings.cpp:{line}')
            for l in call.splitlines():
                if pat.search(l):
                    print('     ' + l.strip()[:140])
            bad += 1
        for ident in set(re.findall(r'\b(k\w+)\b', call)):
            if ident in consts and pat.search(consts[ident]):
                print(f'FAIL fragLib pCustom in {ident} (referenced at Settings.cpp:{line})')
                for l in consts[ident].splitlines():
                    if pat.search(l):
                        print('     ' + l.strip()[:140])
                bad += 1
    for m in re.finditer(r'\bReplace\s*\(\s*(frag|glass|frozenLayer|ice|skyHdr|stars|volFog|postEffects|postProcess|skin|shadeLib)\s*,', src):
        target = m.group(1)
        end = read_call_end(src, m.start() + m.group(0).find('('))
        call = src[m.start():end]
        line = src.count('\n', 0, m.start()) + 1
        if pat_defined.search(call):
            print(f'FAIL CryFX defined() in Replace({target}, ...) at Settings.cpp:{line}')
            for l in call.splitlines():
                if pat_defined.search(l):
                    print('     ' + l.strip()[:140])
            bad += 1
        for ident in set(re.findall(r'\b(k\w+)\b', call)):
            if ident in consts and pat_defined.search(consts[ident]):
                print(f'FAIL CryFX defined() in {ident} (referenced at Settings.cpp:{line})')
                for l in consts[ident].splitlines():
                    if pat_defined.search(l):
                        print('     ' + l.strip()[:140])
                bad += 1
    for kname in ('kCloudTransmissionCfi', 'kVolumetricCloudsCfi', 'kSkyHdrCloudControls'):
        if kname not in consts:
            print(f'FAIL missing {kname} in Settings.cpp')
            bad += 1
            continue
        depth = 0
        for ln in consts[kname].splitlines():
            s = re.sub(r'//.*', '', ln).strip()
            if re.match(r'^#\s*(if|ifdef|ifndef)\b', s):
                depth += 1
            elif re.match(r'^#\s*endif\b', s):
                depth -= 1
                if depth < 0:
                    print(f'FAIL negative #if depth in {kname}')
                    bad += 1
                    break
        if depth != 0:
            print(f'FAIL unbalanced #if/#endif ({depth}) in {kname}')
            bad += 1
    if not bad:
        print('ok   fragLib no pCustom. / no CryFX defined() / cloud #if balanced')
    return bad

def _extract_settings_raw(name):
    src = open(os.path.join(SRC, 'settings', 'Settings.cpp'), encoding='utf-8').read()
    m = re.search(r'const\s+char\s*\*\s*(?:const\s+)?' + re.escape(name) + r'\s*=\s*R"([A-Z0-9_]*)\((.*?)\n\)\1";', src, re.S)
    if not m:
        raise RuntimeError(f'Missing {name} in Settings.cpp')
    return m.group(2) + '\n'

def check_cloud_cryfx():
    """Compiles the patched CryFX shaders for volumetric clouds (SkyHDR, Stars, PostProcess/Fog, PostEffects)."""
    import zipfile
    pak = r'D:\Games\Crysis\Game\Shaders.pak'
    if not os.path.exists(pak):
        print('skip cloud CryFX check (Shaders.pak not found)')
        return 0
    bad = 0
    zf = zipfile.ZipFile(pak)
    cloud_trans = _extract_settings_raw('kCloudTransmissionCfi')
    cloud_cfi = _extract_settings_raw('kVolumetricCloudsCfi')
    cloud_ctrls = _extract_settings_raw('kSkyHdrCloudControls')
    vfog_decl = _extract_settings_raw('kVFogDecl')

    def norm_cryfx(s):
        s = s.replace('\r\n', '\n')
        s = re.sub(r'%([A-Za-z_][A-Za-z_0-9]*)', r'FLAG_\1', s)
        s = re.sub(r'(?s)sampler2D\s+(\w+)\s*=\s*sampler_state\s*\{.*?\};', r'sampler2D \1;', s)
        s = re.sub(r'(?s)sampler3D\s+(\w+)\s*=\s*sampler_state\s*\{.*?\};', r'sampler3D \1;', s)
        s = re.sub(r'(?s)sampler2D\s+(\w+)\s*\n?\s*\{\s*.*?\};', r'sampler2D \1;', s)
        return s

    preamble = """#define D3D10 1
#define half float
#define half2 float2
#define half3 float3
#define half4 float4
#define PROFILE_PS ps_4_0
float4 PS_WorldViewPos;
float4 PS_NearFarClipDist;
float4 vfViewPos;
float4 vfParams;
float3 vfFogColor;
float3 slHazeColPartialRayleighInScatter;
float3 slHazeColPartialMieInScatter;
float3 slSunDirection;
float3 slPhaseFunctionConstants;
float4 miscCamFront;
float4 g_PS_SunColor;
float4 sunShaftsParams;
struct pixout { float4 Color : SV_Target0; };
void DebugOutput(out float4 c, float4 p) { c = p; }
void HDROutput(out pixout o, float4 c, float d) { o.Color = c; }
"""
    tdir = tempfile.gettempdir()

    # 1) SkyHDR (8 permutations)
    sky = zf.read('Shaders/HWScripts/CryFX/SkyHDR.cfx').decode('latin-1').replace('\r\n', '\n')
    sky = sky.replace(
        'sampler2D moonSampler : register(s2);\n',
        'sampler2D moonSampler : register(s2);\n\n#if D3D10\n#ifdef %CRYMT_VOLUMETRIC_CLOUDS\n' +
        cloud_ctrls + '\n#endif\n' + cloud_cfi + '\n#endif\n', 1)
    sky = sky.replace(
        'pixout SkyHDRPS(v2f_hdr IN)\n{\n  pixout OUT;\n',
        'struct CryMT_SkyHDRIn\n{\n#if D3D10\n  float4 WPos     : SV_POSITION;\n#else\n  float4 Position : POSITION;\n#endif\n  float2 baseTC   : TEXCOORD0;\n  float3 skyDir   : TEXCOORD1;\n  float2 moonTC   : TEXCOORD2;\n};\n\n'
        'struct CryMT_CloudOutput\n{\n  float4 Color : COLOR0;\n#if D3D10\n  float4 Layer : COLOR1;\n#endif\n};\n\n'
        'CryMT_CloudOutput CryMT_SkyHDRPS(CryMT_SkyHDRIn IN)\n{\n  CryMT_CloudOutput OUT = (CryMT_CloudOutput)0;\n', 1)
    sky = sky.replace(
        '#ifndef %_RT_HDR_MODE\t\n',
        '#if D3D10\n  float4 cloudFrame = CryMT_CloudFrame(0.0);\n  [branch]\n  if (cloudFrame.w == 7492.0)\n  {\n'
        '    float mieDiffuse = pow(max(miePart_g2_1, 0.000001), -1.5);\n'
        '    float3 mieLobe = max(ColorMie.xyz * SkyDome_PartialMieInScatteringConst * max(miePhase - mieDiffuse, 0.0), 0.0);\n'
        '    float3 cloudAerialSky = max(Color.xyz - mieLobe, 0.0);\n'
        '    float3 cloudSky = max(cloudAerialSky, 0.0);\n'
        '    float cloudDaylight = max(cloudSky.r, max(cloudSky.g, cloudSky.b));\n'
        '#ifdef %CRYMT_VOLUMETRIC_CLOUDS\n'
        '    float4 cryMatP0 = float4(CloudCoverage, CloudBaseHeight, CloudThickness, CloudDensity);\n'
        '    float4 cryMatP1 = float4(CloudWindSpeed, CloudScale, CloudSteps, 1.0);\n'
        '    float4 cryMatP2 = float4(CloudLight, CloudAmbient, CloudTemporal, CloudRim);\n'
        '    bool cryHasMat = true;\n#else\n'
        '    float4 cryMatP0 = 0.0; float4 cryMatP1 = 0.0; float4 cryMatP2 = 0.0; bool cryHasMat = false;\n#endif\n'
        '    Color.xyz = CryMT_RenderVolumetricClouds(Color.xyz, PS_WorldViewPos.xyz, skyDir,\n'
        '      normalize(SkyDome_SunDirection), cloudDaylight * float3(3.2, 3.1, 2.95), cloudSky * 1.32,\n'
        '      cloudAerialSky, cloudFrame, floor(IN.WPos.xy), cryMatP0, cryMatP1, cryMatP2, cryHasMat, OUT.Layer);\n  }\n#endif\n#ifndef %_RT_HDR_MODE\t\n', 1)
    sky = sky.replace('\tHDROutput( OUT, Color, 1 );\t\n', '\tpixout encoded;\n\tHDROutput( encoded, Color, 1 );\n\tOUT.Color = encoded.Color;\n', 1)
    sky = sky[:sky.index('//=============================================================================')]
    sky = re.sub(r'(?s)v2f_hdr\s+SkyHDRVS\(a2v IN\).*?\n\}\s*', '', sky)
    sky = re.sub(r'(?m)^\s*#include "(Common|ModificatorVT)\.cfi"\s*$', '', sky)
    sky = re.sub(r'(?s)float\s+Script\s*:\s*STANDARDSGLOBAL\s*<.*?>;', '', sky)
    sky = re.sub(r'(?m)^float4\s+TFactor\s*:\s*PB_TFactor\s*;', '', sky)
    sky = re.sub(r'(?s)(float\s+Cloud\w+)\s*<[^>]+>\s*=', r'\1 =', sky)
    sky = sky.replace('float4 Color : COLOR0;', 'float4 Color : SV_Target0;').replace('float4 Layer : COLOR1;', 'float4 Layer : SV_Target1;')
    sky = norm_cryfx(sky)
    sky_path = os.path.join(tdir, 'crymt_check_skyhdr.hlsl')
    open(sky_path, 'w', encoding='utf-8').write(preamble + '\n' + sky)
    for en in (0, 1):
        for hdr in (0, 1):
            for bil in (0, 1):
                asm_path = os.path.join(tdir, f'crymt_sky_{en}_{hdr}_{bil}.asm')
                cmd = [FXC, '/nologo', '/T', 'ps_4_0', '/Gec', '/E', 'CryMT_SkyHDRPS', '/O3', '/Fo', os.devnull, '/Fc', asm_path]
                if en: cmd += ['/D', 'FLAG_CRYMT_VOLUMETRIC_CLOUDS=1']
                if hdr: cmd += ['/D', 'FLAG__RT_HDR_MODE=1']
                if bil: cmd += ['/D', 'FLAG_BILINEAR_FP16=1']
                cmd.append(sky_path)
                r = subprocess.run(cmd, capture_output=True, text=True)
                ok = r.returncode == 0
                note = ''
                if ok:
                    asm = open(asm_path, encoding='utf-8').read()
                    if re.search(r'(?m)^dcl_sampler s(?:[6-9]|1\d)\b', asm):
                        ok = False; note = 'sampler > s5'
                    elif not ('CryMT_CloudFrameSampler' in asm and 'CryMT_CloudHistorySampler' in asm and 'CryMT_CloudNoiseSampler' in asm and re.search(r'(?m)^dcl_output o1\b', asm) and re.search(r'(?m)^\s*loop\b', asm)):
                        ok = False; note = 'missing cloud resource/o1/loop'
                    elif bool(en) != ('CloudCoverage' in asm):
                        ok = False; note = 'CloudCoverage mismatch'
                print(('ok   ' if ok else 'FAIL ') + f'SkyHDR en={en} hdr={hdr} bil={bil}' + (f' ({note})' if note else ''))
                if r.returncode != 0:
                    for l in (r.stdout + r.stderr).splitlines()[:6]:
                        print('     ' + l)
                bad += not ok

    # 2) Stars.cfx
    stars = zf.read('Shaders/HWScripts/CryFX/Stars.cfx').decode('latin-1').replace('\r\n', '\n')
    stars = stars.replace(
        'struct g2f\n{\n  float4 Position  : POSITION;\n  float2 QuadPos   : TEXCOORD;\n  float4 Color     : COLOR;\n};\n',
        cloud_trans + '\nstruct g2f\n{\n  float4 Position  : SV_Position;\n  float2 QuadPos   : TEXCOORD0;\n  float4 Color     : COLOR0;\n  float4 CloudClip : TEXCOORD1;\n};\n', 1)
    stars = stars.replace('  \tOut.Color = In[0].Color;\n', '  \tOut.Color = In[0].Color;\n  \tOut.CloudClip = Out.Position;\n', 1)
    stars = stars.replace(
        '\tHDROutput(OUT, float4(colFinal, scale), 1);\n',
        '#if D3D10\n\tfloat2 cloudUV = (IN.CloudClip.xy / IN.CloudClip.w) * float2(0.5, -0.5) + 0.5;\n'
        '\tfloat cloudOpacity = tex2Dlod(CryMT_CloudSkyMaskSampler, float4(cloudUV, 0, 0)).a;\n'
        '\tcolFinal *= CryMT_CloudTransmission(cloudOpacity);\n#endif\n\tHDROutput(OUT, float4(colFinal, scale), 1);\n', 1)
    stars = stars.replace('void StarsGS(', 'void CryMT_CloudStarsGS(').replace('pixout StarsPS(', 'pixout CryMT_CloudStarsPS(')
    stars = stars[:stars.index('\ntechnique Stars')]
    stars = re.sub(r'(?m)^\s*#include "(Common|ModificatorVT)\.cfi"\s*$', '', stars)
    stars = re.sub(r'(?s)float\s+Script\s*:\s*STANDARDSGLOBAL\s*<.*?>;', '', stars)
    stars = stars.replace('float4 Position  : POSITION;\n  float4 Color     : COLOR;\n  float2 PSize     : TEXCOORD;',
                          'float4 Position  : SV_Position;\n  float4 Color     : COLOR0;\n  float2 PSize     : TEXCOORD0;')
    stars = norm_cryfx(stars)
    stars_p = preamble + 'float4 _pos_Common(float4 p) { return p; }\nfloat4 GetInputColor(float4 c) { return c; }\n'
    stars_path = os.path.join(tdir, 'crymt_check_stars.hlsl')
    open(stars_path, 'w', encoding='utf-8').write(stars_p + stars)
    for entry, tgt in (('CryMT_CloudStarsGS', 'gs_4_0'), ('CryMT_CloudStarsPS', 'ps_4_0')):
        r = subprocess.run([FXC, '/nologo', '/T', tgt, '/Gec', '/E', entry, '/O3', '/Fo', os.devnull, stars_path], capture_output=True, text=True)
        print(('ok   ' if r.returncode == 0 else 'FAIL ') + f'Stars {entry} ({tgt})')
        if r.returncode != 0:
            for l in (r.stdout + r.stderr).splitlines()[:6]:
                print('     ' + l)
            bad += 1

    # 3) VolumetricFog.cfi + PostProcess FogPassPS (4 permutations)
    vf = zf.read('Shaders/HWScripts/CryFX/VolumetricFog.cfi').decode('latin-1').replace('\r\n', '\n')
    vf = vf.replace('GetVolumetricFogColorSkyLightBased( in float3 worldPos, in float3 cameraToWorldPos, in float sceneDepth )\n',
                    'CryMT_FogWithCloudTransmission( in float3 worldPos, in float3 cameraToWorldPos, in float sceneDepth, in float skyTransmission )\n', 1)
    vf = vf.replace('slHazeColPartialMieInScatter * miePhase * saturate( ( sceneDepth - 1 ) * fog )',
                    'slHazeColPartialMieInScatter * miePhase * (skyTransmission * saturate( ( sceneDepth - 1 ) * fog ))', 1)
    vf = vf.replace('float4 \nGetVolumetricFogColorSkyLightBased( in float3 worldPos )\n',
                    'float4\nGetVolumetricFogColorSkyLightBased( in float3 worldPos, in float3 cameraToWorldPos, in float sceneDepth )\n{\n'
                    '  return CryMT_FogWithCloudTransmission(worldPos, cameraToWorldPos, sceneDepth, 1.0);\n}\n\n'
                    'float4 \nGetVolumetricFogColorSkyLightBased( in float3 worldPos )\n', 1)
    vf = re.sub(r'(?m)^float[34]\s+(vfViewPos|vfParams|vfFogColor|slHazeCol\w+|slSunDirection|slPhaseFunctionConstants|miscCamFront)\s*:[^;]+;', '', vf)
    pp = zf.read('Shaders/HWScripts/CryFX/PostProcess.cfx').decode('latin-1').replace('\r\n', '\n')
    s0 = pp.index('void FogPassCommon (')
    s1 = pp.index('float4 LightningPos;')
    pp_fog = pp[s0:s1]
    pp_fog = pp_fog.replace('void FogPassCommon (in vert2fragFog IN, out half sceneDepth, out half4 localFogColor, out half3 worldPos, out half3 cameraToWorldPos)\n',
                            cloud_trans + '\n' + vfog_decl +
                            'void FogPassCommon (in vert2fragFog IN, out half sceneDepth, out half4 localFogColor, out half3 worldPos, out half3 cameraToWorldPos, out float skyTransmission)\n', 1)
    pp_fog = pp_fog.replace('  localFogColor = GetVolumetricFogColor(worldPos, cameraToWorldPos, sceneDepth);\n',
                            '  skyTransmission = 1.0;\n#if D3D10\n#if %_RT_SKYLIGHT_BASED_FOG\n'
                            '  float cloudOpacity = tex2Dlod(CryMT_CloudSkyMaskSampler, float4(IN.baseTC.xy, 0, 0)).a;\n'
                            '  skyTransmission = sceneDepth >= 0.999 ? CryMT_CloudTransmission(cloudOpacity) : 1.0;\n'
                            '  localFogColor = CryMT_FogWithCloudTransmission(worldPos, cameraToWorldPos, sceneDepth, skyTransmission);\n'
                            '#else\n  localFogColor = GetVolumetricFogColor(worldPos, cameraToWorldPos, sceneDepth);\n#endif\n#else\n'
                            '  localFogColor = GetVolumetricFogColor(worldPos, cameraToWorldPos, sceneDepth);\n#endif\n', 1)
    pp_fog = pp_fog.replace('pixout FogPassPS(vert2fragFog IN)\n', 'pixout CryMT_FogPassPS(vert2fragFog IN)\n', 1)
    pp_fog = pp_fog.replace('\tFogPassCommon(IN, sceneDepth, localFogColor, worldPos, cameraToWorldPos);\n\t\n\tlocalFogColor.a = 1.0 - localFogColor.a;\n',
                            '\tfloat skyTransmission = 1.0;\n\tFogPassCommon(IN, sceneDepth, localFogColor, worldPos, cameraToWorldPos, skyTransmission);\n'
                            '\tCryMT_VFog(IN.baseTC.xy, cameraToWorldPos, sceneDepth, localFogColor, skyTransmission);\n\t\n\tlocalFogColor.a = 1.0 - localFogColor.a;\n', 1)
    fog_p = preamble + 'sampler2D zMap;\nstruct vert2fragFog { float4 HPosition : SV_Position; float4 baseTC : TEXCOORD0; float4 CamVec : TEXCOORD1; };\n'
    fog_path = os.path.join(tdir, 'crymt_check_fogpass.hlsl')
    open(fog_path, 'w', encoding='utf-8').write(fog_p + norm_cryfx(vf + '\n' + pp_fog))
    for sky_fog in (0, 1):
        for hdr in (0, 1):
            cmd = [FXC, '/nologo', '/T', 'ps_4_0', '/Gec', '/E', 'CryMT_FogPassPS', '/O3', '/Fo', os.devnull]
            if sky_fog: cmd += ['/D', 'FLAG__RT_SKYLIGHT_BASED_FOG=1']
            if hdr: cmd += ['/D', 'FLAG__RT_HDR_MODE=1']
            cmd.append(fog_path)
            r = subprocess.run(cmd, capture_output=True, text=True)
            print(('ok   ' if r.returncode == 0 else 'FAIL ') + f'PostProcess CryMT_FogPassPS skyfog={sky_fog} hdr={hdr}')
            if r.returncode != 0:
                for l in (r.stdout + r.stderr).splitlines()[:6]:
                    print('     ' + l)
                bad += 1

    # 4) PostEffects.cfx SunShaftsMaskGenPS
    pe = zf.read('Shaders/HWScripts/CryFX/PostEffects.cfx').decode('latin-1').replace('\r\n', '\n')
    e0 = pe.index('pixout SunShaftsMaskGenPS(vtxOutTexToTex IN)\n')
    e1 = pe.index('pixout SunShaftsGenPS(', e0)
    pe_fn = pe[e0:e1]
    pe_fn = pe_fn.replace('pixout SunShaftsMaskGenPS(vtxOutTexToTex IN)\n', cloud_trans + '\npixout CryMT_CloudSunShaftsMaskGenPS(vtxOutTexToTex IN)\n', 1)
    pe_fn = pe_fn.replace(
        '    half sceneDepth4 = tex2D(_tex0, IN.baseTC4.xy).r;    \n'
        '    sceneDepth = (sceneDepth0 + sceneDepth1 + sceneDepth2 + sceneDepth3 + sceneDepth4) * 0.2;\n',
        '    half sceneDepth4 = tex2D(_tex0, IN.baseTC4.xy).r;    \n'
        '#if D3D10\n'
        '    float ca0 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC0.xy, 0, 0)).a;\n'
        '    float ca1 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC1.xy, 0, 0)).a;\n'
        '    float ca2 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC2.xy, 0, 0)).a;\n'
        '    float ca3 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC3.xy, 0, 0)).a;\n'
        '    float ca4 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC4.xy, 0, 0)).a;\n'
        '    float cw0 = ca0 >= 0.999 ? 1.0 : 0.0, ct0 = CryMT_CloudTransmission(ca0);\n'
        '    float cw1 = ca1 >= 0.999 ? 1.0 : 0.0, ct1 = CryMT_CloudTransmission(ca1);\n'
        '    float cw2 = ca2 >= 0.999 ? 1.0 : 0.0, ct2 = CryMT_CloudTransmission(ca2);\n'
        '    float cw3 = ca3 >= 0.999 ? 1.0 : 0.0, ct3 = CryMT_CloudTransmission(ca3);\n'
        '    float cw4 = ca4 >= 0.999 ? 1.0 : 0.0, ct4 = CryMT_CloudTransmission(ca4);\n'
        '    float cwSum = cw0 + cw1 + cw2 + cw3 + cw4;\n'
        '    float cfb = cwSum > 0.5 ? (cw0 * ct0 + cw1 * ct1 + cw2 * ct2 + cw3 * ct3 + cw4 * ct4) / cwSum : 1.0;\n'
        '    sceneDepth0 = saturate(sceneDepth0) * (half)(cw0 > 0.5 ? ct0 : cfb);\n'
        '    sceneDepth1 = saturate(sceneDepth1) * (half)(cw1 > 0.5 ? ct1 : cfb);\n'
        '    sceneDepth2 = saturate(sceneDepth2) * (half)(cw2 > 0.5 ? ct2 : cfb);\n'
        '    sceneDepth3 = saturate(sceneDepth3) * (half)(cw3 > 0.5 ? ct3 : cfb);\n'
        '    sceneDepth4 = saturate(sceneDepth4) * (half)(cw4 > 0.5 ? ct4 : cfb);\n'
        '#endif\n'
        '    sceneDepth = (sceneDepth0 + sceneDepth1 + sceneDepth2 + sceneDepth3 + sceneDepth4) * 0.2;\n', 1)
    pe_fn = pe_fn.replace(
        '  else\n  {\n    sceneDepth = tex2D(_tex0, IN.baseTC0.xy).r;\n    scene = tex2D(_tex1, IN.baseTC0.xy);\n  }\n',
        '  else\n  {\n    sceneDepth = tex2D(_tex0, IN.baseTC0.xy).r;\n'
        '#if D3D10\n'
        '    float ca0 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC0.xy, 0, 0)).a;\n'
        '    float ct = ca0 >= 0.999 ? CryMT_CloudTransmission(ca0) : -1.0;\n'
        '    if (ct < 0.0)\n'
        '    {\n'
        '      float ca1 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC1.xy, 0, 0)).a;\n'
        '      float ca2 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC2.xy, 0, 0)).a;\n'
        '      float ca3 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC3.xy, 0, 0)).a;\n'
        '      float ca4 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC4.xy, 0, 0)).a;\n'
        '      float w1 = ca1 >= 0.999 ? 1.0 : 0.0, w2 = ca2 >= 0.999 ? 1.0 : 0.0, w3 = ca3 >= 0.999 ? 1.0 : 0.0, w4 = ca4 >= 0.999 ? 1.0 : 0.0;\n'
        '      float ws = w1 + w2 + w3 + w4;\n'
        '      ct = ws > 0.5 ? (w1 * CryMT_CloudTransmission(ca1) + w2 * CryMT_CloudTransmission(ca2) + w3 * CryMT_CloudTransmission(ca3) + w4 * CryMT_CloudTransmission(ca4)) / ws : 1.0;\n'
        '    }\n'
        '    sceneDepth = saturate(sceneDepth) * (half)ct;\n'
        '#endif\n'
        '    scene = tex2D(_tex1, IN.baseTC0.xy);\n  }\n', 1)
    pe_p = (preamble +
            '#define QUALITY_HIGH 2\n'
            'int GetShaderQuality() { return 2; }\n'
            'sampler2D _tex0; sampler2D _tex1;\n'
            'struct vtxOutTexToTex { float4 HPosition : SV_Position; float2 baseTC0 : TEXCOORD0; float2 baseTC1 : TEXCOORD1; float2 baseTC2 : TEXCOORD2; float2 baseTC3 : TEXCOORD3; float2 baseTC4 : TEXCOORD4; };\n')
    pe_path = os.path.join(tdir, 'crymt_check_posteffects.hlsl')
    open(pe_path, 'w', encoding='utf-8').write(pe_p + norm_cryfx(pe_fn))
    r = subprocess.run([FXC, '/nologo', '/T', 'ps_4_0', '/Gec', '/E', 'CryMT_CloudSunShaftsMaskGenPS', '/O3', '/Fo', os.devnull, pe_path], capture_output=True, text=True)
    print(('ok   ' if r.returncode == 0 else 'FAIL ') + 'PostEffects CryMT_CloudSunShaftsMaskGenPS')
    if r.returncode != 0:
        for l in (r.stdout + r.stderr).splitlines()[:6]:
            print('     ' + l)
        bad += 1
    return bad

def main():
    args = sys.argv[1:]
    target = 'cs_5_0'
    if '-t' in args:
        i = args.index('-t')
        target = args[i + 1]
        del args[i:i + 2]
    if args and args[0] == 'all':
        bad = sum(check(n, e, t) for n, (e, t) in ALL.items())
        bad += check_fraglib_no_pcustom()
        bad += check_cloud_cryfx()
    else:
        bad = check(args[0], args[1:], target)
    sys.exit(1 if bad else 0)

main()
