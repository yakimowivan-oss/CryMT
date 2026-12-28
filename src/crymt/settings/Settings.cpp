// CryMT GI shader patcher (called in-process and via --gi-install / --gi-remove by CryMTLauncher.exe).
// Patches fragLib.cfi and Terrain.cfx (plus Water/Particles/ShadowMask/MotionBlur/ZPass) from the game's
// Game\Shaders.pak into Game\zzCryMT.pak and CryMT\paks\*, with small placeholder Textures\CryMT\*.dds.
#include "ShaderPatcher.h"
#include "../PakVersion.h"

#include <windows.h>
#include <shlobj.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

namespace
{
std::mutex g_shaderMutex;
std::wstring g_dir, g_game;
bool g_ru;

const wchar_t* T(const wchar_t* ru, const wchar_t* en) { return g_ru ? ru : en; }

bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::string ReadAll(const std::wstring& path)
{
    std::string s;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") || !f)
        return s;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        s.append(buf, n);
    fclose(f);
    return s;
}

bool WriteAll(const std::wstring& path, const std::string& data)
{
    SHCreateDirectoryExW(nullptr, path.substr(0, path.find_last_of(L'\\')).c_str(), nullptr);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f)
        return false;
    fwrite(data.data(), 1, data.size(), f);
    fclose(f);
    return true;
}

bool Run(std::wstring cmd)
{
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

// ---- GI shader patch (same edits as tools\prof\patchshaders.py) ---------------------------------------------------
const char* const kEnvAll = R"(#if D3D10
#if !%TEMP_VEGETATION
#if !%TEMP_TERRAIN
#ifndef CRYMT_IS_FROZEN
#ifndef CRYMT_IS_ICE
#ifndef CRYMT_IS_SKIN
  // CryMT: an environment reflection where the material has none (CryMT_EnvSampler; black without CRYMT_ENVMAP).
  if (pPass.nReflectionMapping == 0 && pPass.nQuality != QUALITY_LOW)
  {
    half crymtF = 1 - saturate(pPass.fNdotE);
    crymtF *= crymtF;
    crymtF *= crymtF;
    // The level by the gloss: the engine's cube holds GGX of roughness L / 6 at level L (the voxel cube one level):
    // alpha from the specular power (sqrt(2 / (n + 2))), roughness sqrt(alpha).
    half crymtLod = 6 * sqrt(sqrt(2 / (pPass.fSpecPow + 2)));
    pPass.crymtBoxDir = CryMT_BoxDir(CryMT_EnvSampler, pPass.vReflVec.xyz, pPass.IN.vView.xyz); // CryMT box projection (kEnvBoxDecl)
    half4 crymtCube4 = texCUBElod(CryMT_EnvSampler, float4(pPass.crymtBoxDir, crymtLod));
    half3 crymtCube = crymtCube4.rgb;
    pPass.crymtGlossEnv = crymtCube4.a; // 2: A on (kGlossEnv)
    pPass.crymtEnvCube = half4(crymtCube, crymtLod / 6); // CryMT materials SSR: the cube's radiance taken
    pPass.cEnvironment = crymtCube * (0.04 + 0.96 * crymtF) * 0.35;
    pPass.nReflectionMapping = 3;
  }
#endif
#endif
#endif
#endif
#endif
#endif

  // do custom pass setup
  frag_custom_begin(pPass);)";
// PBR-lite's specular AA after the material's own setup (Illum scales the power by its gloss map there): the derivatives
// taken unconditionally, the switch by lerp (gradients in a branch do not compile under D3D10; the engine then skips the
// shader: flat unlit materials, 2026-11-15).
const char* const kPbrLiteAA = R"(
  {
    float crymtAA = CryMT_SpecAA(pPass.fSpecPow, pPass.vNormal.xyz); // CryMT PBR-lite
    if (pPass.crymtTruePbr.z < 0.5 && pPass.crymtLightPbr.w < 1.5)
      pPass.fSpecPow = lerp(crymtAA, pPass.fSpecPow, CryMT_PBRLiteOff() ? 1.0 : 0.0);
  })";

// The ocean's reflection (Water.cfx WaterPS) by CryMT (CRYMT_WATERCUBE, the reflections page "Water reflection"; the
// engine's planar pass then off: r_WaterReflections 0): 1 the environment cube the D3D12 back end binds in place of
// Textures/CryMT/waterenv.dds (alpha 0 everywhere: the planar reflection stays); 2 screen-space reflections first: AMD
// FidelityFX SSSR's hierarchical ray march (ffx_sssr_intersect.h, FidelityFX SDK 1.1.4, Copyright (C) 2024 Advanced Micro
// Devices, Inc., MIT license: licenses\fidelityfx.license.txt) over the back end's depth pyramid (Textures/CryMT/hiz.dds:
// near / view depth, 0 for the sky and the first-person view, the largest of 2x2 per level, 7 levels), the scene before
// the water (the shader's own scene map, a parameter) at the hit, the cube where it misses. Ported to SM4 for inverted
// depth and mirror rays. Rivers and lakes (WaterVols.cfx WaterSurfacePS) take the same reflection in place of their
// planar one, their static cube or none (the user, 2026-11-13).
// Motion vectors for wind-bent vegetation (2026-11-13): the z-prepass's vertex shader also places each vertex as it was
// bent 1/60 s before (ModificatorVT's bending is a function of the time and the instance's wind, which itself changes
// slowly), both with this frame's camera; the pixel shader writes the screen move (before minus now, screen fractions per
// 1/60 s) into a third target CryMT's back end binds next to the foliage mask; RunMotion scales it to the frame's time.
// Own names (CryMT_ZPassVS / CryMT_ZPassPS, struct vert2fragZ_cry): the shared shader cache keeps Common_ZPassVS/PS
// by name (Methagen.cfx uses those) and vert2fragZ stays as it was.
const char* const kZPassVelocity = R"(// CryMT motion vectors for wind-bent vegetation (see the back end's RunMotion).
#ifndef CRYMT_ZPASS_DECL
#define CRYMT_ZPASS_DECL
struct vert2fragZ_cry
{
  float4 HPosition : POSITION;
#if !%PARALLAX_OCCLUSION_MAPPING && !%_RT_FSAA
  float  ZInfo     : TEXCOORD0_centroid;
#else
  float4 ZInfo     : TEXCOORD0_centroid;
#endif
#if (%_RT_ALPHATEST || %_RT_DISSOLVE || %PARALLAX_OCCLUSION_MAPPING) && !%TEMP_TERRAIN
  float4 baseTC     : TEXCOORD1;
#endif
#if %PARALLAX_OCCLUSION_MAPPING
  float3 viewTS   : TEXCOORD2;
#endif
#if D3D10
 #if !%TEMP_TERRAIN
  // The same where nothing is bent: the pixel shader is built without the vertex modifier flags (MDV), so it cannot
  // tell; with them inside its #if the move was never written (2026-11-13, the first try).
  float4 CryNow    : TEXCOORD6;
  float4 CryBefore : TEXCOORD7;
 #endif
#endif
};

vert2fragZ_cry CryMT_ZPassVS(app2vertZGeneral IN)
{
  vert2fragZ base = Common_ZPassVS(IN);
  vert2fragZ_cry OUT = (vert2fragZ_cry)0;
  OUT.HPosition = base.HPosition;
  OUT.ZInfo = base.ZInfo;
#if (%_RT_ALPHATEST || %_RT_DISSOLVE || %PARALLAX_OCCLUSION_MAPPING) && !%TEMP_TERRAIN
  OUT.baseTC = base.baseTC;
#endif
#if %PARALLAX_OCCLUSION_MAPPING
  OUT.viewTS = base.viewTS;
#endif
#if D3D10
 #if !%TEMP_TERRAIN
  OUT.CryNow = base.HPosition;
  OUT.CryBefore = base.HPosition;
  #if %_VT_TYPE || %_VT_TYPE_MODIF
  streamPos cryPos = (streamPos)0;
  streamPos_FromZ(IN, cryPos);
   #if %_RT_INSTANCING_ATTR
  OUT.CryBefore = CryMT_PosBentBefore(g_VS_ViewProjZeroMatr, cryPos, 1.0 / 60, float4(0, 0, 0, 0), false);
   #else
  // AvgFogVolumeContrib carries the instance's PI_BendInfo of 1/60 s before here: CryMT's back end fills it in the
  // z-prepass (the engine adds a time wave to the bending on the CPU, which the shader's time cannot see).
  OUT.CryBefore = CryMT_PosBentBefore(g_VS_ViewProjZeroMatr, cryPos, 1.0 / 60, AvgFogVolumeContrib, true);
   #endif
  #endif
 #endif
#endif
  return OUT;
}

pixout_cryzpass CryMT_ZPassPS(vert2fragZ_cry IN)
{
  vert2fragZ base = (vert2fragZ)0;
  base.HPosition = IN.HPosition;
  base.ZInfo = IN.ZInfo;
#if (%_RT_ALPHATEST || %_RT_DISSOLVE || %PARALLAX_OCCLUSION_MAPPING) && !%TEMP_TERRAIN
  base.baseTC = IN.baseTC;
#endif
#if %PARALLAX_OCCLUSION_MAPPING
  base.viewTS = IN.viewTS;
#endif
  pixout_cryzpass OUT = CryMT_ZPassCore(base);
#if D3D10
 #if !%TEMP_TERRAIN
  OUT.Velocity = float4((IN.CryBefore.xy / IN.CryBefore.w - IN.CryNow.xy / IN.CryNow.w) * float2(0.5, -0.5), 0, 0);
 #endif
#endif
  return OUT;
}
#endif

)";

// DLSS's bias towards the current colour (2026-11-13): water and particles change by themselves (normal maps, reflections,
// animated sprites), which no motion vector follows, so DLSS's history smears or ghosts there. Their pixel shaders keep the
// names the techniques use and wrap the engine's (renamed *Core): the colour as before, and a mask in SV_Target1 that
// CryMT's back end binds (R16F, blended like the colour, red only) and gives DLSS as kBufferTypeBiasCurrentColorHint
// (lerp(history, current, mask)): water 0.4, alpha-blended particles 0.8 by their alpha, additive ones by brightness.
const char* const kWaterMask = R"(// CryMT: the water's pixels in DLSS's bias mask (see the back end).
#if D3D10
struct pixout_crymask
{
  float4 Color : COLOR0;
  float4 Mask  : COLOR1;
};

pixout_crymask WaterPS(v2fWater IN)
{
  pixout c = CryMT_WaterCore(IN);
  pixout_crymask OUT;
  OUT.Color = c.Color;
  OUT.Mask = float4(0.4, 0, 0, c.Color.a);
  return OUT;
}
#else
pixout WaterPS(v2fWater IN)
{
  return CryMT_WaterCore(IN);
}
#endif

)";
const char* const kWaterVolsMask = R"(// CryMT: the rivers' and lakes' pixels in DLSS's bias mask (see the back end).
#if D3D10
struct pixout_crymask
{
  float4 Color : COLOR0;
  float4 Mask  : COLOR1;
};

pixout_crymask WaterSurfacePS(v2fReflect IN)
{
  pixout c = CryMT_WaterVolCore(IN);
  pixout_crymask OUT;
  OUT.Color = c.Color;
  OUT.Mask = float4(0.4, 0, 0, c.Color.a);
  return OUT;
}
#else
pixout WaterSurfacePS(v2fReflect IN)
{
  return CryMT_WaterVolCore(IN);
}
#endif

)";
const char* const kGlassMask = R"(// CryMT: Glass.cfx pixels in DLSS/FSR/TAA reactive/bias mask (see the back end).
#if D3D10
struct pixout_cryglass
{
  float4 Color : COLOR0;
  float4 Mask  : COLOR1;
};

pixout_cryglass GlassPS(vert2FragGeneral IN)
{
  pixout c = CryMT_GlassCore(IN);
  pixout_cryglass OUT;
  OUT.Color = c.Color;
  float a = saturate(c.Color.a);
  float peak = max(c.Color.r, max(c.Color.g, c.Color.b));
  float vis = saturate(max(a * 0.85, peak * a * 1.35));
#if %REFRACTION_MAP
  vis = max(vis, a * (0.35 + saturate(abs(IN.vBinormal.w) * 20.0) * 0.45));
#endif
  float effBias = clamp(vis, 0.0, 0.55);
  OUT.Mask = float4(0.55, 0, 0, saturate(effBias / 0.55));
  return OUT;
}
#else
pixout GlassPS(vert2FragGeneral IN)
{
  return CryMT_GlassCore(IN);
}
#endif

)";
const char* const kGlassFrostedDecl = R"(// CryMT: depth-aware frosted refraction blur (12-tap rotated Vogel disk) and Beer-Lambert absorption for Glass.cfx (%REFRACTION_MAP).
// Uses only Glass.cfx's existing envMapSamplerRefr ($SceneTarget) and sceneDepthSamplerAO_ ($ZTarget): 0 extra samplers/SRVs.
#ifndef CRYMT_GLASS_FROSTED_DECL
#define CRYMT_GLASS_FROSTED_DECL
#if D3D10
half3 CryMT_GlassFrosted(sampler2D refrSamp, sampler2D depthSamp,
                         float2 baseUV, float2 refrUV, float glassZ, float screenW, float2 bumpXY,
                         float frostedAmt, float frostedRange, half3 diffRGB, half tintAmnt,
                         float2 screenSize, float2 nearFarYZ, float isNearest)
{
  float bgZ = tex2Dlod(depthSamp, float4(refrUV, 0, 0)).r * nearFarYZ.x;
  if (bgZ < glassZ)
  {
    refrUV = clamp(baseUV, 0.001, 0.999);
    bgZ = tex2Dlod(depthSamp, float4(refrUV, 0, 0)).r * nearFarYZ.x;
  }
  float thickness = max(bgZ - glassZ, 0.0);
  if (isNearest > 0.5)
    thickness /= max(nearFarYZ.y, 1e-4); // CommonZPass.cfi scales %_RT_NEAREST ZTarget by NearFarClipDist.z (see Methagen.cfx)
  float depthRange = max(frostedRange, 0.01);
  float depthFac = saturate(thickness / depthRange);
  float fAmt = saturate(frostedAmt);
  float radUV = fAmt * lerp(0.35, 1.0, depthFac) * clamp(0.012 / max(screenW, 0.15), 0.002, 0.016);
  float aspectFix = clamp(screenSize.y / max(screenSize.x, 1.0), 0.25, 1.0);
  // Continuous surface-normal phase rotation (no screen-pixel floor() discontinuity -> zero shimmer under DLAA/TAA jitter and zero stipple noise).
  float rot = bumpXY.x * 2.1 + bumpXY.y * 3.4;

  float3 blurSum = tex2Dlod(refrSamp, float4(refrUV, 0, 0)).xyz;
  float wSum = 1.0;
  [unroll] for (int k = 0; k < 12; k++)
  {
    float rNorm2 = (k + 0.5) * (1.0 / 12.0);
    float rNorm = sqrt(rNorm2);
    float theta = k * 2.39996323 + rot;
    float2 tapUV = clamp(refrUV + float2(cos(theta) * aspectFix, sin(theta)) * (radUV * rNorm), 0.001, 0.999);
    float tapZ = tex2Dlod(depthSamp, float4(tapUV, 0, 0)).r * nearFarYZ.x;
    float tapW = (tapZ < glassZ) ? 0.0 : (1.0 - 0.40 * rNorm2);
    blurSum += tex2Dlod(refrSamp, float4(tapUV, 0, 0)).xyz * tapW;
    wSum += tapW;
  }
  float3 blurred = blurSum / wSum;

  // Beer-Lambert absorption over [0 .. FrostedDepthRange], respecting TintAmount=0 -> zero absorption.
  float3 absorb = (1.0 - saturate((float3)diffRGB)) * saturate((float)tintAmnt) * 1.8;
  float3 beerTint = exp(-depthFac * absorb);
  float3 sharpTint = saturate((float3)diffRGB + (1.0 - (float)tintAmnt));
  return (half3)(blurred * lerp(sharpTint, beerTint, fAmt));
}
#endif
#endif

)";
const char* const kParticleMask = R"(// CryMT: the particles' pixels in DLSS's bias mask (see the back end).
#if D3D10
struct pixout_crymask
{
  float4 Color : COLOR0;
  float4 Mask  : COLOR1;
  float Layer  : COLOR2; // one component: the back end tells it from the z-prepass's SV_Target2 by that
};

pixout_crymask CryMT_ParticlePS(v2f IN)
{
  pixout c = CryMT_ParticleCore(IN);
  pixout_crymask OUT;
  OUT.Color = c.Color;
#if %_RT_ALPHABLEND
  OUT.Mask = float4(0.8, 0, 0, c.Color.a);
  float cover = c.Color.a;
#else
  OUT.Mask = float4(saturate(dot(c.Color.rgb, 0.333)) * 0.8, 0, 0, c.Color.a);
  float cover = saturate(dot(c.Color.rgb, 0.333));
#endif
  // The particle layer for the water's SSR (the back end keeps the nearest: MIN): this pixel's depth along the view
  // (metres) where the particle is dense enough to show in a reflection, else far.
  OUT.Layer = cover > 0.2 ? IN.screenProj.w : 65000;
  return OUT;
}
#else
pixout CryMT_ParticlePS(v2f IN)
{
  return CryMT_ParticleCore(IN);
}
#endif

)";

// Exact object motion for DLSS (2026-11-13). The engine's motion blur pass (CommonMotionBlurPass.cfi) places each moving
// object as it was with MotionBlurData = lerp(view x world now, previous view x previous world, f) (renderer FUN_3803AFC0,
// f = r_MotionBlurShutterSpeed x 0.8 / frame time, x min(1, 0.03125 / frame time) with r_MotionBlurFrameTimeScale), so
// its velocity is the move with the camera's, times f, faded with distance ((1 - d / 200)^8) and zeroed under 0.001 of
// the screen. HPosToScreenTC is linear in homogeneous coordinates under D3D10, so the true before is (lerped - (1 - f) x
// now) / f: the vertex shader takes f from AvgFogVolumeContrib (CryMT's setter hook writes x = f, y = -777 in this pass;
// without it the engine's fog value, no mark: nothing) and puts the before into vNormalWS (the engine's pixel shader does
// not read it); the pixel shader writes SV_Target1 = (before - now in screen fractions, distance / far, 1), or (lerped -
// now, distance / far, 0.5) where there was no exact before (instancing: RunMotion divides by the frame's f). Own names:
// the shared shader cache keeps shaders by name.
const char* const kMotionBlurExact = R"(// CryMT: exact object motion for DLSS (see the back end's RunMotion).
#ifndef CRYMT_MOTION_DECL
#define CRYMT_MOTION_DECL
#if D3D10
struct pixout_crymb
{
  float4 Color  : COLOR0;
  float4 Motion : COLOR1;
};
#endif

vert2fragMotionBlur CryMT_MotionBlurPassVS(app2vertMotionBlur IN)
{
  return Common_MotionBlurPassVS(IN);
}

#if D3D10
pixout_crymb CryMT_MotionBlurPassPS(vert2fragMotionBlur IN)
{
  pixout c = Common_MotionBlurPassPS(IN);
  pixout_crymb OUT;
  OUT.Color = c.Color;
  float2 cryNow = IN.vVelocity.xy / IN.vVelocity.w;
  const float cryWOff = (IN.baseTC.w < -0.5) ? 2.0 : 0.0;
  if (IN.vNormalWS.w > 1e-6)
    OUT.Motion = float4(IN.vNormalWS.xy / IN.vNormalWS.w - cryNow, IN.baseTC.z, 1.0 + cryWOff);
  else
    OUT.Motion = float4(IN.vVelocityPrev.xy / IN.vVelocityPrev.w - cryNow, IN.baseTC.z, 0.5 + cryWOff);
  return OUT;
}
#else
pixout CryMT_MotionBlurPassPS(vert2fragMotionBlur IN)
{
  return Common_MotionBlurPassPS(IN);
}
#endif
#endif

)";

// Pos_VS_General with the vertex bent as fTimeShift seconds before (ModificatorVT.cfi, before Pos_VS_Terrain).
const char* const kBendBefore = R"(// CryMT (motion vectors): Pos_VS_General with the vertex bent as fTimeShift seconds before (the shader's own waves) and,
// with bBendBefore, the instance's main bending as the CPU had it then (vBendBefore).
#ifndef CRYMT_BENDBEFORE_DECL
#define CRYMT_BENDBEFORE_DECL
float4 CryMT_PosBentBefore(float4x4 VPMatrix, inout streamPos IN, float fTimeShift, float4 vBendBefore, bool bBendBefore)
{
#if %_RT_OBJ_IDENTITY
  VPMatrix = g_VS_ViewProjMatr;
#endif
#if %_RT_SKELETON_SSD
  #if MESH_SHORT_POS
    IN.Position.xyz *= MeshScale.xyz;
  #endif
#endif
  Matrix_Inst_General(IN);
  return _pos_Modificators(VPMatrix, IN.InstMatrix, IN, true, false, fTimeShift, vBendBefore, bBendBefore);
}
#endif

)";

const char* const kWaterFluidDecl = R"(#ifndef CRYMT_WATER_FLUID_DECL
#define CRYMT_WATER_FLUID_DECL
#if D3D10
sampler2D CryMT_WaterFluidSampler = sampler_state
{
  Texture = Textures/CryMT/vfogp.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

// Interactive ocean ripples, velocity/vortices, GPU JFA SDF & 2-layer dynamic foam from CryMT's 512x2053 RGBA16F sliding grid
// (y=0..511: nx, ny, foamTrail, h/debug; y=512: clamp; y=513..1024: u, v, foamCore, smoothDepth/obsStatic;
//  y=1025: clamp; y=1026..1537: comp, wetSmooth, terrDepth, shoreSDF; y=1538: clamp;
//  y=1539..2050: shoreN.x, shoreN.y, obsSDF, divVis; y=2051: clamp; y=2052: meta).
half4 CryMT_WaterFluid(float3 posFromEye, out half outDebugMode)
{
  outDebugMode = 0;
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return 0;
  float4 meta1 = tex2Dlod(CryMT_WaterFluidSampler, float4(6.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float4 meta7 = tex2Dlod(CryMT_WaterFluidSampler, float4(30.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  outDebugMode = meta1.z;
  float2 uv = (posFromEye.xy - meta0.xy - meta7.xy) * meta0.z;
  if (any(uv <= 0.002) || any(uv >= 0.998))
    return 0;
  float2 suv = float2(uv.x, (uv.y * 511.0 + 0.5) / 2053.0);
  return tex2Dlod(CryMT_WaterFluidSampler, float4(suv, 0, 0));
}

half4 CryMT_WaterFluidFlow(float3 posFromEye, out half outTime)
{
  outTime = 0;
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return 0;
  float4 meta5 = tex2Dlod(CryMT_WaterFluidSampler, float4(22.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float4 meta7 = tex2Dlod(CryMT_WaterFluidSampler, float4(30.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  outTime = meta5.z + meta5.x + meta5.y;
  float2 uv = (posFromEye.xy - meta0.xy - meta7.xy) * meta0.z;
  if (any(uv <= 0.002) || any(uv >= 0.998))
    return 0;
  float2 suv = float2(uv.x, (uv.y * 511.0 + 513.5) / 2053.0);
  return tex2Dlod(CryMT_WaterFluidSampler, float4(suv, 0, 0));
}

half4 CryMT_WaterFluidAux(float3 posFromEye)
{
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return 0;
  float4 meta7 = tex2Dlod(CryMT_WaterFluidSampler, float4(30.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float2 uv = (posFromEye.xy - meta0.xy - meta7.xy) * meta0.z;
  if (any(uv <= 0.002) || any(uv >= 0.998))
    return 0;
  float2 suv = float2(uv.x, (uv.y * 511.0 + 1026.5) / 2053.0);
  return tex2Dlod(CryMT_WaterFluidSampler, float4(suv, 0, 0));
}

half4 CryMT_WaterFluidSdf(float3 posFromEye)
{
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return half4(0, 0, 24.0, 0);
  float4 meta7 = tex2Dlod(CryMT_WaterFluidSampler, float4(30.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float2 uv = (posFromEye.xy - meta0.xy - meta7.xy) * meta0.z;
  if (any(uv <= 0.002) || any(uv >= 0.998))
    return half4(0, 0, 24.0, 0);
  float2 suv = float2(uv.x, (uv.y * 511.0 + 1539.5) / 2053.0);
  return tex2Dlod(CryMT_WaterFluidSampler, float4(suv, 0, 0));
}

void CryMT_WaterFluidSampleAll(float3 posFromEye, out half4 outTop, out half4 outFlow, out half4 outAux, out half4 outSdf,
                               out half outDbg, out half outWind, out half outFade, out float outTime, out float2 outUv, out float outGridScale)
{
  outTop = 0;
  outFlow = 0;
  outAux = 0;
  outSdf = half4(0, 0, 24.0, 0);
  outDbg = 0;
  outWind = 4.0;
  outFade = 0;
  outTime = 0;
  outUv = 0;
  outGridScale = 0;
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w >= 4243.5 && meta0.w <= 4244.5)
  {
    float4 meta1 = tex2Dlod(CryMT_WaterFluidSampler, float4(6.0 / 512.0, 2052.5 / 2053.0, 0, 0));
    float4 meta2 = tex2Dlod(CryMT_WaterFluidSampler, float4(10.0 / 512.0, 2052.5 / 2053.0, 0, 0));
    float4 meta5 = tex2Dlod(CryMT_WaterFluidSampler, float4(22.0 / 512.0, 2052.5 / 2053.0, 0, 0));
    float4 meta7 = tex2Dlod(CryMT_WaterFluidSampler, float4(30.0 / 512.0, 2052.5 / 2053.0, 0, 0));
    outDbg = meta1.z;
    outWind = meta2.z;
    outTime = meta5.z + meta5.x + meta5.y;
    outGridScale = meta0.z;
    float2 uv = (posFromEye.xy - meta0.xy - meta7.xy) * meta0.z;
    outUv = uv;
    if (all(uv > 0.002) && all(uv < 0.998))
    {
      float d = length((uv - 0.5) * 2.0);
      outFade = smoothstep(0.96, 0.55, d);
      outTop  = tex2Dlod(CryMT_WaterFluidSampler, float4(uv.x, (uv.y * 511.0 +    0.5) / 2053.0, 0, 0));
      outFlow = tex2Dlod(CryMT_WaterFluidSampler, float4(uv.x, (uv.y * 511.0 +  513.5) / 2053.0, 0, 0));
      outAux  = tex2Dlod(CryMT_WaterFluidSampler, float4(uv.x, (uv.y * 511.0 + 1026.5) / 2053.0, 0, 0));
      outSdf  = tex2Dlod(CryMT_WaterFluidSampler, float4(uv.x, (uv.y * 511.0 + 1539.5) / 2053.0, 0, 0));
    }
  }
}

void CryMT_WaterFluidSampleAtUv(float2 uv, half dbg, out half4 outTop, out half4 outFlow, out half4 outAux, out half4 outSdf, out half outFade)
{
  outTop = 0;
  outFlow = 0;
  outAux = 0;
  outSdf = half4(0, 0, 24.0, 0);
  outFade = 0;
  if (dbg > 0.5 && all(uv > 0.002) && all(uv < 0.998))
  {
    outFade = smoothstep(0.96, 0.55, length((uv - 0.5) * 2.0));
    outTop  = tex2Dlod(CryMT_WaterFluidSampler, float4(uv.x, (uv.y * 511.0 +    0.5) / 2053.0, 0, 0));
    outFlow = tex2Dlod(CryMT_WaterFluidSampler, float4(uv.x, (uv.y * 511.0 +  513.5) / 2053.0, 0, 0));
    outAux  = tex2Dlod(CryMT_WaterFluidSampler, float4(uv.x, (uv.y * 511.0 + 1026.5) / 2053.0, 0, 0));
    outSdf  = tex2Dlod(CryMT_WaterFluidSampler, float4(uv.x, (uv.y * 511.0 + 1539.5) / 2053.0, 0, 0));
  }
}

half CryMT_SampleObsSdfAtUv(float2 uv)
{
  if (any(uv <= 0.002) || any(uv >= 0.998))
    return 24.0;
  return tex2Dlod(CryMT_WaterFluidSampler, float4(uv.x, (uv.y * 511.0 + 1539.5) / 2053.0, 0, 0)).z;
}

half4 CryMT_FoamStoch3(sampler2D smp, float2 uv, float2 dux, float2 duy)
{
  float2 uvS = float2(uv.x - 0.57735027 * uv.y, 1.15470054 * uv.y) * 1.7320508;
  float2 v0 = floor(uvS);
  float2 f = uvS - v0;
  float2 v1 = v0 + float2(1.0, 0.0);
  float2 v2 = v0 + float2(0.0, 1.0);
  float3 b = float3(1.0 - f.x - f.y, f.x, f.y);
  if (f.x + f.y > 1.0)
  {
    v0 = v0 + float2(1.0, 1.0);
    b = float3(f.x + f.y - 1.0, 1.0 - f.y, 1.0 - f.x);
  }
  float3 p0 = frac(v0.xyx * float3(0.1031, 0.1030, 0.0973)); p0 += dot(p0, p0.yzx + 33.33);
  float3 p1 = frac(v1.xyx * float3(0.1031, 0.1030, 0.0973)); p1 += dot(p1, p1.yzx + 33.33);
  float3 p2 = frac(v2.xyx * float3(0.1031, 0.1030, 0.0973)); p2 += dot(p2, p2.yzx + 33.33);
  half4 s0 = tex2Dgrad(smp, uv + frac((p0.xx + p0.yz) * p0.zy), dux, duy);
  half4 s1 = tex2Dgrad(smp, uv + frac((p1.xx + p1.yz) * p1.zy), dux, duy);
  half4 s2 = tex2Dgrad(smp, uv + frac((p2.xx + p2.yz) * p2.zy), dux, duy);
  half4 mixVal = s0 * b.x + s1 * b.y + s2 * b.z;
  half wSum = max(sqrt(dot(b, b)), 0.50);
  mixVal.r = saturate(0.5 + (mixVal.r - 0.5) / wSum);
  mixVal.gb = saturate(0.5 + (mixVal.gb - 0.5) / lerp(1.0, wSum, 0.55));
  mixVal.a = saturate(0.42 + (mixVal.a - 0.42) / max(wSum, 0.55));
  return mixVal;
}

half CryMT_WaterWetNoise(float3 posFromEye)
{
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return 0.5;
  float4 meta2 = tex2Dlod(CryMT_WaterFluidSampler, float4(10.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float4 meta6 = tex2Dlod(CryMT_WaterFluidSampler, float4(26.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float2 wp = posFromEye.xy + meta6.xy + meta2.xy + meta6.zw;
  half n1 = sin(wp.x * 3.1 + sin(wp.y * 2.3)) * 0.5 + cos(wp.y * 3.7 + cos(wp.x * 2.7)) * 0.5;
  half n2 = sin((wp.x + wp.y) * 1.15) * cos((wp.x - wp.y) * 1.35);
  return saturate(0.5 + n1 * 0.28 + n2 * 0.22);
}

half CryMT_WaterWind()
{
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return 4.0;
  float4 meta2 = tex2Dlod(CryMT_WaterFluidSampler, float4(10.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  return meta2.z;
}

half CryMT_WaterFluidFade(float3 posFromEye)
{
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return 0;
  float4 meta7 = tex2Dlod(CryMT_WaterFluidSampler, float4(30.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float2 uv = (posFromEye.xy - meta0.xy - meta7.xy) * meta0.z;
  if (any(uv <= 0.002) || any(uv >= 0.998))
    return 0;
  float d = length((uv - 0.5) * 2.0);
  return smoothstep(0.96, 0.55, d);
}

half CryMT_WaterWetFade(float3 posFromEye)
{
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return 0;
  float4 meta7 = tex2Dlod(CryMT_WaterFluidSampler, float4(30.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float2 uv = (posFromEye.xy - meta0.xy - meta7.xy) * meta0.z;
  if (any(uv <= 0.002) || any(uv >= 0.998))
    return 0;
  float d = length((uv - 0.5) * 2.0);
  return smoothstep(0.94, 0.50, d);
}

float CryMT_WaterOceanRelZ(out half outActive)
{
  outActive = 0;
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return -1e5;
  float4 meta2 = tex2Dlod(CryMT_WaterFluidSampler, float4(10.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  outActive = 1;
  return meta2.w;
}

float CryMT_WaterTime()
{
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return 0;
  float4 meta5 = tex2Dlod(CryMT_WaterFluidSampler, float4(22.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  return meta5.z + meta5.x + meta5.y;
}

float CryMT_WaterNearRelZ()
{
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return -1e5;
  float4 meta7 = tex2Dlod(CryMT_WaterFluidSampler, float4(30.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  return meta7.z;
}

float2 CryMT_WaterWorldXY(float3 posFromEye)
{
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return posFromEye.xy;
  float4 meta2 = tex2Dlod(CryMT_WaterFluidSampler, float4(10.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float4 meta6 = tex2Dlod(CryMT_WaterFluidSampler, float4(26.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  return posFromEye.xy + meta6.xy + meta2.xy + meta6.zw;
}

void CryMT_BubbleLayerFast(float2 p, float t, float rad, out half outEdge, out half outHole, out half2 outNorm)
{
  float2 i = floor(p);
  float2 f = frac(p) - 0.5;
  float3 p3 = frac(float3(i.xyx) * float3(0.1031, 0.1030, 0.0973));
  p3 += dot(p3, p3.yzx + 33.33);
  float2 h2 = frac((p3.xx + p3.yz) * p3.zy);
  float ph = frac(t * 0.35 + h2.x + h2.y * 0.5);
  float lifeFade = 4.0 * ph * (1.0 - ph);
  float2 diff = f - (h2 - 0.5) * 0.32;
  float d = length(diff);
  outEdge = smoothstep(rad * 0.42, rad * 0.85, d) * smoothstep(rad * 1.15, rad * 0.85, d) * lifeFade;
  outHole = smoothstep(rad * 0.78, rad * 0.15, d) * lifeFade;
  outNorm = diff / max(d, 0.05) * lifeFade;
}

half4 CryMT_FoamBubbles(float2 uvWorld, float t)
{
  half e0 = 0, h0 = 0;
  half2 n0 = 0;
  CryMT_BubbleLayerFast(uvWorld * 30.0, t, 0.32, e0, h0, n0);
  return half4(saturate(e0 * 1.15), saturate(h0 * 0.90), clamp(n0 * 0.85, -1.0, 1.0));
}

half CryMT_SandNoise(float2 p)
{
  float2 i = floor(p);
  float2 f = p - i;
  f = f * f * (3.0 - 2.0 * f);
  float4 h = frac(float4(i.x, i.x + 1.0, i.x, i.x + 1.0) * 0.1031 + float4(i.y, i.y, i.y + 1.0, i.y + 1.0) * 0.11369);
  h += h * (h + 33.33);
  h = frac(h * (h + 19.19));
  return lerp(lerp(h.x, h.y, f.x), lerp(h.z, h.w, f.x), f.y);
}

half CryMT_EvalSandStreakPhase(float2 p, float2 backDir, float2 backPerp)
{
  float u = dot(p, backDir);
  float v = dot(p, backPerp);
  float vW = v + (CryMT_SandNoise(float2(u * 0.85, v * 1.15)) - 0.5) * 0.55 + sin(u * 2.4 + v * 1.1) * 0.10;
  half nStrand = CryMT_SandNoise(float2(u * 0.72, vW * 4.2));
  half strand = pow(saturate(1.0 - abs(nStrand * 2.0 - 1.0)), 4.5);
  half broken = smoothstep(0.32, 0.76, CryMT_SandNoise(float2(u * 1.55 + 2.3, vW * 2.1)));
  return strand * broken;
}

half CryMT_SandBackStreaks(float3 posFromEye, half wetSmooth, half wetFade, float depth, half swashVel)
{
  return 0;
}

struct CryMT_SwashEval
{
  float breakerZ;
  float breakerSlope;
  float breakerFront;
  float breakerFoam;
  float breakerCurl;
  float swashThick;
  float swashCover;
  float swashMeshCover;
  float behindFront;
  float swashVel;
  float swashEdgeFoam;
  float swashTailFoam;
  float swashCollide;
  float obsSplashFoam;
  float wetDark;
  float wetSheen;
};

float CryMT_SwashEnv(float u)
{
  float rise = smoothstep(0.0, 0.30, u);
  float fall = 1.0 - smoothstep(0.30, 0.88, u);
  return (u < 0.30) ? (1.0 - (1.0 - rise) * (1.0 - rise)) : (fall * fall * (3.0 - 2.0 * fall));
}

CryMT_SwashEval CryMT_EvalSwashCore(float3 posFromEye, float shoreDist, float obsSdf, float obsWindward, half dbgMode, bool evalWet)
{
  CryMT_SwashEval r = (CryMT_SwashEval)0;
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return r;
  float4 meta1 = tex2Dlod(CryMT_WaterFluidSampler, float4(6.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  half effDbg = (dbgMode > 0.5) ? dbgMode : meta1.z;
  if (effDbg <= 0.5 || effDbg >= 2.5)
    return r;
  float4 meta2 = tex2Dlod(CryMT_WaterFluidSampler, float4(10.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float4 meta3 = tex2Dlod(CryMT_WaterFluidSampler, float4(14.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float4 meta5 = tex2Dlod(CryMT_WaterFluidSampler, float4(22.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float4 meta6 = tex2Dlod(CryMT_WaterFluidSampler, float4(26.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float t = meta5.z + meta5.x + meta5.y;
  float2 worldXY = posFromEye.xy + meta6.xy + meta2.xy + meta6.zw;
  float effWs = max(meta3.z, 0.0);
  float effSpd = meta3.w;

  float swScale = (effWs > 0.001) ? min(pow(effWs, 0.35) * 1.48, 1.32) : 0.0;
  swScale *= (effDbg > 1.5 && effDbg < 2.5) ? 1.15 : 1.0;
  if (swScale <= 1e-4)
  {
    if (evalWet)
      r.wetDark = smoothstep(-0.20, 0.05, shoreDist) * 0.45;
    return r;
  }

  float spdS = clamp(effSpd, 0.35, 2.0);
  float sC = clamp(shoreDist, -6.5, 28.0);
  float sPhase = 0.48 * sC + (0.36 * 4.5) * atan((sC - 2.0) / 4.5);
  float dsPhase = 0.48 + 0.36 / (1.0 + ((sC - 2.0) / 4.5) * ((sC - 2.0) / 4.5));

  float wWarp1 = sin(worldXY.x * 0.14 + worldXY.y * 0.11) * 0.72 + cos(worldXY.x * 0.09 - worldXY.y * 0.16) * 0.52;
  float wWarp2 = sin(worldXY.x * 0.31 - worldXY.y * 0.27 + 1.4) * 0.22;
  float obsShadow = saturate(-obsWindward) * smoothstep(3.2, 0.35, obsSdf);
  float obsAtten = 1.0 - 0.55 * obsShadow;
  float obsPhaseDelay = 0.65 * obsShadow;
  float obsImpact = saturate(obsWindward) * smoothstep(2.4, 0.25, obsSdf);
  float alongBreak = smoothstep(0.18, 0.82, 0.5 + 0.5 * sin(worldXY.x * 0.23 - worldXY.y * 0.19 + t * 0.35) * cos(worldXY.x * 0.11 + worldXY.y * 0.29 - t * 0.14));

  float pktSpace1 = sin(worldXY.x * 0.083 + worldXY.y * 0.067 - t * (0.11 * spdS));
  float pktSpace2 = cos(worldXY.x * 0.059 - worldXY.y * 0.091 + t * (0.073 * spdS) + 1.1);
  float pktLocal  = 0.5 + 0.5 * (pktSpace1 * 0.58 + pktSpace2 * 0.42);
  float phaseDriftA = sin(t * (0.16 * spdS) + worldXY.x * 0.055 - worldXY.y * 0.048) * 0.48
                    + cos(t * (0.097 * spdS) - worldXY.x * 0.037 - worldXY.y * 0.062) * 0.32;
  float phaseDriftB = cos(t * (0.123 * spdS) - worldXY.x * 0.049 + worldXY.y * 0.058 + 1.4) * 0.44
                    + sin(t * (0.083 * spdS) + worldXY.x * 0.061 + worldXY.y * 0.033) * 0.28;
  float alongA = wWarp1 * 0.55 + wWarp2 * 0.30 + phaseDriftA - obsPhaseDelay;
  float alongB = (sin(worldXY.x * 0.12 - worldXY.y * 0.17 + 2.1) * 0.62 + cos(worldXY.x * 0.19 + worldXY.y * 0.11) * 0.44) * 0.55 + phaseDriftB - obsPhaseDelay * 0.8;
  float alongC = sin(worldXY.x * 0.27 + worldXY.y * 0.23 - 0.7) * 0.32 - obsPhaseDelay * 0.5;
  float pktTimeA = 0.5 + 0.5 * (sin(t * (0.29 * spdS) - alongA * 0.45) * 0.55 + sin(t * (0.173 * spdS) + 2.3 + pktSpace2 * 0.8) * 0.45);
  float pktTimeB = 0.5 + 0.5 * (sin(t * (0.213 * spdS) + 1.9 - alongB * 0.40) * 0.55 + cos(t * (0.131 * spdS) - 0.7 + pktSpace1 * 0.9) * 0.45);
  float surgeRaw = saturate(0.5 + 0.5 * sin(t * (0.314 * spdS) + pktSpace1 * 1.1)) *
                   saturate(0.5 + 0.5 * sin(t * (0.197 * spdS) + 2.4 - pktSpace2 * 1.3));
  float ninthWave = pow(surgeRaw, 2.2);

  float ampShoal = lerp(0.36, 0.56, smoothstep(16.0, 3.0, shoreDist)) * lerp(0.65, 1.0, smoothstep(-1.2, 2.5, shoreDist));
  float ampRunup = smoothstep(-6.5, 0.6, shoreDist);
  float echelonEnv = ampShoal * ampRunup * smoothstep(20.5, 11.5, shoreDist);
  float skew = lerp(0.18, 0.44, smoothstep(14.0, 2.0, shoreDist)) * smoothstep(-4.5, 0.2, shoreDist);
  float crestPow = lerp(1.85, 2.35, smoothstep(9.0, 1.8, shoreDist));
  float troughDepth = lerp(0.30, 0.10, smoothstep(6.5, 0.4, shoreDist));

  // Train A (~8.0s asymmetric shoaling/breaking roller + uprush)
  float omegaA = 0.785 * spdS;
  float setAmpA = clamp(lerp(0.42, 1.18, pktTimeA * 0.62 + pktLocal * 0.38) + ninthWave * 0.26, 0.40, 1.40);
  float phA = sPhase * 1.00 + t * omegaA + alongA;
  float wA, cA;
  sincos(phA + skew * sin(phA), wA, cA);
  float dwDphA = cA * (1.0 + skew * cos(phA));
  float u01A = saturate(wA * 0.5 + 0.5);
  float crestA = pow(u01A, crestPow);
  float profA = lerp(-troughDepth, 1.0, crestA);
  float dProfDsA = (1.0 + troughDepth) * crestPow * pow(max(u01A, 1e-4), crestPow - 1.0) * 0.5 * dwDphA * 1.00 * dsPhase;
  float frontSteepA = saturate((dwDphA - 0.18) * 1.15) * smoothstep(0.46, 0.90, crestA);
  float rollerCrestA = smoothstep(0.68, 0.96, crestA) * smoothstep(4.2, 0.6, shoreDist) * smoothstep(-2.0, 0.0, shoreDist);
  float velA = lerp(-1.55 * smoothstep(5.0, -0.5, shoreDist), 2.85, crestA) * smoothstep(-3.6, 0.2, shoreDist);

  // Train B (~11.8s interference wave set)
  float omegaB = 0.532 * spdS;
  float setAmpB = clamp(lerp(0.40, 1.12, pktTimeB * 0.60 + pktLocal * 0.40) + ninthWave * 0.24, 0.38, 1.36);
  float phB = sPhase * 0.74 + t * omegaB + alongB + 1.37;
  float wB, cB;
  sincos(phB + skew * 0.85 * sin(phB), wB, cB);
  float dwDphB = cB * (1.0 + skew * 0.85 * cos(phB));
  float u01B = saturate(wB * 0.5 + 0.5);
  float crestB = pow(u01B, crestPow);
  float profB = lerp(-troughDepth, 1.0, crestB);
  float dProfDsB = (1.0 + troughDepth) * crestPow * pow(max(u01B, 1e-4), crestPow - 1.0) * 0.5 * dwDphB * 0.74 * dsPhase;
  float frontSteepB = saturate((dwDphB - 0.18) * 1.15) * smoothstep(0.46, 0.90, crestB);
  float rollerCrestB = smoothstep(0.68, 0.96, crestB) * smoothstep(4.2, 0.6, shoreDist) * smoothstep(-2.0, 0.0, shoreDist);
  float velB = lerp(-1.55 * smoothstep(5.0, -0.5, shoreDist), 2.85, crestB) * smoothstep(-3.6, 0.2, shoreDist);

  // Train C (~4.1s short secondary chop, faded near beach)
  float trainCFade = smoothstep(1.5, 5.5, shoreDist);
  float omegaC = 1.53 * spdS;
  float phC = sPhase * 1.30 + t * omegaC + alongC + 2.71;
  float wC, cC;
  sincos(phC + skew * 0.65 * sin(phC), wC, cC);
  float dwDphC = cC * (1.0 + skew * 0.65 * cos(phC));
  float u01C = saturate(wC * 0.5 + 0.5);
  float crestC = pow(u01C, crestPow);
  float profC = lerp(-troughDepth, 1.0, crestC);
  float dProfDsC = (1.0 + troughDepth) * crestPow * pow(max(u01C, 1e-4), crestPow - 1.0) * 0.5 * dwDphC * 1.30 * dsPhase;

  float colAB = saturate(dwDphA * 1.2) * saturate(-dwDphB * 1.2) * smoothstep(0.25, 0.75, crestA) * smoothstep(5.0, -2.5, shoreDist);
  float colBA = saturate(dwDphB * 1.2) * saturate(-dwDphA * 1.2) * smoothstep(0.25, 0.75, crestB) * smoothstep(5.0, -2.5, shoreDist);
  r.swashCollide = saturate((colAB + colBA) * 1.45) * smoothstep(5.0, 0.5, shoreDist) * smoothstep(-3.2, -0.3, shoreDist) * saturate(swScale);

  float obsLift = obsImpact * (0.16 * swScale * (0.45 + 0.55 * max(frontSteepA, frontSteepB))) * smoothstep(8.0, 0.0, shoreDist);
  float collideLift = 0.06 * r.swashCollide;
  r.breakerZ = clamp(echelonEnv * swScale * (profA * 0.68 * setAmpA + profB * 0.38 * setAmpB + profC * 0.14 * trainCFade) * obsAtten + obsLift + collideLift, -0.28, 0.78);
  r.breakerSlope = clamp(echelonEnv * swScale * (dProfDsA * 0.68 * setAmpA + dProfDsB * 0.38 * setAmpB + dProfDsC * 0.14 * trainCFade) * obsAtten, -0.68, 0.68);

  float rollerZone = smoothstep(8.0, 2.5, shoreDist) * smoothstep(-2.8, 0.2, shoreDist);
  r.breakerFront = saturate(((frontSteepA * 1.15 + rollerCrestA * 0.72) * 0.85 + (frontSteepB * 1.15 + rollerCrestB * 0.72) * 0.50 + saturate(dwDphC - 0.25) * crestC * 0.22 * trainCFade) * rollerZone * obsAtten * lerp(0.45, 1.15, alongBreak) * saturate(swScale) + obsImpact * 0.48);
  r.breakerFoam = saturate(r.breakerFront * smoothstep(5.5, 1.0, shoreDist) * smoothstep(-0.75, 0.35, shoreDist) + r.swashCollide * 0.70);

  float curlBand = smoothstep(9.0, 3.5, shoreDist) * smoothstep(1.8, 3.5, shoreDist);
  r.breakerCurl = clamp((crestA * saturate(0.35 + dwDphA * 0.65) * 0.72 * setAmpA + crestB * saturate(0.35 + dwDphB * 0.65) * 0.42 * setAmpB) * echelonEnv * swScale * 0.58 * curlBand * obsAtten, 0.0, 0.24);

  r.swashVel = clamp((velA * 0.65 * setAmpA + velB * 0.40 * setAmpB) * obsAtten * saturate(swScale), -2.6, 3.4);
  r.swashCover = smoothstep(4.0, -2.5, shoreDist) * saturate(swScale);
  r.swashMeshCover = r.swashCover;
  r.obsSplashFoam = obsImpact * saturate(0.35 + 0.65 * max(r.breakerFront, saturate(abs(r.swashVel) * 0.45))) * smoothstep(7.5, 0.0, shoreDist) * saturate(swScale * 1.15);

  if (evalWet)
  {
    float edgeCurve = wWarp1 * 0.25 + wWarp2 * 0.12;
    float maxReachCap = 2.65 * swScale * 1.20 * obsAtten + 0.35;
    r.wetDark = smoothstep(-maxReachCap - 0.55 + edgeCurve, -maxReachCap + 0.25 + edgeCurve, shoreDist);

    float wA1, wA2, wA3, wB1, wB2, wB3, cTmp;
    float pA1 = phA - 0.6 * omegaA; sincos(pA1 + skew * sin(pA1), wA1, cTmp);
    float pA2 = phA - 1.4 * omegaA; sincos(pA2 + skew * sin(pA2), wA2, cTmp);
    float pA3 = phA - 2.3 * omegaA; sincos(pA3 + skew * sin(pA3), wA3, cTmp);
    float pB1 = phB - 0.6 * omegaB; sincos(pB1 + skew * 0.85 * sin(pB1), wB1, cTmp);
    float pB2 = phB - 1.4 * omegaB; sincos(pB2 + skew * 0.85 * sin(pB2), wB2, cTmp);
    float pB3 = phB - 2.3 * omegaB; sincos(pB3 + skew * 0.85 * sin(pB3), wB3, cTmp);
    float lagA = max(max(crestA * 1.00, pow(saturate(wA1 * 0.5 + 0.5), crestPow) * 0.72),
                     max(pow(saturate(wA2 * 0.5 + 0.5), crestPow) * 0.44, pow(saturate(wA3 * 0.5 + 0.5), crestPow) * 0.20));
    float lagB = max(max(crestB * 1.00, pow(saturate(wB1 * 0.5 + 0.5), crestPow) * 0.72),
                     max(pow(saturate(wB2 * 0.5 + 0.5), crestPow) * 0.44, pow(saturate(wB3 * 0.5 + 0.5), crestPow) * 0.20));
    float reachMask = smoothstep(maxReachCap + 0.25, maxReachCap - 0.65, -shoreDist) * smoothstep(0.45, -0.05, shoreDist);
    float wsRaw = saturate(max(lagA, lagB * 0.90)) * reachMask * saturate(swScale * 1.15);
    r.wetSheen = wsRaw * wsRaw * (3.0 - 2.0 * wsRaw);
  }
  return r;
}

CryMT_SwashEval CryMT_EvalSwash(float3 posFromEye, float shoreDist, float obsSdf, float obsWindward, half dbgMode)
{
  return CryMT_EvalSwashCore(posFromEye, shoreDist, obsSdf, obsWindward, dbgMode, true);
}

struct CryMT_WaveEval
{
  float3 disp;
  float2 grad;
  float  crest;
  float  frontSlope;
  float2 rippleGrad;
};

CryMT_WaveEval CryMT_EvalOceanWaves(float2 worldXY, float t, float2 shoreVec, float shoreDist, float simFade, float distCam, half dbgMode)
{
  CryMT_WaveEval r;
  r.disp = 0;
  r.grad = 0;
  r.crest = 0;
  r.frontSlope = 0;
  r.rippleGrad = 0;

  float4 meta2 = tex2Dlod(CryMT_WaterFluidSampler, float4(10.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float4 meta3 = tex2Dlod(CryMT_WaterFluidSampler, float4(14.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float4 meta4 = tex2Dlod(CryMT_WaterFluidSampler, float4(18.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float2 windDir = (dot(meta3.xy, meta3.xy) > 1e-4) ? normalize(meta3.xy) : float2(0.78, 0.62);
  float effWs = max(meta3.z, 0.0);
  float effSpd = meta3.w;
  float effAmt = meta4.x;

  float baseAmp = (effWs > 0.001) ? min(pow(effWs, 0.38) * 0.41 + max(effWs - 0.8, 0.0) * 0.26, 0.65) : 0.0;
  baseAmp *= (dbgMode > 1.5 && dbgMode < 2.5) ? 1.18 : 1.0;
  if (baseAmp <= 1e-4)
    return r;

  float freqS = lerp(0.82, 1.18, saturate((effAmt - 0.8) / 2.6));
  float spdS = clamp(effSpd, 0.25, 2.2);

  float2 windPerp = float2(-windDir.y, windDir.x);

  float sDist = lerp(40.0, shoreDist, simFade);
  float shoreLen = length(shoreVec);

  float uMain = dot(worldXY, windDir);
  float vMain = dot(worldXY, windPerp);
  float setWave = 0.5 + 0.5 * sin(uMain * 0.044 - t * (0.34 * spdS) + sin(vMain * 0.028) * 1.3);
  float setEnv = lerp(0.42, 1.38, setWave * setWave);

  float depthAtten = smoothstep(2.5, 11.0, sDist);
  float crestAcc = 0.0;

  static const float kK[4] = {0.34, 0.56, 0.88, 1.48};
  static const float kAng[4] = {0.0, 0.384, -0.489, 0.244};
  static const float kSteepCap[4] = {0.22, 0.18, 0.14, 0.10};

  float ampWeights[4];
  ampWeights[0] = 0.44 * setEnv;
  ampWeights[1] = 0.27 * lerp(0.70, 1.15, setWave);
  ampWeights[2] = 0.17 * smoothstep(260.0, 70.0, distCam);
  ampWeights[3] = 0.10 * smoothstep(140.0, 35.0, distCam);

  [unroll] for (int i = 0; i < 4; i++)
  {
    float sA, cA;
    sincos(kAng[i], sA, cA);
    float2 d = windDir * cA + windPerp * sA;
    float k = kK[i] * freqS;
    float omega = sqrt(9.81 * k) * spdS;
    float A = baseAmp * ampWeights[i] * depthAtten;
    float H = min(kSteepCap[i] / k, A * 1.45);
    float ph = dot(worldXY, d) * k - t * omega + (float)i * 1.37;
    float sPh, cPh;
    sincos(ph, sPh, cPh);
    r.disp.xy += d * (H * cPh);
    r.disp.z += A * sPh;
    r.grad += d * (A * k * cPh) / max(1.0 - H * k * sPh, 0.35);
    crestAcc += max(sPh, 0.0) * ampWeights[i];
  }

  r.crest = saturate(crestAcc * 1.05 * depthAtten);
  float slopeMag = length(r.grad);
  float windBoost = lerp(0.85, 1.30, saturate(max(meta2.z, 0.0) * 0.10 + max(effWs - 0.4, 0.0) * 0.30));
  float groupBoost = lerp(0.78, 1.25, smoothstep(0.65, 1.30, setEnv));
  r.frontSlope = saturate((slopeMag - 0.16) * 2.4 * windBoost * groupBoost) * smoothstep(0.32, 0.82, r.crest) * smoothstep(0.08, 0.45, baseAmp);

  // Secondary high-frequency crest capillary ripples
  float ripEnv = smoothstep(0.01, 0.14, baseAmp) * smoothstep(65.0, 12.0, distCam);
  if (ripEnv > 1e-4)
  {
    float2 rd1 = windDir * 0.848 + windPerp * 0.530;
    float2 rd2 = windDir * 0.829 - windPerp * 0.559;
    float rp1 = dot(worldXY, rd1) * 3.8 - t * (2.8 * spdS);
    float rp2 = dot(worldXY, rd2) * 5.4 - t * (3.5 * spdS);
    r.rippleGrad = (rd1 * cos(rp1) * 0.65 + rd2 * cos(rp2) * 0.45) * ripEnv;
  }

  return r;
}

half2 CryMT_ObjWetFactor(float3 posFromEye, float3 worldNormal)
{
  half wAct = 0;
  float oceanRelZ = CryMT_WaterOceanRelZ(wAct);
  float dist = length(posFromEye);
  if (dist > 140.0)
    return 0;
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  bool hasOceanMeta = (meta0.w >= 4243.5 && meta0.w <= 4244.5);
  float2 wp = hasOceanMeta ? CryMT_WaterWorldXY(posFromEye) : posFromEye.xy;
  half nEdge = (CryMT_SandNoise(wp * 1.45) - 0.5) * 0.14 + (CryMT_SandNoise(wp * 4.10) - 0.5) * 0.08 + (1.0 - abs(worldNormal.z)) * 0.05;
  half wetDark = 0, wetGloss = 0;
  if (hasOceanMeta && wAct > 0.5)
  {
    half dbgDum = 0;
    half4 wf = CryMT_WaterFluid(posFromEye, dbgDum);
    half4 aux = CryMT_WaterFluidAux(posFromEye);
    half4 sdf = CryMT_WaterFluidSdf(posFromEye);
    half wetFade = CryMT_WaterWetFade(posFromEye);
    float2 sDir = (dot(sdf.xy, sdf.xy) > 1e-4) ? normalize(sdf.xy) : float2(0.0, 0.0);
    float obsWind = (dot(sDir, sDir) > 0.5) ? clamp(dot(-worldNormal.xy, sDir), -1.0, 1.0) : 0.0;
    CryMT_SwashEval sw = CryMT_EvalSwash(posFromEye, aux.w, sdf.z, max(obsWind, 0.0), 0);
    float waveZ = (sw.breakerZ + clamp(wf.w, -0.25, 0.50)) * wetFade;
    half shoreGate = lerp(1.0, smoothstep(-5.5, -1.2, aux.w), wetFade);
    float hWave = posFromEye.z - (oceanRelZ + waveZ);
    float liveReach = 0.10 + sw.obsSplashFoam * 0.28 + max(obsWind, 0.0) * 0.18 + nEdge * 0.7;
    half liveGloss = smoothstep(liveReach, liveReach - 0.14, hWave) * smoothstep(-2.4, -0.04, hWave);
    float hOc = posFromEye.z - oceanRelZ;
    float maxH = lerp(0.18, 0.48, smoothstep(0.05, 0.85, aux.y)) + max(obsWind, 0.0) * 0.22 + max(waveZ, 0.0) * 0.55 + nEdge;
    half residDark = smoothstep(maxH, maxH - 0.22, hOc) * smoothstep(-2.4, -0.05, hOc);
    wetDark = max(wetDark, max(residDark, liveGloss) * shoreGate);
    wetGloss = max(wetGloss, max(liveGloss, residDark * 0.42) * shoreGate);
  }
#ifdef CRYMT_RIVER_WET_DECL
  if (dist < 64.0)
  {
    CryMT_RiverWet rw = CryMT_RiverWetInfo(posFromEye);
    if (rw.edge > 0.005)
    {
      float riverSurfRelZ = rw.localRelZ + clamp(rw.riverEta, -0.20, 0.35);
      float hRiv = posFromEye.z - riverSurfRelZ;
      half channelGate = smoothstep(-2.8, -0.35, rw.bankSDF) * rw.edge;
      float maxRH = lerp(0.18, 0.42, saturate(rw.wetMask + length(rw.riverFlow) * 0.25)) + nEdge;
      half rivBand = smoothstep(maxRH, maxRH - 0.16, hRiv) * smoothstep(-1.6, -0.04, hRiv) * channelGate;
      half rivLive = smoothstep(0.10 + nEdge * 0.5, -0.02, hRiv) * smoothstep(-1.6, -0.04, hRiv) * channelGate;
      wetDark = max(wetDark, rivBand);
      wetGloss = max(wetGloss, max(rivLive, rivBand * 0.48));
    }
  }
#endif
  half normMask = smoothstep(-0.75, 0.10, worldNormal.z) * 0.40 + 0.60;
  half distF = smoothstep(140.0, 65.0, dist);
  return saturate(half2(wetDark, wetGloss) * normMask) * distF;
}
#else
half4 CryMT_WaterFluid(float3 posFromEye, out half outDebugMode)
{
  outDebugMode = 0;
  return 0;
}

half4 CryMT_WaterFluidFlow(float3 posFromEye, out half outTime)
{
  outTime = 0;
  return 0;
}

half4 CryMT_WaterFluidAux(float3 posFromEye)
{
  return 0;
}

half4 CryMT_WaterFluidSdf(float3 posFromEye)
{
  return half4(0, 0, 24.0, 0);
}

void CryMT_WaterFluidSampleAll(float3 posFromEye, out half4 outTop, out half4 outFlow, out half4 outAux, out half4 outSdf,
                               out half outDbg, out half outWind, out half outFade, out float outTime, out float2 outUv, out float outGridScale)
{
  outTop = 0; outFlow = 0; outAux = 0; outSdf = half4(0, 0, 24.0, 0);
  outDbg = 0; outWind = 4.0; outFade = 0; outTime = 0; outUv = 0; outGridScale = 0;
}

void CryMT_WaterFluidSampleAtUv(float2 uv, half dbg, out half4 outTop, out half4 outFlow, out half4 outAux, out half4 outSdf, out half outFade)
{
  outTop = 0; outFlow = 0; outAux = 0; outSdf = half4(0, 0, 24.0, 0); outFade = 0;
}

half CryMT_SampleObsSdfAtUv(float2 uv)
{
  return 24.0;
}

half CryMT_WaterWetNoise(float3 posFromEye)
{
  return 0.5;
}

half CryMT_WaterWind()
{
  return 4.0;
}

half CryMT_WaterFluidFade(float3 posFromEye)
{
  return 0;
}

half CryMT_WaterWetFade(float3 posFromEye)
{
  return 0;
}

float CryMT_WaterOceanRelZ(out half outActive)
{
  outActive = 0;
  return -1e5;
}

float CryMT_WaterTime()
{
  return 0;
}

float CryMT_WaterNearRelZ()
{
  return -1e5;
}

float2 CryMT_WaterWorldXY(float3 posFromEye)
{
  return posFromEye.xy;
}

half4 CryMT_FoamBubbles(float2 uvWorld, float t)
{
  return 0;
}

half CryMT_SandBackStreaks(float3 posFromEye, half wetSmooth, half wetFade, float depth, half swashVel)
{
  return 0;
}

half2 CryMT_ObjWetFactor(float3 posFromEye, float3 worldNormal)
{
  return 0;
}

struct CryMT_SwashEval
{
  float breakerZ;
  float breakerSlope;
  float breakerFront;
  float breakerFoam;
  float breakerCurl;
  float swashThick;
  float swashCover;
  float swashMeshCover;
  float behindFront;
  float swashVel;
  float swashEdgeFoam;
  float swashTailFoam;
  float swashCollide;
  float obsSplashFoam;
  float wetDark;
  float wetSheen;
};

float CryMT_SwashEnv(float u)
{
  return 0;
}

CryMT_SwashEval CryMT_EvalSwashCore(float3 posFromEye, float shoreDist, float obsSdf, float obsWindward, half dbgMode, bool evalWet)
{
  CryMT_SwashEval r = (CryMT_SwashEval)0;
  return r;
}

CryMT_SwashEval CryMT_EvalSwash(float3 posFromEye, float shoreDist, float obsSdf, float obsWindward, half dbgMode)
{
  CryMT_SwashEval r = (CryMT_SwashEval)0;
  return r;
}

half4 CryMT_FoamStoch3(sampler2D smp, float2 uv, float2 dux, float2 duy)
{
  return tex2Dgrad(smp, uv, dux, duy);
}
#endif
#endif

)";

const char* const kWetEnvDecl = R"(#ifndef CRYMT_WET_ENV_DECL
#define CRYMT_WET_ENV_DECL
#if D3D10
#ifndef CRYMT_WATER_ENV_SAMPLER_DECL
#define CRYMT_WATER_ENV_SAMPLER_DECL
samplerCUBE CryMT_WaterEnvSampler = sampler_state
{
  Texture = Textures/CryMT/waterenv.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = LINEAR;
  AddressU = Clamp;
  AddressV = Clamp;
};
#endif

half3 CryMT_WetEnv(float3 reflDir, half mipLevel, half3 fallbackSky)
{
  float4 meta0 = tex2Dlod(CryMT_WaterFluidSampler, float4(2.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  if (meta0.w < 4243.5 || meta0.w > 4244.5)
    return fallbackSky;
  float4 meta4 = tex2Dlod(CryMT_WaterFluidSampler, float4(18.0 / 512.0, 2052.5 / 2053.0, 0, 0));
  float cubeScale = meta4.z;
  float cubeKind = meta4.w;
  if (cubeKind < -0.5)
    return fallbackSky;
  if (cubeKind > 1.5)
    return texCUBElod(CryMT_WaterEnvSampler, float4(reflDir, mipLevel)).rgb * cubeScale;
  if (cubeKind > 0.5)
  {
    float3 ra = abs(reflDir);
    float3 rc = (ra.y >= ra.x && ra.y >= ra.z) ? float3(reflDir.x, reflDir.y, -reflDir.z) : float3(reflDir.x, -reflDir.y, reflDir.z);
    half4 c = texCUBE(CryMT_WaterEnvSampler, rc);
    return c.rgb * c.a * 16.0 * cubeScale;
  }
  half4 c = texCUBElod(CryMT_WaterEnvSampler, float4(reflDir, mipLevel));
  return (c.a > 0.5) ? (-2.0 * log(max(1.0 - c.rgb, 0.001)) * cubeScale) : fallbackSky;
}
#else
half3 CryMT_WetEnv(float3 reflDir, half mipLevel, half3 fallbackSky)
{
  return fallbackSky;
}
#endif
#endif

)";

const char* const kWaterShadowDecl = R"(#ifndef CRYMT_WATER_SHADOW_DECL
#define CRYMT_WATER_SHADOW_DECL
#if D3D10
Texture2D CryMT_WaterShadowSampler : register(t24);

float CryMT_WSLoad(float fx, float fy)
{
  return CryMT_WaterShadowSampler.Load(int3(clamp((int)floor(fx), 0, 2047), clamp((int)floor(fy), 0, 2048), 0)).r;
}

float CryMT_WSFloat(float x)
{
  return CryMT_WSLoad(x + 0.5, 2048.5);
}

// Sun cascade visibility at posFromEye (world position minus main camera eye) from CryMT's 2048x2049 atlas.
half CryMT_WaterShadow(float3 posFromEye, out half outStr, out half outFloor)
{
  outStr = 0;
  outFloor = 0.30;
  float magic = CryMT_WSFloat(67.0);
  if (magic < 4242.5 || magic > 4243.5)
    return 1.0;
  float count = CryMT_WSFloat(64.0);
  outStr = CryMT_WSFloat(65.0);
  outFloor = CryMT_WSFloat(66.0);
  if (count < 0.5 || outStr <= 0.001)
    return 1.0;
  half res = 1.0;
  [loop] for (int c = 0; c < 4; c++)
  {
    if (c >= (int)count)
      break;
    float base = c * 16.0;
    float4 clip = float4(
      posFromEye.x * CryMT_WSFloat(base + 0.0) + posFromEye.y * CryMT_WSFloat(base + 4.0) + posFromEye.z * CryMT_WSFloat(base + 8.0) + CryMT_WSFloat(base + 12.0),
      posFromEye.x * CryMT_WSFloat(base + 1.0) + posFromEye.y * CryMT_WSFloat(base + 5.0) + posFromEye.z * CryMT_WSFloat(base + 9.0) + CryMT_WSFloat(base + 13.0),
      posFromEye.x * CryMT_WSFloat(base + 2.0) + posFromEye.y * CryMT_WSFloat(base + 6.0) + posFromEye.z * CryMT_WSFloat(base + 10.0) + CryMT_WSFloat(base + 14.0),
      posFromEye.x * CryMT_WSFloat(base + 3.0) + posFromEye.y * CryMT_WSFloat(base + 7.0) + posFromEye.z * CryMT_WSFloat(base + 11.0) + CryMT_WSFloat(base + 15.0));
    if (clip.w > 0)
    {
      float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
      if (all(uv > 0.015) && all(uv < 0.985) && clip.z > 0.0 && clip.z < 1.0)
      {
        float tx = (c == 1 || c == 3) ? 1024.0 : 0.0;
        float ty = (c >= 2) ? 1024.0 : 0.0;
        float2 uv0 = clamp(uv + float2( 1.15,  0.42) / 1024.0, 0.5 / 1024.0, 1023.5 / 1024.0);
        float2 uv1 = clamp(uv + float2(-0.42,  1.15) / 1024.0, 0.5 / 1024.0, 1023.5 / 1024.0);
        float2 uv2 = clamp(uv + float2(-1.15, -0.42) / 1024.0, 0.5 / 1024.0, 1023.5 / 1024.0);
        float2 uv3 = clamp(uv + float2( 0.42, -1.15) / 1024.0, 0.5 / 1024.0, 1023.5 / 1024.0);
        half lit = 0.0;
        lit += (clip.z <= CryMT_WSLoad((tx + uv0.x * 1024.0), (ty + uv0.y * 1024.0))) ? 0.25 : 0.0;
        lit += (clip.z <= CryMT_WSLoad((tx + uv1.x * 1024.0), (ty + uv1.y * 1024.0))) ? 0.25 : 0.0;
        lit += (clip.z <= CryMT_WSLoad((tx + uv2.x * 1024.0), (ty + uv2.y * 1024.0))) ? 0.25 : 0.0;
        lit += (clip.z <= CryMT_WSLoad((tx + uv3.x * 1024.0), (ty + uv3.y * 1024.0))) ? 0.25 : 0.0;
        if (c == (int)count - 1)
        {
          float edge = min(min(uv.x, 1.0 - uv.x), min(uv.y, 1.0 - uv.y));
          lit = lerp(1.0, lit, smoothstep(0.015, 0.08, edge));
        }
        res = lit;
        break;
      }
    }
  }
  return res;
}

// Smooth C1 3x3 quadratic B-spline PCF + normal-offset/slope bias for Glass (casted self-shadow acne + 1P cascade-0 blockiness fix).
half CryMT_GlassShadow(float3 posFromEye, float3 geomN, float3 shadeN, float3 lightDir, half biasScale)
{
  float magic = CryMT_WSFloat(67.0);
  if (magic < 4242.5 || magic > 4243.5)
    return 1.0;
  float count = CryMT_WSFloat(64.0);
  float str = CryMT_WSFloat(65.0);
  if (count < 0.5 || str <= 0.001)
    return 1.0;
  float3 gn = geomN;
  float gnLen2 = dot(gn, gn);
  gn = gnLen2 > 1e-6 ? (gn * rsqrt(gnLen2)) : shadeN;
  if (dot(gn, shadeN) < 0.0)
    gn = -gn;
  float ndl = dot(gn, lightDir);
  float3 biasN = ndl >= 0.0 ? gn : -gn;
  float absNdl = saturate(abs(ndl));
  float sinT = sqrt(saturate(1.0 - absNdl * absNdl));
  half res = 1.0;
  [loop] for (int c = 0; c < 4; c++)
  {
    if (c >= (int)count)
      break;
    float texelM = CryMT_WSFloat(68.0 + (float)c);
    if (texelM <= 1e-5 || texelM > 2.0)
      texelM = 0.015 * (1.0 + (float)c * 2.0);
    float3 samplePos = posFromEye + (biasN * (texelM * (1.8 + 2.8 * sinT)) + lightDir * (texelM * 1.4)) * (float)biasScale;
    float base = c * 16.0;
    float4 clip = float4(
      samplePos.x * CryMT_WSFloat(base + 0.0) + samplePos.y * CryMT_WSFloat(base + 4.0) + samplePos.z * CryMT_WSFloat(base + 8.0) + CryMT_WSFloat(base + 12.0),
      samplePos.x * CryMT_WSFloat(base + 1.0) + samplePos.y * CryMT_WSFloat(base + 5.0) + samplePos.z * CryMT_WSFloat(base + 9.0) + CryMT_WSFloat(base + 13.0),
      samplePos.x * CryMT_WSFloat(base + 2.0) + samplePos.y * CryMT_WSFloat(base + 6.0) + samplePos.z * CryMT_WSFloat(base + 10.0) + CryMT_WSFloat(base + 14.0),
      samplePos.x * CryMT_WSFloat(base + 3.0) + samplePos.y * CryMT_WSFloat(base + 7.0) + samplePos.z * CryMT_WSFloat(base + 11.0) + CryMT_WSFloat(base + 15.0));
    if (clip.w > 0)
    {
      float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
      if (all(uv > 0.015) && all(uv < 0.985) && clip.z > 0.0 && clip.z < 1.0)
      {
        float tx = (c == 1 || c == 3) ? 1024.0 : 0.0;
        float ty = (c >= 2) ? 1024.0 : 0.0;
        float2 t = uv * 1024.0;
        float2 i0 = floor(t);
        float2 f = t - i0;
        float3 wx = float3(0.5 * (1.0 - f.x) * (1.0 - f.x), 0.75 - (f.x - 0.5) * (f.x - 0.5), 0.5 * f.x * f.x);
        float3 wy = float3(0.5 * (1.0 - f.y) * (1.0 - f.y), 0.75 - (f.y - 0.5) * (f.y - 0.5), 0.5 * f.y * f.y);
        float3 px = clamp(float3(i0.x - 0.5, i0.x + 0.5, i0.x + 1.5), 0.5, 1023.5);
        float3 py = clamp(float3(i0.y - 0.5, i0.y + 0.5, i0.y + 1.5), 0.5, 1023.5);
        float lit = 0.0;
        lit += wy.x * (wx.x * (clip.z <= CryMT_WSLoad((tx + px.x), (ty + py.x)) ? 1.0 : 0.0)
                     + wx.y * (clip.z <= CryMT_WSLoad((tx + px.y), (ty + py.x)) ? 1.0 : 0.0)
                     + wx.z * (clip.z <= CryMT_WSLoad((tx + px.z), (ty + py.x)) ? 1.0 : 0.0));
        lit += wy.y * (wx.x * (clip.z <= CryMT_WSLoad((tx + px.x), (ty + py.y)) ? 1.0 : 0.0)
                     + wx.y * (clip.z <= CryMT_WSLoad((tx + px.y), (ty + py.y)) ? 1.0 : 0.0)
                     + wx.z * (clip.z <= CryMT_WSLoad((tx + px.z), (ty + py.y)) ? 1.0 : 0.0));
        lit += wy.z * (wx.x * (clip.z <= CryMT_WSLoad((tx + px.x), (ty + py.z)) ? 1.0 : 0.0)
                     + wx.y * (clip.z <= CryMT_WSLoad((tx + px.y), (ty + py.z)) ? 1.0 : 0.0)
                     + wx.z * (clip.z <= CryMT_WSLoad((tx + px.z), (ty + py.z)) ? 1.0 : 0.0));
        if (c == (int)count - 1)
        {
          float edge = min(min(uv.x, 1.0 - uv.x), min(uv.y, 1.0 - uv.y));
          lit = lerp(1.0, lit, smoothstep(0.015, 0.08, edge));
        }
        res = (half)lit;
        break;
      }
    }
  }
  return res;
}

// Physical CSM thickness-based sunlight transmittance for SkinPBR backlighting translucency.
// Returns [0..1] transmittance from light-space depth difference (meters), or -1.0 when atlas unavailable.
half CryMT_SkinSunTrans(float3 posFromEye)
{
  float magic = CryMT_WSFloat(67.0);
  if (magic < 4242.5 || magic > 4243.5)
    return -1.0;
  float count = CryMT_WSFloat(64.0);
  if (count < 0.5)
    return -1.0;
  half res = -1.0;
  [loop] for (int c = 0; c < 4; c++)
  {
    if (c >= (int)count)
      break;
    float lightFar = CryMT_WSFloat(72.0 + (float)c);
    float biasM = CryMT_WSFloat(76.0 + (float)c);
    if (lightFar <= 1.0)
      continue;
    float base = c * 16.0;
    float4 clip = float4(
      posFromEye.x * CryMT_WSFloat(base + 0.0) + posFromEye.y * CryMT_WSFloat(base + 4.0) + posFromEye.z * CryMT_WSFloat(base + 8.0) + CryMT_WSFloat(base + 12.0),
      posFromEye.x * CryMT_WSFloat(base + 1.0) + posFromEye.y * CryMT_WSFloat(base + 5.0) + posFromEye.z * CryMT_WSFloat(base + 9.0) + CryMT_WSFloat(base + 13.0),
      posFromEye.x * CryMT_WSFloat(base + 2.0) + posFromEye.y * CryMT_WSFloat(base + 6.0) + posFromEye.z * CryMT_WSFloat(base + 10.0) + CryMT_WSFloat(base + 14.0),
      posFromEye.x * CryMT_WSFloat(base + 3.0) + posFromEye.y * CryMT_WSFloat(base + 7.0) + posFromEye.z * CryMT_WSFloat(base + 11.0) + CryMT_WSFloat(base + 15.0));
    if (clip.w > 0)
    {
      float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
      if (all(uv > 0.015) && all(uv < 0.985) && clip.z > -0.05 && clip.z < 1.0)
      {
        float tx = (c == 1 || c == 3) ? 1024.0 : 0.0;
        float ty = (c >= 2) ? 1024.0 : 0.0;
        float curM = clip.z * lightFar + biasM;
        float2 st = clamp(uv * 1024.0 - 0.5, 0.0, 1022.999);
        float2 ij = floor(st);
        float2 fr = st - ij;
        float d00 = CryMT_WSLoad((tx + ij.x + 0.5), (ty + ij.y + 0.5));
        float d10 = CryMT_WSLoad((tx + ij.x + 1.5), (ty + ij.y + 0.5));
        float d01 = CryMT_WSLoad((tx + ij.x + 0.5), (ty + ij.y + 1.5));
        float d11 = CryMT_WSLoad((tx + ij.x + 1.5), (ty + ij.y + 1.5));
        float t00 = max(curM - d00 * lightFar, 0.0);
        float t10 = max(curM - d10 * lightFar, 0.0);
        float t01 = max(curM - d01 * lightFar, 0.0);
        float t11 = max(curM - d11 * lightFar, 0.0);
        float v00 = exp(-t00 * 42.0) * (1.0 - smoothstep(0.022, 0.042, t00));
        float v10 = exp(-t10 * 42.0) * (1.0 - smoothstep(0.022, 0.042, t10));
        float v01 = exp(-t01 * 42.0) * (1.0 - smoothstep(0.022, 0.042, t01));
        float v11 = exp(-t11 * 42.0) * (1.0 - smoothstep(0.022, 0.042, t11));
        float w00 = (1.0 - fr.x) * (1.0 - fr.y) * (d00 < 0.9999 ? 1.0 : 0.0);
        float w10 = fr.x * (1.0 - fr.y) * (d10 < 0.9999 ? 1.0 : 0.0);
        float w01 = (1.0 - fr.x) * fr.y * (d01 < 0.9999 ? 1.0 : 0.0);
        float w11 = fr.x * fr.y * (d11 < 0.9999 ? 1.0 : 0.0);
        float wSum = w00 + w10 + w01 + w11;
        res = (wSum > 1e-4) ? (half)((v00 * w00 + v10 * w10 + v01 * w01 + v11 * w11) / wSum) : (half)(-1.0);
        break;
      }
    }
  }
  return res;
}

// 4-step volumetric integration along the underwater ray segment in one cascade pass (compact for D3D10 CryFX compiler).
half CryMT_WaterVolumeShadow(float3 surfRelEye, float3 rayDir, float volDepth, float fDens, float2 screenUV, out half outStr, out half outFloor)
{
  outStr = 0;
  outFloor = 0.50;
  float magic = CryMT_WSFloat(67.0);
  if (magic < 4242.5 || magic > 4243.5)
    return 1.0;
  float count = CryMT_WSFloat(64.0);
  outStr = CryMT_WSFloat(65.0);
  outFloor = CryMT_WSFloat(66.0);
  if (count < 0.5 || outStr <= 0.001)
    return 1.0;
  static const float2 kOff[4] = {float2(1.15, 0.42), float2(-0.42, 1.15), float2(-1.15, -0.42), float2(0.42, -1.15)};
  float tMax = min(max(volDepth, 0.0), 8.0);
  float3 midPos = surfRelEye + rayDir * min(tMax * 0.35, 5.0);
  float jitter = frac(52.9829189 * frac(dot(screenUV * 1024.0, float2(0.06711056, 0.00583715))));
  half res = 1.0;
  bool done = false;
  [loop] for (int c = 0; c < 4; c++)
  {
    if (!done && c < (int)count)
    {
      float base = c * 16.0;
      float4 r0 = float4(CryMT_WSFloat(base + 0.0), CryMT_WSFloat(base + 1.0), CryMT_WSFloat(base + 2.0), CryMT_WSFloat(base + 3.0));
      float4 r1 = float4(CryMT_WSFloat(base + 4.0), CryMT_WSFloat(base + 5.0), CryMT_WSFloat(base + 6.0), CryMT_WSFloat(base + 7.0));
      float4 r2 = float4(CryMT_WSFloat(base + 8.0), CryMT_WSFloat(base + 9.0), CryMT_WSFloat(base + 10.0), CryMT_WSFloat(base + 11.0));
      float4 r3 = float4(CryMT_WSFloat(base + 12.0), CryMT_WSFloat(base + 13.0), CryMT_WSFloat(base + 14.0), CryMT_WSFloat(base + 15.0));
      float4 clipMid = midPos.x * r0 + midPos.y * r1 + midPos.z * r2 + r3;
      if (clipMid.w > 0)
      {
        float2 uvMid = float2(clipMid.x / clipMid.w * 0.5 + 0.5, 0.5 - clipMid.y / clipMid.w * 0.5);
        if (all(uvMid > 0.02) && all(uvMid < 0.98) && clipMid.z > 0.0 && clipMid.z < 1.0)
        {
          float4 clip0 = surfRelEye.x * r0 + surfRelEye.y * r1 + surfRelEye.z * r2 + r3;
          float4 clipStep = rayDir.x * r0 + rayDir.y * r1 + rayDir.z * r2;
          float tx = (c == 1 || c == 3) ? 1024.0 : 0.0;
          float ty = (c >= 2) ? 1024.0 : 0.0;
          half accVis = 0;
          float accW = 0;
          [unroll] for (int i = 0; i < 4; i++)
          {
            float s = (i + jitter) / 4.0;
            float t = s * s * tMax;
            float w = exp2(-max(fDens, 0.05) * t);
            float4 clip = clip0 + clipStep * t;
            float2 uv = float2(clip.x / max(clip.w, 1e-4) * 0.5 + 0.5, 0.5 - clip.y / max(clip.w, 1e-4) * 0.5);
            float2 tuv = clamp(uv + kOff[i] / 1024.0, 0.5 / 1024.0, 1023.5 / 1024.0);
            float d = CryMT_WSLoad((tx + tuv.x * 1024.0), (ty + tuv.y * 1024.0));
            half hit = (clip.z > 0.0 && clip.z < 1.0 && clip.z <= d) ? 1.0 : 0.0;
            accVis += hit * w;
            accW += w;
          }
          half lit = accVis / max(accW, 1e-4);
          if (c == (int)count - 1)
          {
            float edge = min(min(uvMid.x, 1.0 - uvMid.x), min(uvMid.y, 1.0 - uvMid.y));
            lit = lerp(1.0, lit, smoothstep(0.02, 0.09, edge));
          }
          res = lit;
          done = true;
        }
      }
    }
  }
  return res;
}
#else
half CryMT_WaterShadow(float3 posFromEye, out half outStr, out half outFloor)
{
  outStr = 0;
  outFloor = 0.50;
  return 1.0;
}

half CryMT_WaterVolumeShadow(float3 surfRelEye, float3 rayDir, float volDepth, float fDens, float2 screenUV, out half outStr, out half outFloor)
{
  outStr = 0;
  outFloor = 0.50;
  return 1.0;
}

half CryMT_GlassShadow(float3 posFromEye, float3 geomN, float3 shadeN, float3 lightDir, half biasScale)
{
  return 1.0;
}

half CryMT_SkinSunTrans(float3 posFromEye)
{
  return -1.0;
}
#endif
#endif

)";

const char* const kWaterEnvDecl = R"(#ifndef CRYMT_WATER_ENV_DECL
#define CRYMT_WATER_ENV_DECL
#if D3D10
#ifndef CRYMT_WATER_ENV_SAMPLER_DECL
#define CRYMT_WATER_ENV_SAMPLER_DECL
samplerCUBE CryMT_WaterEnvSampler = sampler_state
{
  Texture = Textures/CryMT/waterenv.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = LINEAR;
  AddressU = Clamp;
  AddressV = Clamp;
};
#endif

// CryMT's frame texture (as ShadowMaskGen's, 16x1): 0 the jitter (fractions of the screen), 2..5 the columns of the unjittered
// view-projection, 7: x the cube's brightness on the water (CRYMT_WATERSKY, CRYMT_ENVCUBE_SCALE), y which cube: 0 the voxel
// grid's, 1 the engine's own capture as it is (RGBK: rgb a 16, as HDRDecode_FromLDR_RGBK; faces flipped), 2 the back end's
// HDR copy of it with mips (D3D's layout), 3 + L that copy at mip level L (debug); z the camera's near plane, w 2 when the
// water's SSR is on (the depth pyramid has the screen's size: from the screen coordinate's derivatives); 8..10 this
// frame's homogeneous screen point (u w, v w, w, 1; w 0 for a direction) to the previous frame's (u w, v w, w), both with
// their jitter; 11: x 1 when CryMT_WaterPrevSampler holds the previous frame's finished scene, y 1 when
// CryMT_WaterPartSampler holds its particle layer (2: its hits shown magenta, CRYMT_SSR_PARTICLES=2), zw its size.
sampler2D CryMT_WaterFrameSampler = sampler_state
{
  Texture = Textures/CryMT/jitter.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

sampler2D CryMT_HiZSampler = sampler_state
{
  Texture = Textures/CryMT/hiz.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

// The previous frame's finished HDR scene (after particles and clouds, before post-processing: the GI's copy), which the
// back end shows in place of Textures/CryMT/ssrprev.dds; read only when the frame texture's texel 11 says so.
sampler2D CryMT_WaterPrevSampler = sampler_state
{
  Texture = Textures/CryMT/ssrprev.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

float4 CryMT_WaterFrame(float i)
{
  return tex2Dlod(CryMT_WaterFrameSampler, float4((i + 0.5) / 16, 0.5, 0, 0));
}

// The previous frame's scene halved level by level (the back end's blur pyramid, in place of Textures/CryMT/ssrblur.dds;
// its alpha 1 where it is there, the placeholder's 0).
sampler2D CryMT_WaterBlurSampler = sampler_state
{
  Texture = Textures/CryMT/ssrblur.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = LINEAR;
  AddressU = Clamp;
  AddressV = Clamp;
};

// The previous frame's scene at uv over a footprint of so many pixels (the waves' spread of the reflected rays at the
// hit's distance on the screen; the frame texture's texel 12.x their roughness): sharp under a pixel, then the blur
// pyramid's levels (level L of it = 2^(L + 1) pixels). Alpha carries the non-weapon mask (0 under previous frame's
// first-person view so SSR falls back to the cube instead of smearing or reflecting the hands/weapon).
half4 CryMT_WaterPrevAt(float2 uv, float footprintPx)
{
  half4 sharp4 = tex2Dlod(CryMT_WaterPrevSampler, float4(uv, 0, 0));
  half sharpKeep = smoothstep(0.5, 0.98, sharp4.a);
  half4 outCol = half4(sharp4.rgb, sharpKeep);
  float lod = log2(max(footprintPx, 1));
  if (lod > 0)
  {
    half4 blurred = tex2Dlod(CryMT_WaterBlurSampler, float4(uv, 0, min(max(lod - 1, 0), 5)));
    if (blurred.a > 0.01)
      outCol = half4(lerp(sharp4.rgb, blurred.rgb, saturate(lod)), lerp(sharpKeep, smoothstep(0.05, 0.5, blurred.a), saturate(lod)));
  }
  return outCol;
}

// The previous frame's particle layer (the back end's, in place of Textures/CryMT/ssrpart.dds): per pixel the depth along
// the view (metres) of the nearest dense particle, 65000 none; read only when the frame texture's texel 11.y is 1.
sampler2D CryMT_WaterPartSampler = sampler_state
{
  Texture = Textures/CryMT/ssrpart.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

// Where a point of this frame's screen (u w, v w, w, 1; a direction: w 0) was on the previous frame's; false off it.
bool CryMT_PrevUv(float4 s, out float2 uv)
{
  float w = dot(s, CryMT_WaterFrame(10));
  uv = float2(dot(s, CryMT_WaterFrame(8)), dot(s, CryMT_WaterFrame(9))) / max(w, 1e-7);
  return w > 0 && all(uv >= 0) && all(uv <= 1);
}

// The level's own size, rounded down, not the fractional one (matssr.hlsl's HiZLoad: bands at odd sizes).
float CryMT_HiZLoad(float2 mipPos, float mip, float2 mipRes)
{
  return tex2Dlod(CryMT_HiZSampler, float4((floor(mipPos) + 0.5) / max(floor(mipRes), 1), 0, mip)).r;
}

// FFX_SSSR_HierarchicalRaymarch: origin and direction in screen space ([0, 1]^2 and the pyramid's depth); true where the
// march came down to level 0 at a surface.
float3 CryMT_HiZMarch(float3 origin, float3 direction, float2 screenSize, out bool valid)
{
  const float big = 3.402823466e+38;
  float3 invDir = float3(direction.x != 0 ? 1 / direction.x : big, direction.y != 0 ? 1 / direction.y : big, direction.z != 0 ? 1 / direction.z : big);
  float mip = 0;
  float2 mipRes = screenSize;
  float2 mipResInv = 1 / mipRes;
  float2 uvOffset = 0.005 / screenSize;
  uvOffset.x = direction.x < 0 ? -uvOffset.x : uvOffset.x;
  uvOffset.y = direction.y < 0 ? -uvOffset.y : uvOffset.y;
  float2 floorOffset = float2(direction.x < 0 ? 0 : 1, direction.y < 0 ? 0 : 1);
  float2 mipPos = mipRes * origin.xy;
  float2 xyPlane = (floor(mipPos) + floorOffset) * mipResInv + uvOffset;
  float2 t2 = xyPlane * invDir.xy - origin.xy * invDir.xy;
  float t = min(t2.x, t2.y);
  float3 pos = origin + t * direction;
  int i = 0;
  while (i < 96 && mip >= 0)
  {
    mipPos = mipRes * pos.xy;
    float surfaceZ = CryMT_HiZLoad(mipPos, mip, mipRes);
    float3 planes = float3((floor(mipPos) + floorOffset) * mipResInv + uvOffset, surfaceZ);
    float3 tt = planes * invDir - origin * invDir;
    tt.z = direction.z < 0 ? tt.z : big; // inverted depth: the z plane only when the ray goes away from the camera
    float tMin = min(min(tt.x, tt.y), tt.z);
    bool above = surfaceZ < pos.z;
    bool skipped = asuint(tMin) != asuint(tt.z) && above;
    t = above ? tMin : t;
    pos = origin + t * direction;
    if (!(skipped && mip >= 6))
    {
      mip += skipped ? 1 : -1;
      mipRes *= skipped ? 0.5 : 2;
      mipResInv *= skipped ? 2 : 0.5;
    }
    i++;
  }
  valid = mip < 0;
  return pos;
}

// FFX_SSSR_ValidateHit: on screen, away from the start, not the sky, the ray close to the surface there (metres), faded
// at the screen's borders.
float CryMT_HiZConfidence(float3 hit, float2 uv, float2 screenSize, float nearZ)
{
  if (hit.x < 0 || hit.y < 0 || hit.x > 1 || hit.y > 1)
    return 0;
  float2 m = abs(hit.xy - uv);
  if (m.x < 2 / screenSize.x && m.y < 2 / screenSize.y)
    return 0;
  float surfaceZ = tex2Dlod(CryMT_HiZSampler, float4(hit.xy, 0, 0)).r;
  if (surfaceZ <= 0)
    return 0;
  float wSurface = nearZ / surfaceZ, wHit = nearZ / max(hit.z, 1e-7);
  float confidence = 1 - smoothstep(0, 0.3 + 0.02 * wSurface, abs(wHit - wSurface));
  confidence *= confidence;
  float2 fov = 0.05 * float2(screenSize.y / screenSize.x, 1);
  float2 border = smoothstep(0, fov, hit.xy) * (1 - smoothstep(1 - fov, 1, hit.xy));
  return confidence * border.x * border.y;
}

// Sun specular visibility against screen-space geometry (terrain, ships, buildings): prevents sun glint from leaking through solid occluders on water.
half CryMT_WaterSunVis(float4 screenProj, half3 sunDir)
{
  float4 hz = CryMT_WaterFrame(7);
  float2 screenSize = CryMT_WaterFrame(11).zw;
  if (hz.w < 1.5 || sunDir.z <= 0.001 || screenSize.x < 1 || screenSize.y < 1)
    return 1;
  float wP = screenProj.w;
  float2 uvP = screenProj.xy / wP;
  float4 f0 = CryMT_WaterFrame(0), c0 = CryMT_WaterFrame(2), c1 = CryMT_WaterFrame(3), c3 = CryMT_WaterFrame(5);
  float xS = dot(sunDir, c0.xyz), yS = dot(sunDir, c1.xyz), wS = dot(sunDir, c3.xyz);
  if (wS <= 1e-5)
    return 1;
  float3 Sh = float3(0.5 * xS + (0.5 + f0.x) * wS, -0.5 * yS + (0.5 + f0.y) * wS, wS);
  float3 origin = float3(uvP, hz.z / wP);
  float3 endFull = float3(Sh.xy / Sh.z, 0.0);
  float3 dir = endFull - origin;
  float tMax = 1.0;
  if (dir.x < -1e-6) tMax = min(tMax, (0.001 - origin.x) / dir.x);
  if (dir.x > 1e-6)  tMax = min(tMax, (0.999 - origin.x) / dir.x);
  if (dir.y < -1e-6) tMax = min(tMax, (0.001 - origin.y) / dir.y);
  if (dir.y > 1e-6)  tMax = min(tMax, (0.999 - origin.y) / dir.y);
  if (tMax <= 1e-5)
    return 1;
  bool valid;
  float3 hit = CryMT_HiZMarch(origin, dir * tMax, screenSize, valid);
  if (!valid || hit.x <= 0.002 || hit.x >= 0.998 || hit.y <= 0.002 || hit.y >= 0.998)
    return 1;
  float2 m = abs(hit.xy - uvP);
  if (m.x < 1.5 / screenSize.x && m.y < 1.5 / screenSize.y)
    return 1;
  float surfaceZ = tex2Dlod(CryMT_HiZSampler, float4(hit.xy, 0, 0)).r;
  if (surfaceZ <= 0)
    return 1;
  float wSurface = hz.z / surfaceZ;
  float wHit = hz.z / max(hit.z, 1e-7);
  if (wSurface < wP * 0.92 || wHit < wSurface - max(0.3, wSurface * 0.02))
    return 1;
  float maxThick = max(20.0, wSurface * 0.65);
  float occ = 1.0 - smoothstep(maxThick, maxThick * 1.5, max(wHit - wSurface, 0.0));
  float2 border = smoothstep(0.0, 0.02, hit.xy) * (1.0 - smoothstep(0.98, 1.0, hit.xy));
  return 1.0 - occ * border.x * border.y;
}

// The reflection towards the mirrored view direction (world): the cube (the voxel grid's holds 1 - exp(-0.5 x), alpha 1;
// the engine's RGBK: back to HDR) or the planar one; with SSR the scene where the ray meets it. screenProj: the pixel's (u, v) * w and w (Water.cfx's).
half4 CryMT_WaterReflection(half4 planar, half3 viewVec, half3 normal, float4 screenProj, sampler2D sceneMap, sampler2D depthMap)
{
  float wP = screenProj.w;
  float2 uvP = screenProj.xy / wP;
  float2 screenSize = floor(1 / max(abs(float2(ddx(uvP.x), ddy(uvP.y))), 1e-6) + 0.5); // before any branch
  half3 n = normalize(half3(normal.xy * 0.5, normal.z));
  half3 r = 2 * dot(viewVec, n) * n - viewVec;
  // Seen from above, water mirrors what is above it. A wave's tilt can turn the mirrored ray below the horizon at grazing
  // angles: there the screen shows the water itself (the ocean writes no depth, so it counts as the sky) and the previous
  // frame's water was mirrored in it, dark dashes along the horizon (the user, Beach, 2026-11-25).
  float4 wf = CryMT_WaterFrame(12); // x the blur, y 1: the ray as it was (A/B, crymt_gictl watertest 1), z 1: the far water's sky from the cube
  if (viewVec.z > 0 && wf.y < 0.5)
    r = normalize(half3(r.xy, max(abs(r.z), 0.002)));
  float4 hz = CryMT_WaterFrame(7);
  // The engine's cube has every face flipped vertically against D3D's cube layout (its face cameras' images are mirrored;
  // measured against screen captures in each direction, 2026-11-13): within the face, y for the X and Z faces, z for the
  // Y faces.
  float3 ra = abs(r);
  float3 rc = hz.y > 0.5 && hz.y < 1.5 ? (ra.y >= ra.x && ra.y >= ra.z ? float3(r.x, r.y, -r.z) : float3(r.x, -r.y, r.z)) : r;
  half4 cAuto = texCUBE(CryMT_WaterEnvSampler, rc);
  half4 cLevel = texCUBElod(CryMT_WaterEnvSampler, float4(rc, max(hz.y - 3, 0)));
  half4 c = hz.y > 2.5 ? cLevel : cAuto;
  half3 cubeHdr = hz.y > 1.5 ? c.rgb : hz.y > 0.5 ? c.rgb * c.a * 16 : -2 * log(max(1 - c.rgb, 0.001));
  half4 base = hz.y > 0.5 || c.a > 0.5 ? half4(cubeHdr * (hz.x > 0 ? hz.x : 1), planar.a) : planar;
  // Without SSR (hz.w < 1.5) only the check of what stands in front of the water below, then the cube as it is.
  float4 f0 = CryMT_WaterFrame(0), c0 = CryMT_WaterFrame(2), c1 = CryMT_WaterFrame(3), c3 = CryMT_WaterFrame(5);
  // The ray's direction as a homogeneous screen point (u w, v w, w) with the jitter; its far end where it stays in front.
  float xR = dot(r, c0.xyz), yR = dot(r, c1.xyz), wR = dot(r, c3.xyz);
  float3 Rh = float3(0.5 * xR + (0.5 + f0.x) * wR, -0.5 * yR + (0.5 + f0.y) * wR, wR);
  float t0 = wR < 0 ? 0.5 * wP / -wR : wP;
  // The previous frame's finished scene: the particles and clouds, drawn after the scene copy Water.cfx reads (sceneMap);
  // taken where the point was then (the camera's move between the frames), the current copy where it was off screen.
  float4 pf = CryMT_WaterFrame(11);
  bool prevOn = pf.x > 0.5 && all(abs(pf.zw - screenSize) < 0.5);
  float2 uvPrev = 0;
  // The sky and its clouds lie at infinity: the mirrored direction itself is the screen point to look at. Where that point
  // is on the screen and the scene there is the sky (linear depth 1; not the weapon, which is near), its colour as the
  // screen shows it (no seams of the cube's faces, the clouds as drawn for this view); faded at the screen's borders.
  if (wR > 0)
  {
    float2 uvSky = Rh.xy / Rh.z;
    float2 skyEdge = smoothstep(0, 0.04, uvSky) * (1 - smoothstep(0.96, 1, uvSky));
    float wSky = skyEdge.x * skyEdge.y;
    // z: far away a pixel covers many waves (its length on the water, metres, by the grazing angle): not one mirrored point
    // of the sky but the cube's mip of it, as the planar reflection and the cube alone show the far sea.
    if (wf.z > 0.5)
    {
      float pixelAngle = 2 / max(length(c1.xyz) * screenSize.y, 1);
      wSky *= 1 - smoothstep(0.5, 4, wP * pixelAngle / max(viewVec.z, 0.002));
    }
    float skyDepth = wSky > 0 ? tex2Dlod(depthMap, float4(uvSky, 0, 0)).r : 1;
    // The cube is taken where the camera is: what stands near the camera (palms over the shore) shows in it in every
    // direction it covers, and far water mirrored it (the user, village 2026-11-26) though it stands in front of that
    // water, between it and the camera. Where the screen shows such a thing in the mirrored direction (nearer than the
    // water point), the sky above it in place of the cube: the screen's, searched upwards, or the cube's towards the
    // zenith. (crymt_gictl watertest 2: not.)
    if (wSky > 0 && skyDepth < 0.999 && abs(wf.y - 2) > 0.5)
    {
      float metres = skyDepth * PS_NearFarClipDist.y;
      float inFront = 1 - smoothstep(0.5, 0.8, metres / max(wP, 1e-3));
      if (inFront > 0)
      {
        half3 skyAbove = 0;
        float found = 0;
        [loop] for (int k = 1; k <= 6 && found < 0.5; k++)
        {
          float2 up = uvSky - float2(0, 0.04 * k);
          if (up.y > 0 && tex2Dlod(depthMap, float4(up, 0, 0)).r >= 0.999)
          {
            skyAbove = tex2Dlod(sceneMap, float4(up, 0, 0)).rgb;
            found = 1;
          }
        }
        if (found < 0.5)
        {
          float3 zenith = normalize(float3(rc.xy * 0.3, abs(rc.z) + 0.8));
          half4 z4 = texCUBElod(CryMT_WaterEnvSampler, float4(zenith, 3));
          skyAbove = hz.y > 1.5 ? z4.rgb : hz.y > 0.5 ? z4.rgb * z4.a * 16 : -2 * log(max(1 - z4.rgb, 0.001));
          skyAbove *= hz.x > 0 ? hz.x : 1;
        }
        skyAbove = (skyAbove >= 0 && skyAbove < 1000) ? skyAbove : base.rgb;
        base.rgb = lerp(base.rgb, skyAbove, inFront * wSky);
      }
    }
    if (hz.w >= 1.5 && wSky > 0 && skyDepth >= 0.999)
    {
      half3 sky = tex2Dlod(sceneMap, float4(uvSky, 0, 0)).rgb;
      half skyKeep = 1;
      if (prevOn && CryMT_PrevUv(float4(Rh, 0), uvPrev))
      {
        half4 psky = CryMT_WaterPrevAt(uvPrev, CryMT_WaterFrame(12).x * 0.1 * screenSize.y);
        sky = psky.rgb;
        skyKeep = psky.a;
      }
      sky = (sky >= 0 && sky < 1000) ? sky : base.rgb; // no NaN, infinite or negative (black after tone mapping)
      base.rgb = lerp(base.rgb, sky, wSky * skyKeep);
    }
  }
  if (hz.w < 1.5)
    return base;
  float3 Eh = float3(uvP * wP, wP) + t0 * Rh;
  float3 origin = float3(uvP, hz.z / wP);
  float3 endPoint = float3(Eh.xy / Eh.z, hz.z / Eh.z);
  bool valid;
  float3 hit = CryMT_HiZMarch(origin, endPoint - origin, screenSize, valid);
  float confidence = valid ? CryMT_HiZConfidence(hit, uvP, screenSize, hz.z) : 0;
  half4 result = base;
  float wHit = hz.z / max(hit.z, 1e-7);
  if (confidence > 0)
  {
    half3 seen = tex2Dlod(sceneMap, float4(hit.xy, 0, 0)).rgb;
    half seenKeep = 1;
    if (prevOn && CryMT_PrevUv(float4(hit.xy * wHit, wHit, 1), uvPrev))
    {
      half4 pseen = CryMT_WaterPrevAt(uvPrev, CryMT_WaterFrame(12).x * length((hit.xy - uvP) * screenSize));
      seen = pseen.rgb;
      seenKeep = pseen.a;
    }
    seen = (seen >= 0 && seen < 1000) ? seen : base.rgb;
    result.rgb = lerp(base.rgb, seen, confidence * seenKeep);
  }
  // Particles (smoke, dust, fire) write no depth: the rays above pass through them. The previous frame's particle layer
  // is marched along the ray's screen path (16 steps, turned per pixel) up to the scene's hit, else towards the ray's far
  // end, clipped to the screen; where the ray lies behind a particle's front by less than its thickness (2 m, 10% far
  // away), the previous frame's scene there: the particle over what lay behind it.
  if (prevOn && pf.y > 0.5)
  {
    float4 q0 = CryMT_WaterFrame(8), q1 = CryMT_WaterFrame(9), q2 = CryMT_WaterFrame(10);
    float3 Ef = float3(uvP * wP, wP) + (wR > 0 ? (min(64 * wP, 2000) - wP) / max(wR, 0.05) : t0) * Rh;
    float2 uv1 = confidence > 0 ? hit.xy : Ef.xy / Ef.z;
    float iw0 = 1 / wP, iw1 = 1 / max(confidence > 0 ? wHit : Ef.z, 1e-3);
    float2 d = uv1 - uvP;
    float aMax = 1;
    if (d.x != 0)
      aMax = min(aMax, ((d.x > 0 ? 1 : 0) - uvP.x) / d.x);
    if (d.y != 0)
      aMax = min(aMax, ((d.y > 0 ? 1 : 0) - uvP.y) / d.y);
    float jitter = frac(52.9829189 * frac(dot(uvP * screenSize, float2(0.06711056, 0.00583715))));
    [loop] for (int k = 1; k <= 16; k++)
    {
      float a = aMax * (k - jitter) / 16;
      float2 uv = uvP + d * a;
      float w = 1 / lerp(iw0, iw1, a);
      float4 s4 = float4(uv * w, w, 1);
      float wPrev = dot(s4, q2);
      float2 pu = float2(dot(s4, q0), dot(s4, q1)) / max(wPrev, 1e-7);
      if (wPrev <= 0 || any(pu < 0) || any(pu > 1))
        continue;
      float front = tex2Dlod(CryMT_WaterPartSampler, float4(pu, 0, 0)).r;
      if (wPrev > front && wPrev < front + max(2.0, 0.1 * front))
      {
        half4 part4 = tex2Dlod(CryMT_WaterPrevSampler, float4(pu, 0, 0));
        if (part4.a < 0.5)
          continue;
        float2 edge = smoothstep(0, 0.05, uv) * (1 - smoothstep(0.95, 1, uv));
        half3 particle = pf.y > 1.5 ? half3(4, 0, 4) : part4.rgb; // 2: debug
        particle = (particle >= 0 && particle < 1000) ? particle : result.rgb;
        result.rgb = lerp(result.rgb, particle, edge.x * edge.y);
        break;
      }
    }
  }
  return result;
}
#else
half4 CryMT_WaterReflection(half4 planar, half3 viewVec, half3 normal, float4 screenProj, sampler2D sceneMap, sampler2D depthMap)
{
  return planar;
}

half CryMT_WaterSunVis(float4 screenProj, half3 sunDir)
{
  return 1;
}
#endif
#endif

)";

// Local 256x772 river/WaterVolume wetting helper for Illum.cfx & Terrain.cfx (keeps Water.cfx at 15/16 samplers)
const char* const kRiverWetDecl = R"(#ifndef CRYMT_RIVER_WET_DECL
#define CRYMT_RIVER_WET_DECL
struct CryMT_RiverWet
{
  half edge;
  float localRelZ;
  float bankSDF;
  float riverEta;
  float wetMask;
  float2 riverFlow;
};
#if D3D10
sampler2D CryMT_RiverFluidSampler = sampler_state
{
  Texture = Textures/CryMT/vfogp.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

CryMT_RiverWet CryMT_RiverWetInfo(float3 posFromEye)
{
  CryMT_RiverWet O = (CryMT_RiverWet)0;
  float4 meta0 = tex2Dlod(CryMT_RiverFluidSampler, float4(2.0 / 512.0, 1.0, 0, 0));
  if (abs(meta0.w - 4245.0) >= 0.5)
    return O;
  float4 meta7 = tex2Dlod(CryMT_RiverFluidSampler, float4(30.0 / 512.0, 1.0, 0, 0));
  float2 uv = (posFromEye.xy - meta0.xy - meta7.xy) * meta0.z;
  if (any(uv <= 0.004) || any(uv >= 0.996))
    return O;
  float4 wet = tex2Dlod(CryMT_RiverFluidSampler, float4(uv.x, (uv.y * 255.0 + 514.5) / 772.0, 0, 0));
  if (wet.x <= -500.0 || wet.y <= -2.8)
    return O;
  float4 top = tex2Dlod(CryMT_RiverFluidSampler, float4(uv.x, (uv.y * 255.0 + 0.5) / 772.0, 0, 0));
  float4 bot = tex2Dlod(CryMT_RiverFluidSampler, float4(uv.x, (uv.y * 255.0 + 257.5) / 772.0, 0, 0));
  O.edge = smoothstep(0.98, 0.84, length((uv - 0.5) * 2.0));
  O.localRelZ = wet.x;
  O.bankSDF = wet.y;
  O.riverEta = top.w;
  O.wetMask = wet.w;
  O.riverFlow = bot.xy;
  return O;
}
#else
CryMT_RiverWet CryMT_RiverWetInfo(float3 posFromEye)
{
  return (CryMT_RiverWet)0;
}
#endif
#endif

)";

// Rivers, streams & lakes (WaterVols.cfx, WaterSurface.cfx): spline flow vector & bed slope, 2-phase flow advection,
// rock/bank deflection & bow wave / leeward foam streaks, Beer-Lambert depth absorption + shallow SSS, 3D porous shaded foam,
// and local 256x256 (marker 4245) or ocean (marker 4244) interactive ripples/splashes via CryMT_RiverFluidSampler.
const char* const kRiverFluidDecl = R"(#ifndef CRYMT_RIVER_FLUID_DECL
#define CRYMT_RIVER_FLUID_DECL
#if D3D10
sampler2D CryMT_RiverFluidSampler = sampler_state
{
  Texture = Textures/CryMT/vfogp.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

struct CryMT_RiverInfo
{
  float3 relPos;
  float3 flowDirWS;
  float2 effFlowDir;
  float2 uvDeflect;
  float flowSpeed;
  float flowSign;
  float riverSlope;
  float bowImpact;
  float leeWake;
  float2 simNormal;
  float2 simVel;
  float simFoamTrail;
  float simFoamCore;
  float simMask;
  float simCurl;
  float simEta;
  float riverStyle;
};

struct CryMT_RiverFoamData
{
  half web;
  half coreBubbles;
  half fLarge;
  half trailPores;
  half corePores;
  half sunDelta;
};

half CryMT_RiverNoise(float2 p)
{
  float2 i = floor(p);
  float2 f = p - i;
  f = f * f * (3.0 - 2.0 * f);
  float a = frac(sin(dot(i, float2(127.1, 311.7))) * 43758.5453);
  float b = frac(sin(dot(i + float2(1.0, 0.0), float2(127.1, 311.7))) * 43758.5453);
  float c = frac(sin(dot(i + float2(0.0, 1.0), float2(127.1, 311.7))) * 43758.5453);
  float d = frac(sin(dot(i + float2(1.0, 1.0), float2(127.1, 311.7))) * 43758.5453);
  return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float CryMT_RiverTime(float fallbackT)
{
  float4 meta0 = tex2Dlod(CryMT_RiverFluidSampler, float4(2.0 / 512.0, 1.0, 0, 0));
  if (abs(meta0.w - 4245.0) < 0.5)
  {
    float4 meta5 = tex2Dlod(CryMT_RiverFluidSampler, float4(22.0 / 512.0, 1.0, 0, 0));
    float rt = meta5.z + meta5.x + meta5.y;
    if (rt > 0.001)
      return rt;
  }
  else if (abs(meta0.w - 4244.0) < 0.5)
  {
    float4 meta5 = tex2Dlod(CryMT_RiverFluidSampler, float4(22.0 / 512.0, 2052.5 / 2053.0, 0, 0));
    float ot = meta5.z + meta5.x + meta5.y;
    if (ot > 0.001)
      return ot;
  }
  return fallbackT;
}

float CryMT_RiverStyle()
{
  float4 meta0 = tex2Dlod(CryMT_RiverFluidSampler, float4(2.0 / 512.0, 1.0, 0, 0));
  if (abs(meta0.w - 4245.0) < 0.5)
  {
    float4 meta7 = tex2Dlod(CryMT_RiverFluidSampler, float4(30.0 / 512.0, 1.0, 0, 0));
    return floor(clamp(meta7.w + 0.5, 0.0, 2.0));
  }
  else if (abs(meta0.w - 4244.0) < 0.5)
  {
    float4 meta7 = tex2Dlod(CryMT_RiverFluidSampler, float4(30.0 / 512.0, 2052.5 / 2053.0, 0, 0));
    return floor(clamp(meta7.w + 0.5, 0.0, 2.0));
  }
  return 1.0;
}

half CryMT_RiverFluidSample(float3 relPos, out half2 outN, out half2 outVel, out half outFoamTrail, out half outFoamCore, out half outCurl, out half outEta)
{
  outN = 0;
  outVel = 0;
  outFoamTrail = 0;
  outFoamCore = 0;
  outCurl = 0;
  outEta = 0;
  float4 meta0 = tex2Dlod(CryMT_RiverFluidSampler, float4(2.0 / 512.0, 1.0, 0, 0));
  bool isRiver = abs(meta0.w - 4245.0) < 0.5;
  bool isOcean = abs(meta0.w - 4244.0) < 0.5;
  if (!isRiver && !isOcean)
    return 0;
  float4 meta7 = tex2Dlod(CryMT_RiverFluidSampler, float4(30.0 / 512.0, 1.0, 0, 0));
  float waterRelZ = isRiver ? meta7.z : tex2Dlod(CryMT_RiverFluidSampler, float4(10.0 / 512.0, 1.0, 0, 0)).w;
  half zFade = smoothstep(5.5, 1.8, abs(relPos.z - waterRelZ));
  if (zFade < 0.005)
    return 0;
  float2 uv = (relPos.xy - meta0.xy - meta7.xy) * meta0.z;
  if (any(uv <= 0.004) || any(uv >= 0.996))
    return 0;
  float d = length((uv - 0.5) * 2.0);
  half edge = isRiver ? zFade : (smoothstep(0.96, 0.55, d) * zFade);
  float vTop = isRiver ? ((uv.y * 255.0 + 0.5) / 772.0) : ((uv.y * 511.0 + 0.5) / 2053.0);
  float vBot = isRiver ? ((uv.y * 255.0 + 257.5) / 772.0) : ((uv.y * 511.0 + 513.5) / 2053.0);
  half4 top = tex2Dlod(CryMT_RiverFluidSampler, float4(uv.x, vTop, 0, 0));
  half4 bot = tex2Dlod(CryMT_RiverFluidSampler, float4(uv.x, vBot, 0, 0));
  outN = top.xy * edge;
  outVel = bot.xy * edge;
  outFoamTrail = top.z * edge;
  outFoamCore = (isRiver ? bot.w : bot.z * 0.85) * edge;
  outCurl = isRiver ? (bot.z * edge) : 0;
  outEta = isRiver ? (top.w * edge) : 0;
  return edge;
}

half2 CryMT_RiverRippleNormal(float2 worldXY, float2 flowDir, half flowMix, float flowSpd, float tSec, float2 simVel, half simCurl, float dist)
{
  half aa = smoothstep(70.0, 6.0, dist);
  if (aa < 0.01)
    return 0;
  float2 p = float2(-flowDir.y, flowDir.x);
  float cycleRate = 0.26 + flowSpd * 0.18;
  float ph0 = frac(tSec * cycleRate);
  float ph1 = frac(ph0 + 0.5);
  half wB = abs(ph0 * 2.0 - 1.0);
  float slideM = 2.60 * flowMix;
  float2 wA = worldXY - flowDir * (slideM * (ph0 - 0.5)) - simVel * (0.36 * (ph0 - 0.5));
  float2 wB2 = worldXY - flowDir * (slideM * (ph1 - 0.5)) - simVel * (0.36 * (ph1 - 0.5));
  float swirl = clamp(simCurl, -2.0, 2.0) * 0.25;
  wA += float2(sin(wA.y * 0.9), cos(wA.x * 0.9)) * swirl;
  wB2 += float2(sin(wB2.y * 0.9), cos(wB2.x * 0.9)) * swirl;
  float2 k0 = float2(0.58, 0.29);
  float2 k1 = float2(-0.44, 0.88);
  float2 k2 = float2(1.42, 0.95);
  float2 k3 = float2(-1.65, 2.15);
  float phT0 = tSec * lerp(1.1, 2.4, flowMix);
  float phT1 = tSec * lerp(1.6, 3.2, flowMix);
  float phT2 = tSec * 2.1;
  float phT3 = tSec * 2.9;
  half g0A = cos(dot(wA, k0) * 6.283 + phT0);
  half g0B = cos(dot(wB2, k0) * 6.283 + phT0);
  half g1A = cos(dot(wA, k1) * 6.283 - phT1);
  half g1B = cos(dot(wB2, k1) * 6.283 - phT1);
  half g2A = cos(dot(wA, k2) * 6.283 + phT2);
  half g2B = cos(dot(wB2, k2) * 6.283 + phT2);
  half g3A = cos(dot(wA, k3) * 6.283 - phT3);
  half g3B = cos(dot(wB2, k3) * 6.283 - phT3);
  float2 n = k0 * lerp(g0A, g0B, wB) * 0.42
           + k1 * lerp(g1A, g1B, wB) * 0.30
           + k2 * lerp(g2A, g2B, wB) * (0.16 * smoothstep(32.0, 4.0, dist))
           + k3 * lerp(g3A, g3B, wB) * (0.10 * smoothstep(20.0, 2.0, dist));
  return n * (aa * 0.22);
}

void CryMT_RiverFlowPhaseUV(float2 uvCoord, float2 flowDirUv, float tSec, float flowSpd, float scale,
                            out float2 uvA, out float2 uvB, out half wB)
{
  float cycle = frac(tSec * (0.26 + flowSpd * 0.18));
  float cycleB = frac(cycle + 0.5);
  wB = abs(cycle * 2.0 - 1.0);
  float2 adv = flowDirUv * (2.60 * scale);
  uvA = uvCoord * scale - adv * (cycle - 0.5);
  uvB = uvCoord * scale - adv * (cycleB - 0.5) + float2(0.37, 0.61);
}

float3 CryMT_RiverPhysFlow(float3 relPos)
{
  float4 meta0 = tex2Dlod(CryMT_RiverFluidSampler, float4(2.0 / 512.0, 1.0, 0, 0));
  if (abs(meta0.w - 4245.0) >= 0.5)
    return 0;
  float edge = smoothstep(30.0, 20.0, max(abs(relPos.x), abs(relPos.y)));
  if (edge < 0.01)
    return 0;
  float4 meta6 = tex2Dlod(CryMT_RiverFluidSampler, float4(44.0 / 512.0, 1.0, 0, 0));
  float spd = length(meta6.xy);
  if (spd <= 0.05)
    return 0;
  return float3(meta6.xy / spd, spd * edge);
}

CryMT_RiverInfo CryMT_RiverAnalyze(float3 relPos, float4 riverTC, float4 projTC, float waterDepth, float depth,
                                   float invCos, float absViewZ, float farZ, sampler2D depthSamp, int nQuality, half allowFlow)
{
  CryMT_RiverInfo R;
  R.relPos = relPos;
  R.flowDirWS = float3(1, 0, 0);
  R.effFlowDir = float2(1, 0);
  R.uvDeflect = 0;
  R.flowSpeed = 0;
  R.flowSign = 1.0;
  R.riverSlope = 0;
  R.bowImpact = 0;
  R.leeWake = 0;
  R.simNormal = 0;
  R.simVel = 0;
  R.simFoamTrail = 0;
  R.simFoamCore = 0;
  R.simMask = 0;
  R.simCurl = 0;
  R.simEta = 0;
  R.riverStyle = CryMT_RiverStyle();

  float3 dPx = ddx(relPos);
  float3 dPy = ddy(relPos);
  float2 dTCx = ddx(riverTC.xy);
  float2 dTCy = ddy(riverTC.xy);
  float det = dTCx.x * dTCy.y - dTCy.x * dTCx.y;

  float rawSpd = (allowFlow > 0.5) ? abs(riverTC.w) : 0.0;
  if (rawSpd > 0.05 && abs(det) > 1e-8)
  {
    float sgnDet = (det >= 0.0) ? 1.0 : -1.0;
    float sgnWs = (riverTC.w >= 0.0) ? -1.0 : 1.0;
    float3 dPdU = (dPx * dTCy.y - dPy * dTCx.y) * (sgnDet * sgnWs);
    float len3 = length(dPdU);
    if (len3 > 1e-5)
    {
      R.flowDirWS = dPdU / len3;
      R.flowSpeed = clamp(rawSpd, 0.05, 5.0);
      R.flowSign = (riverTC.w >= 0.0) ? 1.0 : -1.0;
      R.riverSlope = saturate(max(-R.flowDirWS.z, abs(R.flowDirWS.z) * 0.55) * 3.5) * saturate(R.flowSpeed * 0.75);
    }
  }

  float2 hDir = R.flowDirWS.xy;
  float hLen = length(hDir);
  hDir = (hLen > 1e-4) ? (hDir / hLen) : float2(1.0, 0.0);
  float3 physFlow = (allowFlow > 0.5) ? CryMT_RiverPhysFlow(relPos) : float3(0, 0, 0);
  if (allowFlow > 0.5 && physFlow.z > 0.05)
  {
    float physW = smoothstep(0.05, 0.35, physFlow.z);
    float2 bDir = (R.flowSpeed > 0.05) ? hDir : physFlow.xy;
    float2 blended = lerp(bDir, physFlow.xy, physW);
    float bLen = length(blended);
    hDir = (bLen > 1e-4) ? (blended / bLen) : physFlow.xy;
    float physSpd = clamp(physFlow.z * 0.45, 0.15, 5.0);
    R.flowSpeed = lerp(R.flowSpeed, physSpd, physW);
    R.riverSlope = max(R.riverSlope, saturate((physFlow.z - 2.0) * 0.10) * physW);
    R.flowDirWS.xy = lerp(R.flowDirWS.xy, physFlow.xy, physW * 0.65);
  }
  R.effFlowDir = hDir;
  float2 hPerp = float2(-hDir.y, hDir.x);

  float depthVert = depth * absViewZ;
  if (allowFlow > 0.5 && nQuality >= 2 && depthVert < 0.75 && R.flowSpeed > 0.05 && projTC.w > 0.5)
  {
    float2 screenUv = projTC.xy / projTC.w;
    float uX = dot(dPx.xy, hDir);
    float uY = dot(dPy.xy, hDir);
    float pX = dot(dPx.xy, hPerp);
    float pY = dot(dPy.xy, hPerp);
    float detS = uX * pY - uY * pX;
    if (abs(detS) > 1e-8)
    {
      float sDet = (detS >= 0.0) ? 1.0 : -1.0;
      float2 sFlow = float2(pY, -pX) * sDet;
      float2 sPerp = float2(-uY, uX) * sDet;
      float sfL = length(sFlow);
      float spL = length(sPerp);
      if (sfL > 1e-5 && spL > 1e-5)
      {
        float stepUv = clamp(0.40 / max(projTC.w, 0.8), 0.0020, 0.012);
        float2 dFlowUv = (sFlow / sfL) * stepUv;
        float2 dPerpUv = (sPerp / spL) * stepUv;
        float depthCap = min(depthVert, 1.5);
        float rawUp    = (tex2Dlod(depthSamp, float4(clamp(screenUv - dFlowUv, 0.003, 0.997), 0, 0)).r * farZ - waterDepth) * invCos * absViewZ;
        float rawDown  = (tex2Dlod(depthSamp, float4(clamp(screenUv + dFlowUv, 0.003, 0.997), 0, 0)).r * farZ - waterDepth) * invCos * absViewZ;
        float rawLeft  = (tex2Dlod(depthSamp, float4(clamp(screenUv - dPerpUv, 0.003, 0.997), 0, 0)).r * farZ - waterDepth) * invCos * absViewZ;
        float rawRight = (tex2Dlod(depthSamp, float4(clamp(screenUv + dPerpUv, 0.003, 0.997), 0, 0)).r * farZ - waterDepth) * invCos * absViewZ;
        float dUp    = (rawUp    < -0.18) ? depthCap : clamp(rawUp,    0.0, 1.5);
        float dDown  = (rawDown  < -0.18) ? depthCap : clamp(rawDown,  0.0, 1.5);
        float dLeft  = (rawLeft  < -0.18) ? depthCap : clamp(rawLeft,  0.0, 1.5);
        float dRight = (rawRight < -0.18) ? depthCap : clamp(rawRight, 0.0, 1.5);
        float shallowGate = smoothstep(0.42, 0.03, depthVert);
        float flowAct = saturate((R.flowSpeed - 0.12) * 0.95);
        R.bowImpact = saturate((dUp - dDown) * 2.1 + max(depthCap - dDown, 0.0) * 0.90) * shallowGate * smoothstep(0.50, 0.02, min(depthCap, dDown)) * flowAct;
        R.leeWake = saturate((dDown - dUp) * 1.9) * shallowGate * smoothstep(0.50, 0.02, dUp) * smoothstep(0.015, 0.12, depthCap) * flowAct;
        float defGate = smoothstep(0.55, 0.04, depthVert) * flowAct;
        float gAlong = dDown - dUp;
        float gPerp = dRight - dLeft;
        R.uvDeflect = float2(clamp(gAlong * 0.14, -0.14, 0.14), clamp(gPerp * 0.16, -0.16, 0.16)) * defGate;
      }
    }
  }

  R.simMask = CryMT_RiverFluidSample(relPos, R.simNormal, R.simVel, R.simFoamTrail, R.simFoamCore, R.simCurl, R.simEta);
  return R;
}

void CryMT_RiverBubbleLayerFast(float2 p, float t, float rad, out half outEdge, out half outHole, out half2 outNorm)
{
  float2 i = floor(p);
  float2 f = frac(p) - 0.5;
  float2 h2 = frac(sin(float2(dot(i, float2(127.1, 311.7)), dot(i, float2(269.5, 183.3)))) * 43758.5453);
  float lifeFade = sin(frac(t * 0.35 + h2.x * 6.283 + h2.y * 3.17) * 3.14159);
  float2 diff = f - (h2 - 0.5) * 0.32;
  float d = length(diff);
  outEdge = smoothstep(rad * 0.42, rad * 0.85, d) * smoothstep(rad * 1.15, rad * 0.85, d) * lifeFade;
  outHole = smoothstep(rad * 0.78, rad * 0.15, d) * lifeFade;
  outNorm = (d > 1e-4) ? (diff / max(d, 0.05) * lifeFade) : half2(0, 0);
}

half4 CryMT_RiverFoamBubbles(float2 uvWorld, float t)
{
  half e0 = 0, h0 = 0, e1 = 0, h1 = 0;
  half2 n0 = 0, n1 = 0;
  CryMT_RiverBubbleLayerFast(uvWorld * 24.0, t, 0.33, e0, h0, n0);
  CryMT_RiverBubbleLayerFast(uvWorld * 52.0 + float2(7.3, 4.1), t * 1.35, 0.30, e1, h1, n1);
  return half4(saturate(e0 * 0.85 + e1 * 0.95), saturate(h0 * 0.85 + h1 * 0.45), clamp(n0 * 0.65 + n1 * 0.55, -1.0, 1.0));
}

CryMT_RiverFoamData CryMT_RiverFoamTexGloss(sampler2D glossSamp, float2 worldXY, float2 effFlow, float tSec, float flowSpd, float2 simVel, half simCurl, float dist, half streakMix, half allowFlow, float3 sunDir)
{
  CryMT_RiverFoamData O = (CryMT_RiverFoamData)0;
  float spdEff = (allowFlow > 0.5) ? clamp(flowSpd, 0.0, 3.5) : 0.0;
  half flowMix = smoothstep(0.02, 0.25, spdEff);
  float simLen = length(simVel);
  half simW = saturate(simLen * 1.4);
  float2 advVec = lerp(effFlow * (spdEff * 0.92 * flowMix), simVel * 0.85 + effFlow * (spdEff * 0.35 * flowMix), simW) + float2(simCurl, -simCurl) * 0.06;
  float phaseJit = CryMT_RiverNoise(worldXY * 0.13) * 0.50 + CryMT_RiverNoise(worldXY * 0.31) * 0.22;
  float cycM0 = frac(tSec * (0.16 + spdEff * 0.08 + simLen * 0.05) + phaseJit);
  float cycM1 = frac(cycM0 + 0.5);
  half wM = abs(cycM0 * 2.0 - 1.0);
  float cycF0 = frac(tSec * (0.38 + spdEff * 0.14 + simLen * 0.08) + phaseJit * 1.37);
  float cycF1 = frac(cycF0 + 0.5);
  half wF = abs(cycF0 * 2.0 - 1.0);
  float2 fDir = (flowMix > 0.05 && allowFlow > 0.5) ? effFlow : ((simLen > 0.06) ? (simVel / simLen) : float2(1.0, 0.0));
  float2 curlSwirl = float2(-fDir.y, fDir.x) * clamp(simCurl, -3.0, 3.0);
  float2 velMacro = advVec * 1.85;
  float2 wMA = worldXY - velMacro * (cycM0 - 0.5) + curlSwirl * (0.16 * (cycM0 - 0.5));
  float2 wMB = worldXY - velMacro * (cycM1 - 0.5) + curlSwirl * (0.16 * (cycM1 - 0.5));
  float2 wFA = worldXY - advVec * (cycF0 - 0.5);
  float2 wFB = worldXY - advVec * (cycF1 - 0.5);
  float2 rMedA  = float2( wMA.x * 0.7986 - wMA.y * 0.6018,  wMA.x * 0.6018 + wMA.y * 0.7986) * 0.73;
  float2 rMedB  = float2( wMB.x * 0.7986 - wMB.y * 0.6018,  wMB.x * 0.6018 + wMB.y * 0.7986) * 0.73 + float2(0.37, 0.61);
  float2 rFineA = float2(-wFA.x * 0.3907 - wFA.y * 0.9205,  wFA.x * 0.9205 - wFA.y * 0.3907) * 1.43;
  float2 rFineB = float2(-wFB.x * 0.3907 - wFB.y * 0.9205,  wFB.x * 0.9205 - wFB.y * 0.3907) * 1.43 + float2(0.53, 0.19);
  float2 rBubA  = float2( wFA.x * 0.3907 + wFA.y * 0.9205, -wFA.x * 0.9205 + wFA.y * 0.3907) * 2.81;
  float2 rBubB  = float2( wFB.x * 0.3907 + wFB.y * 0.9205, -wFB.x * 0.9205 + wFB.y * 0.3907) * 2.81 + float2(0.71, 0.29);
  half fLarge = saturate(lerp(tex2D(glossSamp, wMA * 0.42).r, tex2D(glossSamp, wMB * 0.42 + float2(0.37, 0.61)).r, wM));
  float2 warp = float2(fLarge - 0.5, 0.5 - fLarge) * 0.085 + curlSwirl * ((fLarge - 0.5) * 0.036);
  half fMed = lerp(tex2D(glossSamp, rMedA + warp).r, tex2D(glossSamp, rMedB + warp).r, wM);
  half fStr = lerp(tex2D(glossSamp, rMedA + warp - fDir * 0.18).r, tex2D(glossSamp, rMedB + warp - fDir * 0.18).r, wM);
  fMed = lerp(fMed, (fMed * 0.55 + fStr * 0.45), streakMix * max(flowMix, simW));
  float2 warp2 = warp + float2(-(fMed - 0.5), fMed - 0.5) * 0.048 + curlSwirl * ((fMed - 0.5) * 0.025);
  half nearDetail = smoothstep(26.0, 3.5, dist);
  half fFine = lerp(0.5, lerp(tex2D(glossSamp, rFineA + warp2 * 1.4).r, tex2D(glossSamp, rFineB + warp2 * 1.4).r, wF), nearDetail);
  half fBubble = lerp(0.5, lerp(tex2D(glossSamp, rBubA + warp2 * 1.8).r, tex2D(glossSamp, rBubB + warp2 * 1.8).r, wF), nearDetail);
  float2 sunOff = sunDir.xy * 0.015;
  half fFineSun = lerp(0.5, lerp(tex2D(glossSamp, rFineA + warp2 * 1.4 + sunOff).r, tex2D(glossSamp, rFineB + warp2 * 1.4 + sunOff).r, wF), nearDetail);
  half macroEnv = smoothstep(0.18, 0.78, fLarge);
  half crymtVein = pow(saturate(1.0 - abs(fMed * 2.0 - 1.0)), 3.0) * macroEnv * nearDetail;
  half crymtFineWeb = pow(saturate(1.0 - abs(fFine * 2.0 - 1.0)), 3.2) * smoothstep(0.22, 0.74, fMed) * nearDetail;
  half netCut = saturate(fMed * 0.45 + fFine * 0.35 + fBubble * 0.20 + crymtVein * 0.42 + crymtFineWeb * 0.34);
  O.web = saturate(macroEnv * lerp(0.55, 1.15, netCut) * 0.75 + crymtVein * 0.35 + crymtFineWeb * 0.25);
  O.coreBubbles = saturate(smoothstep(0.14, 0.74, fLarge) * 0.42 + fMed * 0.24 + fFine * 0.20 + fBubble * 0.18 + crymtVein * 0.28 + crymtFineWeb * 0.20);
  O.fLarge = fLarge;
  O.trailPores = lerp(1.0, smoothstep(0.28, 0.68, fFine * 0.40 + fBubble * 0.60 + crymtFineWeb * 0.18), nearDetail * 0.84);
  O.corePores = lerp(1.0, smoothstep(0.28, 0.68, fFine * 0.50 + fBubble * 0.50 + crymtVein * 0.18), nearDetail * 0.80);
  O.sunDelta = fFine - fFineSun;
  return O;
}

CryMT_RiverFoamData CryMT_RiverFoamTexProc(float2 worldXY, float2 effFlow, float tSec, float flowSpd, float2 simVel, half simCurl, float dist, half streakMix, half allowFlow, float3 sunDir)
{
  CryMT_RiverFoamData O = (CryMT_RiverFoamData)0;
  float spdEff = (allowFlow > 0.5) ? clamp(flowSpd, 0.0, 3.5) : 0.0;
  half flowMix = smoothstep(0.02, 0.25, spdEff);
  float simLen = length(simVel);
  half simW = saturate(simLen * 1.4);
  float2 advVec = lerp(effFlow * (spdEff * 0.92 * flowMix), simVel * 0.85 + effFlow * (spdEff * 0.35 * flowMix), simW) + float2(simCurl, -simCurl) * 0.06;
  float phaseJit = CryMT_RiverNoise(worldXY * 0.13) * 0.50 + CryMT_RiverNoise(worldXY * 0.31) * 0.22;
  float cycM0 = frac(tSec * (0.16 + spdEff * 0.08 + simLen * 0.05) + phaseJit);
  float cycM1 = frac(cycM0 + 0.5);
  half wM = abs(cycM0 * 2.0 - 1.0);
  float cycF0 = frac(tSec * (0.38 + spdEff * 0.14 + simLen * 0.08) + phaseJit * 1.37);
  float cycF1 = frac(cycF0 + 0.5);
  half wF = abs(cycF0 * 2.0 - 1.0);
  float2 fDir = (flowMix > 0.05 && allowFlow > 0.5) ? effFlow : ((simLen > 0.06) ? (simVel / simLen) : float2(1.0, 0.0));
  float2 curlSwirl = float2(-fDir.y, fDir.x) * clamp(simCurl, -3.0, 3.0);
  float2 velMacro = advVec * 1.85;
  float2 wMA = worldXY - velMacro * (cycM0 - 0.5) + curlSwirl * (0.16 * (cycM0 - 0.5));
  float2 wMB = worldXY - velMacro * (cycM1 - 0.5) + curlSwirl * (0.16 * (cycM1 - 0.5));
  float2 wFA = worldXY - advVec * (cycF0 - 0.5);
  float2 wFB = worldXY - advVec * (cycF1 - 0.5);
  float2 rMedA  = float2( wMA.x * 0.7986 - wMA.y * 0.6018,  wMA.x * 0.6018 + wMA.y * 0.7986) * 1.24;
  float2 rMedB  = float2( wMB.x * 0.7986 - wMB.y * 0.6018,  wMB.x * 0.6018 + wMB.y * 0.7986) * 1.24 + float2(0.73, 1.19);
  float2 rFineA = float2(-wFA.x * 0.3907 - wFA.y * 0.9205,  wFA.x * 0.9205 - wFA.y * 0.3907) * 2.45;
  float2 rFineB = float2(-wFB.x * 0.3907 - wFB.y * 0.9205,  wFB.x * 0.9205 - wFB.y * 0.3907) * 2.45 + float2(1.13, 0.47);
  float2 rBubA  = float2( wFA.x * 0.3907 + wFA.y * 0.9205, -wFA.x * 0.9205 + wFA.y * 0.3907) * 4.82;
  float2 rBubB  = float2( wFB.x * 0.3907 + wFB.y * 0.9205, -wFB.x * 0.9205 + wFB.y * 0.3907) * 4.82 + float2(1.71, 0.89);
  half fLarge = saturate(lerp(CryMT_RiverNoise(wMA * 0.72), CryMT_RiverNoise(wMB * 0.72 + float2(0.71, 1.13)), wM));
  float2 warp = float2(fLarge - 0.5, 0.5 - fLarge) * 0.20 + curlSwirl * ((fLarge - 0.5) * 0.068);
  half fMed = lerp(CryMT_RiverNoise(rMedA + warp), CryMT_RiverNoise(rMedB + warp), wM);
  half fStr = lerp(CryMT_RiverNoise(rMedA + warp - fDir * 0.25), CryMT_RiverNoise(rMedB + warp - fDir * 0.25), wM);
  fMed = lerp(fMed, (fMed * 0.55 + fStr * 0.45), streakMix * max(flowMix, simW));
  float2 warp2 = warp + float2(-(fMed - 0.5), fMed - 0.5) * 0.11 + curlSwirl * ((fMed - 0.5) * 0.055);
  half nearDetail = smoothstep(26.0, 3.5, dist);
  half fFine = lerp(0.5, lerp(CryMT_RiverNoise(rFineA + warp2 * 1.4), CryMT_RiverNoise(rFineB + warp2 * 1.4), wF), nearDetail);
  half fBubble = lerp(0.5, lerp(CryMT_RiverNoise(rBubA + warp2 * 1.8), CryMT_RiverNoise(rBubB + warp2 * 1.8), wF), nearDetail);
  float2 sunOff = sunDir.xy * 0.045;
  half fFineSun = lerp(0.5, lerp(CryMT_RiverNoise(rFineA + warp2 * 1.4 + sunOff), CryMT_RiverNoise(rFineB + warp2 * 1.4 + sunOff), wF), nearDetail);
  half macroEnv = smoothstep(0.18, 0.78, fLarge);
  half crymtVein = pow(saturate(1.0 - abs(fMed * 2.0 - 1.0)), 3.0) * macroEnv * nearDetail;
  half crymtFineWeb = pow(saturate(1.0 - abs(fFine * 2.0 - 1.0)), 3.2) * smoothstep(0.22, 0.74, fMed) * nearDetail;
  half netCut = saturate(fMed * 0.45 + fFine * 0.35 + fBubble * 0.20 + crymtVein * 0.42 + crymtFineWeb * 0.34);
  O.web = saturate(macroEnv * lerp(0.55, 1.15, netCut) * 0.75 + crymtVein * 0.35 + crymtFineWeb * 0.25);
  O.coreBubbles = saturate(smoothstep(0.14, 0.74, fLarge) * 0.42 + fMed * 0.24 + fFine * 0.20 + fBubble * 0.18 + crymtVein * 0.28 + crymtFineWeb * 0.20);
  O.fLarge = fLarge;
  O.trailPores = lerp(1.0, smoothstep(0.28, 0.68, fFine * 0.40 + fBubble * 0.60 + crymtFineWeb * 0.18), nearDetail * 0.84);
  O.corePores = lerp(1.0, smoothstep(0.28, 0.68, fFine * 0.50 + fBubble * 0.50 + crymtVein * 0.18), nearDetail * 0.80);
  O.sunDelta = fFine - fFineSun;
  return O;
}

void CryMT_RiverOpticsAndFoam(CryMT_RiverInfo R, float2 splineUV, float2 worldXY, float depth, float depthVert, half softIntersect, half3 refractColor, half3 cSunShading,
                              half3 sunDir, half3 sunCol, half3 skyCol, half shadowVis, half shadowStr, half shadowFloor,
                              half foamMul, half3 foamNormal, half extraFoam, float tSec, CryMT_RiverFoamData fTex,
                              inout half3 reflectCol, inout half3 waterColor, out half foamSuppress)
{
  half shMul = lerp(1.0, lerp(shadowFloor, 1.0, shadowVis), shadowStr);
  half dist = length(R.relPos);
  half farFade = smoothstep(75.0, 16.0, dist);
  half rStyle = R.riverStyle;
  float depthEff = lerp(depthVert, depth, 0.15);

  // River/lake style: 0=vanilla (author colors intact), 1=balanced (default), 2=ocean (ocean-grade Beer-Lambert + scatter)
  half absorbMix = (rStyle < 0.5) ? 0.0 : ((rStyle < 1.5) ? 0.22 : 0.78);
  half sssScale  = (rStyle < 0.5) ? 0.0 : ((rStyle < 1.5) ? 0.11 : 0.26);
  half foamScale = (rStyle < 0.5) ? 0.55 : ((rStyle < 1.5) ? 0.85 : 1.00);

  if (absorbMix > 0.005)
  {
    half optD = min(max(depthEff - 0.06, 0.0), 4.0);
    half3 absorb = exp(-optD * half3(0.32, 0.11, 0.07) * (1.0 - R.riverSlope * 0.22));
    half lightNorm = saturate(dot(max(skyCol, 0) + min(max(sunCol, 0), half3(2.0, 2.0, 2.0)), half3(0.333, 0.333, 0.333)) * 0.42);
    half3 envTint = normalize(max(skyCol, half3(0.02, 0.03, 0.04)));
    half3 deepTint = normalize(max(refractColor, half3(0.02, 0.04, 0.05)));
    half3 waterHue = lerp(half3(0.12, 0.42, 0.46) * (0.55 + 0.75 * envTint), deepTint * 0.55, 0.42 * smoothstep(0.6, 2.4, depthEff));
    half3 scatter = waterHue * lightNorm;
    half beerW = smoothstep(0.02, 0.20, depthEff) * smoothstep(5.5, 1.8, depthEff) * absorbMix;
    half3 refrTinted = refractColor * absorb + scatter * (1.0 - absorb);
    waterColor = lerp(waterColor, refrTinted + (waterColor - refractColor), beerW);
  }

  // Subtle shallow SSS only on sunlit rapids, rock bow waves & CFD crests (no glow on flat water)
  if (sssScale > 0.005)
  {
    half crestSssMask = smoothstep(0.03, 0.20, depthEff) * smoothstep(2.2, 0.22, depthEff) *
                        saturate(R.bowImpact * 1.15 + R.riverSlope * 1.35 + saturate(R.simEta * 14.0)) *
                        saturate(sunDir.z * 4.0) * shMul * farFade;
    half3 sssCol = half3(0.14, 0.46, 0.35) * (0.28 + 0.72 * shMul) * max(cSunShading, half3(0.25, 0.28, 0.30));
    waterColor += sssCol * crestSssMask * sssScale;
  }

  // 2-channel ocean-grade 3D-lit lacy trails + porous core foam (all depth gates on vertical depthVert)
  half flowAct = saturate((R.flowSpeed - 0.35) * 0.85);
  half shoreLace = smoothstep(0.24, 0.02, depthVert) * smoothstep(0.008, 0.06, depthVert) * flowAct;
  half bowW = R.bowImpact * 1.00;
  half leeW = R.leeWake * 0.85;
  half rapW = R.riverSlope * 1.00;
  half edgeW = shoreLace * 0.34;
  half foamEdge = smoothstep(0.008, 0.065, depthVert);

  half trailAmt = saturate((leeW + edgeW) * foamScale + R.simFoamTrail * 1.15 + extraFoam * 0.55 * foamScale);
  half coreAmt  = saturate((bowW + rapW) * foamScale + R.simFoamCore * 1.10 + extraFoam * 0.45 * foamScale);
  half trailThr = clamp(lerp(0.88, 0.56, trailAmt), 0.52, 0.92);
  half coreThr  = clamp(lerp(0.84, 0.54, coreAmt), 0.50, 0.90);
  half trailMask = smoothstep(trailThr - 0.045, trailThr + 0.045, fTex.web) * fTex.trailPores * smoothstep(0.06, 0.30, trailAmt);
  half coreMask  = smoothstep(coreThr - 0.055, coreThr + 0.055, fTex.coreBubbles) * fTex.corePores * smoothstep(0.05, 0.28, coreAmt) * 0.92;
  half foamMask  = saturate(max(trailMask, coreMask));
  half foamAlpha = foamMask * foamEdge * max(foamMul, 0.35);

  half NdotL = saturate(dot(normalize(foamNormal + half3(0, 0, 1.15)), normalize(sunDir)) * 0.65 + 0.35);
  half foamBump = saturate(0.72 + (fTex.fLarge - 0.5) * 0.45 + fTex.sunDelta * 2.1 * coreMask);
  half foamEdgeAO = 1.0 - smoothstep(0.15, 0.85, coreMask) * saturate(0.48 - (fTex.coreBubbles - 0.35)) * 0.24;
  half3 foamSun = min(max(sunCol, half3(0, 0, 0)), half3(3.0, 3.0, 3.0)) * saturate(sunDir.z * 2.5);
  half3 foamLit = (max(skyCol, half3(0.18, 0.20, 0.24)) * (0.68 + 0.18 * NdotL) + foamSun * shMul * foamBump * NdotL * 0.88) * foamEdgeAO;
  half foamLuma = dot(foamLit, half3(0.299, 0.587, 0.114));
  foamLit = lerp(foamLuma.xxx * half3(0.96, 0.98, 1.02), foamLit, 0.48);

  half nearBubble = smoothstep(10.0, 1.5, dist);
  if (nearBubble > 0.01 && foamMask > 0.03)
  {
    half4 rBub = CryMT_RiverFoamBubbles(worldXY, tSec) * nearBubble;
    foamAlpha *= (1.0 - rBub.y * 0.32 * saturate(trailMask * (1.0 - coreMask)));
    half3 rBubN = normalize(half3(foamNormal.xy + rBub.zw * 0.75, max(foamNormal.z, 0.45)));
    half rBubAmb = saturate(0.55 + 0.45 * dot(rBubN, normalize(half3(0.2, 0.2, 1.0))));
    half rBubSun = pow(saturate(dot(normalize(-normalize(R.relPos) + sunDir), rBubN)), 64.0) * saturate(sunDir.z * 2.5);
    foamLit += (max(skyCol, half3(0.18, 0.20, 0.24)) * (0.42 * rBubAmb) + foamSun * shMul * rBubSun * 0.85) * rBub.x;
  }

  // Subtle non-tiled bottom caustics in sunlit clear shallows (37-deg rotated second layer + clamped HDR sun)
  if (rStyle > 0.5 && depthEff > 0.06 && depthEff < 2.20)
  {
    half3 cSun = min(max(sunCol, half3(0, 0, 0)), half3(1.5, 1.5, 1.5));
    float2 cShift = R.simVel * 0.35 + R.effFlowDir * 0.28;
    float2 cUvA = (worldXY - cShift * tSec + foamNormal.xy * 0.40) * 1.45;
    float2 pB = (worldXY + cShift * (tSec * 0.65) + foamNormal.xy * 0.40) * 1.95 + float2(2.7, 1.3);
    float2 cUvB = float2(0.80 * pB.x - 0.60 * pB.y, 0.60 * pB.x + 0.80 * pB.y);
    half cA = pow(saturate(1.0 - abs(CryMT_RiverNoise(cUvA) * 2.0 - 1.0)), 3.0);
    half cB = pow(saturate(1.0 - abs(CryMT_RiverNoise(cUvB) * 2.0 - 1.0)), 3.0);
    half cGate = smoothstep(0.10, 0.35, depthEff) * smoothstep(1.80, 0.45, depthEff) *
                 saturate(sunDir.z * 4.0) * shMul * (1.0 - saturate(foamAlpha * 1.2)) * smoothstep(28.0, 5.0, dist);
    waterColor += refractColor * cSun * (cA * cB * cGate * ((rStyle > 1.5) ? 0.26 : 0.16));
  }

  reflectCol *= (1.0 - foamAlpha * 0.62);
  waterColor = lerp(waterColor, foamLit, foamAlpha * 0.78);
  foamSuppress = 1.0 - saturate(foamAlpha * 0.88);
}
#else
struct CryMT_RiverInfo
{
  float3 relPos;
  float3 flowDirWS;
  float2 effFlowDir;
  float2 uvDeflect;
  float flowSpeed;
  float flowSign;
  float riverSlope;
  float bowImpact;
  float leeWake;
  float2 simNormal;
  float2 simVel;
  float simFoamTrail;
  float simFoamCore;
  float simMask;
  float simCurl;
  float simEta;
  float riverStyle;
};

struct CryMT_RiverFoamData
{
  half web;
  half coreBubbles;
  half fLarge;
  half trailPores;
  half corePores;
  half sunDelta;
};

float CryMT_RiverTime(float fallbackT)
{
  return fallbackT;
}

float CryMT_RiverStyle()
{
  return 1.0;
}

half2 CryMT_RiverRippleNormal(float2 worldXY, float2 flowDir, half flowMix, float flowSpd, float tSec, float2 simVel, half simCurl, float dist)
{
  return 0;
}

void CryMT_RiverFlowPhaseUV(float2 uvCoord, float2 flowDirUv, float tSec, float flowSpd, float scale,
                            out float2 uvA, out float2 uvB, out half wB)
{
  uvA = uvCoord * scale;
  uvB = uvCoord * scale;
  wB = 0;
}

CryMT_RiverInfo CryMT_RiverAnalyze(float3 relPos, float4 riverTC, float4 projTC, float waterDepth, float depth,
                                   float invCos, float absViewZ, float farZ, sampler2D depthSamp, int nQuality, half allowFlow)
{
  CryMT_RiverInfo R = (CryMT_RiverInfo)0;
  R.flowDirWS = float3(1, 0, 0);
  R.effFlowDir = float2(1, 0);
  return R;
}

half4 CryMT_RiverFoamBubbles(float2 uvWorld, float t)
{
  return 0;
}

CryMT_RiverFoamData CryMT_RiverFoamTexGloss(sampler2D glossSamp, float2 worldXY, float2 effFlow, float tSec, float flowSpd, float2 simVel, half simCurl, float dist, half streakMix, half allowFlow, float3 sunDir)
{
  return (CryMT_RiverFoamData)0;
}

CryMT_RiverFoamData CryMT_RiverFoamTexProc(float2 worldXY, float2 effFlow, float tSec, float flowSpd, float2 simVel, half simCurl, float dist, half streakMix, half allowFlow, float3 sunDir)
{
  return (CryMT_RiverFoamData)0;
}

void CryMT_RiverOpticsAndFoam(CryMT_RiverInfo R, float2 splineUV, float2 worldXY, float depth, float depthVert, half softIntersect, half3 refractColor, half3 cSunShading,
                              half3 sunDir, half3 sunCol, half3 skyCol, half shadowVis, half shadowStr, half shadowFloor,
                              half foamMul, half3 foamNormal, half extraFoam, float tSec, CryMT_RiverFoamData fTex,
                              inout half3 reflectCol, inout half3 waterColor, out half foamSuppress)
{
  foamSuppress = 1;
}
#endif
#endif

)";

const char* const kEnvSamplerDecl = R"(#ifndef CRYMT_ENV_DECL
#define CRYMT_ENV_DECL
#if D3D10
// CryMT environment reflection: the placeholder Textures/CryMT/env.dds (a black cube) where CryMT's D3D12 back end
// shows its environment cube (CRYMT_ENVMAP).
samplerCUBE CryMT_EnvSampler = sampler_state
{
  Texture = Textures/CryMT/env.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = LINEAR;
  AddressU = Clamp;
  AddressV = Clamp;
};
#endif
#endif

)";

// CryMT GI: the engine binds the placeholder Textures/CryMT/gi.dds (all zero: the ambient stays as it was); CryMT's
// D3D12 back end shows its GI texture in its place. rgb = indirect light added, a = share of the engine's ambient
// replaced (sky occlusion) plus flags (below).
const char* const kGiCoreDecl = R"(#ifndef CRYMT_GI_DECL
#define CRYMT_GI_DECL
#if D3D10
sampler2D CryMT_GISampler = sampler_state
{
  Texture = Textures/CryMT/gi.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

// 16x1 RGBA32F structured runtime flags/parameters (0 sampler slots, no fp16 bit-packing).
// slot 0: (active, pbrLite, pbrEnvOff, specShadowOn)
// slot 1: (envSunOn, envCubeFor2D, pbrEnergyOff, pbrSmithOff)
// slot 2: (pbrLightFresnelOff, truePbrOn, skinPbrOn, microShadowMode)
// slot 3: (envShapeWeak, suitScale, pomOff, leafAoKeepSsao)
// slot 4: (rainPuddlesOn, floraVarOn, floraWetOn, rainWet)
// slot 5: (rainPhase8, giControlMask, giControlStartM, matSsrOn)
// slot 6: (skinTrans, 0, 0, 0)
Texture2D CryMT_ParamsTex : register(t20);

float4 CryMT_Param(int slot)
{
  return CryMT_ParamsTex.Load(int3(slot, 0, 0));
}

bool CryMT_MatSsrActive()
{
  return CryMT_Param(0).x > 0.5 && CryMT_Param(5).w > 0.5;
}

// a = share + 2 where CryMT's GI is in effect. Which of the engine's terms it replaces: the top-left texel's a / 2
// (bits: 1 SSAO, 2 the objects' RAM, 4 their sky amount, 8 TerrainAO, 16 the terrain's vertex AO; its rgb 0). The
// placeholder (no GI) is 0: everything as the engine has it.
half4 CryMT_GI(float4 screenProj)
{
  return tex2D(CryMT_GISampler, screenProj.xy / screenProj.w);
}

half CryMT_GIFlags(half w)
{
  return floor(w * 0.5);
}

half CryMT_GIShare(half w)
{
  return saturate(w - 2 * CryMT_GIFlags(w));
}

half3 CryMT_GIAmbient(half3 ambient, float4 screenProj)
{
  half4 gi = CryMT_GI(screenProj);
  return ambient * (1 - CryMT_GIShare(gi.w)) + gi.xyz;
}

// The share of the sky the GI sees (1 - its occlusion), for all specular (specular occlusion): the environment map's
// reflection is shaded by the ambient and diffuse light only, and shadow maps miss the inner faces of one-layer roofs
// and walls, so metal glinted in shadowed rooms. Off for now (the user, 2026-11-09: comparing the reflections without it);
// it was: return 1 - CryMT_GIShare(CryMT_GI(screenProj).w);
half CryMT_GISpecular(float4 screenProj)
{
  return 1;
}

// The top-left texel's a / 2: the mask of the engine's terms the GI replaces (bits below; 32: the particles' GI,
// Particles.cfi) plus 64 x half the distance (metres) from which the engine's TerrainAO takes over from the GI again.
float CryMT_GIControl()
{
  float4 p0 = CryMT_Param(0);
  return p0.x > 0.5 ? CryMT_Param(5).y : 0;
}

// Whether the GI replaces the engine's term `bit` at this pixel.
bool CryMT_GIReplaces(float4 screenProj, half bit)
{
  if (CryMT_Param(0).x < 0.5)
    return false;
  float mask = CryMT_Param(5).y;
  return CryMT_GIFlags(CryMT_GI(screenProj).w) > 0.5 && fmod(floor(mask / bit), 2) > 0.5;
}

// How much of a baked term the GI hands back at this distance (metres in slot 5.z): none up to `start`, all from 2.5 x `start`.
half CryMT_GIBakedShare(float4 screenProj)
{
  if (CryMT_Param(0).x < 0.5)
    return 0;
  float start = CryMT_Param(5).z;
  return start > 0 ? saturate((screenProj.w - start) / (1.5 * start)) : 0;
}

// The engine's TerrainAO (under the trees; a 2.5D map: one canopy height per terrain cell): near the camera the GI's
// own occlusion takes its place (bit 8), further the engine's (far trees are sprites, beyond the voxels).
half CryMT_GITerrainAOMix(float4 screenProj, half tao)
{
  if (!CryMT_GIReplaces(screenProj, 8))
    return tao;
  return lerp(1, tao, CryMT_GIBakedShare(screenProj));
}

// The engine's SSAO term, or 1 where the GI's occlusion replaces it.
half CryMT_GISSAOMix(float4 screenProj, half ssao)
{
  return CryMT_GIReplaces(screenProj, 1) ? 1 : ssao;
}

// Leaves keep the engine's SSAO (slot 3.w == 1; the panel's "Затенение листвы").
half CryMT_LeavesSSAOMix(float4 screenProj, half ssao)
{
  return (CryMT_Param(0).x > 0.5 && CryMT_Param(3).w > 0.5) ? ssao : CryMT_GISSAOMix(screenProj, ssao);
}

// A baked occlusion factor (bit: 2 RAM, 4 sky amount, 8 TerrainAO, 16 the terrain's vertex AO), or 1 where the GI
// replaces it.
half CryMT_GIBakedMix(float4 screenProj, half baked, half bit)
{
#ifdef CRYMT_IS_GLASS
  return baked;
#else
  return CryMT_GIReplaces(screenProj, bit) ? lerp(1, baked, CryMT_GIBakedShare(screenProj)) : baked;
#endif
}
#else
half3 CryMT_GIAmbient(half3 ambient, float4 screenProj)
{
  return ambient;
}

half CryMT_GISpecular(float4 screenProj)
{
  return 1;
}

half CryMT_GISSAOMix(float4 screenProj, half ssao)
{
  return ssao;
}

half CryMT_LeavesSSAOMix(float4 screenProj, half ssao)
{
  return ssao;
}

half CryMT_GIBakedMix(float4 screenProj, half baked, half bit)
{
  return baked;
}

half CryMT_GITerrainAOMix(float4 screenProj, half tao)
{
  return tao;
}

bool CryMT_MatSsrActive()
{
  return false;
}
#endif
#endif

)";

const char* const kSssCoreDecl = R"(#ifndef CRYMT_SSS_DECL
#define CRYMT_SSS_DECL
#if D3D10
#ifndef CRYMT_SSS_CORE_TEX_DECL
#define CRYMT_SSS_CORE_TEX_DECL
// CryMT's screen-space shadows and local GTAO (Bend Studio's, D3D12 back end), bound at t26 without consuming a sampler slot.
Texture2D CryMT_SSSTex : register(t26);

float4 CryMT_LoadSSS(float4 screenProj)
{
  uint w = 0, h = 0;
  CryMT_SSSTex.GetDimensions(w, h);
  if (w == 0 || h == 0)
    return 0;
  float2 uv = saturate(screenProj.xy / max(screenProj.w, 1e-5));
  return CryMT_SSSTex.Load(int3(min((uint)(uv.x * (float)w), w - 1), min((uint)(uv.y * (float)h), h - 1), 0));
}
#endif

// The sun's shadow from the screen's shadow mask (red) taken with the screen-space shadows: the deferred shadow pass
// adds them only within the shadow maps' cascades, beyond them it draws nothing; here they reach as far as the back
// end's reach (CRYMT_SSS_REACH, the AO page).
half CryMT_SunShadow(half mask, float4 screenProj)
{
  return max(mask, CryMT_LoadSSS(screenProj).r);
}

half CryMT_ContactShadow(float4 screenProj)
{
  return CryMT_LoadSSS(screenProj).r;
}

half CryMT_LocalContactShadow(float4 screenProj)
{
  float4 s = CryMT_LoadSSS(screenProj);
  return s.a > 0.5 ? s.g : 0;
}

half CryMT_RoofMask(float4 screenProj)
{
  float4 s = CryMT_LoadSSS(screenProj);
  return s.a > 0.5 ? s.b : 0;
}

half CryMT_LocalGtao(float4 screenProj)
{
  float4 s = CryMT_LoadSSS(screenProj);
  return s.a > 0.5 ? saturate((s.a - 0.5) * 2.0) : 1.0;
}
#else
half CryMT_SunShadow(half mask, float4 screenProj)
{
  return mask;
}

half CryMT_ContactShadow(float4 screenProj)
{
  return 0;
}

half CryMT_LocalContactShadow(float4 screenProj)
{
  return 0;
}

half CryMT_RoofMask(float4 screenProj)
{
  return 0;
}

half CryMT_LocalGtao(float4 screenProj)
{
  return 1.0;
}
#endif
#endif

)";

// CryMT's frame texture for the deferred shadows (CryMT's back end binds it in place of the placeholder, whose texels
// read as zero): the camera jitter (the depth at a pixel is the point the unjittered camera sees at the pixel minus
// the jitter) and the sun and camera for the contact shadows.
const char* const kJitterDecl = R"(
#if D3D10
sampler2D CryMT_JitterSampler = sampler_state
{
  Texture = Textures/CryMT/jitter.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

// CryMT's foliage mask (the z-prepass's second target: 1 on alpha-tested surfaces), in place of this placeholder.
sampler2D CryMT_FoliageSampler = sampler_state
{
  Texture = Textures/CryMT/foliage.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

#ifndef CRYMT_SSS_SAMPLER_DECL
#define CRYMT_SSS_SAMPLER_DECL
// CryMT's screen-space shadows for the sun (Bend Studio's, made by the D3D12 back end after the z-prepass): the
// occlusion per pixel of the screen (1 shadowed), in place of this placeholder (zero: none).
sampler2D CryMT_SSSSampler = sampler_state
{
  Texture = Textures/CryMT/sss.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};
#endif

// CryMT's frame texture, 16x1 (the placeholder's texels are zero but the last, CryMT's mark): 0 the camera jitter
// (fractions of the screen) and the frame (0..63); 1 towards the sun, w 2 with contact shadows, 3 with the screen-space
// shadows instead (CryMT_SSSSampler); 2..5 the columns of
// the unjittered view-projection; 6 the contact shadows' length and thickness at 10 m, their reach (metres), w 1:
// foliage casts them too.
float4 CryMT_Frame(float i)
{
  return tex2Dlod(CryMT_JitterSampler, float4((i + 0.5) / 16, 0.5, 0, 0));
}

// The frame's jitter in pixels of this pass's target (fractions of the screen over the screen coordinate's step).
float2 CryMT_JitterPixels(float2 screenTC)
{
  return CryMT_Frame(0).xy / float2(ddx(screenTC.x), ddy(screenTC.y));
}

// Contact shadows: from the pixel's point towards the sun, 12 steps over a length growing with distance, against the
// depth buffer: a step behind the depth there (by more than the surface's own depth step, less than a thickness) is
// shadowed. 1 shadowed, fading over the last part of the length and of the reach.
half CryMT_ContactShadow(float3 viewVect, float sceneDepth, float2 screenTC, float2 wpos)
{
  float2 jit = CryMT_JitterPixels(screenTC);
  float3 ray = viewVect - jit.x * ddx(viewVect) - jit.y * ddy(viewVect);
  float2 texel = float2(ddx(screenTC.x), ddy(screenTC.y));
  float4 sun = CryMT_Frame(1);
  float4 prm = CryMT_Frame(6);
  if (sun.w > 2.5) // the screen-space shadows, made by CryMT's back end (BendSss.h)
  {
    float sss = tex2Dlod(CryMT_SSSSampler, float4(screenTC, 0, 0)).r;
    if (abs(sss - 1.0 / 255) > 0.5 / 255)
      return sss;
    // 1 / 255: the old 12 steps here (bend_sss.hlsl kOldMark: the first-person view, skin and eyes; CRYMT_SSS_OLDNEAR)
  }
  if (sun.w < 1.5 || sceneDepth <= 0)
    return 0;
  float4 f0 = CryMT_Frame(0);
  float4 c0 = CryMT_Frame(2), c1 = CryMT_Frame(3), c3 = CryMT_Frame(5);
  float3 P = vfViewPos.xyz + ray * sceneDepth;
  float w0 = dot(float4(P, 1), c3);
  if (w0 < 0.3 || w0 > prm.z)
    return 0;
  float zScale = w0 / sceneDepth;
  // The surface's depth step to a neighbour pixel (the smaller side of each axis: not across an edge).
  float zl = tex2Dlod(sceneDepthSampler, float4(screenTC - float2(texel.x, 0), 0, 0)).r;
  float zr = tex2Dlod(sceneDepthSampler, float4(screenTC + float2(texel.x, 0), 0, 0)).r;
  float zu = tex2Dlod(sceneDepthSampler, float4(screenTC - float2(0, texel.y), 0, 0)).r;
  float zd = tex2Dlod(sceneDepthSampler, float4(screenTC + float2(0, texel.y), 0, 0)).r;
  float slope = max(min(abs(zl - sceneDepth), abs(zr - sceneDepth)), min(abs(zu - sceneDepth), abs(zd - sceneDepth))) * zScale;
  float crySelfMark = tex2Dlod(CryMT_FoliageSampler, float4(screenTC, 0, 0)).r;
  bool cryIsSkin = (crySelfMark > 0.2 && crySelfMark < 0.4);
  float skinTermFade = 1;
  if (cryIsSkin)
  {
    bool pickR = abs(zr - sceneDepth) < abs(zl - sceneDepth);
    bool pickD = abs(zd - sceneDepth) < abs(zu - sceneDepth);
    float3 dPx = pickR ? (ray * (zr - sceneDepth) + ddx(viewVect) * zr) : (ray * (sceneDepth - zl) + ddx(viewVect) * zl);
    float3 dPy = pickD ? (ray * (zd - sceneDepth) + ddy(viewVect) * zd) : (ray * (sceneDepth - zu) + ddy(viewVect) * zu);
    float3 geoN = cross(dPx, dPy);
    float gl2 = dot(geoN, geoN);
    geoN = gl2 > 1e-12 ? geoN * rsqrt(gl2) : -normalize(ray);
    if (dot(geoN, ray) > 0)
      geoN = -geoN;
    skinTermFade = smoothstep(-0.05, 0.20, dot(geoN, sun.xyz));
  }
  float k = clamp(w0 / 10, 0.3, 3);
  float len = prm.x * k;
  float bias = 1.5 * slope + 0.002 * w0 + 0.01;
  float thick = max(prm.y * k, 2 * bias);
  float noise = frac(52.9829189 * frac(dot(wpos + 5.588238 * f0.z, float2(0.06711056, 0.00583715))));
  half occ = 0;
  half skinOcc = 0;
  for (int i = 0; i < 12; i++)
  {
    float t = (i + noise) / 12;
    float4 Q = float4(P + sun.xyz * (t * len), 1);
    float qw = dot(Q, c3);
    float2 uv = float2(dot(Q, c0), -dot(Q, c1)) / qw * 0.5 + 0.5 + f0.xy;
    if (qw <= 0 || any(uv != saturate(uv)))
      break;
    float dz = qw - tex2Dlod(sceneDepthSampler, float4(uv, 0, 0)).r * zScale;
    // Foliage (leaves, grass: the mask) casts none unless CRYMT_CONTACTFOLIAGE=1 (frame texel 6 w): grass showed
    // floating over the ground and darkened whole meadows at a low sun.
    if (dz > bias + 0.02 * t * len && dz < thick && (prm.w > 0.5 || tex2Dlod(CryMT_FoliageSampler, float4(uv, 0, 0)).r < 0.5))
    {
      if (cryIsSkin)
      {
        skinOcc += smoothstep(0.0, 0.45 * thick, dz - (bias + 0.02 * t * len)) * (1.0 - smoothstep(0.20, 1.0, t)) * 0.55;
      }
      else
      {
        occ = 1 - smoothstep(0.6, 1, t);
        break;
      }
    }
  }
  if (cryIsSkin)
    occ = min(skinOcc, 0.85) * skinTermFade;
  return occ * saturate((prm.z - w0) / (0.25 * prm.z));
}
#else
float2 CryMT_JitterPixels(float2 screenTC)
{
  return 0;
}

half CryMT_ContactShadow(float3 viewVect, float sceneDepth, float2 screenTC, float2 wpos)
{
  return 0;
}
#endif
)";

// Forward+ test (CryMT's D3D12 back end with CRYMT_FPLUS=1 or the engine page's Num1; needs r_LightsSinglePass 1, the
// single-pass light loop): the loop also takes the frame's point lamps without shadow maps from CryMT's lists per
// 32-pixel screen tile, and drops the engine's own copies of them (the same position and radius). The placeholder
// (Textures/CryMT/fplus.dds, texel 0 zero) and cameras other than the frame's (reflections) keep the engine's lights.
// CryMT's 1024 x 128 texture: texel 0 (on, tiles across, down, lamps); 1 + 2k and 2 + 2k lamp k's position from the
// camera and 1 / radius, its colour (a the specular multiplier); 65 the camera; from 128 one per tile (its first index
// texel, its lamp count); then the tiles' lamp indices, 4 a texel.
const char* const kFPlusDecl = R"(
struct CryMT_FPlusTile
{
  int count;   // the tile's lamps (0: off)
  float start; // its first index texel
};

#if D3D10
// The engine's light count for the loop (LightsNum_DB, an int): under D3D10 the engine writes it as a float, so the int
// read the float's bits (3.0 = 1077936128 iterations a pixel: the GPU never finished the frame, the game hung on its
// first frame with r_ShadersDynamicBranching 1). A count that is not small is taken as a float's bits, and the result
// is held to 0..32 (the level's light list holds 32): the user's mine run still hung the GPU in its second loop (frame
// 2207) with only the float case handled, so some draws get other values.
int CryMT_LightsNum(int n)
{
  float f = (n < 0 || n > 64) ? asfloat(n) : (float)n;
  return (int)clamp(f, 0, 32);
}

Texture2D CryMT_FPlusSampler : register(t25);

float4 CryMT_FPlusTexel(float t)
{
  int it = clamp((int)floor(t + 0.5), 0, 131071);
  return CryMT_FPlusSampler.Load(int3(it & 1023, it >> 10, 0));
}

CryMT_FPlusTile CryMT_FPlusAt(float4 screenProj)
{
  CryMT_FPlusTile t;
  t.count = 0;
  t.start = 0;
  float4 h = CryMT_FPlusTexel(0);
  float4 cam = CryMT_FPlusTexel(65);
  if (h.x > 0.5 && all(abs(cam.xyz - PS_WorldViewPos.xyz) < 0.05))
  {
    float2 tile = min(floor(saturate(screenProj.xy / screenProj.w) * h.yz), h.yz - 1);
    float4 g = CryMT_FPlusTexel(128 + tile.y * h.y + tile.x);
    t.count = (int)g.y;
    t.start = g.x;
  }
  return t;
}

void CryMT_FPlusLamp(CryMT_FPlusTile t, float j, out float4 pos, out float4 colour)
{
  float4 ix = CryMT_FPlusTexel(t.start + floor(j / 4));
  float m = j - 4 * floor(j / 4);
  float k = m < 0.5 ? ix.x : m < 1.5 ? ix.y : m < 2.5 ? ix.z : ix.w;
  pos = CryMT_FPlusTexel(1 + 2 * k);
  colour = CryMT_FPlusTexel(2 + 2 * k);
}

bool CryMT_FPlusHas(CryMT_FPlusTile t, float4 lightPos)
{
  bool found = false;
  [unroll]
  for (int j = 0; j < 4; j++)
  {
    float4 pos, colour;
    CryMT_FPlusLamp(t, j, pos, colour);
    if (j < t.count && all(abs(pos.xyz - lightPos.xyz) < 0.25) && abs(pos.w - lightPos.w) <= 0.01 * lightPos.w)
      found = true;
  }
  return found;
}
#else
int CryMT_LightsNum(int n)
{
  return n;
}

CryMT_FPlusTile CryMT_FPlusAt(float4 screenProj)
{
  CryMT_FPlusTile t;
  t.count = 0;
  t.start = 0;
  return t;
}

void CryMT_FPlusLamp(CryMT_FPlusTile t, float j, out float4 pos, out float4 colour)
{
  pos = 0;
  colour = 0;
}

bool CryMT_FPlusHas(CryMT_FPlusTile t, float4 lightPos)
{
  return false;
}
#endif
)";

// The single-pass light loop with 4 slots for CryMT's tile lamps after the engine's (kFPlusDecl). The loop's count is
// the engine's constant plus 4, the same for every pixel: a count read from the tile texture varies per pixel, and the
// gradient samples inside the loop (parallax, terrain layers' per-light code) then failed to compile under D3D10 (X3570),
// so those passes were not drawn (the user: flat, one-colour textures almost everywhere: terrain detail layers gone).
const char* const kFPlusLoop = R"(#if %DYN_BRANCHING
  float2 tcLI = LightInfoTC_DB.xy;
  float tcIter = LightInfoTC_DB.z;
  float tcIterParam = LightInfoTC_DB.w;
  CryMT_FPlusTile cryTile = CryMT_FPlusAt(pPass.IN.screenProj); // CryMT Forward+: this screen tile's lamps
  int cryLightsDB = CryMT_LightsNum(LightsNum_DB);
  for (int i=0; i<cryLightsDB+4; i++, tcLI.x+=tcIter)
#else
)";

const char* const kFPlusLight = R"(#if %DYN_BRANCHING
    // We can't index constants in cycle, so get light/shadow info from the texture
    half4 Diffuse;
    half4 ShadowChanMask;
    float nType;
    if (i < cryLightsDB)
    {
      WorldLightPos = tex2Dlod(LightInfoSampler_DB, float4(tcLI, 0, 0));
      Diffuse = tex2Dlod(LightInfoSampler_DB, float4(tcLI.x+tcIterParam, tcLI.y, 0, 0));
      ShadowChanMask = tex2Dlod(LightInfoSampler_DB, float4(tcLI.x+tcIterParam*3, tcLI.y, 0, 0));
      nType = tex2Dlod(LightInfoSampler_DB, float4(tcLI.x+tcIterParam*2, tcLI.y, 0, 0)).w;
      // CryMT Forward+: the engine's copy of a lamp the tile gives goes (no light, no falloff)
      if (cryTile.count > 0 && nType == LT_OMNI && CryMT_FPlusHas(cryTile, WorldLightPos))
      {
        WorldLightPos.w = 1e6;
        Diffuse = 0;
      }
    }
    else
    {
      float4 cryColour;
      CryMT_FPlusLamp(cryTile, i - cryLightsDB, WorldLightPos, cryColour); // CryMT Forward+: the tile's lamp
      Diffuse = cryColour;
      if (i - cryLightsDB >= cryTile.count)
      {
        WorldLightPos.w = 1e6; // an empty slot: no light, no falloff
        Diffuse = 0;
      }
      ShadowChanMask = 0;
      nType = LT_OMNI;
    }
    half4 Specular = Diffuse;
    Specular.xyz *= Diffuse.w;
#else
)";

const char* const kGiAmbient = R"(  // custom ambient pass
#ifdef CRYMT_IS_GLASS
  amb.xyz = CryMT_GIParticleAmbient(amb.xyz, crymtGlassVol, 1.0);
#endif
  frag_custom_ambient(pPass, amb);

  pPass.crymtSkyGi = g_PS_SkyColor.xyz; // CryMT GI: the sky's light on the ground under the pixel (Vegetation.cfx GetTerrainColor)
#ifndef CRYMT_IS_GLASS
#if !%_RT_FOG
#ifdef CRYMT_IS_SKIN
#if D3D10
#if %_RT_NEAREST
  half3 crymt1pSkinAmb = pPass.cAmbientAcc.xyz;
#endif
#endif
#endif
  pPass.cAmbientAcc.xyz = CryMT_GIAmbient(pPass.cAmbientAcc.xyz, pPass.IN.screenProj);
#ifdef CRYMT_IS_SKIN
#if D3D10
#if %_RT_NEAREST
  if (CryMT_SkinPbrOn())
    pPass.cAmbientAcc.xyz = max(pPass.cAmbientAcc.xyz, crymt1pSkinAmb * 0.22);
#endif
#endif
#endif
  pPass.crymtSkyGi = CryMT_GIAmbient(pPass.crymtSkyGi, pPass.IN.screenProj);
#elif D3D10
  {
    half crymtCubeGiOn = tex2Dlod(CryMT_GISampler, float4(0, 0, 0, 0)).w < -1.0 ? 1.0 : 0.0;
    half4 crymtCubeGi = tex2Dlod(CryMT_GISampler, float4(0.5, 0.5, 0, 0));
    half crymtCubeShare = saturate(crymtCubeGi.w) * crymtCubeGiOn;
    half3 crymtCubeAdd = crymtCubeGi.xyz * crymtCubeGiOn;
    pPass.cAmbientAcc.xyz = pPass.cAmbientAcc.xyz * (1.0 - crymtCubeShare) + crymtCubeAdd;
    pPass.crymtSkyGi = pPass.crymtSkyGi * (1.0 - crymtCubeShare) + crymtCubeAdd;
  }
#endif
#endif)";

std::string g_patchFailed; // the text the last failed Replace looked for (--gi-install writes it to cache\\gi_install_error.txt)

bool Replace(std::string& text, const std::string& from, const std::string& to)
{
    const size_t at = text.find(from);
    if (at == std::string::npos || text.find(from, at + 1) != std::string::npos)
    {
        g_patchFailed = (at == std::string::npos ? "not found: " : "found more than once: ") + from;
        return false;
    }
    text.replace(at, from.size(), to);
    return true;
}

std::string Lf(std::string s)
{
    std::string out;
    for (char c : s)
        if (c != '\r')
            out += c;
    return out;
}

std::string Crlf(const std::string& s)
{
    std::string out;
    for (char c : s)
    {
        if (c == '\n')
            out += '\r';
        out += c;
    }
    return out;
}

// CryMT volumetric fog, stage 1: the GI in the engine's fog (PostProcess.cfx FogPass; 2026-11-14). The engine's fog lights
// all air alike, so it glowed in dark rooms and in the shade. CryMT's D3D12 back end gives, in place of
// Textures/CryMT/vfog.dds (a 4x1x2 volume of zeros), a volume over the screen: 16-pixel tiles, 64 slices to 128 m (slice
// k ending at 128 ((k + 1) / 64)^2 m), per slice 1 minus the light's visibility from the camera to its far end, weighted
// by where the fog scatters along the ray (the engine's own fog formula): rgb the fog colour's part (the GI's ambient
// loss and tint), a the sun's part (the Mie and Rayleigh haze; the sun's shadow maps, else the voxels' sun indoors). The
// fog keeps its amount (the scene's attenuation is the engine's); only its colour is darkened by that visibility up to
// 128 m, the rest of the ray as before.
// The near air (CRYMT_VFOG_HAZE, the panel's "Плотность воздуха вблизи"): a haze of its own density up to half its reach,
// fading to none at its reach, added to the engine's fog in both the scene's attenuation and the fog's light (lit and
// shaded alike), so the sun's shafts show in a thin fog too.
// The back end writes its parameters each frame into CryMT_VFogParamSampler's slot (x the haze's density, log2 units a
// metre; y its reach, m; w 4242, the mark): without the mark (no CryMT back end, the editor's other viewports, a pass the
// volume was not made for) the engine's fog exactly, whatever the engine left bound there (2026-11-15: the editor). The
// pixel shader is renamed so no cached build of the old one (ShaderCache.pak) is used.
// CryMT box projection of the environment (CryMT.cpp EnvBoxUpdate; 2026-11-26): the engine's cube is drawn at the camera, a
// face a flush; a surface reads it towards where its reflected ray leaves the camera's room (its VisArea as a box: Lagarde
// & Zanuttini's parallax-corrected cube maps), so walls, floor and lamps reflect where they are and stand still while the
// camera walks. The back end writes the box, against this frame's camera (the cube's centre), into the ALPHA of the
// materials' cubes' last two levels (their colour stays: shaders reading the cube at the hardware's own level reach them on
// bumpy edges; the green glints of 2026-11-26 had the data in the colour): the last level's faces +X the mark -(L + 0.99
// strength) (L that level's index; strength 0..1, the fades between rooms), -X the yaw (radians), +Y, -Y, +Z the half
// extents along the box's x, y, z; the level before's +X face (2 x 2), texels (0,0) (1,0) (0,1), the box centre minus the
// camera. Points outside the box (another room seen through a portal) fade to the plain lookup within 1 m. Without the mark
// (another cube: the game's own maps, the voxels', the placeholder; the switch off) the direction stays as it was. The
// materials' SSR (matssr.hlsl) projects its cube read the same way.
const char* const kEnvBoxDecl = R"(#ifndef CRYMT_ENVBOX_DECL
#define CRYMT_ENVBOX_DECL
#if D3D10
float3 CryMT_BoxProject(float3 R, float3 P, float3 B, float2 cs, float3 h, float3 C, float strength, float margin)
{
  float3 r = normalize(R);
  float3 q = P - B;
  q.xy = float2(cs.x * q.x + cs.y * q.y, cs.x * q.y - cs.y * q.x);
  float3 rb = float3(cs.x * r.x + cs.y * r.y, cs.x * r.y - cs.y * r.x, r.z);
  float w = strength * saturate(1 - length(max(abs(q) - h, 0)) / max(margin, 0.01));
  float3 sg = rb >= 0 ? float3(1, 1, 1) : float3(-1, -1, -1);
  float3 tExit = (h - sg * q) / max(abs(rb), 1e-5);
  float t = max(min(min(tExit.x, tExit.y), tExit.z), 0);
  float3 d = normalize(P + r * t - C);
  return w > 0 ? normalize(lerp(r, d, w)) : R;
}

// The lookup direction for reflection vector R at the point toPoint from the camera (IN.vView), from cube s's data.
float3 CryMT_BoxDir(samplerCUBE s, float3 R, float3 toPoint)
{
  float m = texCUBElod(s, float4(1, 0, 0, 16)).a;
  float L = floor(-m);
  float strength = (-m - L) / 0.99;
  if (m > -7.5 || strength < 0.002)
    return R;
  float yaw = texCUBElod(s, float4(-1, 0, 0, 16)).a;
  float3 h = float3(texCUBElod(s, float4(0, 1, 0, 16)).a, texCUBElod(s, float4(0, -1, 0, 16)).a, texCUBElod(s, float4(0, 0, 1, 16)).a);
  float3 B = float3(texCUBElod(s, float4(1, 0.5, 0.5, L - 1)).a, texCUBElod(s, float4(1, 0.5, -0.5, L - 1)).a,
                    texCUBElod(s, float4(1, -0.5, 0.5, L - 1)).a);
  float cMark = texCUBElod(s, float4(-1, -0.5, -0.5, L - 1)).a;
  float3 C = cMark < -7.5 ? float3(texCUBElod(s, float4(-1, 0.5, 0.5, L - 1)).a,
                                   texCUBElod(s, float4(-1, 0.5, -0.5, L - 1)).a,
                                   texCUBElod(s, float4(-1, -0.5, 0.5, L - 1)).a) : float3(0, 0, 0);
  return CryMT_BoxProject(R, toPoint, B, float2(cos(yaw), sin(yaw)), h, C, saturate(strength), 1);
}

// Weight (0..1) of the camera room's VisArea box projection at toPoint (0 outdoors or without box data).
half CryMT_BoxStrength(samplerCUBE s, float3 toPoint)
{
  float m = texCUBElod(s, float4(1, 0, 0, 16)).a;
  float L = floor(-m);
  float strength = (-m - L) / 0.99;
  if (m > -7.5 || strength < 0.002)
    return 0;
  float yaw = texCUBElod(s, float4(-1, 0, 0, 16)).a;
  float3 h = float3(texCUBElod(s, float4(0, 1, 0, 16)).a, texCUBElod(s, float4(0, -1, 0, 16)).a, texCUBElod(s, float4(0, 0, 1, 16)).a);
  float3 B = float3(texCUBElod(s, float4(1, 0.5, 0.5, L - 1)).a, texCUBElod(s, float4(1, 0.5, -0.5, L - 1)).a,
                    texCUBElod(s, float4(1, -0.5, 0.5, L - 1)).a);
  float2 cs = float2(cos(yaw), sin(yaw));
  float3 q = toPoint - B;
  q.xy = float2(cs.x * q.x + cs.y * q.y, cs.x * q.y - cs.y * q.x);
  return (half)(saturate(strength) * saturate(1 - length(max(abs(q) - h, 0))));
}
#endif
#endif
)";

const char* const kPbrLite = R"(// CryMT PBR-lite for the game's own materials, no new textures (the user, 2026-11-15): the specular lobe's AA by the
// normal's change over the pixel (as Kaplanyan & Hill: alpha^2 += min(2 (|dN/dx|^2 + |dN/dy|^2), 0.18), alpha^2 = 2 /
// (n + 2): a highlight no longer glitters between pixels on bumpy rocks and edges) and Schlick's Fresnel on the
// specular colour (towards white at grazing views, damped for rough surfaces). The lobe's shape (GGX) is shadeLib's
// (kLobe). The environment's reflection (CryMT_EnvShape) and the specular in shadow (CryMT_SpecShadow,
// CryMT_SunEnvOcc) since the same day's evening.
// Live switches: the GI texture's top-left texel's blue holds the back end's flags (whole numbers): 1 PBR-lite on
// (crymt_gictl pbrlite 1, CRYMT_PBRLITE=1; off by default, and without the GI's texture), 2 the environment's shape off
// (pbrenv, CRYMT_PBR_ENV), 4 the lights' specular in shadow off (specshadow, CRYMT_SPECSHADOW), 8 the sun in the
// environment in shadow off (envsun, CRYMT_ENVSUN), 16 2D environment maps take the engine's cube (its mode); Illum's
// lights (2026-11-19, the PBR agreement with Sandbox X's importer; on by default, the user compares by the switches):
// 32 energy conservation off (pbrenergy, CRYMT_PBR_ENERGY), 64 Smith G and N.L off (pbrsmith, CRYMT_PBR_SMITH), 128 the
// Fresnel per light off (pbrfresnel, CRYMT_PBR_LIGHTFRESNEL).
#ifndef CRYMT_PBRLITE_DECL
#define CRYMT_PBRLITE_DECL
#if D3D10
// Structured RGBA32F parameters read directly from CryMT_ParamsTex (no fp16 bit-packing).
bool CryMT_PBRLiteOff()
{
  float4 p0 = CryMT_Param(0);
  return p0.x < 0.5 || p0.y < 0.5;
}

// 2D environment maps (sphere-mapped: the weapons) take the engine's cube in their place.
bool CryMT_EnvCubeFor2D()
{
  return CryMT_Param(0).x > 0.5 && CryMT_Param(1).y > 0.5;
}

// Whether True PBR v2 (linear HDR IBL + multi-scatter GGX + Burley) is active for .pbr materials.
bool CryMT_TruePbrOn()
{
  return CryMT_Param(0).x > 0.5 && CryMT_Param(2).y > 0.5;
}

// Whether Pre-Integrated Skin SSS + Dual-Lobe GGX is active on HumanSkin.
bool CryMT_SkinPbrOn()
{
  return CryMT_Param(0).x > 0.5 && CryMT_Param(2).z > 0.5;
}

// SkinPBR view-dependent backlighting translucency scale (0 = off, preserves frozen v34 baseline).
float CryMT_SkinTrans()
{
  return CryMT_Param(0).x > 0.5 ? max(CryMT_Param(6).x, 0.0) : 0.0;
}

// Analytical Micro-Shadowing mode (Jimenez, SIGGRAPH 2016): 0=OFF, 1=MICRO+GTAO, 2=1P GI WRAP SAFE, 3=1P GI WRAP RAW.
int CryMT_MicroShadowMode()
{
  return CryMT_Param(0).x > 0.5 ? (int)(CryMT_Param(2).w + 0.5) : 0;
}

bool CryMT_MicroShadowOn()
{
  return CryMT_MicroShadowMode() > 0;
}

half CryMT_MicroShadow(half ao, half NdotL)
{
  half a = saturate(ao);
  half effAo = pow(max(a, 1e-4), 1.30);
  half aperture = 2.0 * effAo * effAo;
  return max(saturate(NdotL + aperture - 1.0), lerp(0.15, 1.0, a * a));
}

bool CryMT_EnvMapActive()
{
  return CryMT_EnvCubeFor2D() || CryMT_TruePbrOn() || !CryMT_PBRLiteOff() || CryMT_GIControl() > 0.5;
}

// Whether a PBR/fix part is off (bit values kept for call-site compatibility):
// 2 env shape off, 4 spec in shadow ON, 8 sun env in shadow ON, 32 energy off, 64 Smith off, 128 light Fresnel off.
bool CryMT_PBROff(float part)
{
  float4 p0 = CryMT_Param(0);
  if (p0.x < 0.5)
    return true;
  bool pbrOff = p0.y < 0.5;
  if (part < 2.5) return pbrOff || p0.z > 0.5;
  if (part < 4.5) return p0.w < 0.5;
  if (part < 8.5) return CryMT_Param(1).x < 0.5;
  if (part < 32.5) return pbrOff || CryMT_Param(1).z > 0.5;
  if (part < 64.5) return pbrOff || CryMT_Param(1).w > 0.5;
  return pbrOff || CryMT_Param(2).x > 0.5;
}

// The environment BRDF's share taken back (0 .. 1: the panel's "Форма отражения" 100 .. 0 %).
float CryMT_EnvShapeWeak()
{
  return CryMT_Param(0).x > 0.5 ? saturate(CryMT_Param(3).x) : 1.0;
}

// The nanosuit's reflection strength (4, 8, 16, 32).
float CryMT_SuitScale()
{
  return CryMT_Param(0).x > 0.5 ? max(CryMT_Param(3).y, 1.0) : 1.0;
}
#else
float CryMT_EnvShapeWeak()
{
  return 1;
}

float CryMT_SuitScale()
{
  return 1;
}

bool CryMT_EnvCubeFor2D()
{
  return false;
}

bool CryMT_PBRLiteOff()
{
  return true;
}

bool CryMT_PBROff(float part)
{
  return true;
}

bool CryMT_TruePbrOn()
{
  return false;
}

bool CryMT_SkinPbrOn()
{
  return false;
}

float CryMT_SkinTrans()
{
  return 0.0;
}

int CryMT_MicroShadowMode()
{
  return 0;
}

bool CryMT_MicroShadowOn()
{
  return false;
}

half CryMT_MicroShadow(half ao, half NdotL)
{
  return 1.0;
}

bool CryMT_EnvMapActive()
{
  return false;
}
#endif

float CryMT_SpecAA(float specPow, float3 N)
{
  float3 dx = ddx(N), dy = ddy(N);
  float v = min(2 * (dot(dx, dx) + dot(dy, dy)), 0.18);
  float a2 = 2 / (max(specPow, 0) + 2);
  return max(2 / (a2 + v) - 2, 1);
}

// Schlick's Fresnel on the specular colour by the view (spec = acc x the gloss map). With the Fresnel per light (Illum,
// perLight 1) the lights took theirs by their half vectors: lightsAcc is their part of acc without its Fresnel share,
// lightsW that share (towards white); the view's Fresnel then applies to the rest of acc (the environment) only.
half3 CryMT_SpecFresnel(half3 spec, half3 acc, half NdotE, half specPow, half3 lightsAcc, half3 lightsW, half3 gloss, half perLight)
{
  if (CryMT_PBRLiteOff())
    return spec;
  half f = 1 - saturate(NdotE);
  half f2 = f * f;
  half w = f2 * f2 * f * saturate((specPow - 4) / 60);
  if (perLight < 0.5)
    return lerp(spec, acc, w);
  half3 env = acc - lightsAcc;
  return spec + (env - env * gloss) * w + lightsW;
}

// The material's .pbr companion (Sandbox X's importer; CryMT's Pbr.cpp finds it): CryMT_PbrSampler receives _ra.dds
// (R = perceptual roughness, G = AO, A = 1); CryMT_PbrEmisTex receives the pre-scaled HDR emissive (1x1 RGBA32F for
// scalar emissive or baked RGBA16F from _emis.dds * color * nits * scale, with .a = stockBrightness).
// CryMT_PbrSampState is declared in shadeLib.cfi so HumanSkin.cfx can share the same SamplerState for CryMT_SkinLutTex.
#if D3D10
Texture2D CryMT_PbrSampler : register(t23);

Texture2D CryMT_PbrEmisTex : register(t22);

half4 CryMT_PbrRA(float2 uv)
{
  half4 t = CryMT_PbrSampler.Sample(CryMT_PbrSampState, uv);
  return half4(t.r, t.g, t.a > 0.5 ? 1 : 0, 0);
}

half3 CryMT_PbrEmissive(float2 uv)
{
  return (half3)CryMT_PbrEmisTex.Sample(CryMT_PbrSampState, uv).rgb;
}

half CryMT_PbrStockBrightness(float2 uv)
{
  half a = (half)CryMT_PbrEmisTex.SampleLevel(CryMT_PbrSampState, uv, 0).a;
  return a > 0.05 ? a : 0.5;
}
#else
half4 CryMT_PbrRA(float2 uv)
{
  return 0;
}

half3 CryMT_PbrEmissive(float2 uv)
{
  return 0;
}

half CryMT_PbrStockBrightness(float2 uv)
{
  return 0.5;
}
#endif

// Illum's lights' parts on (1) or off (0) for this pixel: for HumanSkin (w > 1.5), x = SkinPbrOn; for Illum (w == 1),
// x Smith G and N.L, y Fresnel per light, z energy conservation.
half3 CryMT_LightPbrFlags(half mark)
{
  if (mark > 1.5)
    return CryMT_SkinPbrOn() ? half3(1, (half)CryMT_SkinTrans(), 1) : half3(0, 0, 0);
  if (mark < 0.5)
    return 0;
  return half3(CryMT_PBROff(64) ? 0 : 1, CryMT_PBROff(128) ? 0 : 1, CryMT_PBROff(32) ? 0 : 1);
}

// Karis' analytic environment BRDF (UE4 on mobile, 2014): the split sum's scale and bias for F0 at a roughness.
float CryMT_EnvBRDF(float f0, float rough, float NoV)
{
  float2 ab = CryMT_EnvBRDF_AB(rough, NoV);
  return f0 * ab.x + ab.y;
}

// Energy conservation (Illum, the PBR agreement 2026-11-19): the diffuse gives up what the specular reflects more than
// head-on: (1 - E(NoV)) / (1 - E(1)), E the split sum's specular albedo (CryMT_EnvBRDF) for F0 the specular colour's
// luminance and the material's roughness. Head-on nothing changes (the materials' diffuse was made for it); towards
// grazing views a glossy surface's diffuse fades as its reflection grows, a rough one's hardly.
half CryMT_DiffuseKeep(half3 specCol, half NdotE, half specPow)
{
  float rough = sqrt(sqrt(2 / (max(specPow, 0) + 2)));
  float f0 = clamp(dot(specCol, float3(0.2126, 0.7152, 0.0722)), 0.02, 0.9);
  float e1 = saturate(CryMT_EnvBRDF(f0, rough, 1));
  float ev = saturate(CryMT_EnvBRDF(f0, rough, saturate(NdotE)));
  return saturate((1 - ev) / max(1 - e1, 0.05));
}

// The environment's reflection shaped as the split sum's environment BRDF says against a mirror's of the same F0 (the
// game's and CryMT's Fresnel stay: a rough surface loses most of its grazing sheen, 2-6 x at grazing views for powers
// 8-32, a smooth one stays), times the horizon occlusion (Jimenez et al. 2016: a normal-mapped reflection pointing
// below the geometric surface fades: (1 + 1.3 R.Ng)^2). F0 the specular colour's luminance (at least 0.04).
// Ambient occlusion is not applied here: the engine shades the reflection by the ambient (cAmbientAcc), which holds the
// SSAO / GTAO and the GI's occlusion already.
half CryMT_EnvShape(half3 specCol, half NdotE, half specPow, float3 R, float3 ng, float3 n)
{
  if (CryMT_PBROff(2))
    return 1;
  float NoV = saturate(NdotE);
  float rough = sqrt(sqrt(2 / (max(specPow, 0) + 2)));
  float f0 = clamp(dot(specCol, float3(0.2126, 0.7152, 0.0722)), 0.04, 1);
  float shape = lerp(CryMT_EnvBRDF(f0, rough, NoV) / max(CryMT_EnvBRDF(f0, 0, NoV), 0.001), 1, CryMT_EnvShapeWeak());
  float lng = dot(ng, ng);
  float h = 1;
  if (lng > 1e-6)
  {
    ng *= (dot(ng, n) < 0 ? -1 : 1) * rsqrt(lng); // the side the shading normal is on (two-sided materials)
    h = saturate(1 + 1.3 * dot(normalize(R), ng));
  }
  return shape * h * h;
}

// The power the environment BRDF takes: the Blinn power of the cube level's roughness where the reflection has one (a
// shader's own roughness, Metal's and Cloth's Ward lobes, set its level), else the material's power.
half CryMT_EnvPow(half specPow, half4 envCube)
{
  float r2 = envCube.a * envCube.a;
  return envCube.a > 0 ? 2 / max(r2 * r2, 1e-4) - 2 : specPow;
}

// The weight CryMT_SpecFresnel lerps the specular to its accumulation with (0 without PBR-lite).
half CryMT_SpecFresnelWeight(half NdotE, half specPow)
{
  if (CryMT_PBRLiteOff())
    return 0;
  half f = 1 - saturate(NdotE);
  half f2 = f * f;
  return f2 * f2 * f * saturate((specPow - 4) / 60);
}

// The materials' SSR (the back end's RunMatSsr, added before the fog): k, what the environment term adds to the pixel per
// unit of the cube's radiance, per channel (a channel under 5 % of the brightest divided as if at 5 %: no blow-up), with
// the cube level's roughness; 0 without a cube sample (2D maps, no reflection).
half4 CryMT_ReflK(half3 envFinal, half4 cubeSample)
{
  float m = max(cubeSample.r, max(cubeSample.g, cubeSample.b));
  if (m < 1e-4)
    return 0;
  return half4(min(envFinal / max(cubeSample.rgb, 0.05 * m), 8), cubeSample.a);
}

// The light the engine shades the environment by (ambient + diffuse): luminance, kept apart from k as the length of the
// reflection's direction (B: the back end takes it out again, matssr.hlsl lightFree).
half CryMT_ReflLight(half3 light)
{
  return clamp(dot(light, float3(0.2126, 0.7152, 0.0722)), 0.0156, 32);
}

// How far above the geometric surface the reflection leaves (0 below it, 1 from ~15 degrees up): a normal-mapped
// reflection pointing into the surface met the same surface a few pixels on (black speckles on rough floors, 2026-11-15).
half CryMT_ReflAbove(float3 R, float3 ng, float3 n)
{
  float lng = dot(ng, ng);
  if (lng < 1e-6)
    return 1;
  ng *= (dot(ng, n) < 0 ? -1 : 1) * rsqrt(lng);
  return saturate(dot(normalize(R), ng) * 4);
}

// The lights' specular in shadow: the engine lifts a light's shadow by 0.05 for the diffuse and the specular alike
// ("make shadowed areas more interesting"), so 5 % of the sun's highlight stayed in shade (the user, 2026-11-15:
// glints like the sun's on objects in shadow, not in VisAreas: no sun there; the GGX lobe's higher peak showed them
// more). The light's specular colour times unlifted / lifted: the diffuse keeps the lift.
half CryMT_SpecShadow(half raw, half lifted)
{
  return CryMT_PBROff(4) ? 1 : raw / max(lifted, 0.001);
}

// The sun in the environment map where the sun is hidden (its shadow): the cube holds the sky's sun and its glow, and
// in shade it glinted like the sun itself. The share hidden by the reflection's closeness to the sun, as wide as the
// material's lobe (Phong's power about a quarter of Blinn's), at least ~30 degrees for the sky's glow.
half CryMT_SunEnvOcc(half raw, float3 R, float3 L, half specPow)
{
  if (CryMT_PBROff(8))
    return 0;
  return (1 - raw) * pow(saturate(dot(normalize(R), L)), clamp(specPow * 0.25, 4, 64));
}
#endif

)";
const char* const kLobe = R"(
// CryMT PBR-lite: the game's Blinn and Phong lobes as GGX (its longer tail, a sharper core) with the power as the
// roughness (Blinn: alpha^2 = 2 / (n + 2); Phong's power about a quarter of Blinn's for the same highlight), the peak
// scaled as the game's at power 16 and growing with the power more gently than a normalized lobe ((n + 2) / 18 within
// 0.5 .. 4: the materials were made for unnormalized lobes). The game's own: *_Game (CRYMT_PBR_LOBE=0 at --gi-install).
half CryMT_Lobe(half NdotH, half blinnExp, half scaleExp)
{
  float a2 = 2 / (max(blinnExp, 0) + 2);
  float d = NdotH * NdotH * (a2 - 1) + 1;
  return (a2 * a2 / max(d * d, 1e-8)) * clamp((scaleExp + 2) / 18, 0.5, 4);
}

half Blinn(half3 N, half3 V, half3 L, half Exp)
{
  half3 H = normalize(V + L);
  return CryMT_Lobe(saturate(dot(N, H)), Exp, Exp);
}

half Phong(half3 N, half3 V, half3 L, half Exp)
{
  half3 R = reflect(-L, N);
  return CryMT_Lobe(sqrt(saturate(0.5 + 0.5 * dot(V, R))), 4 * Exp, Exp);
}

half Phong(half3 R, half3 L, half Exp)
{
  return CryMT_Lobe(sqrt(saturate(0.5 + 0.5 * dot(L, R))), 4 * Exp, Exp);
}

)";
// Illum's lights (2026-11-19, the PBR agreement): plain maths in shadeLib, which Illum includes before its own functions
// (fragLib's CryMT functions and samplers come after them); fragLib sets the switches into pPass.crymtLightPbr.
const char* const kLightPbr = R"(#ifndef CRYMT_LIGHT_PBR_DECL
#define CRYMT_LIGHT_PBR_DECL
#if D3D10
SamplerState CryMT_PbrSampState
{
  Filter = MIN_MAG_MIP_LINEAR;
  AddressU = Wrap;
  AddressV = Wrap;
};
#endif

// Karis' analytic split-sum BRDF (scale, bias) for roughness r and NoV.
float2 CryMT_EnvBRDF_AB(float rough, float NoV)
{
  const float4 c0 = float4(-1, -0.0275, -0.572, 0.022);
  const float4 c1 = float4(1, 0.0425, 1.04, -0.04);
  float4 r = rough * c0 + c1;
  float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
  return float2(-1.04, 1.04) * a004 + r.zw;
}

// Physical GGX NDF * Height-Correlated Smith Visibility (Heitz 2014) for True PBR v2 and HumanSkin.
half CryMT_GGX_DV(half NoH, half NoV, half NoL, half r)
{
  float a = max((float)r * (float)r, 0.002);
  float a2 = a * a;
  float d = (float)NoH * (float)NoH * (a2 - 1.0) + 1.0;
  float D = a2 / max(3.14159265 * d * d, 1e-7);
  float v = max((float)NoV, 1e-4);
  float l = max((float)NoL, 1e-4);
  float gv = l * sqrt(v * v * (1.0 - a2) + a2);
  float gl = v * sqrt(l * l * (1.0 - a2) + a2);
  float V = 0.5 / max(gv + gl, 1e-5);
  return (half)min(D * V, 1024.0);
}

// Beckmann NDF for Kelemen-Szirmay-Kalos skin specular (d'Eon, GPU Gems 3 Ch. 14).
float CryMT_SkinBeckmannD(float NoH, float m)
{
  if (NoH <= 1e-3)
    return 0.0;
  float nh2 = NoH * NoH;
  float m2 = max(m * m, 1e-4);
  float ex = (nh2 - 1.0) / max(nh2 * m2, 1e-5);
  return (ex > -80.0) ? (exp(ex) / max(3.14159265 * m2 * nh2 * nh2, 1e-5)) : 0.0;
}

// Schlick Fresnel with micro-occlusion f90 (Lagarde 2014).
half3 CryMT_SchlickF90(half3 F0, half VoH)
{
  half f90 = saturate(dot(F0, half3(0.3333, 0.3333, 0.3333)) / 0.02);
  half c = 1.0 - saturate(VoH);
  half c2 = c * c;
  return F0 + (f90 - F0) * (c2 * c2 * c);
}

// Energy-conserving Disney/Burley diffuse factor (Frostbite 2014), normalized to Lambert N.L.
half CryMT_BurleyDiffuse(half NoV, half NoL, half LoH, half rough)
{
  half f90 = 0.5 + 2.0 * rough * LoH * LoH;
  half fl = 1.0 - saturate(NoL);
  half fv = 1.0 - saturate(NoV);
  half fl2 = fl * fl;
  half fv2 = fv * fv;
  half lightScatter = 1.0 + (f90 - 1.0) * (fl2 * fl2 * fl);
  half viewScatter = 1.0 + (f90 - 1.0) * (fv2 * fv2 * fv);
  return lightScatter * viewScatter;
}

// CryMT PBR-lite: GGX's height-correlated Smith visibility with N.L (Heitz 2014; as Filament: 4 N.L V), relative to a
// head-on light and view so the lobe's calibrated peak stays; at most 4, as the lobe's own peak is held within 0.5 .. 4
// (the materials were made for unnormalized lobes). a2 = alpha^2 of the lobe.
half CryMT_SmithNL(half NoL, half NoV, half a2)
{
  float l = saturate(NoL);
  float v = max(saturate(NoV), 1e-3);
  float gv = l * sqrt(v * v * (1 - a2) + a2);
  float gl = v * sqrt(l * l * (1 - a2) + a2);
  return min(2 * l / max(gv + gl, 1e-4), 4);
}

// Schlick's Fresnel weight towards white for one light, by its half vector: (1 - V.H)^5.
half CryMT_FresnelW(half3 V, half3 L)
{
  half c = 1 - saturate(dot(normalize(V + L), V));
  half c2 = c * c;
  return c2 * c2 * c;
}
#endif

)";

const char* const kPom = R"(// CryMT: parallax occlusion mapping for the terrain's detail layers and decals, in place of shadeLib's
// ParallaxOcclusionMap (15 fixed steps; a step of view.xy / view.z that ran away at grazing views: the smear on steep
// ground, the user 2026-11-15). Steps by the angle (8 looking down, 32 at a grazing view), the relief faded out below
// ~8 degrees to the surface (gone at 2; fading from 17 flattened the ruts), the start dithered by a hash of the texture position (the DLAA jitter moves it each frame: the
// layers' steps become noise the temporal AA averages, as DTAAPOM), a second linear search in fifths inside the step
// where the ray went under (as CRPM's contact refinement), then the crossing between its two ends. The GI texture's
// top-left texel's green 1: this POM; 0 (crymt_gictl pomold, or no GI texture: the MT presets, 2026-11-18) shadeLib's own.
#if D3D10
bool CryMT_POMOld()
{
  return CryMT_Param(0).x < 0.5 || CryMT_Param(3).z > 0.5;
}


#else
bool CryMT_POMOld()
{
  return true;
}
#endif

float2 CryMT_POM(float2 baseTC, float lod, float3 viewDir, float displacement)
{
  float3 v = normalize(viewDir);
  float vz = max(-v.z, 1e-3);
  float scale = displacement * saturate((vz - 0.035) / 0.105); // gone below ~2 degrees, full from ~8
  if (scale <= 0)
    return baseTC;
  float steps = floor(lerp(32, 8, saturate(vz)));
  float stepH = 1.0 / steps;
  float2 delta = v.xy * scale / (vz * steps);
  float jitter = frac(sin(dot(baseTC, float2(12.9898, 78.233))) * 43758.5453);
  float2 uv0 = baseTC + delta * jitter;
  float h0 = 1 - stepH * jitter;
  float d0 = tex2Dlod(bumpHeightMapSampler, float4(uv0, 0, lod)).w;
  if (d0 >= h0)
    return uv0;
  float2 uv1 = uv0;
  float h1 = h0, d1 = d0;
  [loop] for (int i = 0; i < 32; i++)
  {
    if (i >= steps)
      break;
    uv1 = uv0 + delta;
    h1 = h0 - stepH;
    d1 = tex2Dlod(bumpHeightMapSampler, float4(uv1, 0, lod)).w;
    if (d1 >= h1)
      break;
    uv0 = uv1;
    h0 = h1;
    d0 = d1;
  }
  if (d1 < h1)
    return uv1;
  float2 subUV = (uv1 - uv0) * 0.2;
  float subH = (h0 - h1) * 0.2;
  [loop] for (int k = 0; k < 4; k++)
  {
    float2 uvm = uv0 + subUV;
    float hm = h0 - subH;
    float dm = tex2Dlod(bumpHeightMapSampler, float4(uvm, 0, lod)).w;
    if (dm >= hm)
    {
      uv1 = uvm;
      h1 = hm;
      d1 = dm;
      break;
    }
    uv0 = uvm;
    h0 = hm;
    d0 = dm;
  }
  float a = h0 - d0, b = d1 - h1;
  return lerp(uv0, uv1, saturate(a / max(a + b, 1e-5)));
}

)";

const char* const kVFogDecl = R"(// CryMT: the GI in the fog (see CryMT_VFog)
#ifndef CRYMT_VFOG_DECL
#define CRYMT_VFOG_DECL
#if D3D10
sampler3D CryMT_VFogSampler = sampler_state
{
  Texture = Textures/CryMT/vfog.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
  AddressW = Clamp;
};

#ifndef CRYMT_VFOG_PARAM_SAMPLER_DECL
#define CRYMT_VFOG_PARAM_SAMPLER_DECL
sampler2D CryMT_VFogParamSampler = sampler_state
{
  Texture = Textures/CryMT/vfogp.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};
#endif

sampler2D CryMT_GlobalFogRaysSampler = sampler_state
{
  Texture = Textures/CryMT/vfogp.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

// The near air's depth along a ray to t: full density to reach / 2, then fading linearly to none at reach.
float CryMT_HazeDepth(float t, float reach)
{
  float b = clamp(t - 0.5 * reach, 0, 0.5 * reach);
  return min(t, 0.5 * reach) + b - b * b / max(reach, 0.001);
}

void CryMT_VFog(float2 tc, float3 cameraToWorldPos, float sceneDepth, inout half4 localFogColor, float skyTransmission = 1.0)
{
  float4 params = tex2Dlod(CryMT_VFogParamSampler, float4(0.125, 0.5, 0, 0));
  if (params.w < 4241.5 || params.w > 4242.5)
    return;
  float dist = length(cameraToWorldPos);
  float reach = min(dist, 128.0);
  float tEngine = ComputeVolumetricFog(cameraToWorldPos);
  float tFull = tEngine * exp2(-params.x * CryMT_HazeDepth(dist, params.y));
  float tNear = ComputeVolumetricFog(cameraToWorldPos * (reach / max(dist, 0.001))) * exp2(-params.x * CryMT_HazeDepth(reach, params.y));
  float slice = sqrt(reach / 128.0) * 64.0;
  float4 loss = tex3Dlod(CryMT_VFogSampler, float4(tc, (slice - 0.5) / 64.0, 0));
  float4 vis = ((1 - loss) * (1 - tNear) + (tNear - tFull)) / max(1 - tFull, 0.00001);
  // Hybrid solar visibility: half-res raymarched vis.a for [0, min(sceneDepth, 128m)], preserving 3D froxel vis.rgb and >128m.
  float2 gSize = tex2Dlod(CryMT_VFogParamSampler, float4(0.875, 0.5, 0, 0)).zw;
  [branch] if (all(gSize >= 1.0))
  {
    float2 pixel = tc * gSize - 0.5;
    float2 cell = floor(pixel);
    float2 fracP = frac(pixel);
    float tol = max(0.25, reach * 0.035);
    float accVis = 0.0;
    float accW = 0.0;
    [unroll] for (int i = 0; i < 4; ++i)
    {
      float2 off = float2(i & 1, i >> 1);
      float2 uv = (clamp(cell + off, 0, gSize - 1) + 0.5) / gSize;
      float2 tap = tex2Dlod(CryMT_GlobalFogRaysSampler, float4(uv, 0, 0)).xy;
      float2 b = lerp(1.0 - fracP, fracP, off);
      float w = b.x * b.y * saturate(1.0 - abs(tap.y - reach) / tol);
      accVis += w * tap.x;
      accW += w;
    }
    if (accW > 1e-4)
      vis.a = (saturate(accVis / accW) * (1.0 - tNear) + (tNear - tFull)) / max(1.0 - tFull, 0.00001);
  }
#if !%_RT_FSAA
  localFogColor.a = tFull;
#endif
#if %_RT_SKYLIGHT_BASED_FOG
  float3 skyDir = normalize(cameraToWorldPos);
  float cosine = -dot(slSunDirection, skyDir);
  float cosine2 = cosine * cosine;
  float miePhase = (1.0 + cosine2) * pow(slPhaseFunctionConstants.y + slPhaseFunctionConstants.x * cosine, -1.5);
  float rayleighPhase = 0.75 * (1.0 + cosine2);
  float3 sunPart = slHazeColPartialMieInScatter * miePhase * (skyTransmission * saturate((sceneDepth - 1) * tEngine)) + slHazeColPartialRayleighInScatter * rayleighPhase;
  float3 fogColor = sunPart * vis.a + vfFogColor.xyz * vis.rgb;
  #if %_RT_HDR_MODE
  fogColor = min(fogColor, (float3)16384.0);
  #else
  fogColor = 1 - exp(-1 * fogColor);
  #endif
#else
  float3 fogColor = vfFogColor.xyz * vis.rgb;
#endif
  localFogColor.xyz = fogColor;
}
#else
void CryMT_VFog(float2 tc, float3 cameraToWorldPos, float sceneDepth, inout half4 localFogColor, float skyTransmission = 1.0)
{
}
#endif
#endif

)";

const char* const kPVolDecl = R"(// CryMT GI for blended particles (smoke, dust), from the D3D12 back end's volumes around the camera (in place of
// Textures/CryMT/pvol.dds): per cell x the share of ambient a particle there loses (outdoors a part of it, capped), y
// the sun's visibility through the voxels (-1: no sun), z the indoor share; and the tint of the light the voxels bring
// there (hue only: luminance 1, part white). The game lit particles by the sun with the screen's shadow mask behind
// each pixel (and our first try took the GI there too): both flipped as dust crossed lit and shaded backgrounds (a
// sunlit floor, a dark wall, a window). The voxels' sun is taken indoors (by the indoor share); outdoors the game's (the
// voxels' grass and coarse ground cells shaded dust in the open sun). Two volumes of 64 x 64 x 32 cells: fine (0.5 m:
// walls and ceilings of rooms) and coarse (1.5 m, +-48 m), each as z-slices tiled 8 across 512 x 256 of a 1024 x 513
// atlas (RGBA32F: fine left, coarse right; rows 0-255 the shares, 257-512 the tints); row 256's texels 0-3 and 4-7 their
// first cell relative to the camera (metres) and cell size. Read once per pixel (CryMT_PVolAt at the shader's start):
// two slices blended per volume; the fine one where it reaches, over its outer cells to the coarse one, which fades out
// over its own (then the game's own). The ambient is darkened and tinted, not brightened. Additive particles (fire,
// sparks, flashes) are left as they are. The placeholder (no CryMT, or the effect off: key "-") has cell sizes of 0: the
// game's own. The pixel shader is renamed so no cached build of the old one is used.
#ifndef CRYMT_PVOL_DECL
#define CRYMT_PVOL_DECL
struct CryMT_PVol
{
  float share;     // of the ambient that goes
  float3 tint;     // the ambient's tint
  float sun;       // the sun's visibility (the voxels')
  float sunWeight; // how much of it to take (indoors, inside the volumes); 0: the game's own
};

#if D3D10
sampler2D CryMT_PVolSampler = sampler_state
{
  Texture = Textures/CryMT/pvol.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

// One volume (params at row 256's texels p .. p + 3, slices from atlas column x0): its share, sun and indoor share, its
// tint, its weight (0 outside, rising over the outer 4 cells).
void CryMT_PVolOne(float3 pos, float p, float x0, out float3 v, out float3 tint, out float weight)
{
  v = 0;
  tint = 1;
  weight = 0;
  float cell = tex2Dlod(CryMT_PVolSampler, float4((p + 3.5) / 1024, 256.5 / 513, 0, 0)).x;
  if (cell <= 0)
    return;
  float3 first = float3(tex2Dlod(CryMT_PVolSampler, float4((p + 0.5) / 1024, 256.5 / 513, 0, 0)).x,
                        tex2Dlod(CryMT_PVolSampler, float4((p + 1.5) / 1024, 256.5 / 513, 0, 0)).x,
                        tex2Dlod(CryMT_PVolSampler, float4((p + 2.5) / 1024, 256.5 / 513, 0, 0)).x);
  float3 dims = float3(64, 64, 32);
  float3 g = (pos - first) / cell - 0.5; // cell coordinates, the cells' centres at whole numbers
  float edge = min(min(min(g.x, dims.x - 1 - g.x), min(g.y, dims.y - 1 - g.y)), min(g.z, dims.z - 1 - g.z));
  if (edge < 0)
    return;
  float z0 = floor(g.z);
  float z1 = min(z0 + 1, dims.z - 1);
  float fz = g.z - z0;
  float2 xy = clamp(g.xy + 0.5, 0.5, dims.xy - 0.5);
  float2 uv0 = (float2(x0, 0) + float2(fmod(z0, 8), floor(z0 / 8)) * dims.xy + xy) / float2(1024, 513);
  float2 uv1 = (float2(x0, 0) + float2(fmod(z1, 8), floor(z1 / 8)) * dims.xy + xy) / float2(1024, 513);
  float2 down = float2(0, 257.0 / 513);
  v = lerp(tex2Dlod(CryMT_PVolSampler, float4(uv0, 0, 0)).xyz, tex2Dlod(CryMT_PVolSampler, float4(uv1, 0, 0)).xyz, fz);
  tint = lerp(tex2Dlod(CryMT_PVolSampler, float4(uv0 + down, 0, 0)).xyz, tex2Dlod(CryMT_PVolSampler, float4(uv1 + down, 0, 0)).xyz, fz);
  weight = saturate(edge / 4);
}

CryMT_PVol CryMT_PVolAt(float3 posFromCamera)
{
  float3 fv, ft, cv, ct;
  float fw, cw;
  CryMT_PVolOne(posFromCamera, 0, 0, fv, ft, fw);
  CryMT_PVolOne(posFromCamera, 4, 512, cv, ct, cw);
  CryMT_PVol r;
  r.share = lerp(saturate(cv.x) * cw, saturate(fv.x), fw);
  r.tint = clamp(lerp(lerp(1, ct, cw), ft, fw), 0, 2);
  float cs = saturate(cv.z) * cw, fs = saturate(fv.z) * fw;
  r.sun = fs > 0 ? saturate(fv.y) : saturate(cv.y);
  r.sunWeight = (fv.y < -0.5 || cv.y < -0.5) ? 0 : max(fs, cs); // no sun this frame: the game's own
  return r;
}

// Thin particles (their own opacity under 0.5: light haze, mist) lose less (down to 35% of it for a clear one): darkened
// they matched the background and vanished; dense smoke and dust take it all.
half3 CryMT_GIParticleAmbient(half3 ambient, CryMT_PVol vol, half opacity)
{
  return ambient * (1 - vol.share * lerp(0.35, 1, saturate(opacity * 2))) * vol.tint;
}

half CryMT_GIParticleSun(half engine, CryMT_PVol vol)
{
  return lerp(engine, vol.sun, vol.sunWeight);
}
#else
CryMT_PVol CryMT_PVolAt(float3 posFromCamera)
{
  CryMT_PVol r;
  r.share = 0;
  r.tint = 1;
  r.sun = 1;
  r.sunWeight = 0;
  return r;
}

half3 CryMT_GIParticleAmbient(half3 ambient, CryMT_PVol vol, half opacity)
{
  return ambient;
}

half CryMT_GIParticleSun(half engine, CryMT_PVol vol)
{
  return engine;
}
#endif
#endif

)";

// CryMT: volumetric GI & sun shadows inside local FogVolume boxes/ellipsoids (CRYMT_VFOG_VOLUMES).
const char* const kFogVolDecl = R"(#if D3D10
sampler3D CryMT_FogVolSampler = sampler_state
{
  Texture = Textures/CryMT/vfog.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
  AddressW = Clamp;
};

#ifndef CRYMT_VFOG_PARAM_SAMPLER_DECL
#define CRYMT_VFOG_PARAM_SAMPLER_DECL
sampler2D CryMT_VFogParamSampler = sampler_state
{
  Texture = Textures/CryMT/vfogp.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};
#endif

sampler2D CryMT_FogRaysCompositeSampler = sampler_state
{
  Texture = Textures/CryMT/vfogp.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

float CryMT_ResolveFogRays(float2 tc, float3 frontRel, float3 distVec, float sceneDepth, float fallback)
{
  float2 size = tex2Dlod(CryMT_VFogParamSampler, float4(0.875, 0.5, 0, 0)).xy;
  if (any(size < 1))
    return fallback;
  float2 pixel = tc * size - 0.5;
  float2 cell = floor(pixel);
  float2 fraction = frac(pixel);
  float2 span = float2(length(frontRel), length(frontRel + distVec));
  float depthTolerance = max(0.15, sceneDepth * 0.015);
  float2 spanTolerance = max(0.25, span * 0.035);
  float visibility = 0;
  float weight = 0;
  [unroll] for (int i = 0; i < 4; ++i)
  {
    float2 offset = float2(i & 1, i >> 1);
    float2 uv = (clamp(cell + offset, 0, size - 1) + 0.5) / size;
    float4 tap = tex2Dlod(CryMT_FogRaysCompositeSampler, float4(uv, 0, 0));
    float2 b = lerp(1 - fraction, fraction, offset);
    float2 volumeMatch = saturate(1 - abs(tap.zw - span) / spanTolerance);
    float depthMatch = saturate(1 - abs(tap.y - sceneDepth) / depthTolerance);
    float w = tap.w > tap.z ? b.x * b.y * depthMatch * volumeMatch.x * volumeMatch.y : 0;
    visibility += w * tap.x;
    weight += w;
  }
  return weight > 1e-4 ? saturate(visibility / weight) : fallback;
}

float3 CryMT_FogSun(float4 hPosTexProj, float3 frontRel, float3 distVec, float3 viewDirWS, float3 falloffDir,
                    float sceneDepth, float fogInt)
{
  // Stock-compatible intensity: driven purely by standard globalDensity.y (no engine/Lua SunRayIntensity hook).
  float intensity = saturate(globalDensity.y / 0.002);
  if (intensity <= 0 || fogInt <= 0)
    return 0;
  float4 p0 = tex2Dlod(CryMT_VFogParamSampler, float4(0.125, 0.5, 0, 0));
  if (p0.w < 4240.5 || p0.w > 4242.5 || p0.z <= 0.001)
    return 0;
  float4 p1 = tex2Dlod(CryMT_VFogParamSampler, float4(0.375, 0.5, 0, 0));
  if (p1.w <= 0.5)
    return 0;
  float4 p2 = tex2Dlod(CryMT_VFogParamSampler, float4(0.625, 0.5, 0, 0));
  float2 tc = saturate(hPosTexProj.xy / max(hPosTexProj.w, 1e-5));
  float visibility = CryMT_ResolveFogRays(tc, frontRel, distVec, sceneDepth, -1.0);
  [branch] if (visibility < 0)
  {
    float jitter = frac(52.9829189 * frac(dot(tc * 1024.0, float2(0.06711056, 0.00583715))));
    float accVis = 0;
    float accW = 0;
    [unroll] for (int i = 0; i < 8; i++)
    {
      float s = (i + jitter) / 8.0;
      float d = length(frontRel + distVec * s);
      float rho = exp(-clamp(dot(distVec * s, falloffDir), -8.0, 8.0));
      float slice = sqrt(saturate(d / 128.0)) - 0.5 / 64.0;
      float sh = tex3Dlod(CryMT_FogVolSampler, float4(tc, slice, 0)).a;
      accVis += rho * saturate(sh) * (1 - saturate((d - 128.0) / 32.0));
      accW += rho;
    }
    visibility = accVis / max(accW, 1e-5);
  }
  float cosT = clamp(dot(normalize(viewDirWS), p1.xyz), -1.0, 1.0);
  float g = 0.62;
  float hg = (1.0 - g * g) / (12.56637 * pow(max(1.0 + g * g - 2.0 * g * cosT, 0.05), 1.5));
  float sunPhase = clamp(hg * 1.4, 0.15, 2.2);
  // The independent sun-ray density is 0.01/m (the same value in the half-res raymarch).
  float rays = 1 - exp2(-0.01442695 * fogInt);
  return max(g_PS_SunColor.xyz, 0) * (rays * saturate(visibility) * sunPhase * intensity * max(p2.w, 0) * p0.z);
}
#else
float3 CryMT_FogSun(float4 hPosTexProj, float3 frontRel, float3 distVec, float3 viewDirWS, float3 falloffDir,
                    float sceneDepth, float fogInt)
{
  return 0;
}
#endif

)";

// CryMT: Metal's lobe is Ward's (anisotropic: the shape factors and the power) or Cook-Torrance's (Beckmann m = Glossiness), not the
// power fragLib took the environment's level from (Metal's power is small: its reflections came from the cube's
// blurriest levels, 2026-11-15). Metal puts its roughness (alpha) into crymtEnvCube.a as -1 - alpha; fragLib, after
// frag_custom_begin (the samplers are declared there, not yet where Metal's functions stand: the first try failed to
// compile), reads the cube again at level 6 sqrt(alpha) from the same map and scales the reflection by the new read
// against the old (its factors stay); the materials' SSR takes the same read.
const char* const kMetalEnvLevel = R"(
  if (pPass.crymtEnvCube.a > 0) // CryMT: the environment's level from Metal's own roughness (fragLib reads again)
  {
  #if %ANISO_SPECULAR
    // Ward's lobe falls as exp(-theta^2 Exp s^2) per axis (s: the shape's inverse factors in vSurfaceRoughness, Exp the
    // power): alpha per axis 1 / (s sqrt(Exp)), the isotropic equivalent their geometric mean.
    pPass.crymtEnvCube.a = -1 - saturate(sqrt(1 / max(pPass.pCustom.vSurfaceRoughness.x * pPass.pCustom.vSurfaceRoughness.y * pPass.fSpecPow, 1e-3)));
  #else
    pPass.crymtEnvCube.a = -1 - saturate(Glossiness);
  #endif
  }
)";
// CryMT: pre-setup after frag_custom_begin (unconditional derivatives for SpecAA + LightPbr flags; no fwidth curvature).
const char* const kPbrPreSetup = R"(
#if D3D10
  {
    float3 cryDx = ddx(pPass.vNormal.xyz), cryDy = ddy(pPass.vNormal.xyz);
    pPass.crymtTruePbr.w = min(2 * (dot(cryDx, cryDx) + dot(cryDy, cryDy)), 0.18);
    pPass.crymtSkinCurv = 0.20;
  }
  pPass.crymtLightPbr.xyz = CryMT_LightPbrFlags(pPass.crymtLightPbr.w);
#endif
)";
// CryMT: Illum's roughness from its .pbr companion (CryMT_PbrRA) at full precision: in True PBR v2 mode computes r_aa and
// 1/stockBrightness; in legacy mode uses Blinn 2/r^4 - 2. Also reads .pbr / material roughness + SpecAA for HumanSkin.
const char* const kPbrRoughness = R"(
#if D3D10
  if (pPass.crymtLightPbr.w > 0.5 && pPass.crymtLightPbr.w < 1.5)
  {
    pPass.crymtPbr = CryMT_PbrRA(pPass.IN.baseTC.xy);
    if (pPass.crymtPbr.z > 0.5)
    {
      if (CryMT_TruePbrOn() && pPass.nQuality != QUALITY_LOW)
      {
        float crymtR = clamp(pPass.crymtPbr.x, 0.045, 1.0);
        if (pPass.crymtWet.y > 0.005)
          crymtR = lerp(crymtR, min(crymtR, 0.18), pPass.crymtWet.y * 0.85);
        if (pPass.crymtPuddle > 0.005)
          crymtR = lerp(crymtR, 0.045, pPass.crymtPuddle);
        float crymtR2 = crymtR * crymtR;
        float crymtA2 = clamp(crymtR2 * crymtR2 + pPass.crymtTruePbr.w, 0.0004, 1.0);
        float crymtRaa = pow(crymtA2, 0.25);
        float crymtInvSb = 1.0 / clamp(CryMT_PbrStockBrightness(pPass.IN.baseTC.xy), 0.1, 1.0);
        pPass.crymtTruePbr.xyz = half3(crymtRaa, crymtInvSb, 1.0);
        pPass.fSpecPow = 2 / max(crymtA2, 1e-4) - 2;
        pPass.crymtEnvCube.a = -1 - crymtRaa * crymtRaa;
      }
      else
      {
        float crymtR = max(pPass.crymtPbr.x, 0.04);
        if (pPass.crymtWet.y > 0.005)
          crymtR = lerp(crymtR, min(crymtR, 0.18), pPass.crymtWet.y * 0.85);
        if (pPass.crymtPuddle > 0.005)
          crymtR = lerp(crymtR, 0.04, pPass.crymtPuddle);
        float crymtR2 = crymtR * crymtR;
        pPass.fSpecPow = 2 / (crymtR2 * crymtR2) - 2;
        pPass.crymtEnvCube.a = -1 - crymtR2;
      }
    }
  }
  else if (pPass.crymtLightPbr.w > 1.5)
  {
    pPass.crymtPbr = CryMT_PbrRA(pPass.IN.baseTC.xy);
    float crymtGlossLum = dot((float3)pPass.cGlossMap.xyz, float3(0.3333, 0.3333, 0.3333));
    float crymtGlossT = saturate(crymtGlossLum * 1.6);
    float crymtGlossCurve = (crymtGlossT > 1e-4) ? pow(crymtGlossT, 1.35) : 0.0;
    float crymtSkinBaseR = clamp(sqrt(sqrt(2.0 / (max((float)pPass.fSpecPow, 1.0) + 2.0))), 0.48, 0.82);
    float crymtSkinR = (pPass.crymtPbr.z > 0.5)
      ? clamp((float)pPass.crymtPbr.x, 0.42, 0.90)
      : max(lerp(0.76, 0.52, crymtGlossCurve), crymtSkinBaseR * 0.92);
    float crymtSkinInvSb = (pPass.crymtPbr.z > 0.5)
      ? (1.0 / clamp(CryMT_PbrStockBrightness(pPass.IN.baseTC.xy), 0.1, 1.0))
      : 2.0;
    pPass.crymtTruePbr.xy = half2(crymtSkinR, crymtSkinInvSb);
    float crymtSkPbrAo = lerp(1.0, (float)pPass.crymtPbr.y, (float)pPass.crymtPbr.z);
#if %_RT_NEAREST
    float crymtSkCav = lerp(1.0, crymtSkPbrAo, 0.85);
#else
    float crymtSkLocGtao = (float)CryMT_LocalGtao(pPass.IN.screenProj);
    float crymtSkCav = crymtSkPbrAo * lerp(1.0, crymtSkLocGtao, 0.45);
#endif
    pPass.crymtSkinCurv = (half)crymtSkCav;
  }
#endif
)";

// CryMT: A of the user's list (2026-11-25, on by default): Illum reads the environment before its gloss map's alpha scales
// the specular power (frag_custom_begin), so its level and the materials' SSR's roughness were the material's alone; with
// it the environment is read again at the scaled power's level (kEnvLevelAgain). The switch: the materials' cubes' alpha
// (2 on; back end GlossEnv, works without the GI). Inserted before the .pbr companion's own roughness.
const char* const kGlossEnv = R"(
#if D3D10
  if (pPass.crymtGlossEnv > 1.5 && pPass.crymtLightPbr.w > 0.5 && pPass.crymtLightPbr.w < 1.5 && pPass.crymtEnvCube.a > 0)
    pPass.crymtEnvCube.a = -1 - sqrt(2 / (pPass.fSpecPow + 2));
#endif
)";

const char* const kEnvLevelAgain = R"(
#if D3D10
#ifndef CRYMT_IS_GLASS
#if !%TEMP_VEGETATION
#if !%TEMP_TERRAIN
#if %_RT_AMBIENT
  if (pPass.crymtTruePbr.z > 0.5) // CryMT True PBR v2: unified linear HDR cubemap IBL regardless of Environment slot (ambient pass only)
  {
    float crymtLodT = 6 * pPass.crymtTruePbr.x;
  #if %_TT3_TCUBE
    pPass.crymtBoxDir = CryMT_BoxDir(envMapSamplerCUBE, pPass.vReflVec.xyz, pPass.IN.vView.xyz);
    half3 crymtHdrC = texCUBElod(envMapSamplerCUBE, float4(pPass.crymtBoxDir, crymtLodT)).rgb;
  #else
    pPass.crymtBoxDir = CryMT_BoxDir(CryMT_EnvSampler, pPass.vReflVec.xyz, pPass.IN.vView.xyz);
    half3 crymtHdrC = texCUBElod(CryMT_EnvSampler, float4(pPass.crymtBoxDir, crymtLodT)).rgb;
  #endif
    pPass.cEnvironment = crymtHdrC;
    pPass.crymtEnvCube = half4(crymtHdrC, pPass.crymtTruePbr.x);
    pPass.nReflectionMapping = 3;
  }
#endif
  if (pPass.crymtEnvCube.a < 0 && pPass.crymtTruePbr.z < 0.5) // CryMT: a shader's own roughness for the environment (Metal's): read again at its level
  {
    float crymtLodM = 6 * sqrt(saturate(-1 - pPass.crymtEnvCube.a));
  #if %_TT3_TCUBE
    half3 crymtNew = texCUBElod(envMapSamplerCUBE, float4(pPass.crymtBoxDir, crymtLodM)).rgb;
  #else
    half3 crymtNew = texCUBElod(CryMT_EnvSampler, float4(pPass.crymtBoxDir, crymtLodM)).rgb;
  #endif
    pPass.cEnvironment *= min(crymtNew / max(pPass.crymtEnvCube.rgb, 1e-4), 16);
    pPass.crymtEnvCube = half4(crymtNew, crymtLodM / 6);
  }
#endif
#endif
#endif
#endif
)";

// CryMT: Cloth's own composition (bCustomComposition) left the environment out, so the nanosuit reflected nothing. With
// anisotropic specular (the nanosuit; Cloth draws no specular at all without it, so plain cloth stays as it was) its
// level comes from its Ward lobe as Metal's (kMetalEnvLevel) and the composition adds the reflection as fragLib's does
// (the lighting, the sun hidden, the environment BRDF, its gloss and specular colour), with the materials' SSR data.
// Not with the multiplayer nanosuit's own reflection (%NANOSUIT_EFFECTS).
const char* const kClothEnvLevel = R"(
#if %ANISO_SPECULAR
#if !%NANOSUIT_EFFECTS
  if (pPass.crymtEnvCube.a > 0) // CryMT: the environment's level from the Ward lobe (fragLib reads again)
    pPass.crymtEnvCube.a = -1 - saturate(sqrt(1 / max(pPass.pCustom.vSurfaceRoughness.x * pPass.pCustom.vSurfaceRoughness.y * pPass.fSpecPow, 1e-3)));
  pPass.crymtReflDir.w = -1; // CryMT: fragLib adds the environment's reflection after this shader's own composition
#endif
#endif
)";
// fragLib, after a shader's own composition (frag_custom_end): the functions and samplers are declared there, not where
// Cloth's functions stand (as Metal's first try showed).
// CryMT: the rain puddles, animated drop ripples, and flora variation/wetness helpers (0 extra samplers).
const char* const kRainPuddleDecl = R"(#ifndef CRYMT_RAIN_PUDDLE_DECL
#define CRYMT_RAIN_PUDDLE_DECL
#if D3D10
float CryMT_RainWet()
{
  return CryMT_Param(0).x > 0.5 ? saturate(CryMT_Param(4).w) : 0;
}

float CryMT_RainPhase()
{
  return CryMT_Param(5).x;
}

bool CryMT_RainFlag(float bit)
{
  if (CryMT_Param(0).x < 0.5)
    return false;
  float4 r = CryMT_Param(4);
  if (bit < 1.5) return r.x > 0.5;
  if (bit < 2.5) return r.y > 0.5;
  return r.z > 0.5;
}

float CryMT_PudHash21(float2 p)
{
  p = frac(p * float2(123.34, 456.21));
  p += dot(p, p + 45.32);
  return frac(p.x * p.y);
}

float2 CryMT_PudHash22(float2 p)
{
  float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
  p3 += dot(p3, p3.yzx + 33.33);
  return frac((p3.xx + p3.yz) * p3.zy);
}

float CryMT_PudNoise(float2 p)
{
  float2 i = floor(p);
  float2 f = p - i;
  f = f * f * (3.0 - 2.0 * f);
  float a = CryMT_PudHash21(i);
  float b = CryMT_PudHash21(i + float2(1, 0));
  float c = CryMT_PudHash21(i + float2(0, 1));
  float d = CryMT_PudHash21(i + float2(1, 1));
  return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float CryMT_PuddleFbm(float2 wp)
{
  return CryMT_PudNoise(wp * 0.14) * 0.55 +
         CryMT_PudNoise(wp * 0.33 + 17.3) * 0.30 +
         CryMT_PudNoise(wp * 0.72 - 9.1) * 0.15;
}

half2 CryMT_RippleLayer(float2 wp, float scale, float phase8, float seed)
{
  float2 uv = wp * scale;
  float2 cell = floor(uv);
  float2 f = uv - cell;
  float2 rnd = CryMT_PudHash22(cell + seed);
  float2 ctr = float2(0.25, 0.25) + rnd * 0.50;
  float2 dv = f - ctr;
  float d = length(dv);
  float ph = frac(phase8 * 4.0 + rnd.x * 7.13 + rnd.y * 3.71);
  float r = ph * 0.42;
  float ring = d - r;
  float env = exp(-abs(ring) * 20.0) * (1.0 - ph) * smoothstep(0.0, 0.08, ph) * smoothstep(0.48, 0.28, d);
  float slope = cos(ring * 38.0) * env;
  return d > 1e-4 ? (half2)((dv / d) * (slope * 0.16)) : half2(0, 0);
}

half2 CryMT_PuddleRipples(float2 wp, float phase8, float dist)
{
  half fade = smoothstep(22.0, 4.0, dist);
  if (fade <= 0.005)
    return half2(0, 0);
  half2 n = CryMT_RippleLayer(wp, 5.5, phase8, 1.3) + CryMT_RippleLayer(wp + 0.41, 3.8, phase8, 7.9);
  return n * fade;
}

void CryMT_EvalRainPuddle(float3 worldPos, float3 geoN, float4 screenProj, float dist,
                          out half outPuddle, out half outWetRim, out half2 outRippleN)
{
  outPuddle = 0;
  outWetRim = 0;
  outRippleN = 0;
  if (!CryMT_RainFlag(1.0) || geoN.z < 0.84)
    return;
  float wet = CryMT_RainWet();
  if (wet <= 0.005)
    return;
  float distFade = smoothstep(95.0, 35.0, dist);
  if (distFade <= 0.005)
    return;
  float openSky = saturate(1.0 - CryMT_RoofMask(screenProj) * 1.4);
  if (openSky <= 0.01)
    return;
  float flat = smoothstep(0.86, 0.94, geoN.z);
  float m = CryMT_PuddleFbm(worldPos.xy) * flat * openSky * wet;
  outPuddle = smoothstep(0.42, 0.60, m) * distFade;
  outWetRim = smoothstep(0.26, 0.46, m) * distFade;
  if (outPuddle > 0.01)
    outRippleN = CryMT_PuddleRipples(worldPos.xy, CryMT_RainPhase(), dist) * outPuddle * openSky * wet;
}

half3 CryMT_FloraVar(float2 wpXY)
{
  if (!CryMT_RainFlag(2.0))
    return half3(1, 1, 1);
  float n1 = CryMT_PudNoise(wpXY * 0.07) * 2.0 - 1.0;
  float n2 = CryMT_PudNoise(wpXY * 0.23 + 11.7) * 2.0 - 1.0;
  return half3(1.0 + n1 * 0.06 + n2 * 0.04, 1.0 + n1 * 0.055, 1.0 + n1 * 0.04 - n2 * 0.05);
}
#else
float CryMT_RainWet() { return 0; }
bool CryMT_RainFlag(float bit) { return false; }
void CryMT_EvalRainPuddle(float3 worldPos, float3 geoN, float4 screenProj, float dist,
                          out half outPuddle, out half outWetRim, out half2 outRippleN)
{
  outPuddle = 0; outWetRim = 0; outRippleN = 0;
}
half3 CryMT_FloraVar(float2 wpXY) { return half3(1, 1, 1); }
#endif
#endif

)";

const char* const kCustomEnv = R"(
#if D3D10
  if (pPass.bCustomComposition && pPass.crymtReflDir.w < -0.5 && pPass.nReflectionMapping && pPass.nQuality > QUALITY_LOW)
  {
    // CryMT: the environment's reflection for a shader's own composition that asks for it (Cloth with anisotropic
    // specular: the nanosuit), as frag_final_composition adds it; with the materials' SSR data.
    half3 crymtEnv = pPass.cEnvironment.xyz * (pPass.cAmbientAcc.xyz + pPass.cDiffuseAcc.xyz) * (1 - pPass.crymtSunEnv) *
                     CryMT_EnvShape(pPass.cGlossMap.xyz * MatSpecColor.xyz, pPass.fNdotE, CryMT_EnvPow(pPass.fSpecPow, pPass.crymtEnvCube),
                                    pPass.vReflVec, pPass.mTangentToWS[2], pPass.vNormal);
    half3 crymtAdd = crymtEnv * pPass.cGlossMap.xyz * MatSpecColor.xyz * CryMT_SuitScale();
    cOut.xyz += crymtAdd;
    pPass.crymtReflK = CryMT_ReflK(crymtAdd, pPass.crymtEnvCube);
    pPass.crymtReflDir = half4(normalize(pPass.vReflVec.xyz) * CryMT_ReflLight(pPass.cAmbientAcc.xyz + pPass.cDiffuseAcc.xyz),
                               CryMT_ReflAbove(pPass.vReflVec.xyz, pPass.mTangentToWS[2], pPass.vNormal.xyz));
  }
#if %_RT_AMBIENT
#ifndef CRYMT_IS_FROZEN
#ifndef CRYMT_IS_ICE
  if (pPass.crymtPuddle > 0.005)
  {
    half3 crymtPR = normalize(reflect(-pPass.vView, pPass.vNormal));
    crymtPR = normalize(half3(crymtPR.xy, max(crymtPR.z, 0.02)));
    half3 crymtPBoxR = CryMT_BoxDir(CryMT_EnvSampler, crymtPR, pPass.IN.vView.xyz);
    half3 crymtPCube = texCUBElod(CryMT_EnvSampler, float4(crymtPBoxR, 0.15)).rgb;
    half crymtPF = (0.02 + 0.98 * pow(max(1.0 - saturate(dot(pPass.vView, pPass.vNormal)), 0.0), 5.0)) * pPass.crymtPuddle;
    cOut.xyz = lerp(cOut.xyz, crymtPCube, crymtPF * 0.92);
    pPass.crymtReflK = lerp(pPass.crymtReflK, half4(crymtPF.xxx * 0.92, 0.03), pPass.crymtPuddle);
    pPass.crymtReflDir = half4(crymtPR, 1.0);
  }
#endif
#endif
#endif
#endif
)";

// CryMT: the wet layer (rain; WetLayer.cfx, a pass over the wet objects) drew a grey sheen from a fixed texture
// (frost_refl2's alpha, sphere-mapped): the materials' engine cube in its place (Textures/CryMT/env.dds: the back end
// shows the materials' cube there; black without it: the game's sheen then), sharp (level 1), the same Fresnel, shadow and
// strength; and its data for the materials' SSR in two more targets (k: what it adds per unit of the cube's radiance;
// the direction), a fifth output marking the layer (the back end binds the targets for this blended pass too).
const char* const kWetDecl = R"(#if D3D10
samplerCUBE CryMT_WetEnvSampler = sampler_state
{
  Texture = Textures/CryMT/env.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = LINEAR;
  AddressU = Clamp;
  AddressV = Clamp;
};

half3 CryMT_WetEnv(half3 crymtGame, half3 crymtR, half3 crymtN, half crymtBump, half crymtFresnel, out float4 crymtK, out float4 crymtDir)
{
  // WetVS computes reflect(vEye, N) with vEye = -WorldPos (surface->camera), which points into the surface; negate it.
  half3 crymtRefl = normalize(-crymtR + crymtN * crymtBump);
  half3 crymtCube = texCUBElod(CryMT_WetEnvSampler, float4(crymtRefl, 1)).rgb;
  crymtK = 0;
  crymtDir = 0;
  if (max(crymtCube.r, max(crymtCube.g, crymtCube.b)) <= 0)
    return crymtGame;
  crymtK = float4(crymtFresnel, crymtFresnel, crymtFresnel, 1.0 / 6);
  crymtDir = float4(crymtRefl, 1);
  return crymtCube * crymtFresnel;
}
#else
half3 CryMT_WetEnv(half3 crymtGame, half3 crymtR, half3 crymtN, half crymtBump, half crymtFresnel, out float4 crymtK, out float4 crymtDir)
{
  crymtK = 0;
  crymtDir = 0;
  return crymtGame;
}
#endif

)";
const char* const kWetPS = R"(#if D3D10
struct pixout_crywet
{
  float4 Color   : COLOR0;
  float4 ReflK   : COLOR3;
  float4 ReflDir : COLOR4;
  float Mark     : COLOR5; // the wet layer's mark for the back end (goes nowhere)
};

pixout_crywet CryMT_WetPS(vtxCommonOut IN)
{
  float4 crymtK, crymtD;
  pixout crymtC = CryMT_WetBody(IN, crymtK, crymtD);
  pixout_crywet crymtOut;
  crymtOut.Color = crymtC.Color;
  crymtOut.ReflK = crymtK;
  crymtOut.ReflDir = crymtD;
  crymtOut.Mark = 0;
  return crymtOut;
}
#else
pixout CryMT_WetPS(vtxCommonOut IN)
{
  float4 crymtK, crymtD;
  return CryMT_WetBody(IN, crymtK, crymtD);
}
#endif

)";
// CryMT: CommonRainPass.cfi (the actual rain layer pass shared by Illum/Metal/Cloth/Vegetation/Glass/Skin/Hair/Eye)
// also sampled static frost_refl2.dds; replace it with the materials' engine cube (Textures/CryMT/env.dds) + SSR.
const char* const kRainDecl = R"(#if D3D10
samplerCUBE CryMT_RainEnvSampler = sampler_state
{
  Texture = Textures/CryMT/env.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = LINEAR;
  AddressU = Clamp;
  AddressV = Clamp;
};

half3 CryMT_RainEnv(half3 crymtGame, half3 crymtR, half crymtFresnel, out float4 crymtK, out float4 crymtDir)
{
  half3 crymtRefl = normalize(crymtR);
  half3 crymtCube = texCUBElod(CryMT_RainEnvSampler, float4(crymtRefl, 1)).rgb;
  crymtK = 0;
  crymtDir = 0;
  if (max(crymtCube.r, max(crymtCube.g, crymtCube.b)) <= 0)
    return crymtGame;
  crymtK = float4(crymtFresnel, crymtFresnel, crymtFresnel, 1.0 / 6);
  crymtDir = float4(crymtRefl, 1);
  return crymtCube * crymtFresnel;
}

// CryMT: offset-only 3-tap triangle-grid stochastic tiling for rain ripples (normal map safe, no rotation)
float2 CryMT_RainHash(float2 p)
{
  return frac(sin(float2(dot(p, float2(127.1, 311.7)), dot(p, float2(269.5, 183.3)))) * 43758.5453);
}

half4 CryMT_RainWaves(sampler2D s, float2 uv)
{
  float2 uvS = uv * 0.85;
  float2 dx = ddx(uvS);
  float2 dy = ddy(uvS);
  float2 skew = float2(uvS.x - 0.57735027 * uvS.y, 1.15470054 * uvS.y) * 3.4641016;
  float2 vx = floor(skew);
  float2 f = skew - vx;
  float2 v1 = vx;
  float2 v2 = vx + ((f.x > f.y) ? float2(1, 0) : float2(0, 1));
  float2 v3 = vx + float2(1, 1);
  float3 w = (f.x > f.y)
    ? float3(1.0 - f.x, f.x - f.y, f.y)
    : float3(1.0 - f.y, f.y - f.x, f.x);
  w *= w;
  w *= w;
  w /= max(w.x + w.y + w.z, 1e-5);
  return tex2Dgrad(s, uvS + CryMT_RainHash(v1), dx, dy) * w.x
       + tex2Dgrad(s, uvS + CryMT_RainHash(v2), dx, dy) * w.y
       + tex2Dgrad(s, uvS + CryMT_RainHash(v3), dx, dy) * w.z;
}
#else
half3 CryMT_RainEnv(half3 crymtGame, half3 crymtR, half crymtFresnel, out float4 crymtK, out float4 crymtDir)
{
  crymtK = 0;
  crymtDir = 0;
  return crymtGame;
}

half4 CryMT_RainWaves(sampler2D s, float2 uv)
{
  return tex2D(s, uv);
}
#endif

)";
const char* const kRainPS = R"(#if D3D10
struct pixout_cryrain
{
  float4 Color   : COLOR0;
  float4 ReflK   : COLOR3;
  float4 ReflDir : COLOR4;
  float Mark     : COLOR5; // the wet layer's mark for the back end (goes nowhere)
};

pixout_cryrain CryMT_RainLayerPS(vtxCommonOut IN)
{
  float4 crymtK, crymtD;
  pixout crymtC = CryMT_RainBody(IN, crymtK, crymtD);
  pixout_cryrain crymtOut;
  crymtOut.Color = crymtC.Color;
  crymtOut.ReflK = crymtK;
  crymtOut.ReflDir = crymtD;
  crymtOut.Mark = 0;
  return crymtOut;
}
#else
pixout CryMT_RainLayerPS(vtxCommonOut IN)
{
  float4 crymtK, crymtD;
  return CryMT_RainBody(IN, crymtK, crymtD);
}
#endif

)";

// The materials' SSR: Illum's and Metal's pixel shaders with two more outputs (see the back end's RunMatSsr); renamed so
// no precompiled build of the old ones (ShaderCache.pak) is used.
const char* const kReflPS_Illum = R"(// CryMT materials SSR: the pixel shader with the reflection's data in two more targets (k and roughness, the
// direction), which the back end binds for opaque scene draws (RunMatSsr); elsewhere they go nowhere.
#if D3D10
struct pixout_cryrefl
{
  float4 Color   : COLOR0;
  float4 ReflK   : COLOR3;
  float4 ReflDir : COLOR4;
};

pixout_cryrefl CryMT_IlluminationPS(vert2FragGeneral IN)
{
  pixout OUT = (pixout)0;
  fragPass pPass = (fragPass) 0;
  frag_unify(pPass, IN);
  half4 cFinal = frag_shared_output(pPass);
  HDROutput(OUT, cFinal, 1);
#if %_RT_SCATTERSHADE
  OUT.Color.a = 0.0f;
#endif
  pixout_cryrefl R;
  R.Color = OUT.Color;
  R.ReflK = pPass.crymtReflK;
  if (pPass.crymtTruePbr.z > 0.5) // True PBR v2: linear HDR cube + envW in ReflK (+4 for MatSSR)
    R.ReflK.a += 4;
  else if (pPass.crymtPbr.z > 0.5) // legacy .pbr companion: physical values (+2 for MatSSR)
    R.ReflK.a += 2;
  if (pPass.bVertexColors) // they multiply the whole pixel after the composition
    R.ReflK.rgb *= pPass.IN.Color.rgb;
  R.ReflDir = pPass.crymtReflDir;
#if %_RT_NEAREST
  R.ReflDir.w += 2; // the first-person weapon and hands (their own depth range): the pass looks the direction up
#endif
  return R;
}
#else
pixout CryMT_IlluminationPS(vert2FragGeneral IN)
{
  pixout OUT = (pixout)0;
  fragPass pPass = (fragPass) 0;
  frag_unify(pPass, IN);
  half4 cFinal = frag_shared_output(pPass);
  HDROutput(OUT, cFinal, 1);
#if %_RT_SCATTERSHADE
  OUT.Color.a = 0.0f;
#endif
  return OUT;
}
#endif

)";
const char* const kReflPS_Metal = R"(// CryMT materials SSR: the pixel shader with the reflection's data in two more targets (k and roughness, the
// direction), which the back end binds for opaque scene draws (RunMatSsr); elsewhere they go nowhere.
#if D3D10
struct pixout_cryrefl
{
  float4 Color   : COLOR0;
  float4 ReflK   : COLOR3;
  float4 ReflDir : COLOR4;
};

pixout_cryrefl CryMT_MetalPS(vert2FragGeneral IN)
{
  pixout OUT = (pixout)0;
  fragPass pPass = (fragPass) 0;
  frag_unify(pPass, IN);
  half4 cFinal = frag_shared_output(pPass);
  HDROutput(OUT, cFinal, 1);
  pixout_cryrefl R;
  R.Color = OUT.Color;
  R.ReflK = pPass.crymtReflK;
  if (pPass.bVertexColors) // they multiply the whole pixel after the composition
    R.ReflK.rgb *= pPass.IN.Color.rgb;
  R.ReflDir = pPass.crymtReflDir;
#if %_RT_NEAREST
  R.ReflDir.w += 2; // the first-person weapon and hands (their own depth range): the pass looks the direction up
#endif
  return R;
}
#else
pixout CryMT_MetalPS(vert2FragGeneral IN)
{
  pixout OUT = (pixout)0;
  fragPass pPass = (fragPass) 0;
  frag_unify(pPass, IN);
  half4 cFinal = frag_shared_output(pPass);
  HDROutput(OUT, cFinal, 1);
  return OUT;
}
#endif

)";
const char* const kReflPS_Skin = R"(// CryMT SkinPBR SSSS: full fallback colour in COLOR0, linear specular in COLOR3, linear albedo + negative skin mark in COLOR4.
#if D3D10
struct pixout_cryrefl
{
  float4 Color   : COLOR0;
  float4 ReflK   : COLOR3;
  float4 ReflDir : COLOR4;
};

pixout_cryrefl CryMT_SkinPS(vert2FragGeneral IN)
{
  pixout OUT = (pixout)0;
  fragPass pPass = (fragPass)0;
  frag_unify(pPass, IN);
  half4 cFinal = frag_shared_output(pPass);
  HDROutput(OUT, cFinal, 1);
  pixout_cryrefl R;
  R.Color = OUT.Color;
  R.ReflK = pPass.crymtReflK;
  R.ReflDir = pPass.crymtReflDir;
  if (pPass.bVertexColors)
  {
    float3 vcLin = pow(max((float3)pPass.IN.Color.rgb, 0.0), 2.2);
    R.ReflK.rgb *= vcLin;
    R.ReflDir.rgb *= vcLin;
  }
#if %_RT_NEAREST
  if (R.ReflDir.w < -0.001)
    R.ReflDir.w -= 2.0; // [-3.0, -2.05] marks 1P skin (%_RT_NEAREST)
#endif
  return R;
}
#else
pixout CryMT_SkinPS(vert2FragGeneral IN)
{
  pixout OUT = (pixout)0;
  fragPass pPass = (fragPass)0;
  frag_unify(pPass, IN);
  half4 cFinal = frag_shared_output(pPass);
  HDROutput(OUT, cFinal, 1);
  return OUT;
}
#endif

)";
const char* const kReflPS_Cloth = R"(// CryMT materials SSR: the pixel shader with the reflection's data in two more targets (k and roughness, the
// direction), which the back end binds for opaque scene draws (RunMatSsr); elsewhere they go nowhere.
#if D3D10
struct pixout_cryrefl
{
  float4 Color   : COLOR0;
  float4 ReflK   : COLOR3;
  float4 ReflDir : COLOR4;
};

pixout_cryrefl CryMT_ClothPS(vert2FragGeneral IN)
{
  pixout OUT = (pixout)0;
  fragPass pPass = (fragPass) 0;
  frag_unify(pPass, IN);
  half4 cFinal = frag_shared_output(pPass);
  HDROutput(OUT, cFinal, 1);
  pixout_cryrefl R;
  R.Color = OUT.Color;
  R.ReflK = pPass.crymtReflK;
  if (pPass.bVertexColors) // they multiply the whole pixel after the composition
    R.ReflK.rgb *= pPass.IN.Color.rgb;
  R.ReflDir = pPass.crymtReflDir;
#if %_RT_NEAREST
  R.ReflDir.w += 2; // the first-person weapon and hands (their own depth range): the pass looks the direction up
#endif
  return R;
}
#else
pixout CryMT_ClothPS(vert2FragGeneral IN)
{
  pixout OUT = (pixout)0;
  fragPass pPass = (fragPass) 0;
  frag_unify(pPass, IN);
  half4 cFinal = frag_shared_output(pPass);
  HDROutput(OUT, cFinal, 1);
  return OUT;
}
#endif

)";

const wchar_t* kPostProcess = L"Shaders\\HWScripts\\CryFX\\PostProcess.cfx";
const wchar_t* kSkyHdr = L"Shaders\\HWScripts\\CryFX\\SkyHDR.cfx";
const wchar_t* kSkyHdrExt = L"Shaders\\SkyHDR.ext";
const wchar_t* kStars = L"Shaders\\HWScripts\\CryFX\\Stars.cfx";
const wchar_t* kVolumetricFog = L"Shaders\\HWScripts\\CryFX\\VolumetricFog.cfi";
const wchar_t* kPostEffects = L"Shaders\\HWScripts\\CryFX\\PostEffects.cfx";

// CryMT volumetric clouds (GPL-3.0, clean-room adaptation from CryMT-VolumetricClouds-v22.patch):
// Rendered directly inside SkyHDR with 16x1 RGBA32F parameter table so both modded materials
// (%CRYMT_VOLUMETRIC_CLOUDS, 11 Material Editor sliders) and vanilla levels (no sky.mtl edits) work.
const char* const kCloudTransmissionCfi = R"(// SPDX-License-Identifier: GPL-3.0-only
#ifndef CRYMT_CLOUD_TRANSMISSION_INCLUDED
#define CRYMT_CLOUD_TRANSMISSION_INCLUDED
#if D3D10

sampler2D CryMT_CloudSkyMaskSampler = sampler_state
{
  Texture = Textures/defaults/16_grey.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

sampler2D CryMT_CloudShaftMaskSampler = sampler_state
{
  Texture = Textures/defaults/16_grey.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

float CryMT_CloudTransmission(float encodedOpacity)
{
  // SkyHDR writes 1 + opacity. Geometry, null SRVs and placeholder
  // have alpha <= 1, so only pixels shaded by clouds attenuate light.
  return saturate(2.0 - encodedOpacity);
}
#endif
#endif
)";

const char* const kSkyHdrCloudControls = R"CRYMT(float CloudCoverage
<
  psregister = PS_REG_PM_3.x;
  string UIName = "Cloud Coverage";
  string UIWidget = "slider";
  string UIHelp = "Volumetric clouds: Coverage";
  float UIMin = 0.000;
  float UIMax = 1.000;
  float UIStep = 0.005;
> = 0.605;

float CloudBaseHeight
<
  psregister = PS_REG_PM_3.y;
  string UIName = "Cloud Base height (m)";
  string UIWidget = "slider";
  string UIHelp = "Volumetric clouds: Base height (m)";
  float UIMin = 200.000;
  float UIMax = 6000.000;
  float UIStep = 50.000;
> = 1400.000;

float CloudThickness
<
  psregister = PS_REG_PM_3.z;
  string UIName = "Cloud Thickness (m)";
  string UIWidget = "slider";
  string UIHelp = "Volumetric clouds: Thickness (m)";
  float UIMin = 200.000;
  float UIMax = 7000.000;
  float UIStep = 50.000;
> = 2800.000;

float CloudDensity
<
  psregister = PS_REG_PM_3.w;
  string UIName = "Cloud Density";
  string UIWidget = "slider";
  string UIHelp = "Volumetric clouds: Density";
  float UIMin = 0.000;
  float UIMax = 8.000;
  float UIStep = 0.050;
> = 2.850;

float CloudWindSpeed
<
  psregister = PS_REG_PM_4.x;
  string UIName = "Cloud Max wind speed (m/s)";
  string UIWidget = "slider";
  string UIHelp = "Cloud drift speed in full scene wind";
  float UIMin = 0.000;
  float UIMax = 80.000;
  float UIStep = 0.500;
> = 13.500;

float CloudScale
<
  psregister = PS_REG_PM_4.z;
  string UIName = "Cloud Shape scale";
  string UIWidget = "slider";
  string UIHelp = "Volumetric clouds: Shape scale";
  float UIMin = 0.200;
  float UIMax = 3.000;
  float UIStep = 0.010;
> = 0.830;

float CloudSteps
<
  psregister = PS_REG_PM_4.w;
  string UIName = "Cloud Ray steps";
  string UIWidget = "slider";
  string UIHelp = "Volumetric clouds: Ray steps";
  float UIMin = 24.000;
  float UIMax = 128.000;
  float UIStep = 1.000;
> = 48.000;

float CloudLight
<
  psregister = PS_REG_PM_5.x;
  string UIName = "Cloud Sunlight";
  string UIWidget = "slider";
  string UIHelp = "Volumetric clouds: Sunlight";
  float UIMin = 0.000;
  float UIMax = 3.000;
  float UIStep = 0.010;
> = 0.740;

float CloudAmbient
<
  psregister = PS_REG_PM_5.y;
  string UIName = "Cloud Ambient";
  string UIWidget = "slider";
  string UIHelp = "Volumetric clouds: Ambient";
  float UIMin = 0.000;
  float UIMax = 3.000;
  float UIStep = 0.010;
> = 0.800;

float CloudTemporal
<
  psregister = PS_REG_PM_5.z;
  string UIName = "Cloud Temporal reprojection";
  string UIWidget = "slider";
  string UIHelp = "Volumetric clouds: Temporal reprojection";
  float UIMin = 0.000;
  float UIMax = 1.000;
  float UIStep = 1.000;
> = 1.000;

float CloudRim
<
  psregister = PS_REG_PM_5.w;
  string UIName = "Cloud Silver lining";
  string UIWidget = "slider";
  string UIHelp = "Volumetric clouds: Silver lining";
  float UIMin = 0.000;
  float UIMax = 2.000;
  float UIStep = 0.010;
> = 1.000;
)CRYMT";

const char* const kVolumetricCloudsCfi = R"(// SPDX-License-Identifier: GPL-3.0-only
#ifndef CRYMT_VOLUMETRIC_CLOUDS_INCLUDED
#define CRYMT_VOLUMETRIC_CLOUDS_INCLUDED

// Original CryMT volumetric atmosphere. Z up, metres, linear HDR.
// SkyHDR binds the two scattering tables and moon internally. Generate
// three-dimensional value noise without relying on an extra texture slot.
static const float CryMT_CloudPlanetRadius = 6371000.0;
static const float CryMT_CloudMaxDistance = 65000.0;

float CryMT_CloudNoise(float3 position)
{
  float3 cell = floor(position);
  float3 f = frac(position);
  f = f * f * (3.0 - 2.0 * f);
  float4 corners = dot(cell, float3(1.0, 157.0, 113.0)) + float4(0, 1, 157, 158);
  float4 a = frac(corners * 0.1031);
  float4 b = frac((corners + 113.0) * 0.1031);
  a *= a + 33.33;
  b *= b + 33.33;
  float4 n = lerp(frac(a * (a + a)), frac(b * (b + b)), f.z);
  float2 row = lerp(n.xz, n.yw, f.x);
  return lerp(row.x, row.y, f.y);
}

float CryMT_CloudShape(float3 position)
{
  float coarse = CryMT_CloudNoise(position);
  float3 octave = float3(position.y, -position.x, position.z) * 2.13 + 19.37;
  return coarse * 0.71 + CryMT_CloudNoise(octave) * 0.29;
}

// CryMT injects these two SRVs only on the SkyHDR draw. At other times
// the marker is absent and the shader returns the stock sky.
sampler2D CryMT_CloudFrameSampler = sampler_state
{
  Texture = Textures/defaults/16_grey.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};
sampler2D CryMT_CloudHistorySampler = sampler_state
{
  Texture = Textures/defaults/16_grey.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};
sampler3D CryMT_CloudNoiseSampler = sampler_state
{
  Texture = Textures/CryMT/vfog.dds;
  MinFilter = LINEAR;
  MagFilter = LINEAR;
  MipFilter = POINT;
  AddressU = Wrap;
  AddressV = Wrap;
  AddressW = Wrap;
};

float CryMT_CloudNoiseLut(float3 position)
{
  float3 cell = floor(position);
  float3 f = position - cell;
  f = f * f * (3.0 - 2.0 * f);
  return tex3Dlod(CryMT_CloudNoiseSampler, float4((cell + f) * (1.0 / 128.0) + (0.5 / 128.0), 0.0)).r;
}

float4 CryMT_CloudFrame(float i)
{
  return tex2Dlod(CryMT_CloudFrameSampler, float4((i + 0.5) / 16.0, 0.5, 0, 0));
}

float3 CryMT_CloudProject(float3 v, float first)
{
  return float3(dot(v, CryMT_CloudFrame(first).xyz),
                dot(v, CryMT_CloudFrame(first + 1.0).xyz),
                dot(v, CryMT_CloudFrame(first + 2.0).xyz));
}

// Reproject a point in the lower half of the layer, relative to the old
// camera. Return zero for uncovered history, a cut, full-frame mode or cube pass.
float4 CryMT_ReadCloudHistory(float3 ray, float2 interval, float2 windTravel, float4 frame,
  float2 screenPos, float temporalEnabled, bool forceFullFrame, out float refresh)
{
  refresh = 1.0;
  if (forceFullFrame || temporalEnabled < 0.5) return 0.0;
  float4 change = CryMT_CloudFrame(1.0);
  if (change.w < 0.0) return 0.0;

  float3 oldRay = ray * lerp(interval.x, interval.y, 0.36) + change.xyz;
  oldRay.xy -= windTravel;
  float3 old = CryMT_CloudProject(oldRay, 5.0);
  if (old.z <= 0.0001) return 0.0;
  float2 prevUV = old.xy / old.z;
  float2 border = 1.5 / max(frame.xy, 1.0);
  if (any(prevUV < border) || any(prevUV > 1.0 - border)) return 0.0;

  float2 texPos = prevUV * frame.xy - 0.5;
  float2 baseTex = floor(texPos);
  float2 f = texPos - baseTex;
  float2 invSize = 1.0 / max(frame.xy, 1.0);
  float2 uv00 = (baseTex + 0.5) * invSize;
  float4 h00 = tex2Dlod(CryMT_CloudHistorySampler, float4(uv00, 0, 0));
  float4 h10 = tex2Dlod(CryMT_CloudHistorySampler, float4(uv00 + float2(invSize.x, 0.0), 0, 0));
  float4 h01 = tex2Dlod(CryMT_CloudHistorySampler, float4(uv00 + float2(0.0, invSize.y), 0, 0));
  float4 h11 = tex2Dlod(CryMT_CloudHistorySampler, float4(uv00 + invSize, 0, 0));
  bool ok00 = h00.a >= 0.999 && h00.a <= 2.001 && all(h00.rgb >= 0.0);
  bool ok10 = h10.a >= 0.999 && h10.a <= 2.001 && all(h10.rgb >= 0.0);
  bool ok01 = h01.a >= 0.999 && h01.a <= 2.001 && all(h01.rgb >= 0.0);
  bool ok11 = h11.a >= 0.999 && h11.a <= 2.001 && all(h11.rgb >= 0.0);
  if (!(ok00 && ok10 && ok01 && ok11)) return 0.0;

  float4 history = lerp(lerp(h00, h10, f.x), lerp(h01, h11, f.x), f.y);
  float2 tile = fmod(floor(screenPos * float2(0.125, 0.25)), 2.0);
  history.a -= 1.0;
  refresh = (tile.x + 2.0 * tile.y == frame.z) ? 1.0 : 0.0;
  return history;
}

bool CryMT_CloudSphere(float3 origin, float3 direction, float altitude, out float2 roots)
{
  float b = dot(origin, direction) + CryMT_CloudPlanetRadius * direction.z;
  float c = dot(origin.xy, origin.xy) +
    (origin.z - altitude) * (2.0 * CryMT_CloudPlanetRadius + origin.z + altitude);
  float disc = b * b - c;
  roots = float2(0, 0);
  if (disc < 0.0) return false;
  float d = sqrt(disc);
  float q = -b - (b >= 0.0 ? d : -d);
  if (abs(q) < 0.001)
  {
    roots = float2(-b - d, -b + d);
    return true;
  }
  float r = c / q;
  roots = float2(min(q, r), max(q, r));
  return true;
}

bool CryMT_CloudInterval(float3 origin, float3 direction, float baseHeight,
  float thickness, out float2 interval)
{
  float2 outerRoots;
  interval = float2(0, 0);
  if (!CryMT_CloudSphere(origin, direction, baseHeight + thickness, outerRoots))
    return false;
  interval = float2(max(outerRoots.x, 0.0), min(outerRoots.y, CryMT_CloudMaxDistance));
  float2 innerRoots;
  if (CryMT_CloudSphere(origin, direction, baseHeight, innerRoots))
  {
    if (innerRoots.x > interval.x)
      interval.y = min(interval.y, innerRoots.x);
    else if (innerRoots.y > interval.x)
      interval.x = innerRoots.y;
  }
  return interval.y > interval.x;
}

float CryMT_CloudAltitude(float3 p)
{
  return p.z + dot(p.xy, p.xy) * (0.5 / CryMT_CloudPlanetRadius);
}

float CryMT_CloudDensityAtLut(float3 p, float2 windOffset, float baseHeight, float thickness,
  float coverage, float scale, float detail)
{
  float h = (CryMT_CloudAltitude(p) - baseHeight) / thickness;
  if (h <= 0.0 || h >= 1.0) return 0.0;

  float2 xy = (p.xy - windOffset * (1.0 + 0.08 * h)) / scale;
  float weather = CryMT_CloudShape(float3(xy * (1.0 / 5300.0) + float2(0.33, -0.07), 2.08));
  float cover = smoothstep(0.0, 0.32, weather + coverage - 0.97);
  if (cover < 0.01) return 0.0;

  float3 q = float3(xy * (1.0 / 1350.0), h * 1.70 + 0.19);
  q.xy += h * float2(0.24, -0.10);
  float3 oct = float3(q.y, -q.x, q.z) * 2.13 + 19.37;
  float mass = CryMT_CloudNoiseLut(q) * 0.71 + CryMT_CloudNoiseLut(oct) * 0.29;
  float billow = CryMT_CloudNoiseLut(q.zxy * 4.12 + float3(7.5, 0.6, 9.4));
  mass = lerp(mass, billow, 0.23);
  float top = lerp(0.30, 0.99, cover) * lerp(0.56, 1.0, smoothstep(0.23, 0.73, mass));
  float baseFloor = clamp(0.012 + (0.55 - weather) * 0.055 + (1.0 - cover) * 0.025, 0.004, 0.085);
  float profile = smoothstep(baseFloor, baseFloor + 0.082, h) * (1.0 - smoothstep(top * 0.56, top, h));
  if (profile < 0.002) return 0.0;

  float body = mass - lerp(0.59, 0.32, cover) - (1.0 - profile) * 0.22;
  if (body <= 0.0) return 0.0;
  if (detail > 0.0 && body < 0.6061)
  {
    float3 edge = q.yzx * 7.83 + float3(7.14, 3.5, 11.9);
    edge.z += windOffset.x * 0.00023;
    float ripples = CryMT_CloudNoiseLut(edge);
    float wisps = CryMT_CloudNoiseLut(edge.zxy * 2.73 + 3.6);
    float erosion = lerp(ripples, wisps, 0.36);
    body -= (0.4 - 0.55 * erosion) * detail * saturate(1.0 - body * 1.65);
  }
  return smoothstep(0.0, 0.24, body) * profile * cover;
}

float CryMT_CloudSunVisibilityLut(float3 p, float3 sunDir, float2 windOffset, float baseHeight,
  float thickness, float coverage, float scale, float extinction)
{
  float opticalDepth = 0.0;
  float offset = 0.0;
  [loop]
  for (int i = 0; i < 3; ++i)
  {
    float stepLength = 165.0 * (1.0 + i * 2.25);
    float3 samplePos = p + sunDir * (offset + stepLength * 0.5);
    opticalDepth += CryMT_CloudDensityAtLut(samplePos, windOffset, baseHeight, thickness,
      coverage, scale, 0.0) * stepLength * extinction;
    offset += stepLength;
  }
  return exp(-opticalDepth) * 0.78 + exp(-opticalDepth * 0.30) * 0.22;
}

float CryMT_CloudDensityAtAlu(float3 p, float2 windOffset, float baseHeight, float thickness,
  float coverage, float scale, float detail)
{
  float h = (CryMT_CloudAltitude(p) - baseHeight) / thickness;
  if (h <= 0.0 || h >= 1.0) return 0.0;

  float2 xy = (p.xy - windOffset * (1.0 + 0.08 * h)) / scale;
  float weather = CryMT_CloudShape(float3(xy * (1.0 / 5300.0) + float2(0.33, -0.07), 2.08));
  float cover = smoothstep(0.0, 0.32, weather + coverage - 0.97);
  if (cover < 0.01) return 0.0;

  float3 q = float3(xy * (1.0 / 1350.0), h * 1.70 + 0.19);
  q.xy += h * float2(0.24, -0.10);
  float mass = CryMT_CloudShape(q);
  float billow = CryMT_CloudNoise(q.zxy * 4.12 + float3(7.5, 0.6, 9.4));
  mass = lerp(mass, billow, 0.23);
  float top = lerp(0.30, 0.99, cover) * lerp(0.56, 1.0, smoothstep(0.23, 0.73, mass));
  float baseFloor = clamp(0.012 + (0.55 - weather) * 0.055 + (1.0 - cover) * 0.025, 0.004, 0.085);
  float profile = smoothstep(baseFloor, baseFloor + 0.082, h) * (1.0 - smoothstep(top * 0.56, top, h));
  if (profile < 0.002) return 0.0;

  float body = mass - lerp(0.59, 0.32, cover) - (1.0 - profile) * 0.22;
  if (body <= 0.0) return 0.0;
  if (detail > 0.0 && body < 0.6061)
  {
    float3 edge = q.yzx * 7.83 + float3(7.14, 3.5, 11.9);
    edge.z += windOffset.x * 0.00023;
    float ripples = CryMT_CloudNoise(edge);
    float wisps = CryMT_CloudNoise(edge.zxy * 2.73 + 3.6);
    float erosion = lerp(ripples, wisps, 0.36);
    body -= (0.4 - 0.55 * erosion) * detail * saturate(1.0 - body * 1.65);
  }
  return smoothstep(0.0, 0.24, body) * profile * cover;
}

float CryMT_CloudSunVisibilityAlu(float3 p, float3 sunDir, float2 windOffset, float baseHeight,
  float thickness, float coverage, float scale, float extinction)
{
  float opticalDepth = 0.0;
  float offset = 0.0;
  [loop]
  for (int i = 0; i < 3; ++i)
  {
    float stepLength = 165.0 * (1.0 + i * 2.25);
    float3 samplePos = p + sunDir * (offset + stepLength * 0.5);
    opticalDepth += CryMT_CloudDensityAtAlu(samplePos, windOffset, baseHeight, thickness,
      coverage, scale, 0.0) * stepLength * extinction;
    offset += stepLength;
  }
  return exp(-opticalDepth) * 0.78 + exp(-opticalDepth * 0.30) * 0.22;
}

void CryMT_AccumCloudStep(float3 p, float density, float sunVis, float baseHeight, float thickness,
  float extinction, float stepLen, float distance, float phase, float rim, float rimScale,
  float3 skyFill, float3 direct, float3 aerialSky, inout float3 scattered, inout float transmittance)
{
  float h = saturate((CryMT_CloudAltitude(p) - baseHeight) / thickness);
  float3 indirect = skyFill * lerp(float3(0.19, 0.245, 0.36), float3(0.93, 0.98, 1.04), sqrt(h));
  float powder = 1.0 - exp(-density * 3.2);
  float sunScatter = sunVis * (0.29 + 0.25 * phase + 0.38 * rim);
  sunScatter += (1.0 - sunVis) * (0.052 + 0.19 * h) * powder;
  float3 lighting = indirect * (1.0 - density * 0.22) + direct * sunScatter;
  float lining = (1.0 - powder) * sunVis * (0.14 + 0.75 * rim) * rimScale;
  lighting += direct * lining;

  float segmentT = exp(-density * extinction * stepLen);
  float weight = transmittance * (1.0 - segmentT);
  float aerial = 1.0 - exp(-distance * 0.000023);
  scattered += weight * lerp(lighting, aerialSky, aerial);
  transmittance *= segmentT;
}

float CryMT_CloudPhase(float cosTheta, float g)
{
  float gg = g * g;
  return (1.0 - gg) / pow(max(1.0 + gg - 2.0 * g * cosTheta, 0.025), 1.5);
}

float3 CryMT_RenderVolumetricClouds(float3 background, float3 origin, float3 rayDir,
  float3 sunDir, float3 sunColor, float3 skyColor, float3 aerialSky, float4 frame, float2 screenPos,
  float4 matP0, float4 matP1, float4 matP2, bool hasMatParams, out float4 historyOut)
{
  historyOut = float4(0, 0, 0, 1);
  // Extended parameter slots 9..13 packed by d3d12/clouds.inc:
  // 9:  coverage, baseHeight, thickness, density
  // 10: windSpeed, scale, steps, detailScale
  // 11: light, ambient, temporal, rim
  // 12: overrideMaterial, forceFullFrame, isCubePass, veilScale
  // 13: ignCycle (0..3), debugStepsOverride (0 or 16..128), qualityScale, useNoiseLut (0 or 1)
  float4 p0 = CryMT_CloudFrame(9.0);
  float4 p1 = CryMT_CloudFrame(10.0);
  float4 p2 = CryMT_CloudFrame(11.0);
  float4 p3 = CryMT_CloudFrame(12.0);
  float4 p4 = CryMT_CloudFrame(13.0);
  bool matValid = hasMatParams && (matP0.y > 0.0 || matP0.z > 0.0 || matP1.z > 0.0);
  bool useMat = matValid && (p3.x < 0.5);
  bool isCubePass = (p3.z > 0.5);
  bool useLut = (p4.w > 0.5);
  bool forceFull = (p3.y > 0.5) || isCubePass;

  float4 c0 = useMat ? matP0 : p0;
  float4 c1 = useMat ? float4(matP1.xyz, p1.w) : p1;
  float4 c2 = useMat ? matP2 : p2;

  bool defaults = (c0.y <= 0.0 && c0.z <= 0.0 && c1.z <= 0.0);
  float coverage = defaults ? 0.605 : saturate(c0.x);
  float extinction = (defaults ? 2.85 : max(c0.w, 0.0)) * 0.001;
  if (coverage <= 0.001 || extinction <= 0.000001) return background;

  float baseHeight = max((defaults ? 1400.0 : c0.y), 100.0);
  float thickness = max((defaults ? 2800.0 : c0.z), 100.0);
  float scale = max((defaults ? 0.83 : c1.y), 0.2);
  float2 interval;
  if (!CryMT_CloudInterval(origin, rayDir, baseHeight, thickness, interval))
    return background;

  float2 ground;
  if (CryMT_CloudSphere(origin, rayDir, 0.0, ground) && ground.x > 0.0)
    interval.y = min(interval.y, ground.x);
  if (interval.y <= interval.x) return background;

  float windSpeed = defaults ? 13.5 : max(c1.x, 0.0);
  float4 wind = CryMT_CloudFrame(8.0) * windSpeed;
  float2 windOffset = wind.xy;
  float temporalOn = defaults ? 1.0 : c2.z;
  float refresh;
  float4 previous = CryMT_ReadCloudHistory(rayDir, interval, wind.zw * 1.04, frame,
    screenPos, temporalOn, forceFull, refresh);

  [branch]
  if (refresh < 0.5)
  {
    historyOut = float4(previous.rgb, 1.0 + previous.a);
    return max(background * (1.0 - previous.a) + previous.rgb, 0.0);
  }

  float rawSteps = defaults ? 48.0 : (useMat ? c1.z * max(p4.z, 0.5) : c1.z);
  if (p4.y >= 16.0) rawSteps = p4.y;
  float baseSteps = clamp(rawSteps, 16.0, 128.0);
  float horizonSteps = min(baseSteps * 2.0, 128.0);
  float horizonFactor = pow(1.0 - saturate(rayDir.z), 2.0);
  int sampleCount = isCubePass ? 16 : (int)clamp(lerp(baseSteps, horizonSteps, horizonFactor) + 0.5, 16.0, 128.0);
  float invSamples = 1.0 / (float)sampleCount;
  float span = interval.y - interval.x;
  float stepCurve = isCubePass ? 0.0 : (0.62 * smoothstep(6000.0, 38000.0, span));
  float stepLinear = 1.0 - stepCurve;
  float detailScale = saturate(p1.w);
  float invDetailRef = 1.0 / (115.0 * scale);
  float sunAltitude = smoothstep(-0.12, 0.12, sunDir.z);
  float cosTheta = dot(rayDir, sunDir);
  float phase = min(3.0, 0.77 * CryMT_CloudPhase(cosTheta, 0.53) +
                         0.23 * CryMT_CloudPhase(cosTheta, -0.22));
  float3 sunlight = max(sunColor, 0.0);
  float brightness = max(sunlight.x, max(sunlight.y, sunlight.z));
  float dusk = 1.0 - smoothstep(0.015, 0.40, sunDir.z);
  float3 warm = lerp(float3(1.0, 0.985, 0.96), float3(1.0, 0.55, 0.34), dusk);
  float3 direct = sunlight * warm * (sunAltitude * (defaults ? 0.74 : c2.x) / (1.0 + 0.32 * brightness));
  float3 ambient = max(skyColor, 0.0) * (defaults ? 0.8 : c2.y);
  float rim = pow(saturate(cosTheta), 14.0);
  float3 skyFill = lerp(ambient, sunlight * 0.17, 0.32) + max(aerialSky, 0.0) * 0.055;

  float4 veilLayer = 0.0;
  float veilScale = saturate(p3.w);
  float2 highRoots;
  if (veilScale > 0.001 && rayDir.z > 0.045 &&
      CryMT_CloudSphere(origin, rayDir, baseHeight + thickness + 3100.0, highRoots))
  {
    float highDistance = highRoots.x > 0.0 ? highRoots.x : highRoots.y;
    if (highDistance > interval.y && highDistance < CryMT_CloudMaxDistance)
    {
      float2 highXY = origin.xy + rayDir.xy * highDistance - windOffset * 1.65;
      float2 band = float2(dot(highXY, float2(0.8, 0.6)), dot(highXY, float2(-0.6, 0.8)));
      band /= float2(11000.0, 1850.0) * scale;
      float veil = CryMT_CloudNoise(float3(band * 0.41, 5.41));
      band.y += veil * 1.8;
      float fibre = CryMT_CloudShape(float3(band, 8.53));
      float opacity = smoothstep(0.53, 0.79, fibre * 0.64 + veil * 0.36);
      opacity *= 0.24 * coverage * veilScale * smoothstep(0.045, 0.26, rayDir.z);
      veilLayer = float4((skyFill + direct * 0.62) * opacity, opacity);
    }
  }

  float3 scattered = float3(0, 0, 0);
  float transmittance = 1.0;
  float ignBase = frac(52.9829189 * frac(dot(screenPos, float2(0.06711056, 0.00583715))));
  float ignPhase = (!forceFull && previous.a > 0.001) ? (p4.x * 0.25) : 0.0;
  float jitter = frac(ignBase + ignPhase);
  float u0 = min(jitter * invSamples, 1.0);
  float dist0 = interval.x + span * (u0 * (stepLinear + stepCurve * u0));
  bool sunVisValid = false;
  float cachedSunVis = 0.0;
  float rimScale = defaults ? 1.0 : max(c2.w, 0.0);
  [branch]
  if (useLut)
  {
    [loop]
    for (int stepIndex = 0; stepIndex < 128; ++stepIndex)
    {
      if (stepIndex >= sampleCount || transmittance < 0.009) break;
      float u1 = min(((float)stepIndex + 1.0 + jitter) * invSamples, 1.0);
      float dist1 = interval.x + span * (u1 * (stepLinear + stepCurve * u1));
      float stepLen = dist1 - dist0;
      if (stepLen <= 0.001) break;
      float distance = 0.5 * (dist0 + dist1);
      dist0 = dist1;
      float detail = 0.0;
      if (detailScale > 0.001 && distance < 16500.0 && transmittance > 0.25)
      {
        float effStep = max(stepLen, distance * 0.055) * invDetailRef;
        float lodT = saturate(((effStep - 1.741) / (effStep + 2.65)) * 1.4588);
        float lodFade = 1.0 - lodT * lodT * (3.0 - 2.0 * lodT);
        detail = lodFade * (1.0 - smoothstep(10500.0, 16500.0, distance)) *
                 smoothstep(0.25, 0.55, transmittance) * detailScale;
        if (detail < 0.02) detail = 0.0;
      }
      float3 p = origin + rayDir * distance;
      float density = CryMT_CloudDensityAtLut(p, windOffset, baseHeight, thickness,
        coverage, scale, detail);
      density *= 1.0 - smoothstep(47000.0, CryMT_CloudMaxDistance, distance);
      if (density > 0.002)
      {
        float sunVis = 0.0;
        if (sunAltitude > 0.001)
        {
          if (!sunVisValid || stepLen > 300.0 || isCubePass)
          {
            cachedSunVis = CryMT_CloudSunVisibilityLut(p, sunDir, windOffset, baseHeight,
              thickness, coverage, scale, extinction);
            sunVisValid = true;
          }
          else
          {
            sunVisValid = false;
          }
          sunVis = cachedSunVis;
        }
        CryMT_AccumCloudStep(p, density, sunVis, baseHeight, thickness, extinction, stepLen, distance,
          phase, rim, rimScale, skyFill, direct, aerialSky, scattered, transmittance);
      }
      else
      {
        sunVisValid = false;
      }
    }
  }
  else
  {
    [loop]
    for (int stepIndex = 0; stepIndex < 128; ++stepIndex)
    {
      if (stepIndex >= sampleCount || transmittance < 0.009) break;
      float u1 = min(((float)stepIndex + 1.0 + jitter) * invSamples, 1.0);
      float dist1 = interval.x + span * (u1 * (stepLinear + stepCurve * u1));
      float stepLen = dist1 - dist0;
      if (stepLen <= 0.001) break;
      float distance = 0.5 * (dist0 + dist1);
      dist0 = dist1;
      float detail = 0.0;
      if (detailScale > 0.001 && distance < 16500.0 && transmittance > 0.25)
      {
        float effStep = max(stepLen, distance * 0.055) * invDetailRef;
        float lodT = saturate(((effStep - 1.741) / (effStep + 2.65)) * 1.4588);
        float lodFade = 1.0 - lodT * lodT * (3.0 - 2.0 * lodT);
        detail = lodFade * (1.0 - smoothstep(10500.0, 16500.0, distance)) *
                 smoothstep(0.25, 0.55, transmittance) * detailScale;
        if (detail < 0.02) detail = 0.0;
      }
      float3 p = origin + rayDir * distance;
      float density = CryMT_CloudDensityAtAlu(p, windOffset, baseHeight, thickness,
        coverage, scale, detail);
      density *= 1.0 - smoothstep(47000.0, CryMT_CloudMaxDistance, distance);
      if (density > 0.002)
      {
        float sunVis = 0.0;
        if (sunAltitude > 0.001)
        {
          if (!sunVisValid || stepLen > 300.0 || isCubePass)
          {
            cachedSunVis = CryMT_CloudSunVisibilityAlu(p, sunDir, windOffset, baseHeight,
              thickness, coverage, scale, extinction);
            sunVisValid = true;
          }
          else
          {
            sunVisValid = false;
          }
          sunVis = cachedSunVis;
        }
        CryMT_AccumCloudStep(p, density, sunVis, baseHeight, thickness, extinction, stepLen, distance,
          phase, rim, rimScale, skyFill, direct, aerialSky, scattered, transmittance);
      }
      else
      {
        sunVisValid = false;
      }
    }
  }
  scattered += transmittance * veilLayer.rgb;
  transmittance *= 1.0 - veilLayer.a;
  float4 layer = float4(max(scattered, 0.0), 1.0 - transmittance);
  if (!forceFull && previous.a >= 0.0 && previous.a <= 1.0 && previous.a > 0.001)
  {
    float change = abs(previous.a - layer.a);
    float3 bound = max(layer.rgb * 0.25, 0.001);
    float3 clipped = clamp(previous.rgb, layer.rgb - bound, layer.rgb + bound);
    layer.rgb = lerp(layer.rgb, clipped, 0.25 * (1.0 - smoothstep(0.03, 0.2, change)));
  }
  historyOut = float4(layer.rgb, 1.0 + layer.a);
  return max(background * (1.0 - layer.a) + layer.rgb, 0.0);
}
#endif
)";
const wchar_t* kHumanSkin = L"Shaders\\HWScripts\\CryFX\\HumanSkin.cfx";
const wchar_t* kEye = L"Shaders\\HWScripts\\CryFX\\Eye.cfx";
const wchar_t* kWaterSurface = L"Shaders\\HWScripts\\CryFX\\WaterSurface.cfx";
// (GT7 tone mapping, Polyphony Digital's operator in HDRFinalScenePS, was tried 2026-11-15 and removed the same day:
// too much contrast, a white sky; tag experiments-2026-11-15.)
// CryMT tone mapping to compare with the engine's (the user, 2026-11-15; the panel's engine page "Тонмаппинг"):
// Khronos PBR Neutral, AgX, AgX with the punchy look in place of the engine's last curve (1 - exp(-k x)) in
// HDRFinalScenePS, only when CryMT's back end fills CryMT_PostParamSampler's slot with its mark (x the mode 1..3, y the
// exposure scale, w 4242; the placeholder is zero: the engine's curve). The engine's eye adaptation, blue shift, bloom
// and colour matrix stay. CE2 works in gamma space: the exposed value k x goes to linear by 2.2, times y, through the
// operator and back by 1 / 2.2. PBR Neutral from its specification (KhronosGroup/ToneMapping, Apache-2.0); AgX (Troy
// Sobotka's display transform) as three.js's minimal version (MIT, Copyright (c) 2010-2026 three.js authors; its
// polynomial Benjamin Wrensch's, the look an ASC CDL): ToneMapping.LICENSE.txt.
const char* const kTonemapDecl = R"(// CryMT tone mapping: Khronos PBR Neutral (from its specification), AgX (as three.js's
// minimal version, MIT, Copyright (c) 2010-2026 three.js authors)
#if D3D10
sampler2D CryMT_PostParamSampler = sampler_state
{
  Texture = Textures/CryMT/vfogp.dds;
  MinFilter = POINT;
  MagFilter = POINT;
  MipFilter = POINT;
  AddressU = Clamp;
  AddressV = Clamp;
};

// Linear in, linear out (0..1).
float3 CryMT_PbrNeutral(float3 c)
{
  float x = min(c.r, min(c.g, c.b));
  c -= x < 0.08 ? x - 6.25 * x * x : 0.04;
  float p = max(c.r, max(c.g, c.b));
  if (p < 0.76)
    return c;
  float pn = 1 - 0.0576 / (p - 0.52);
  float g = 1 - 1 / (0.15 * (p - pn) + 1);
  return lerp(c * (pn / p), pn.xxx, g);
}

float3 CryMT_AgX(float3 c, bool punchy)
{
  const float3x3 toRec2020 = {0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0113, 0.0164, 0.0880, 0.8956};
  const float3x3 fromRec2020 = {1.6605, -0.5876, -0.0728, -0.1246, 1.1329, -0.0083, -0.0182, -0.1006, 1.1187};
  const float3x3 inset = {0.856627153315983, 0.0951212405381588, 0.0482516061458583,
                          0.137318972929847, 0.761241990602591, 0.101439036467562,
                          0.11189821299995, 0.0767994186031903, 0.811302368396859};
  const float3x3 outset = {1.1271005818144368, -0.11060664309660323, -0.016493938717834573,
                           -0.1413297634984383, 1.157823702216272, -0.016493938717834257,
                           -0.14132976349843826, -0.11060664309660294, 1.2519364065950405};
  c = mul(inset, mul(toRec2020, c));
  c = saturate((log2(max(c, 1e-10)) + 12.47393) / 16.5);
  float3 c2 = c * c, c4 = c2 * c2;
  c = 15.5 * c4 * c2 - 40.14 * c4 * c + 31.96 * c4 - 6.868 * c2 * c + 0.4298 * c2 + 0.1191 * c - 0.00232;
  if (punchy)
  {
    c = pow(max(c, 0), 1.35);
    float l = dot(c, float3(0.2627, 0.6780, 0.0593));
    c = l + 1.4 * (c - l);
  }
  c = pow(max(mul(outset, c), 0), 2.2);
  return saturate(mul(fromRec2020, c));
}

// The operators' colour over the game's own curve: greys come out as 1 - exp(-x), so shadows and middle tones stay as the
// level's colour grading expects them (it cuts the blacks after this pass; an operator's own toe under that cut crushed
// them). Neutral: the colour's ratios kept, towards white as the peak goes past the curve; AgX / ACES Filmic: the curve
// per channel in each operator's primaries.
// Stephen Hill ACES Filmic fit (MJP BakingLab, MIT): linear sRGB in, linear sRGB out (0..1).
float3 CryMT_AcesFilmic(float3 c)
{
  const float3x3 acesIn = {0.59719, 0.35458, 0.04823,
                           0.07600, 0.90834, 0.01566,
                           0.02840, 0.13383, 0.83777};
  const float3x3 acesOut = { 1.60475, -0.53108, -0.07367,
                            -0.10208,  1.10813, -0.00605,
                            -0.00327, -0.07276,  1.07602};
  float3 v = mul(acesIn, c);
  float3 a = v * (v + 0.0245786) - 0.000090537;
  float3 b = v * (0.983729 * v + 0.4329510) + 0.238081;
  return saturate(mul(acesOut, a / b));
}

float3 CryMT_FullTonemap(float3 lin, float mode)
{
  return mode < 1.5 ? CryMT_PbrNeutral(lin) : (mode < 3.5 ? CryMT_AgX(lin, mode > 2.5) : CryMT_AcesFilmic(lin));
}

float3 CryMT_OverGameCurve(float3 x, float mode)
{
  if (mode < 1.5)
  {
    float m = max(x.r, max(x.g, x.b));
    float v = 1 - exp(-m);
    float g = 1 - 1 / (0.15 * (m - v) + 1); // the scene's values are gamma ones: squared the sky went white
    return lerp(x * (v / max(m, 1e-4)), v.xxx, g);
  }
  if (mode >= 3.5)
  {
    const float3x3 acesIn = {0.59719, 0.35458, 0.04823,
                             0.07600, 0.90834, 0.01566,
                             0.02840, 0.13383, 0.83777};
    const float3x3 acesOut = { 1.60475, -0.53108, -0.07367,
                              -0.10208,  1.10813, -0.00605,
                              -0.00327, -0.07276,  1.07602};
    float3 c = mul(acesIn, pow(x, 2.2));
    c = pow(1 - exp(-pow(max(c, 0), 1.0 / 2.2)), 2.2);
    c = mul(acesOut, c);
    return pow(saturate(c), 1.0 / 2.2);
  }
  bool punchy = mode > 2.5;
  const float3x3 toRec2020 = {0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0113, 0.0164, 0.0880, 0.8956};
  const float3x3 fromRec2020 = {1.6605, -0.5876, -0.0728, -0.1246, 1.1329, -0.0083, -0.0182, -0.1006, 1.1187};
  const float3x3 inset = {0.856627153315983, 0.0951212405381588, 0.0482516061458583,
                          0.137318972929847, 0.761241990602591, 0.101439036467562,
                          0.11189821299995, 0.0767994186031903, 0.811302368396859};
  const float3x3 outset = {1.1271005818144368, -0.11060664309660323, -0.016493938717834573,
                           -0.1413297634984383, 1.157823702216272, -0.016493938717834257,
                           -0.14132976349843826, -0.11060664309660294, 1.2519364065950405};
  float3 c = mul(inset, mul(toRec2020, pow(x, 2.2)));
  c = pow(1 - exp(-pow(max(c, 0), 1 / 2.2)), 2.2);
  if (punchy)
  {
    float l = dot(c, float3(0.2627, 0.6780, 0.0593));
    c = l + 1.3 * (c - l);
  }
  c = mul(fromRec2020, mul(outset, c));
  return pow(saturate(c), 1 / 2.2);
}

// Stock blue shift + noiseMap lifts dark fabrics/rubber even in daylight when a CryMT tonemapper is active.
// Bypass it in bright scenes and apply only a soft, noiseless scotopic shift in real darkness.
half3 CryMT_BlueShift(half3 rgb, half fLum, half3 crymtNoise, half fAdaptedLum)
{
  half3 stockShift = lerp((fLum * float3(0.8f, 0.8f, 1.4f)) + crymtNoise * fLum * float3(0.8f, 0.8f, 1.4f), rgb, saturate(5.0f * fLum));
  float4 p = tex2Dlod(CryMT_PostParamSampler, float4(0.125, 0.5, 0, 0));
  if (abs(p.w - 4242) > 0.5 || p.x < 0.5)
    return stockShift;
  float nightW = (1.0 - smoothstep(0.04, 0.14, (float)fAdaptedLum)) * 0.35;
  if (nightW <= 0.001)
    return rgb;
  return lerp(rgb, (half3)lerp(fLum * float3(0.85, 0.90, 1.25), (float3)rgb, saturate(5.0 * (float)fLum)), (half)nightW);
}

// p0: (tonemapMode 0..4, userExposure, toe 0..1, 4242); p1: (deband, visorWet, rainTime, 1);
// p2: (visorSpawn, frameSeed, invW, invH); p3: (anchorScale, 0, 0, 0).
half3 CryMT_Tonemap(half3 engine, half3 cryPre, half fAdaptedLumDest)
{
  float4 p = tex2Dlod(CryMT_PostParamSampler, float4(0.125, 0.5, 0, 0));
  if (abs(p.w - 4242) > 0.5 || p.x < 0.5)
    return engine;
  float3 pre = max((float3)cryPre, 0);
  float adaptExp = max((float)fAdaptedLumDest, 0) * p.y;
  float3 exposed = pre * adaptExp;
  float toe = saturate(p.z);
  float3 overGame = 0;
  if (toe < 0.999)
    overGame = CryMT_OverGameCurve(exposed, p.x);
  if (toe <= 0.001)
    return (half3)overGame;
  float4 p3 = tex2Dlod(CryMT_PostParamSampler, float4(0.875, 0.5, 0, 0));
  float anchor = p3.x > 0.0 ? p3.x : (p.x < 1.5 ? 0.7741 : (p.x < 2.5 ? 0.4606 : (p.x < 3.5 ? 0.8474 : 0.9465)));
  float3 lin = pow(pre, 2.2) * (pow(adaptExp, 2.2) * anchor);
  float3 own = pow(saturate(CryMT_FullTonemap(lin, p.x)), 1.0 / 2.2);
  if (toe >= 0.999)
    return (half3)own;
  return (half3)lerp(overGame, own, toe);
}

float CryMT_PostIgn(float2 px, float seed)
{
  float2 p = px + 5.588238 * seed;
  return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float2 CryMT_VisorHash2(float2 p)
{
  float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
  p3 += dot(p3, p3.yzx + 33.33);
  return frac((p3.xx + p3.yz) * p3.zy);
}

float2 CryMT_VisorDropLayer(float2 uv, float t, float scale, float spawn, out float outHi)
{
  float2 sUv = uv * float2(scale, scale * 0.55);
  float2 id = floor(sUv);
  float2 gv = frac(sUv) - 0.5;
  float2 rnd = CryMT_VisorHash2(id);
  float yCycle = frac(t * (0.20 + 0.12 * rnd.x) + rnd.y * 6.31);
  float active = spawn > 0.5 ? 1.0 : smoothstep(0.95, 0.25, yCycle);
  float x = (rnd.x - 0.5) * 0.65 + sin((uv.y * 10.0 + rnd.y * 6.28) * 1.4) * 0.07;
  float y = -0.42 + yCycle * 0.84;
  float2 d = gv - float2(x, y);
  d.y *= 1.7;
  float mainDrop = smoothstep(0.16, 0.04, length(d));
  float trail = smoothstep(0.08, 0.015, abs(gv.x - x)) * smoothstep(y - 0.38, y, gv.y) * smoothstep(y + 0.04, y - 0.02, gv.y) * smoothstep(-0.50, -0.42, gv.y);
  float trailDrops = smoothstep(0.055, 0.012, length(float2(gv.x - x, frac(gv.y * 8.0) - 0.5) * float2(1.0, 0.6))) * trail;
  float m = max(mainDrop, trailDrops * 0.7) * active;
  outHi = saturate(mainDrop * smoothstep(0.0, 0.14, d.y)) * active;
  return d * (m * 0.09);
}

void CryMT_VisorRain(float2 uv, out float2 outOffset, out half outHi)
{
  outOffset = 0;
  outHi = 0;
  float4 p0 = tex2Dlod(CryMT_PostParamSampler, float4(0.125, 0.5, 0, 0));
  if (abs(p0.w - 4242) > 0.5)
    return;
  float4 p1 = tex2Dlod(CryMT_PostParamSampler, float4(0.375, 0.5, 0, 0));
  float wet = p1.y;
  if (wet <= 0.005)
    return;
  float4 p2 = tex2Dlod(CryMT_PostParamSampler, float4(0.625, 0.5, 0, 0));
  float aspect = p2.w > 0 ? p2.w / max(p2.z, 1e-6) : 1.777;
  float2 auv = float2(uv.x * aspect, uv.y);
  float hi1 = 0, hi2 = 0;
  float2 o1 = CryMT_VisorDropLayer(auv, p1.z, 6.0, p2.x, hi1);
  float2 o2 = CryMT_VisorDropLayer(auv + 3.17, p1.z * 0.75 + 1.9, 11.5, p2.x, hi2) * 0.65;
  outOffset = (o1 + o2) * (0.18 * wet);
  outHi = (half)((hi1 + hi2 * 0.7) * 0.08 * wet);
}

half3 CryMT_Deband(float2 uv, half3 c)
{
  float4 p0 = tex2Dlod(CryMT_PostParamSampler, float4(0.125, 0.5, 0, 0));
  if (abs(p0.w - 4242) > 0.5)
    return c;
  float4 p1 = tex2Dlod(CryMT_PostParamSampler, float4(0.375, 0.5, 0, 0));
  if (p1.x < 0.5)
    return c;
  float4 p2 = tex2Dlod(CryMT_PostParamSampler, float4(0.625, 0.5, 0, 0));
  float2 px = uv / max(p2.zw, float2(1e-6, 1e-6));
  float s = p2.y;
  float3 n0 = float3(CryMT_PostIgn(px, s), CryMT_PostIgn(px + 13.7, s), CryMT_PostIgn(px + 29.3, s));
  float3 n1 = float3(CryMT_PostIgn(px + 41.1, s + 7.0), CryMT_PostIgn(px + 57.9, s + 7.0), CryMT_PostIgn(px + 73.5, s + 7.0));
  float3 tri = (n0 - n1) * (0.75 / 255.0);
  float peak = max(c.r, max(c.g, c.b));
  float fade = smoothstep(0.0, 1.5 / 255.0, peak);
  return (half3)saturate((float3)c + tri * fade);
}
#else
half3 CryMT_BlueShift(half3 rgb, half fLum, half3 crymtNoise, half fAdaptedLum)
{
  return lerp((fLum * float3(0.8f, 0.8f, 1.4f)) + crymtNoise * fLum * float3(0.8f, 0.8f, 1.4f), rgb, saturate(5.0f * fLum));
}
half3 CryMT_Tonemap(half3 engine, half3 cryPre, half fAdaptedLumDest)
{
  return engine;
}
void CryMT_VisorRain(float2 uv, out float2 outOffset, out half outHi)
{
  outOffset = 0; outHi = 0;
}
half3 CryMT_Deband(float2 uv, half3 c)
{
  return c;
}
#endif

)";
// Rivers (WaterSurface.cfx: river_village.mtl, river_harbor.mtl; lakes and pools are WaterVols.cfx) take the water's
// reflection as the ocean and lakes do (CryMT_WaterReflection: the engine's cube in HDR and SSR), in place of their
// planar or static cube one - only when the back end gives the engine's cube (CryMT_WaterFrame(7).y > 0.5), not the
// voxel grid's (the user, 2026-11-15: "для вокселей не делай пока"). Their own cube was the material's (shaded by the
// sun and sky colour on top: the voxel cube in its place came out overbright, 2026-11-11), so it stays out of
// EnvSubstitute (IsRefractiveResource) and is replaced here instead.
const char* const kRiverReflection = R"(  // CryMT: the water's reflection (the engine's cube, SSR) on rivers too, not with the voxel grid's cube
#if D3D10
  if (CryMT_WaterFrame(7).y > 0.5)
    reflectColor = CryMT_WaterReflection(half4(reflectColor, 1), viewVec, bumpNormal.xyz, IN.projTC, screenMapSampler, sceneDepthSampler).rgb;
#endif
)";
// Skin and eyes mark themselves in the z-prepass's foliage mask (0.3: under every foliage test's 0.5): CryMT's screen-space
// shadows leave them to the old 12-step contact shadows (CRYMT_SSS_OLDNEAR; the user, 2026-11-15: no SSS on skin for now;
// 2026-11-26: the old ones on faces); they still cast. Their own z technique, the common one's with a pixel shader that
// writes the mark (Eye.cfx and HumanSkin.cfx both use the common ZPass).
const char* const kSkinZPass = R"(
// CryMT: skin's z-prepass marks it in the foliage mask (0.3): the screen-space shadows leave it (see BendSss.h).
#if D3D10
pixout_cryzpass CryMT_SkinZPassPS(vert2fragZ_cry IN)
{
  pixout_cryzpass OUT = CryMT_ZPassPS(IN);
  OUT.Foliage = 0.3;
  return OUT;
}
#endif

technique CryMT_SkinZPass
{
  pass p0
  {
    VertexShader = compile vs_Auto CryMT_ZPassVS() ZVS;
#if D3D10
    PixelShader = compile ps_Auto CryMT_SkinZPassPS() ZPS;
#else
    PixelShader = compile ps_Auto CryMT_ZPassPS() ZPS;
#endif
    ZEnable = true;
    ZWriteEnable = true;
    CullMode = Back;
  }
}
)";
const char* const kEyeZPass = R"(
// CryMT: eye's z-prepass marks 0.38 (still in 0.2..0.4 for BendSss/NearCS, but distinct from HumanSkin's 0.30 for SSSS).
#if D3D10
pixout_cryzpass CryMT_EyeZPassPS(vert2fragZ_cry IN)
{
  pixout_cryzpass OUT = CryMT_ZPassPS(IN);
  OUT.Foliage = 0.38;
  return OUT;
}
#endif

technique CryMT_EyeZPass
{
  pass p0
  {
    VertexShader = compile vs_Auto CryMT_ZPassVS() ZVS;
#if D3D10
    PixelShader = compile ps_Auto CryMT_EyeZPassPS() ZPS;
#else
    PixelShader = compile ps_Auto CryMT_EyeZPassPS() ZPS;
#endif
    ZEnable = true;
    ZWriteEnable = true;
    CullMode = Back;
  }
}
)";
const wchar_t* kFragLib = L"Shaders\\HWScripts\\CryFX\\fragLib.cfi";
const wchar_t* kTerrain = L"Shaders\\HWScripts\\CryFX\\Terrain.cfx";
const wchar_t* kShadowMask = L"Shaders\\HWScripts\\CryFX\\ShadowMaskGen.cfx";
const wchar_t* kZPass = L"Shaders\\HWScripts\\CryFX\\CommonZPass.cfi";
const wchar_t* kParticles = L"Shaders\\HWScripts\\CryFX\\Particles.cfi";
const wchar_t* kMetal = L"Shaders\\HWScripts\\CryFX\\Metal.cfx";
const wchar_t* kVegetation = L"Shaders\\HWScripts\\CryFX\\Vegetation.cfx";
const wchar_t* kWater = L"Shaders\\HWScripts\\CryFX\\Water.cfx";
const wchar_t* kWaterVols = L"Shaders\\HWScripts\\CryFX\\WaterVols.cfx";
const wchar_t* kGlass = L"Shaders\\HWScripts\\CryFX\\Glass.cfx";
const wchar_t* kFrozenLayer = L"Shaders\\HWScripts\\CryFX\\FrozenLayerWip.cfx";
const wchar_t* kIce = L"Shaders\\HWScripts\\CryFX\\Ice.cfx";
const wchar_t* kModificator = L"Shaders\\HWScripts\\CryFX\\ModificatorVT.cfi";
const wchar_t* kMotionBlurPass = L"Shaders\\HWScripts\\CryFX\\CommonMotionBlurPass.cfi";
const wchar_t* kPlaceholder = L"Textures\\CryMT\\gi.dds";
// The patch goes into the game as a pak: without -DEVMODE CryPak reads files only from paks (loose files are ignored)
// and a later pak by name overrides the earlier ones (as the official ZPatch1.pak does), so zzCryMT.pak's sources
// replace Shaders.pak's; the engine compiles the changed shaders into the user shader cache on first use.
const wchar_t* kPak = L"zzCryMT.pak";

// A zip with stored entries and no data descriptors, directory entries or extra fields: CryPak took this one (a
// tar.exe zip, deflated with data descriptors, it ignored).
bool WriteStoredZip(const std::wstring& path, const std::vector<std::pair<std::string, std::string>>& entries)
{
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    const auto crc32 = [](const std::string& d) {
        uint32_t c = 0xFFFFFFFFu;
        for (unsigned char b : d)
            c = table[(c ^ b) & 0xFF] ^ (c >> 8);
        return c ^ 0xFFFFFFFFu;
    };
    // A pak that already holds exactly these entries is left as it is: rewriting it gives them new dates, and the engine
    // then parses the shader sources again (the first start after that draws objects grey while they compile). The
    // launcher installs before every start, so this keeps a start without changes a start without shader work.
    const std::string old = ReadAll(path);
    if (!old.empty())
    {
        const auto rd16 = [&](size_t at) { return static_cast<uint32_t>(static_cast<unsigned char>(old[at]) | static_cast<unsigned char>(old[at + 1]) << 8); };
        const auto rd32 = [&](size_t at) { return rd16(at) | rd16(at + 2) << 16; };
        size_t at = 0;
        bool same = true;
        for (const auto& [name, data] : entries)
        {
            if (at + 30 > old.size() || rd32(at) != 0x04034B50 || rd16(at + 8) != 0)
            {
                same = false;
                break;
            }
            const size_t nameLen = rd16(at + 26), extraLen = rd16(at + 28), size = rd32(at + 18), body = at + 30 + nameLen + extraLen;
            if (nameLen != name.size() || size != data.size() || body + size > old.size() || old.compare(at + 30, nameLen, name) != 0 ||
                old.compare(body, size, data) != 0)
            {
                same = false;
                break;
            }
            at = body + size;
        }
        if (same && at + 4 <= old.size() && rd32(at) == 0x02014B50)
            return true;
    }
    std::string out, central;
    // The entries' time and date: now (the engine compares a source's date with its parsed cache, Shaders/Cache/*.cfib;
    // a fixed date kept the first GI version's fragLib parsed after the patch changed).
    SYSTEMTIME now;
    GetLocalTime(&now);
    const uint32_t dosTime = (now.wHour << 11) | (now.wMinute << 5) | (now.wSecond / 2);
    const uint32_t dosDate = ((now.wYear - 1980) << 9) | (now.wMonth << 5) | now.wDay;
    const auto u16 = [](std::string& o, uint32_t v) { o.push_back(static_cast<char>(v)); o.push_back(static_cast<char>(v >> 8)); };
    const auto u32 = [&](std::string& o, uint32_t v) { u16(o, v & 0xFFFF); u16(o, v >> 16); };
    for (const auto& [name, data] : entries)
    {
        const uint32_t crc = crc32(data), size = static_cast<uint32_t>(data.size()), offset = static_cast<uint32_t>(out.size());
        u32(out, 0x04034B50); u16(out, 10); u16(out, 0); u16(out, 0); u16(out, dosTime); u16(out, dosDate);
        u32(out, crc); u32(out, size); u32(out, size); u16(out, static_cast<uint32_t>(name.size())); u16(out, 0);
        out += name;
        out += data;
        u32(central, 0x02014B50); u16(central, 20); u16(central, 10); u16(central, 0); u16(central, 0); u16(central, dosTime);
        u16(central, dosDate); u32(central, crc); u32(central, size); u32(central, size); u16(central, static_cast<uint32_t>(name.size()));
        u16(central, 0); u16(central, 0); u16(central, 0); u16(central, 0); u32(central, 0); u32(central, offset);
        central += name;
    }
    const uint32_t centralAt = static_cast<uint32_t>(out.size()), count = static_cast<uint32_t>(entries.size());
    out += central;
    u32(out, 0x06054B50); u16(out, 0); u16(out, 0); u16(out, count); u16(out, count);
    u32(out, static_cast<uint32_t>(central.size())); u32(out, centralAt); u16(out, 0);
    return WriteAll(path, out);
}

// Crysis Wars (2026-11-18): its dedicated server sits in Bin64; its user folder is My Games\Crysis Wars.
bool GameIsWars()
{
    return GetFileAttributesW((g_game + L"Bin64\\CrysisWarsDedicatedServer.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring UserShaders()
{
    wchar_t docs[MAX_PATH] = {};
    SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, docs);
    return std::wstring(docs) + (GameIsWars() ? L"\\My Games\\Crysis Wars\\Shaders" : L"\\My Games\\Crysis\\Shaders");
}

void CopyTree(const std::wstring& from, const std::wstring& to)
{
    CreateDirectoryW(to.c_str(), nullptr);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((from + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do
    {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..")
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            CopyTree(from + L"\\" + name, to + L"\\" + name);
        else
            CopyFileW((from + L"\\" + name).c_str(), (to + L"\\" + name).c_str(), FALSE);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Files compiled from the patched shaders go; the rest comes back from the backup.
void RestoreTree(const std::wstring& cur, const std::wstring& backup)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((cur + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do
    {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..")
            continue;
        const std::wstring c = cur + L"\\" + name, b = backup + L"\\" + name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            RestoreTree(c, b);
        else if (!Exists(b))
            DeleteFileW(c.c_str());
        else if (ReadAll(c) != ReadAll(b))
            CopyFileW(b.c_str(), c.c_str(), FALSE);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

inline float Clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

inline float SmoothStep(float e0, float e1, float x)
{
    float t = Clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

inline uint32_t Hash2i(int x, int y, uint32_t seed)
{
    uint32_t h = static_cast<uint32_t>(x) * 1619u ^ static_cast<uint32_t>(y) * 31337u ^ seed * 6971u;
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;
    return h;
}

float PerGrad2(float x, float y, int px, int py, uint32_t seed)
{
    static constexpr float kGrad16[16][2] = {
        { 1.000000f,  0.000000f}, { 0.923880f,  0.382683f}, { 0.707107f,  0.707107f}, { 0.382683f,  0.923880f},
        { 0.000000f,  1.000000f}, {-0.382683f,  0.923880f}, {-0.707107f,  0.707107f}, {-0.923880f,  0.382683f},
        {-1.000000f,  0.000000f}, {-0.923880f, -0.382683f}, {-0.707107f, -0.707107f}, {-0.382683f, -0.923880f},
        { 0.000000f, -1.000000f}, { 0.382683f, -0.923880f}, { 0.707107f, -0.707107f}, { 0.923880f, -0.382683f}
    };
    const float flx = floorf(x), fly = floorf(y);
    const int ix = static_cast<int>(flx), iy = static_cast<int>(fly);
    const float fx = x - flx, fy = y - fly;
    const float ux = fx * fx * fx * (fx * (fx * 6.0f - 15.0f) + 10.0f);
    const float uy = fy * fy * fy * (fy * (fy * 6.0f - 15.0f) + 10.0f);
    const int ix0 = ((ix % px) + px) % px, ix1 = (ix0 + 1) % px;
    const int iy0 = ((iy % py) + py) % py, iy1 = (iy0 + 1) % py;
    const float* g00 = kGrad16[Hash2i(ix0, iy0, seed) & 15u];
    const float* g10 = kGrad16[Hash2i(ix1, iy0, seed) & 15u];
    const float* g01 = kGrad16[Hash2i(ix0, iy1, seed) & 15u];
    const float* g11 = kGrad16[Hash2i(ix1, iy1, seed) & 15u];
    const float n00 = g00[0] * fx + g00[1] * fy;
    const float n10 = g10[0] * (fx - 1.0f) + g10[1] * fy;
    const float n01 = g01[0] * fx + g01[1] * (fy - 1.0f);
    const float n11 = g11[0] * (fx - 1.0f) + g11[1] * (fy - 1.0f);
    const float nx0 = n00 + (n10 - n00) * ux;
    const float nx1 = n01 + (n11 - n01) * ux;
    return Clamp01(0.5f + 0.707f * (nx0 + (nx1 - nx0) * uy));
}

void PerWorley(float x, float y, int p, uint32_t seed, float& outD1, float& outD2)
{
    const float flx = floorf(x), fly = floorf(y);
    const int ix = static_cast<int>(flx), iy = static_cast<int>(fly);
    const float fx = x - flx, fy = y - fly;
    float d1Sq = 1e9f, d2Sq = 1e9f;
    for (int dy = -1; dy <= 1; ++dy)
    {
        const int cy = (((iy + dy) % p) + p) % p;
        for (int dx = -1; dx <= 1; ++dx)
        {
            const int cx = (((ix + dx) % p) + p) % p;
            const uint32_t h = Hash2i(cx, cy, seed);
            const float px = static_cast<float>(dx) + 0.12f + 0.76f * (static_cast<float>(h & 0xFFFFu) / 65535.0f);
            const float py = static_cast<float>(dy) + 0.12f + 0.76f * (static_cast<float>((h >> 16) & 0xFFFFu) / 65535.0f);
            const float ddx = px - fx, ddy = py - fy;
            const float dd = ddx * ddx + ddy * ddy;
            if (dd < d1Sq)
            {
                d2Sq = d1Sq;
                d1Sq = dd;
            }
            else if (dd < d2Sq)
            {
                d2Sq = dd;
            }
        }
    }
    outD1 = sqrtf(d1Sq);
    outD2 = sqrtf(d2Sq);
}

void WriteDds512Mips(std::string& dds)
{
    constexpr int W = 512, H = 512, Mips = 10;
    const unsigned int hdr[] = {0x20534444u, 124u, 0x2100Fu, W, H, W * 4u, 0u, Mips};
    const unsigned int pf[]  = {32u, 0x41u, 0u, 32u, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u};
    const unsigned int caps  = 0x401008u; // DDSCAPS_COMPLEX | DDSCAPS_TEXTURE | DDSCAPS_MIPMAP
    memcpy(&dds[0], hdr, sizeof(hdr));
    memcpy(&dds[76], pf, sizeof(pf));
    memcpy(&dds[108], &caps, sizeof(caps));

    size_t prevOff = 128;
    int prevW = W;
    for (int m = 1; m < Mips; ++m)
    {
        const int curW = prevW >> 1;
        const size_t curOff = prevOff + static_cast<size_t>(prevW) * prevW * 4;
        const uint8_t* src = reinterpret_cast<const uint8_t*>(&dds[prevOff]);
        uint8_t* dst = reinterpret_cast<uint8_t*>(&dds[curOff]);
        for (int y = 0; y < curW; ++y)
        {
            const uint8_t* r0 = src + (static_cast<size_t>(y) * 2 * prevW) * 4;
            const uint8_t* r1 = src + (static_cast<size_t>(y * 2 + 1) * prevW) * 4;
            for (int x = 0; x < curW; ++x)
            {
                const int sx = x * 8;
                for (int c = 0; c < 4; ++c)
                {
                    const unsigned sum = r0[sx + c] + r0[sx + 4 + c] + r1[sx + c] + r1[sx + 4 + c];
                    dst[(static_cast<size_t>(y) * curW + x) * 4 + c] = static_cast<uint8_t>((sum + 2u) >> 2);
                }
            }
        }
        prevOff = curOff;
        prevW = curW;
    }
}

void NormalizeHist01(std::vector<float>& buf, float loP, float hiP, float targetMed)
{
    if (buf.empty())
        return;
    float mn = buf[0], mx = buf[0];
    for (float v : buf)
    {
        if (v < mn) mn = v;
        if (v > mx) mx = v;
    }
    const float span = mx - mn;
    if (span < 1e-6f)
        return;
    constexpr int kBins = 1024;
    uint32_t hist[kBins] = {};
    const float invSpan = static_cast<float>(kBins - 1) / span;
    for (float v : buf)
    {
        int b = static_cast<int>((v - mn) * invSpan + 0.5f);
        if (b < 0) b = 0;
        if (b >= kBins) b = kBins - 1;
        hist[b]++;
    }
    const uint32_t n = static_cast<uint32_t>(buf.size());
    const uint32_t loTarget = static_cast<uint32_t>(Clamp01(loP) * n);
    const uint32_t medTarget = static_cast<uint32_t>(0.50f * n);
    const uint32_t hiTarget = static_cast<uint32_t>(Clamp01(hiP) * n);
    float loVal = mn, hiVal = mx;
    uint32_t acc = 0;
    bool gotLo = false;
    for (int i = 0; i < kBins; ++i)
    {
        acc += hist[i];
        const float val = mn + (static_cast<float>(i) + 0.5f) / invSpan;
        if (!gotLo && acc >= loTarget) { loVal = val; gotLo = true; }
        if (acc >= hiTarget) { hiVal = val; break; }
    }
    const float stretch = (hiVal - loVal) > 1e-5f ? (0.96f / (hiVal - loVal)) : 1.0f;
    for (float& v : buf)
        v = Clamp01(0.02f + (v - loVal) * stretch);
    if (targetMed > 0.05f && targetMed < 0.95f)
    {
        for (uint32_t& h : hist) h = 0;
        for (float v : buf)
        {
            int b = static_cast<int>(v * (kBins - 1) + 0.5f);
            if (b < 0) b = 0;
            if (b >= kBins) b = kBins - 1;
            hist[b]++;
        }
        float curMed = 0.5f;
        acc = 0;
        for (int i = 0; i < kBins; ++i)
        {
            acc += hist[i];
            if (acc >= medTarget)
            {
                curMed = (static_cast<float>(i) + 0.5f) / static_cast<float>(kBins - 1);
                break;
            }
        }
        if (curMed > 0.05f && curMed < 0.95f)
        {
            const float gamma = logf(targetMed) / logf(curMed);
            for (float& v : buf)
                v = Clamp01(powf(v, gamma));
        }
    }
}

void CurlWarp2(float u, float v, uint32_t seedA, uint32_t seedB, float amp, float& outDu, float& outDv)
{
    const float eps = 1.0f / 512.0f;
    auto psi = [&](float x, float y) -> float {
        return 0.68f * PerGrad2(x * 2.0f, y * 2.0f, 2, 2, seedA) +
               0.32f * PerGrad2(x * 4.0f, y * 4.0f, 4, 4, seedB);
    };
    const float dPdx = (psi(u + eps, v) - psi(u - eps, v)) / (2.0f * eps);
    const float dPdy = (psi(u, v + eps) - psi(u, v - eps)) / (2.0f * eps);
    outDu =  dPdy * amp * 0.18f;
    outDv = -dPdx * amp * 0.18f;
}

// Seamless 512x512 macro foam height (R), baked 3D normal (G,B), S-curved strands (A), 10 mips (A8R8G8B8).
std::string MakeWaterFoamLaceDds()
{
    constexpr int W = 512, H = 512, Mips = 10;
    size_t totalPixels = 0;
    for (int m = 0, s = W; m < Mips; ++m, s >>= 1)
        totalPixels += static_cast<size_t>(s) * s;
    std::string dds(128 + totalPixels * 4, '\0');

    const size_t N = static_cast<size_t>(W) * H;
    std::vector<float> bufR(N, 0.0f), bufS(N, 0.0f), bufA(N, 0.0f);
    for (int y = 0; y < H; ++y)
    {
        const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(H);
        for (int x = 0; x < W; ++x)
        {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(W);
            float du, dv;
            CurlWarp2(u, v, 101u, 109u, 0.17f, du, dv);
            const float uw = u + du, vw = v + dv;

            const float f0 = PerGrad2(uw * 2.0f, vw * 2.0f, 2, 2, 11u);
            const float f1 = PerGrad2(uw * 4.0f, vw * 4.0f, 4, 4, 23u);
            const float f2 = PerGrad2(uw * 8.0f, vw * 8.0f, 8, 8, 37u);
            const float fBase = 0.52f * f0 + 0.32f * f1 + 0.16f * f2;

            float d1a, d2a, d1b, d2b;
            PerWorley(uw * 3.0f, vw * 3.0f, 3, 211u, d1a, d2a);
            PerWorley(uw * 4.0f, vw * 4.0f, 4, 223u, d1b, d2b);
            const float chanCut = SmoothStep(0.14f, 0.46f, d1a) * SmoothStep(0.12f, 0.40f, d1b);
            const float pillow = fBase * (0.28f + 0.72f * chanCut) - 0.16f * (1.0f - chanCut);

            const float edge6  = PerGrad2(uw * 6.0f,  vw * 6.0f,  6,  6,  239u);
            const float edge12 = PerGrad2(uw * 12.0f, vw * 12.0f, 12, 12, 251u);
            const float softDetail = 0.62f * edge6 + 0.38f * edge12 - 0.50f;
            const float slopeMask = SmoothStep(0.12f, 0.40f, pillow) * SmoothStep(0.78f, 0.46f, pillow);
            const float rVal = pillow + softDetail * 0.24f * slopeMask;
            bufR[static_cast<size_t>(y) * W + x] = rVal;

            float d1s, d2s;
            PerWorley(uw * 5.0f, vw * 5.0f, 5, 409u, d1s, d2s);
            const float secG = 0.62f * PerGrad2(uw * 5.0f, vw * 5.0f, 5, 5, 419u) +
                               0.38f * PerGrad2(uw * 10.0f, vw * 10.0f, 10, 10, 431u);
            bufA[static_cast<size_t>(y) * W + x] = secG * SmoothStep(0.10f, 0.42f, d1s);
        }
    }
    NormalizeHist01(bufR, 0.042f, 0.958f, 0.51f);
    NormalizeHist01(bufA, 0.050f, 0.950f, 0.38f);

    // Two 3x3 periodic box-smooth passes of R for creamy rounded ridge normals
    std::vector<float> tmpS(bufR);
    for (int pass = 0; pass < 2; ++pass)
    {
        const std::vector<float>& src = (pass == 0) ? bufR : tmpS;
        std::vector<float>& dst = (pass == 0) ? bufS : bufS;
        std::vector<float> out(N);
        for (int y = 0; y < H; ++y)
        {
            const int ym = (y + H - 1) & 511, yp = (y + 1) & 511;
            for (int x = 0; x < W; ++x)
            {
                const int xm = (x + W - 1) & 511, xp = (x + 1) & 511;
                out[static_cast<size_t>(y) * W + x] = (
                    src[static_cast<size_t>(ym) * W + xm] + src[static_cast<size_t>(ym) * W + x] + src[static_cast<size_t>(ym) * W + xp] +
                    src[static_cast<size_t>(y)  * W + xm] + src[static_cast<size_t>(y)  * W + x] + src[static_cast<size_t>(y)  * W + xp] +
                    src[static_cast<size_t>(yp) * W + xm] + src[static_cast<size_t>(yp) * W + x] + src[static_cast<size_t>(yp) * W + xp]
                ) * (1.0f / 9.0f);
            }
        }
        if (pass == 0) tmpS.swap(out);
        else dst.swap(out);
    }

    uint8_t* dst0 = reinterpret_cast<uint8_t*>(&dds[128]);
    for (int y = 0; y < H; ++y)
    {
        const int ym = (y + H - 1) & 511, yp = (y + 1) & 511;
        for (int x = 0; x < W; ++x)
        {
            const int xm = (x + W - 1) & 511, xp = (x + 1) & 511;
            const size_t iC = static_cast<size_t>(y) * W + x;
            const float dRdu = (bufS[static_cast<size_t>(y) * W + xp] - bufS[static_cast<size_t>(y) * W + xm]) * 0.5f;
            const float dRdv = (bufS[static_cast<size_t>(yp) * W + x] - bufS[static_cast<size_t>(ym) * W + x]) * 0.5f;
            float nx = -dRdu * 12.0f, ny = -dRdv * 12.0f, nz = 1.0f;
            const float invL = 1.0f / sqrtf(nx * nx + ny * ny + nz * nz);
            nx *= invL; ny *= invL;

            const size_t idx = iC * 4;
            dst0[idx + 0] = static_cast<uint8_t>(Clamp01(ny * 0.5f + 0.5f) * 255.0f + 0.5f); // B
            dst0[idx + 1] = static_cast<uint8_t>(Clamp01(nx * 0.5f + 0.5f) * 255.0f + 0.5f); // G
            dst0[idx + 2] = static_cast<uint8_t>(Clamp01(bufR[iC]) * 255.0f + 0.5f);         // R
            dst0[idx + 3] = static_cast<uint8_t>(Clamp01(bufA[iC]) * 255.0f + 0.5f);         // A
        }
    }
    WriteDds512Mips(dds);
    return dds;
}

// Seamless 512x512 near 3D bubble normals (R,G), macro cloud break-up (B), edge pores + bubble height (A), 10 mips (A8R8G8B8).
std::string MakeWaterFoamBubblesDds()
{
    constexpr int W = 512, H = 512, Mips = 10;
    size_t totalPixels = 0;
    for (int m = 0, s = W; m < Mips; ++m, s >>= 1)
        totalPixels += static_cast<size_t>(s) * s;
    std::string dds(128 + totalPixels * 4, '\0');

    const size_t N = static_cast<size_t>(W) * H;
    std::vector<float> cluster(N, 0.0f), nxBuf(N, 0.0f), nyBuf(N, 0.0f), hBuf(N, 0.0f), macroB(N, 0.0f), poreA(N, 0.0f);
    for (int y = 0; y < H; ++y)
    {
        const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(H);
        for (int x = 0; x < W; ++x)
        {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(W);
            const size_t iC = static_cast<size_t>(y) * W + x;
            cluster[iC] = SmoothStep(0.36f, 0.68f,
                0.65f * PerGrad2(u * 3.0f, v * 3.0f, 3, 3, 501u) +
                0.35f * PerGrad2(u * 6.0f, v * 6.0f, 6, 6, 509u));

            float du, dv;
            CurlWarp2(u, v, 601u, 607u, 0.16f, du, dv);
            const float uw = u + du, vw = v + dv;
            macroB[iC] = 0.62f * PerGrad2(uw * 2.0f, vw * 2.0f, 2, 2, 613u) +
                         0.38f * PerGrad2(uw * 3.0f, vw * 3.0f, 3, 3, 619u);

            float d1p, d2p;
            PerWorley(u * 14.0f, v * 14.0f, 14, 631u, d1p, d2p);
            poreA[iC] = SmoothStep(0.18f, 0.02f, d2p - d1p);
        }
    }
    NormalizeHist01(macroB, 0.042f, 0.958f, 0.50f);

    struct BubScale { int gridN; float rMin; float rMax; uint32_t seed; };
    const BubScale scales[3] = {
        {14, 7.0f, 13.0f, 701u},
        {26, 4.0f,  7.0f, 719u},
        {46, 2.0f,  4.0f, 733u}
    };
    for (const auto& sc : scales)
    {
        const float cellW = static_cast<float>(W) / static_cast<float>(sc.gridN);
        for (int gy = 0; gy < sc.gridN; ++gy)
        {
            for (int gx = 0; gx < sc.gridN; ++gx)
            {
                const uint32_t h1 = Hash2i(gx, gy, sc.seed);
                const uint32_t h2 = Hash2i(gx, gy, sc.seed + 97u);
                const float hx = static_cast<float>(h1 & 0xFFFFu) / 65535.0f;
                const float hy = static_cast<float>((h1 >> 16) & 0xFFFFu) / 65535.0f;
                const float hr = static_cast<float>(h2 & 0xFFFFu) / 65535.0f;
                const float hp = static_cast<float>((h2 >> 16) & 0xFFFFu) / 65535.0f;
                const float cx = (static_cast<float>(gx) + 0.14f + 0.72f * hx) * cellW;
                const float cy = (static_cast<float>(gy) + 0.14f + 0.72f * hy) * cellW;
                const int icx = static_cast<int>(floorf(cx)) & 511;
                const int icy = static_cast<int>(floorf(cy)) & 511;
                const float cl = cluster[static_cast<size_t>(icy) * W + icx];
                if (cl < 0.15f || (cl < 0.45f && hp > cl * 1.4f))
                    continue;
                const float rad = sc.rMin + (sc.rMax - sc.rMin) * hr;
                const int ir = static_cast<int>(ceilf(rad));
                const float invR = 1.0f / rad;
                const float invR2 = invR * invR;
                for (int dy = -ir; dy <= ir; ++dy)
                {
                    const int py = (static_cast<int>(floorf(cy)) + dy) & 511;
                    const float ddy = (static_cast<float>(floorf(cy) + dy) + 0.5f) - cy;
                    for (int dx = -ir; dx <= ir; ++dx)
                    {
                        const int px = (static_cast<int>(floorf(cx)) + dx) & 511;
                        const float ddx = (static_cast<float>(floorf(cx) + dx) + 0.5f) - cx;
                        const float d2 = (ddx * ddx + ddy * ddy) * invR2;
                        if (d2 >= 1.0f)
                            continue;
                        const float hSph = sqrtf(1.0f - d2) * (0.65f + 0.35f * cl);
                        const size_t iC = static_cast<size_t>(py) * W + px;
                        if (hSph > hBuf[iC])
                        {
                            hBuf[iC] = hSph;
                            nxBuf[iC] = Clamp01(0.5f + 0.46f * (ddx * invR)) * 2.0f - 1.0f;
                            nyBuf[iC] = Clamp01(0.5f + 0.46f * (ddy * invR)) * 2.0f - 1.0f;
                        }
                    }
                }
            }
        }
    }

    uint8_t* dst0 = reinterpret_cast<uint8_t*>(&dds[128]);
    for (size_t i = 0; i < N; ++i)
    {
        const size_t idx = i * 4;
        const float chA = Clamp01(hBuf[i] * 0.82f + poreA[i] * 0.32f);
        dst0[idx + 0] = static_cast<uint8_t>(Clamp01(macroB[i]) * 255.0f + 0.5f);              // B
        dst0[idx + 1] = static_cast<uint8_t>(Clamp01(nyBuf[i] * 0.5f + 0.5f) * 255.0f + 0.5f); // G
        dst0[idx + 2] = static_cast<uint8_t>(Clamp01(nxBuf[i] * 0.5f + 0.5f) * 255.0f + 0.5f); // R
        dst0[idx + 3] = static_cast<uint8_t>(chA * 255.0f + 0.5f);                              // A
    }
    WriteDds512Mips(dds);
    return dds;
}

std::string LoadCustomFoamDds(const std::wstring& filename, std::string& logOut, std::string (*fallbackFn)())
{
    const std::wstring path = g_dir + L"custom\\" + filename;
    std::string raw = ReadAll(path);
    const std::string nameA(filename.begin(), filename.end());
    if (raw.size() >= 128 && memcmp(raw.data(), "DDS ", 4) == 0)
    {
        uint32_t h = 0, w = 0, mips = 0;
        memcpy(&h, raw.data() + 12, 4);
        memcpy(&w, raw.data() + 16, 4);
        memcpy(&mips, raw.data() + 28, 4);
        auto isPow2 = [](uint32_t v) { return v >= 64u && (v & (v - 1u)) == 0u; };
        if (isPow2(w) && isPow2(h))
        {
            char line[256];
            snprintf(line, sizeof(line), "custom override: %s (%ux%u, mips=%u, %zu B)\n",
                     nameA.c_str(), w, h, mips, raw.size());
            logOut += line;
            return raw;
        }
    }
    std::string fb = fallbackFn();
    char line[256];
    snprintf(line, sizeof(line), "builtin procedural: %s (512x512, mips=10, %zu B)\n",
             nameA.c_str(), fb.size());
    logOut += line;
    return fb;
}

void AppendCryMtSdkHeaders(std::vector<std::pair<std::string, std::string>>& out, bool full)
{
    const std::string api = full
        ? "#ifndef CRYMT_API_CFI\r\n#define CRYMT_API_CFI\r\n#define CRYMT_ACTIVE 1\r\n#define CRYMT_SHADER_API_VERSION 1\r\n#endif\r\n"
        : "#ifndef CRYMT_API_CFI\r\n#define CRYMT_API_CFI\r\n#define CRYMT_SHADER_API_VERSION 1\r\n#endif\r\n";
    out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_API.cfi", api);
    if (full)
    {
        out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_GI.cfi",
                         Crlf("#include \"CryMT/CryMT_API.cfi\"\n\n" + std::string(kGiCoreDecl)));
        out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_SSS.cfi",
                         Crlf("#include \"CryMT/CryMT_API.cfi\"\n\n" + std::string(kSssCoreDecl)));
        out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_EnvPBR.cfi",
                         Crlf("#include \"CryMT/CryMT_API.cfi\"\n#include \"CryMT/CryMT_GI.cfi\"\n\n" +
                              std::string(kEnvSamplerDecl) + kEnvBoxDecl + kLightPbr + kPbrLite));
        out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_Water.cfi",
                         Crlf("#include \"CryMT/CryMT_API.cfi\"\n\n" + std::string(kWaterFluidDecl) + kWaterShadowDecl + kWaterEnvDecl));
        out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_Fog.cfi",
                         Crlf("#include \"CryMT/CryMT_API.cfi\"\n\n" + std::string(kPVolDecl) + "#ifdef CRYMT_NEED_VFOG\n" + kVFogDecl + "#endif\n"));
    }
    else
    {
        out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_GI.cfi",
                         "#include \"CryMT/CryMT_API.cfi\"\r\n#ifndef CRYMT_GI_DECL\r\n#define CRYMT_GI_DECL\r\n"
                         "half4 CryMT_GI(float4 screenProj) { return 0; }\r\n"
                         "half CryMT_GIFlags(half w) { return 0; }\r\n"
                         "half CryMT_GIShare(half w) { return 0; }\r\n"
                         "half3 CryMT_GIAmbient(half3 ambient, float4 screenProj) { return ambient; }\r\n"
                         "half CryMT_GISpecular(float4 screenProj) { return 1; }\r\n"
                         "float CryMT_GIControl() { return 0; }\r\n"
                         "bool CryMT_GIReplaces(float4 screenProj, half bit) { return false; }\r\n"
                         "half CryMT_GIBakedShare(float4 screenProj) { return 1; }\r\n"
                         "half CryMT_GITerrainAOMix(float4 screenProj, half tao) { return tao; }\r\n"
                         "half CryMT_GISSAOMix(float4 screenProj, half ssao) { return ssao; }\r\n"
                         "half CryMT_LeavesSSAOMix(float4 screenProj, half ssao) { return ssao; }\r\n"
                         "half CryMT_GIBakedMix(float4 screenProj, half baked, half bit) { return baked; }\r\n"
                         "#endif\r\n");
        out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_SSS.cfi",
                         "#include \"CryMT/CryMT_API.cfi\"\r\n#ifndef CRYMT_SSS_DECL\r\n#define CRYMT_SSS_DECL\r\n"
                         "half CryMT_SunShadow(half mask, float4 screenProj) { return mask; }\r\n"
                         "half CryMT_ContactShadow(float4 screenProj) { return 0; }\r\n"
                         "half CryMT_RoofMask(float4 screenProj) { return 0; }\r\n"
                         "#endif\r\n");
        out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_EnvPBR.cfi",
                         "#include \"CryMT/CryMT_API.cfi\"\r\n#include \"CryMT/CryMT_GI.cfi\"\r\n#ifndef CRYMT_PBRLITE_DECL\r\n#define CRYMT_PBRLITE_DECL\r\n"
                         "float3 CryMT_BoxDir(samplerCUBE s, float3 R, float3 toPoint) { return R; }\r\n"
                         "bool CryMT_PBRLiteOff() { return true; }\r\n"
                         "bool CryMT_TruePbrOn() { return false; }\r\n"
                         "bool CryMT_SkinPbrOn() { return false; }\r\n"
                         "float CryMT_SkinTrans() { return 0.0; }\r\n"
                         "int CryMT_MicroShadowMode() { return 0; }\r\n"
                         "bool CryMT_MicroShadowOn() { return false; }\r\n"
                         "half CryMT_MicroShadow(half ao, half NdotL) { return 1.0; }\r\n"
                         "bool CryMT_EnvMapActive() { return false; }\r\n"
                         "float CryMT_SpecAA(float specPow, float3 N) { return specPow; }\r\n"
                         "half3 CryMT_SpecFresnel(half3 spec, half3 acc, half NdotE, half specPow, half3 lightsAcc, half3 lightsW, half3 gloss, half perLight) { return spec; }\r\n"
                         "half4 CryMT_PbrRA(float2 uv) { return 0; }\r\n"
                         "half3 CryMT_PbrEmissive(float2 uv) { return 0; }\r\n"
                         "half CryMT_PbrStockBrightness(float2 uv) { return 0.5; }\r\n"
                         "#endif\r\n");
        out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_Water.cfi",
                         Crlf("#include \"CryMT/CryMT_API.cfi\"\n#ifndef CRYMT_WATER_FLUID_DECL\n#define CRYMT_WATER_FLUID_DECL\n"
                              "struct CryMT_SwashEval { float breakerZ, breakerSlope, breakerFront, breakerFoam, breakerCurl; "
                              "float swashThick, swashCover, swashMeshCover, behindFront, swashVel; "
                              "float swashEdgeFoam, swashTailFoam, swashCollide, obsSplashFoam, wetDark, wetSheen; };\n"
                              "struct CryMT_WaveEval { float3 disp; float2 grad; float crest; float frontSlope; float2 rippleGrad; };\n"
                              "half4 CryMT_WaterFluid(float3 posFromEye, out half outDebugMode) { outDebugMode = 0; return 0; }\n"
                              "half4 CryMT_WaterFluidFlow(float3 posFromEye, out half outTime) { outTime = 0; return 0; }\n"
                              "half4 CryMT_WaterFluidAux(float3 posFromEye) { return 0; }\n"
                              "half4 CryMT_WaterFluidSdf(float3 posFromEye) { return half4(0, 0, 24.0, 0); }\n"
                              "void CryMT_WaterFluidSampleAll(float3 posFromEye, out half4 outTop, out half4 outFlow, out half4 outAux, out half4 outSdf, "
                              "out half outDbg, out half outWind, out half outFade, out float outTime, out float2 outUv, out float outGridScale) "
                              "{ outTop = 0; outFlow = 0; outAux = 0; outSdf = half4(0, 0, 24.0, 0); outDbg = 0; outWind = 4.0; outFade = 0; outTime = 0; outUv = 0; outGridScale = 0; }\n"
                              "void CryMT_WaterFluidSampleAtUv(float2 uv, half dbg, out half4 outTop, out half4 outFlow, out half4 outAux, out half4 outSdf, out half outFade) "
                              "{ outTop = 0; outFlow = 0; outAux = 0; outSdf = half4(0, 0, 24.0, 0); outFade = 0; }\n"
                              "half CryMT_SampleObsSdfAtUv(float2 uv) { return 24.0; }\n"
                              "half4 CryMT_FoamStoch3(sampler2D smp, float2 uv, float2 dux, float2 duy) { return tex2Dgrad(smp, uv, dux, duy); }\n"
                              "half CryMT_WaterWetNoise(float3 posFromEye) { return 0; }\n"
                              "half CryMT_WaterWind() { return 4.0; }\n"
                              "half CryMT_WaterFluidFade(float3 posFromEye) { return 0; }\n"
                              "half CryMT_WaterWetFade(float3 posFromEye) { return 0; }\n"
                              "float CryMT_WaterOceanRelZ(out half outActive) { outActive = 0; return 0; }\n"
                              "float CryMT_WaterTime() { return 0; }\n"
                              "float CryMT_WaterNearRelZ() { return 0; }\n"
                              "float2 CryMT_WaterWorldXY(float3 posFromEye) { return posFromEye.xy; }\n"
                              "void CryMT_BubbleLayerFast(float2 p, float t, float rad, out half outEdge, out half outHole, out half2 outNorm) { outEdge = 0; outHole = 0; outNorm = 0; }\n"
                              "half4 CryMT_FoamBubbles(float2 uvWorld, float t) { return 0; }\n"
                              "half CryMT_SandNoise(float2 p) { return 0; }\n"
                              "half CryMT_EvalSandStreakPhase(float2 p, float2 backDir, float2 backPerp) { return 0; }\n"
                              "half CryMT_SandBackStreaks(float3 posFromEye, half wetSmooth, half wetFade, float depth, half swashVel) { return 0; }\n"
                              "float CryMT_SwashEnv(float u) { return 0; }\n"
                              "CryMT_WaveEval CryMT_EvalOceanWaves(float2 worldXY, float t, float2 shoreVec, float shoreDist, float simFade, float distCam, half dbgMode) { return (CryMT_WaveEval)0; }\n"
                              "half2 CryMT_ObjWetFactor(float3 posFromEye, float3 worldNormal) { return 0; }\n"
                              "CryMT_SwashEval CryMT_EvalSwashCore(float3 posFromEye, float shoreDist, float obsSdf, float obsWindward, half dbgMode, bool evalWet) { return (CryMT_SwashEval)0; }\n"
                              "CryMT_SwashEval CryMT_EvalSwash(float3 posFromEye, float shoreDist, float obsSdf, float obsWindward, half dbgMode) { return (CryMT_SwashEval)0; }\n"
                              "#endif\n#ifndef CRYMT_WATER_ENV_DECL\n#define CRYMT_WATER_ENV_DECL\n"
                              "half4 CryMT_WaterReflection(half4 planar, half3 viewVec, half3 normal, float4 screenProj, sampler2D sceneMap, sampler2D depthMap) { return planar; }\n"
                              "half CryMT_WaterSunVis(float4 screenProj, half3 sunDir) { return 1; }\n#endif\n"));
        out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_Fog.cfi",
                         "#include \"CryMT/CryMT_API.cfi\"\r\n#ifndef CRYMT_PVOL_DECL\r\n#define CRYMT_PVOL_DECL\r\n"
                         "struct CryMT_PVol { float share; float3 tint; float sun; float sunWeight; };\r\n"
                         "CryMT_PVol CryMT_PVolAt(float3 posFromCamera) { CryMT_PVol r = (CryMT_PVol)0; r.tint = 1; r.sun = 1; return r; }\r\n"
                         "half3 CryMT_GIParticleAmbient(half3 ambient, CryMT_PVol vol, half opacity) { return ambient; }\r\n"
                         "half CryMT_GIParticleSun(half engine, CryMT_PVol vol) { return engine; }\r\n"
                         "void CryMT_VFog(float2 tc, float3 cameraToWorldPos, float sceneDepth, inout half4 localFogColor, float skyTransmission = 1.0) {}\r\n"
                         "#endif\r\n");
    }
    out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_ZPass.cfi",
                     Crlf("#include \"CryMT/CryMT_API.cfi\"\n\n" + std::string(kBendBefore) + "#ifdef CRYMT_NEED_ZPASS\n" + kZPassVelocity + "#endif\n"));
    out.emplace_back("Shaders/HWScripts/CryFX/CryMT/CryMT_Motion.cfi",
                     Crlf("#include \"CryMT/CryMT_API.cfi\"\n\n#ifdef CRYMT_NEED_MOTION\n" + std::string(kMotionBlurExact) + "#endif\n"));
}

std::wstring InstallGi()
{
    const std::wstring backup = g_dir + L"cache\\usershaders_backup";
    if (!Exists(backup) && Exists(UserShaders()))
        CopyTree(UserShaders(), backup);
    const std::wstring tmp = g_dir + L"cache\\shaders_src";
    SHCreateDirectoryExW(nullptr, tmp.c_str(), nullptr);
    if (!Run(L"tar.exe -xf \"" + g_game + L"Game\\Shaders.pak\" -C \"" + tmp + L"\" Shaders/HWScripts/CryFX/fragLib.cfi Shaders/HWScripts/CryFX/Terrain.cfx Shaders/HWScripts/CryFX/ShadowMaskGen.cfx Shaders/HWScripts/CryFX/CommonZPass.cfi Shaders/HWScripts/CryFX/Particles.cfi Shaders/HWScripts/CryFX/Metal.cfx Shaders/HWScripts/CryFX/Vegetation.cfx Shaders/HWScripts/CryFX/Water.cfx Shaders/HWScripts/CryFX/WaterVols.cfx Shaders/HWScripts/CryFX/WaterVolume.cfx Shaders/HWScripts/CryFX/ModificatorVT.cfi Shaders/HWScripts/CryFX/CommonMotionBlurPass.cfi Shaders/HWScripts/CryFX/PostProcess.cfx Shaders/HWScripts/CryFX/HumanSkin.cfx Shaders/HWScripts/CryFX/Eye.cfx Shaders/HWScripts/CryFX/WaterSurface.cfx Shaders/HWScripts/CryFX/shadeLib.cfi Shaders/HWScripts/CryFX/Illum.cfx Shaders/HWScripts/CryFX/Cloth.cfx Shaders/HWScripts/CryFX/WetLayer.cfx Shaders/HWScripts/CryFX/CommonRainPass.cfi Shaders/HWScripts/CryFX/AmbientOcclusion.cfx Shaders/HWScripts/CryFX/FogVolume.cfx Shaders/HWScripts/CryFX/CommonCausticsPass.cfi Shaders/HWScripts/CryFX/Glass.cfx Shaders/HWScripts/CryFX/FrozenLayerWip.cfx Shaders/HWScripts/CryFX/Ice.cfx Shaders/HWScripts/CryFX/SkyHDR.cfx Shaders/SkyHDR.ext Shaders/HWScripts/CryFX/Stars.cfx Shaders/HWScripts/CryFX/VolumetricFog.cfi Shaders/HWScripts/CryFX/PostEffects.cfx"))
        return T(L"не удалось распаковать Shaders.pak", L"could not unpack Shaders.pak");
    std::string frag = Lf(ReadAll(tmp + L"\\" + kFragLib)), terrain = Lf(ReadAll(tmp + L"\\" + kTerrain)),
                shadowMask = Lf(ReadAll(tmp + L"\\" + kShadowMask)), zpass = Lf(ReadAll(tmp + L"\\" + kZPass)),
                particles = Lf(ReadAll(tmp + L"\\" + kParticles)), metal = Lf(ReadAll(tmp + L"\\" + kMetal)),
                vegetation = Lf(ReadAll(tmp + L"\\" + kVegetation)), water = Lf(ReadAll(tmp + L"\\" + kWater)),
                waterVols = Lf(ReadAll(tmp + L"\\" + kWaterVols)), glass = Lf(ReadAll(tmp + L"\\" + kGlass)),
                frozenLayer = Lf(ReadAll(tmp + L"\\" + kFrozenLayer)), ice = Lf(ReadAll(tmp + L"\\" + kIce)),
                modificator = Lf(ReadAll(tmp + L"\\" + kModificator)),
                motionBlur = Lf(ReadAll(tmp + L"\\" + kMotionBlurPass)), postProcess = Lf(ReadAll(tmp + L"\\" + kPostProcess)),
                skin = Lf(ReadAll(tmp + L"\\" + kHumanSkin)), eye = Lf(ReadAll(tmp + L"\\" + kEye)), waterSurface = Lf(ReadAll(tmp + L"\\" + kWaterSurface)),
                shadeLib = Lf(ReadAll(tmp + L"\\Shaders\\HWScripts\\CryFX\\shadeLib.cfi")),
                illum = Lf(ReadAll(tmp + L"\\Shaders\\HWScripts\\CryFX\\Illum.cfx")),
                cloth = Lf(ReadAll(tmp + L"\\Shaders\\HWScripts\\CryFX\\Cloth.cfx")),
                wet = Lf(ReadAll(tmp + L"\\Shaders\\HWScripts\\CryFX\\WetLayer.cfx")),
                rainPass = Lf(ReadAll(tmp + L"\\Shaders\\HWScripts\\CryFX\\CommonRainPass.cfi")),
                ao = Lf(ReadAll(tmp + L"\\Shaders\\HWScripts\\CryFX\\AmbientOcclusion.cfx")),
                fogVol = Lf(ReadAll(tmp + L"\\Shaders\\HWScripts\\CryFX\\FogVolume.cfx")),
                waterVolume = Lf(ReadAll(tmp + L"\\Shaders\\HWScripts\\CryFX\\WaterVolume.cfx")),
                causticsPass = Lf(ReadAll(tmp + L"\\Shaders\\HWScripts\\CryFX\\CommonCausticsPass.cfi")),
                skyHdr = Lf(ReadAll(tmp + L"\\" + kSkyHdr)),
                skyHdrExt = Lf(ReadAll(tmp + L"\\" + kSkyHdrExt)),
                stars = Lf(ReadAll(tmp + L"\\" + kStars)),
                volFog = Lf(ReadAll(tmp + L"\\" + kVolumetricFog)),
                postEffects = Lf(ReadAll(tmp + L"\\" + kPostEffects));
    // Fill lights (Deferred_FillLight_Pass_PS, 2026-11-27, the user's miami import): the game's falloff 1 - d/R ends in a
    // visible crease at the radius; smoothstep of it (same centre and radius, no edge). Not fatal: without the line the
    // file goes in as the game has it.
    Replace(ao, "  OUT.Color = saturate(1.f-length(vLightDir) / FillLightPos.w);\n",
            "  half crymtFill = saturate(1.f-length(vLightDir) / FillLightPos.w); // CryMT: smooth edge (was linear)\n"
            "  OUT.Color = crymtFill * crymtFill * (3.f - 2.f * crymtFill);\n");
    // PBR-lite's lobe (kLobe): the game's Blinn / Phong renamed *_Game, the GGX ones after them (shadeLib itself uses
    // Phong further on). CRYMT_PBR_LOBE=0: shadeLib as it is.
    wchar_t lobeVar[8] = {};
    if (!(GetEnvironmentVariableW(L"CRYMT_PBR_LOBE", lobeVar, 8) && lobeVar[0] == L'0') &&
        !(Replace(shadeLib, "half Blinn(half3 N, half3 V, half3 L, half Exp)\n", "half Blinn_Game(half3 N, half3 V, half3 L, half Exp)\n") &&
          Replace(shadeLib, "half Phong(half3 N, half3 V, half3 L, half Exp)\n", "half Phong_Game(half3 N, half3 V, half3 L, half Exp)\n") &&
          Replace(shadeLib, "half Phong(half3 R, half3 L, half Exp)\n", "half Phong_Game(half3 R, half3 L, half Exp)\n") &&
          Replace(shadeLib, "//////////////////////////////// Cook-Torrance model ////////////////////////",
                  std::string(kLobe) + "//////////////////////////////// Cook-Torrance model ////////////////////////")))
        return T(L"не удалось изменить shadeLib.cfi", L"could not patch shadeLib.cfi");
    wchar_t fpv[8] = {};
    const bool fplusLoop = !(GetEnvironmentVariableW(L"CRYMT_FPLUS_SHADERS", fpv, 8) && fpv[0] == L'0');
    // CRYMT_VFOG_SHADERS=0 (tests): the fog pass as the game's (the editor showed no fog, 2026-11-15).
    const bool vfogShaders = !(GetEnvironmentVariableW(L"CRYMT_VFOG_SHADERS", fpv, 8) && fpv[0] == L'0');
    const bool grassTerrain = !(GetEnvironmentVariableW(L"CRYMT_GRASSTERRAIN_SHADERS", fpv, 8) && fpv[0] == L'0');
    const bool tonemapShaders = !(GetEnvironmentVariableW(L"CRYMT_TONEMAP_SHADERS", fpv, 8) && fpv[0] == L'0');
    const bool matSsrShaders = !(GetEnvironmentVariableW(L"CRYMT_MATSSR_SHADERS", fpv, 8) && fpv[0] == L'0');
    wchar_t pbrv[16] = {};
    const bool pbrSet = GetEnvironmentVariableW(L"CRYMT_PBRLITE_SHADERS", pbrv, 16) != 0;
    const bool pbrAA = !pbrSet || _wcsicmp(pbrv, L"all") == 0 || _wcsicmp(pbrv, L"aa") == 0;
    const bool pbrFresnel = !pbrSet || _wcsicmp(pbrv, L"all") == 0 || _wcsicmp(pbrv, L"fresnel") == 0;
    const bool pbrEnv = !pbrSet || _wcsicmp(pbrv, L"all") == 0 || _wcsicmp(pbrv, L"env") == 0;
    // Illum's lights (kLightPbr: Smith G and N.L, the Fresnel per light, energy conservation); "light" alone for tests.
    const bool pbrLight = !pbrSet || _wcsicmp(pbrv, L"all") == 0 || _wcsicmp(pbrv, L"light") == 0;
    const std::string dbLoop = "#if %DYN_BRANCHING\n  float2 tcLI = LightInfoTC_DB.xy;\n  float tcIter = LightInfoTC_DB.z;\n"
                               "  float tcIterParam = LightInfoTC_DB.w;\n  for (int i=0; i<LightsNum_DB; i++, tcLI.x+=tcIter)\n#else\n";
    const bool ok = // The ocean's reflection from CryMT's cube when it is bound (kWaterEnvDecl).
                    Replace(water, "// Anisotropic not working ..\nsampler2D oceanBumpMapSampler\n", std::string(kWaterFluidDecl) + kWaterShadowDecl + kWaterEnvDecl + "// Anisotropic not working ..\nsampler2D oceanBumpMapSampler\n") &&
                    Replace(water, "  float4 cColor : COLOR0;\n};\n",
                            "  float4 cColor : COLOR0;\n"
                            "#if D3D10\n"
                            "  float4 crymtWavePos : TEXCOORDN; // xy: worldXY (pre-choppiness), z: animTime, w: waveWin\n"
                            "  float4 crymtShore   : TEXCOORDN; // xy: shoreDir * shoreConf, z: simFade, w: crestVS\n"
                            "  float4 crymtWaveA   : TEXCOORDN; // xy: waveN_xy, z: waveCrest, w: waveFront\n"
                            "  float4 crymtWaveB   : TEXCOORDN; // x: swashVel, y: rollerBase, z: swashCollide, w: curlBoost\n"
                            "  float4 crymtSimUV   : TEXCOORDN; // xy: fluid uv, z: dbg, w: wind\n"
                            "#endif\n"
                            "};\n") &&
                    Replace(water, "  float atten = ( vPos.z );\n",
                            "  if (vPos.z < -0.5)\n"
                            "  {\n"
                            "    float crymtT = saturate(-vPos.z - 1.0);\n"
                            "    float crymtNear = (crymtT > 1e-4) ? pow(saturate(crymtT / 0.80), 1.15) : 0.0;\n"
                            "    float crymtMid  = (crymtT > 0.6801) ? pow(saturate((crymtT - 0.68) / 0.32), 2.5) : 0.0;\n"
                            "    float crymtFar  = (crymtT > 0.7801) ? pow(saturate((crymtT - 0.78) / 0.22), 3.8) : 0.0;\n"
                            "    float crymtR = 38.0 * crymtNear + 140.0 * crymtMid + (g_VS_NearFarClipDist.y * 0.88) * crymtFar;\n"
                            "    float2 cpos = g_VS_WorldViewPos.xy;\n"
                            "    cpos.xy -= frac(cpos.xy * 8.0) * 0.125;\n"
                            "    vPos = float4(cpos.xy + vPos.xy * crymtR, OceanParams1.w, 1);\n"
                            "    return;\n"
                            "  }\n"
                            "  float atten = ( vPos.z );\n") &&
                    Replace(water, "  float bEdgeDispl =1 - saturate(saturate(vPos.z +0.05)*2-1.0); //vPos.z;\n",
                            "  float bEdgeDispl = (vPos.z < -0.5) ? (1.0 - smoothstep(0.75, 0.94, saturate(-vPos.z - 1.0))) : (1 - saturate(saturate(vPos.z +0.05)*2-1.0)); // CryMT\n") &&
                    Replace(water, "#if !%WAVE_DECAL  \n  vPos.xyz = lerp(vPosOrig.xyz, vPos.xyz, saturate(fNearbyCameraAtten * bEdgeDispl));                                        // 2 alu //* bEdgeDispl\n#endif  \n",
                            "#if !%WAVE_DECAL  \n  vPos.xyz = lerp(vPosOrig.xyz, vPos.xyz, saturate(fNearbyCameraAtten * bEdgeDispl));                                        // 2 alu //* bEdgeDispl\n"
                            "#if D3D10\n"
                            "  OUT.crymtWavePos = 0;\n"
                            "  OUT.crymtShore = 0;\n"
                            "  OUT.crymtWaveA = 0;\n"
                            "  OUT.crymtWaveB = 0;\n"
                            "  OUT.crymtSimUV = 0;\n"
                            "  {\n"
                            "    half crymtDbgVS = 0, crymtWindVS = 4.0, crymtSimFade = 0;\n"
                            "    float crymtTvs = 0, crymtGridScaleVS = 0;\n"
                            "    float2 crymtUvVS = 0;\n"
                            "    half4 crymtF = 0, crymtFlowVS = 0, crymtAuxVS = 0, crymtSdfVS = 0;\n"
                            "    float3 crymtRelVS = vPos.xyz - g_VS_WorldViewPos.xyz;\n"
                            "    CryMT_WaterFluidSampleAll(crymtRelVS, crymtF, crymtFlowVS, crymtAuxVS, crymtSdfVS, crymtDbgVS, crymtWindVS, crymtSimFade, crymtTvs, crymtUvVS, crymtGridScaleVS); // CryMT SWE 3D waves/swash + hybrid Gerstner/shoaling + JFA SDF\n"
                            "    OUT.crymtSimUV = float4(crymtUvVS, crymtDbgVS, crymtWindVS);\n"
                            "    OUT.crymtWavePos = float4(vPosOrig.xy, (crymtDbgVS > 0.5) ? crymtTvs : g_VS_AnimGenParams.z, 0);\n"
                            "    float2 crymtPosPreXY = vPos.xy;\n"
                            "    if (crymtDbgVS > 0.5 && crymtDbgVS < 2.5)\n"
                            "    {\n"
                            "      float crymtH = crymtFlowVS.w;\n"
                            "      float crymtWin = saturate(fNearbyCameraAtten * bEdgeDispl);\n"
                            "      float crymtInSim = smoothstep(0.0, 0.15, crymtSimFade);\n"
                            "      float2 crymtShoreVec = crymtSdfVS.xy;\n"
                            "      float crymtObsSdfVS = crymtSdfVS.z;\n"
                            "      float2 crymtSDirVS = (dot(crymtShoreVec, crymtShoreVec) > 1e-4) ? normalize(crymtShoreVec) : float2(0.0, 0.0);\n"
                            "      float crymtObsWindVS = 0.0;\n"
                            "      if (crymtObsSdfVS < 3.0 && dot(crymtShoreVec, crymtShoreVec) > 1e-4)\n"
                            "      {\n"
                            "        float crymtObsAhead = CryMT_SampleObsSdfAtUv(crymtUvVS + crymtSDirVS * (0.6 * crymtGridScaleVS));\n"
                            "        crymtObsWindVS = clamp((crymtObsSdfVS - crymtObsAhead) / 0.6, -1.0, 1.0);\n"
                            "      }\n"
                            "      CryMT_WaveEval crymtWv = CryMT_EvalOceanWaves(vPosOrig.xy, g_VS_AnimGenParams.z, crymtShoreVec, crymtAuxVS.w, crymtSimFade, fDistToCam, crymtDbgVS);\n"
                            "      CryMT_SwashEval crymtSw = CryMT_EvalSwashCore(crymtRelVS, crymtAuxVS.w, crymtObsSdfVS, crymtObsWindVS, crymtDbgVS, false);\n"
                            "      float crymtSweW = crymtWin * crymtSimFade * crymtInSim;\n"
                            "      float crymtSweEta = clamp(crymtF.w, -0.35, 0.70) * crymtSweW;\n"
                            "      float crymtWaveEta = crymtWv.disp.z * crymtWin + crymtSw.breakerZ * (crymtWin * crymtSimFade) + crymtSweEta;\n"
                            "      float terrDepth = crymtAuxVS.z;\n"
                            "      float terrRelZ = -terrDepth;\n"
                            "      float depthAmpScale = lerp(0.55, 1.0, smoothstep(0.03, 0.28, terrDepth));\n"
                            "      if (crymtWaveEta > 0.0)\n"
                            "        crymtWaveEta *= depthAmpScale;\n"
                            "      if (terrDepth > 0.015)\n"
                            "      {\n"
                            "        float floorZ = terrRelZ + 0.018 * smoothstep(0.015, 0.08, terrDepth);\n"
                            "        float dF = floorZ - crymtWaveEta;\n"
                            "        float kF = 0.06;\n"
                            "        float hF = saturate(0.5 + 0.5 * dF / kF);\n"
                            "        crymtWaveEta = lerp(crymtWaveEta, floorZ, hF) + kF * hF * (1.0 - hF);\n"
                            "      }\n"
                            "      float avgSlope = abs(terrRelZ) / max(abs(crymtAuxVS.w), 0.65);\n"
                            "      float flatSlopeW = smoothstep(0.16, 0.05, avgSlope);\n"
                            "      float runupMaxZ = max(crymtWaveEta, 0.0) * 1.25;\n"
                            "      float flatBeachGate = flatSlopeW * smoothstep(0.48, 0.14, terrRelZ) * smoothstep(-8.5, -2.5, crymtAuxVS.w) * crymtSweW;\n"
                            "      float filmCover = smoothstep(runupMaxZ + 0.02, runupMaxZ - 0.09, terrRelZ) * smoothstep(0.012, 0.07, runupMaxZ);\n"
                            "      float filmZ = terrRelZ + 0.003 + 0.042 * filmCover * filmCover;\n"
                            "      float targetEta = crymtWaveEta;\n"
                            "      if (flatBeachGate > 0.005 && filmCover > 0.005)\n"
                            "      {\n"
                            "        float dZ = filmZ - crymtWaveEta;\n"
                            "        float kSm = 0.08;\n"
                            "        float hSm = saturate(0.5 + 0.5 * dZ / kSm);\n"
                            "        float smaxZ = lerp(crymtWaveEta, filmZ, hSm) + kSm * hSm * (1.0 - hSm);\n"
                            "        targetEta = lerp(crymtWaveEta, smaxZ, flatBeachGate * filmCover);\n"
                            "      }\n"
                            "      vPos.z = lerp(vPos.z + crymtWv.disp.z * crymtWin, OceanParams1.w + targetEta, crymtSweW);\n"
                            "      float crymtChopSafe = smoothstep(2.0, 6.5, max(crymtAuxVS.w, 0.0) + (1.0 - crymtSimFade) * 40.0);\n"
                            "      vPos.xy += crymtWv.disp.xy * (crymtWin * crymtChopSafe) + crymtSDirVS * (crymtSw.breakerCurl * crymtWin * crymtSimFade) + clamp(crymtFlowVS.xy, -2.5, 2.5) * (0.020 * smoothstep(0.08, 0.40, crymtH) * crymtSweW);\n"
                            "      OUT.crymtSimUV.xy = crymtUvVS + (vPos.xy - crymtPosPreXY) * crymtGridScaleVS;\n"
                            "      OUT.crymtWavePos = float4(vPosOrig.xy, crymtTvs, crymtWin);\n"
                            "      OUT.crymtShore = float4(crymtShoreVec, crymtSimFade, crymtWv.crest);\n"
                            "      float crymtRipWVS = lerp(0.28, 1.35, saturate(crymtWv.crest + length(crymtFlowVS.xy) * 0.35));\n"
                            "      float2 crymtWNVS = (-crymtWv.grad * lerp(1.0, 0.72, crymtSimFade) + crymtSDirVS * (crymtSw.breakerSlope * crymtSimFade) - crymtWv.rippleGrad * (crymtRipWVS * 0.16)) * crymtWin;\n"
                            "      crymtWNVS /= (1.0 + length(crymtWNVS) * 1.4);\n"
                            "      float crymtCrestVS = saturate(crymtWv.crest + crymtSw.breakerFront * 0.7 * crymtSimFade);\n"
                            "      float crymtFrontVS = saturate(crymtWv.frontSlope + crymtSw.breakerFront * crymtSimFade);\n"
                            "      float crymtRollerBaseVS = saturate(crymtSw.breakerFoam * 0.95 + crymtSw.swashCollide * 0.80 + crymtSw.obsSplashFoam * 1.00);\n"
                            "      OUT.crymtWaveA = float4(crymtWNVS, crymtCrestVS, crymtFrontVS);\n"
                            "      OUT.crymtWaveB = float4(crymtSw.swashVel, crymtRollerBaseVS, crymtSw.swashCollide, saturate(crymtSw.breakerCurl * 2.4));\n"
                            "    }\n"
                            "  }\n"
                            "#endif\n"
                            "#else\n"
                            "#if D3D10\n"
                            "  OUT.crymtWavePos = 0;\n"
                            "  OUT.crymtShore = 0;\n"
                            "  OUT.crymtWaveA = 0;\n"
                            "  OUT.crymtWaveB = 0;\n"
                            "  OUT.crymtSimUV = 0;\n"
                            "#endif\n"
                            "#endif  \n") &&
                    Replace(water, "    OUT.normalVec.xyz = ComputeSurfaceNormal( FlowDir, vPosOrig, vPos, bEdgeDispl, IN);\n",
                            "    OUT.normalVec.xyz = ComputeSurfaceNormal( FlowDir, vPosOrig, vPos, bEdgeDispl, IN);\n"
                            "#if D3D10 && !%WAVE_DECAL\n"
                            "    {\n"
                            "      half crymtDbgN = 0;\n"
                            "      half4 crymtFN = CryMT_WaterFluid(vPos.xyz - g_VS_WorldViewPos.xyz, crymtDbgN);\n"
                            "      if (crymtDbgN > 0.5 && crymtDbgN < 2.5)\n"
                            "        OUT.normalVec.xy += clamp(crymtFN.xy, -0.65, 0.65) * 0.55;\n"
                            "    }\n"
                            "#endif\n") &&
                    Replace(water, "  /* Begin:: Generate normal map from 4 normal map layers */\n \n  half3 vVertexNormal = IN.normalVec.xyz;  \n  half3 bumpNormal = BumpGen( IN );\n",
                            "  /* Begin:: Generate normal map from 4 normal map layers */\n \n  half3 vVertexNormal = IN.normalVec.xyz;  \n  half3 bumpNormal = BumpGen( IN );\n"
                            "  half crymtFluidDbg = 0, crymtWindPS = 4.0, crymtFadePS = 0;\n"
                            "  float crymtFlowTime = 0, crymtGridScalePS = 0;\n"
                            "  float2 crymtUvPS = 0;\n"
                            "  half4 crymtFluid = 0, crymtFlow = 0, crymtAux = 0, crymtSdfPS = 0;\n"
                            "#if D3D10 && !%WAVE_DECAL\n"
                            "  crymtFluidDbg = IN.crymtSimUV.z;\n"
                            "  crymtWindPS = IN.crymtSimUV.w;\n"
                            "  crymtFlowTime = IN.crymtWavePos.z;\n"
                            "  crymtUvPS = IN.crymtSimUV.xy;\n"
                            "  CryMT_WaterFluidSampleAtUv(crymtUvPS, crymtFluidDbg, crymtFluid, crymtFlow, crymtAux, crymtSdfPS, crymtFadePS); // CryMT\n"
                            "#else\n"
                            "  CryMT_WaterFluidSampleAll(-IN.viewVec.xyz, crymtFluid, crymtFlow, crymtAux, crymtSdfPS, crymtFluidDbg, crymtWindPS, crymtFadePS, crymtFlowTime, crymtUvPS, crymtGridScalePS); // CryMT\n"
                            "#endif\n"
                            "  bool crymtFluidOn = (crymtFluidDbg > 0.5 && crymtFluidDbg < 2.5);\n"
                            "  half2 crymtNorm = crymtFluid.xy / (1.0 + length(crymtFluid.xy) * 1.4);\n"
                            "  half crymtSwashSpd = length(crymtFlow.xy);\n"
                            "  half crymtSwashLip = crymtFluidOn\n"
                            "    ? (saturate((crymtFlow.w - 0.012) * 30.303) * saturate((0.16 - crymtFlow.w) * 10.0) * saturate((crymtSwashSpd - 0.12) * 3.0303))\n"
                            "    : 0.0;\n"
                            "  half2 crymtWaveN = 0;\n"
                            "  half crymtWaveOn = 0;\n"
                            "  float2 crymtEffFlow = crymtFlow.xy;\n"
                            "  float2 crymtShoreDirPS = float2(0.0, 0.0);\n"
                            "#if D3D10 && !%WAVE_DECAL\n"
                            "  if (crymtFluidOn && IN.crymtWavePos.w > 1e-4)\n"
                            "  {\n"
                            "    crymtWaveOn = 1.0;\n"
                            "    crymtShoreDirPS = (dot(IN.crymtShore.xy, IN.crymtShore.xy) > 1e-4) ? normalize(IN.crymtShore.xy) : float2(0.0, 0.0);\n"
                            "    crymtWaveN = IN.crymtWaveA.xy;\n"
                            "    crymtEffFlow += crymtShoreDirPS * (IN.crymtWaveB.x * IN.crymtShore.z * 0.22 * saturate((0.8 - crymtSwashSpd) * 1.4286));\n"
                            "  }\n"
                            "#endif\n"
                            "  bumpNormal = normalize(half3(bumpNormal.xy + crymtNorm * (0.62 + crymtSwashLip * 0.20) + crymtWaveN * 0.72, bumpNormal.z));\n") &&
                    Replace(water, "  // Get foam = 5 alu\n  half fFoam = saturate(tex2D(foamSamplerSec, IN.baseTC.xy - vFinalNormal.xy*0.1).x);                   // 1 alu\n  fFoam += tex2D(foamSampler, IN.baseTC.wz  + vFinalNormal.xy*0.4).x;                        // 2 alu\n",
                            "  // Get foam + micro-ripple flow advection (4-layer foam computed after reflection/shadow to cut live-range temps)\n"
                            "  half2 crymtMicroN = 0;\n"
                            "  if (crymtFluidOn)\n"
                            "  {\n"
                            "    half crymtWindN = saturate(crymtWindPS * 0.11);\n"
                            "#if D3D10 && !%WAVE_DECAL\n"
                            "    float crymtMT = IN.crymtWavePos.z;\n"
                            "#else\n"
                            "    float crymtMT = crymtFlowTime;\n"
                            "#endif\n"
                            "    float2 crymtMicroBase = IN.Wave1.xy * 3.4 + float2(crymtMT * (0.020 + 0.035 * crymtWindN), -crymtMT * (0.012 + 0.024 * crymtWindN));\n"
                            "    half mp0 = frac(crymtFlowTime * 0.42);\n"
                            "    half mp1 = frac(mp0 + 0.5);\n"
                            "    half mpw = abs(mp0 * 2.0 - 1.0);\n"
                            "    float2 crymtFlowStep = clamp(crymtEffFlow, -2.5, 2.5) * 0.22;\n"
                            "    half2 mNA = FetchNormalMap(oceanBumpMapSampler, crymtMicroBase - crymtFlowStep * (mp0 - 0.5)).xy * 2.0 - 1.0;\n"
                            "    half2 mNB = FetchNormalMap(oceanBumpMapSampler, crymtMicroBase - crymtFlowStep * (mp1 - 0.5) + float2(0.37, 0.61)).xy * 2.0 - 1.0;\n"
                            "    crymtMicroN = lerp(mNA, mNB, mpw) * (lerp(0.04, 0.38, crymtWindN) * saturate((55.0 - IN.screenProj.w) * 0.02041) * saturate((normalize(IN.viewVec.xyz).z - 0.06) * 3.448));\n"
                            "    crymtMicroN *= (1.0 + saturate(length(crymtEffFlow) * 0.45 + saturate(crymtFluid.z) * 0.35) * 0.45);\n"
                            "  }\n"
                            "  half fFoam = saturate(crymtFluidOn ? tex2D(foamSamplerSec, IN.baseTC.xy - vFinalNormal.xy * 0.1).b : tex2D(foamSamplerSec, IN.baseTC.xy - vFinalNormal.xy * 0.1).x);\n"
                            "  fFoam += tex2D(foamSampler, IN.baseTC.wz + vFinalNormal.xy * 0.4).r;\n"
                            "  half crymtBubDist = 0, fBubble = 0, subAer = 0;\n"
                            "  half3 crymtFoamSpecRaw = 0;\n") &&
                    Replace(water, " \thalf softIntersect = saturate( SoftIntersectionFactor * depth ); \t\n    \n  // soften camera intersections",
                            " \thalf softIntersect = saturate( SoftIntersectionFactor * depth ); \t\n"
                            "  if (crymtFluidOn)\n"
                            "  {\n"
                            "    half crymtNormEdge = lerp(0.15, 1.0, saturate(depth * 6.25));\n"
                            "    bumpNormal.xy *= crymtNormEdge;\n"
                            "    crymtNorm *= crymtNormEdge;\n"
                            "    vFinalNormal = vVertexNormal.xyz + half3(bumpNormal.xy, 0);\n"
                            "  }\n"
                            "    \n  // soften camera intersections") &&
                    Replace(water, "  half fFresnel= GetFresnel( NdotI , 0, 5) * FresnelScale;\n",
                            "  half fFresnel= GetFresnel( NdotI , 0, 5) * FresnelScale;\n"
                            "  if (crymtFluidOn)\n"
                            "    fFresnel *= lerp(0.12, 1.0, saturate(depth * 6.25));\n") &&
                    Replace(water, "  half4 reflectColor = tex2D(envMapSamplerRefl, reflNewst);\n\n//  OUT.Color = reflectColor;",
                            "  half4 reflectColor = tex2D(envMapSamplerRefl, reflNewst);\n"
                            "  half crymtThinFlat = lerp(0.35, 1.0, saturate((depth - 0.01) * 5.882));\n"
                            "  half crymtReflFlat = lerp(0.32, 1.0, saturate((viewVec.z - 0.06) * 3.448)) * crymtThinFlat;\n"
                            "  half3 crymtReflNormal = crymtFluidOn ? normalize(half3((bumpNormal.xy + crymtNorm * 0.62 + crymtWaveN * 0.42 + crymtMicroN * 0.26) * crymtReflFlat, max(bumpNormal.z, 0.60))) : bumpNormal;\n"
                            "  reflectColor = CryMT_WaterReflection(reflectColor, viewVec, crymtReflNormal, IN.screenProj, envMapSamplerRefr, sceneDepthSampler); // CryMT\n\n//  OUT.Color = reflectColor;") &&
                    Replace(water, "  float2 refrTC = bumpNormal.xy *(0.1+ 0.1*fInsideReflection)*saturate( softIntersect*4); // Difraction amount always 0.1\n",
                            "  float2 refrTC = bumpNormal.xy *(0.1+ 0.1*fInsideReflection)*saturate( softIntersect*4); // Difraction amount always 0.1\n"
                            "  float crymtDisp = 0.15;\n"
                            "  if (crymtFluidOn)\n"
                            "  {\n"
                            "    refrTC *= saturate((depth - 0.03) * 2.703);\n"
                            "    crymtDisp = 0.07 * saturate((depth - 0.35) * 0.8);\n"
                            "  }\n"
                            "  else\n"
                            "    crymtDisp = 0.15 * saturate((depth - 0.18) * 1.389);\n") &&
                    Replace(water, " \t    float3 depthRefr = tex2D( sceneDepthSampler, refrNewst + refrTC.xy * 1.15 ).r;\n \t    depthRefr.y = tex2D( sceneDepthSampler, refrNewst + refrTC.xy ).r;\n \t    depthRefr.z = tex2D( sceneDepthSampler, refrNewst + refrTC.xy * 0.85 ).r;\n",
                            " \t    float3 depthRefr = tex2D( sceneDepthSampler, refrNewst + refrTC.xy * (1.0 + crymtDisp) ).r;\n \t    depthRefr.y = tex2D( sceneDepthSampler, refrNewst + refrTC.xy ).r;\n \t    depthRefr.z = tex2D( sceneDepthSampler, refrNewst + refrTC.xy * (1.0 - crymtDisp) ).r;\n") &&
                    Replace(water, "    refractColor.x = tex2D(envMapSamplerRefr, refrNewst + refrTC * 1.15 ).x;;\n    refractColor.y = tex2D(envMapSamplerRefr, refrNewst + refrTC ).y;\n    refractColor.z = tex2D(envMapSamplerRefr, refrNewst + refrTC * 0.85 ).z;\n",
                            "    refractColor.x = tex2D(envMapSamplerRefr, refrNewst + refrTC * (1.0 + crymtDisp) ).x;;\n    refractColor.y = tex2D(envMapSamplerRefr, refrNewst + refrTC ).y;\n    refractColor.z = tex2D(envMapSamplerRefr, refrNewst + refrTC * (1.0 - crymtDisp) ).z;\n") &&
                    Replace(water, "#if %SUN_SHINE  \n  half3 mirrorEye = ( 2 * dot( viewVec, bumpNormal) * bumpNormal - viewVec );\n  half dotSpec =  saturate(dot( mirrorEye.xyz, g_PS_SunLightDir ) * 0.5 + 0.5);\n\n  half3 vSunGlow = fFresnel*saturate(g_PS_SunLightDir.z) *( ( pow( dotSpec, 512 ) )*(fFoamGloss*1.8+0.2))* g_PS_SunColor.xyz  ;\n  vSunGlow += vSunGlow *25 *saturate(fFoamGloss-0.05)* g_PS_SunColor.xyz;\n#endif",
                            "  half crymtWsStr = 0, crymtWsFloor = 0.50, crymtFoamCover = 0;\n"
                            "  half crymtWsVis = CryMT_WaterShadow(-IN.viewVec.xyz, crymtWsStr, crymtWsFloor); // CryMT\n"
                            "  half crymtWsMod = lerp(1.0, crymtWsVis, crymtWsStr);\n"
                            "  half2 crymtSharpXY = crymtFluid.xy * (2.8 + crymtAux.x * 2.4) * (1.0 + crymtSwashLip * 0.65) / (1.0 + length(crymtFluid.xy) * 1.15);\n"
                            "  half3 crymtSpecNormal = crymtFluidOn ? normalize(half3(bumpNormal.xy * 1.25 + crymtSharpXY + crymtWaveN * 0.85 + crymtMicroN * 0.45, max(bumpNormal.z, 0.45))) : bumpNormal;\n"
                            "  if (crymtFluidOn)\n"
                            "  {\n"
                            "    half crymtOptD = min(max(depth, 0.0), 4.0);\n"
                            "    half3 crymtAbsorb = exp(-crymtOptD * half3(0.32, 0.11, 0.07));\n"
                            "    half crymtLightNorm = saturate(dot(g_PS_SkyColor.xyz + g_PS_SunColor.xyz, half3(0.333, 0.333, 0.333)) * 0.42);\n"
                            "    half3 crymtEnvTint = normalize(max(g_PS_SkyColor.xyz, half3(0.02, 0.03, 0.04)));\n"
                            "    half3 crymtDeepTint = normalize(max(refractColor, half3(0.02, 0.04, 0.05)));\n"
                            "    half3 crymtWaterHue = lerp(half3(0.12, 0.42, 0.46) * (0.55 + 0.75 * crymtEnvTint), crymtDeepTint * 0.55, 0.42 * saturate((depth - 0.6) * 0.5556));\n"
                            "    half3 crymtScatter = crymtWaterHue * crymtLightNorm;\n"
                            "    half crymtBeerW = saturate((depth - 0.02) * 5.556) * saturate((5.5 - depth) * 0.2703) * 0.65;\n"
                            "    refractColor = lerp(refractColor, refractColor * crymtAbsorb + crymtScatter * (1.0 - crymtAbsorb), crymtBeerW);\n"
                            "#if D3D10 && !%WAVE_DECAL\n"
                            "    if (depth > 0.06 && depth < 2.80)\n"
                            "    {\n"
                            "      half3 cOcSun = min(max(g_PS_SunColor.xyz, half3(0, 0, 0)), half3(1.5, 1.5, 1.5));\n"
                            "      float2 cShO = clamp(crymtEffFlow, -2.5, 2.5) * 0.35;\n"
                            "      float2 cW0 = (IN.crymtWavePos.xy - cShO * crymtFlowTime + bumpNormal.xy * 0.35) * 1.40;\n"
                            "      float2 cP1 = (IN.crymtWavePos.xy + cShO * (crymtFlowTime * 0.62) + bumpNormal.xy * 0.35) * 1.92 + float2(2.7, 1.3);\n"
                            "      float2 cW1 = float2(0.80 * cP1.x - 0.60 * cP1.y, 0.60 * cP1.x + 0.80 * cP1.y);\n"
                            "      half cN0 = sin(cW0.x * 2.1 + cos(cW0.y * 1.9)) * 0.5 + 0.5;\n"
                            "      half cN1 = cos(cW1.x * 2.3 - sin(cW1.y * 2.0)) * 0.5 + 0.5;\n"
                            "      half cI = saturate(1.0 - abs(cN0 * 2.0 - 1.0)) * saturate(1.0 - abs(cN1 * 2.0 - 1.0));\n"
                            "      half3 cCausRGB = (cI * cI * cI) * half3(1.04, 1.0, 0.96);\n"
                            "      half cOcGate = saturate((depth - 0.06) * 4.545) * saturate((2.80 - depth) * 0.4444) * saturate(g_PS_SunLightDir.z * 4.0) * crymtWsMod * (1.0 - saturate(crymtFluid.z * 1.1 + crymtFlow.z * 1.2)) * saturate((32.0 - IN.screenProj.w) * 0.03704);\n"
                            "      refractColor += refractColor * cOcSun * cCausRGB * (cOcGate * 0.24);\n"
                            "    }\n"
                            "#endif\n"
                            "  }\n"
                            "#if %SUN_SHINE  \n  half3 mirrorEye = ( 2 * dot( viewVec, crymtSpecNormal) * crymtSpecNormal - viewVec );\n  half dotSpec =  saturate(dot( mirrorEye.xyz, g_PS_SunLightDir ) * 0.5 + 0.5);\n\n  half3 vSunGlow = fFresnel*saturate(g_PS_SunLightDir.z) *( ( pow( dotSpec, 512 ) )*(fFoamGloss*1.8+0.2))* g_PS_SunColor.xyz  ;\n  vSunGlow += vSunGlow *25 *saturate(fFoamGloss-0.05)* g_PS_SunColor.xyz;\n"
                            "  if (crymtFluidOn)\n"
                            "  {\n"
                            "    half3 spDx = ddx(crymtSpecNormal);\n"
                            "    half3 spDy = ddy(crymtSpecNormal);\n"
                            "    half spVar = saturate(max(dot(spDx, spDx), dot(spDy, spDy)) * 3.0);\n"
                            "    vSunGlow += fFresnel * saturate(g_PS_SunLightDir.z) * pow(dotSpec, lerp(96.0, 24.0, spVar)) * (0.35 + crymtAux.x * 0.8) * min(g_PS_SunColor.xyz, half3(4.0, 4.0, 4.0));\n"
                            "    vSunGlow /= (1.0 + spVar * 3.5 + vSunGlow * 0.08);\n"
                            "  }\n#endif") &&
                    Replace(water, "    final += (g_PS_SkyColor.xyz + g_PS_SunColor.xyz )  * cFoamFinal ; // 2 alu\n",
                            "    half crymtViewGrazing = saturate((viewVec.z - 0.08) * 2.941);\n"
                            "    half crymtNearBub = saturate((12.0 - IN.screenProj.w) * 0.1) * crymtViewGrazing;\n"
                            "    crymtBubDist = saturate((34.0 - IN.screenProj.w) * 0.03448);\n"
                            "#if D3D10 && !%WAVE_DECAL\n"
                            "    half crymtWaveCrest = IN.crymtWaveA.z * crymtWaveOn;\n"
                            "    half crymtWaveFront = IN.crymtWaveA.w * crymtWaveOn;\n"
                            "    half crymtSwashVelPS = IN.crymtWaveB.x * crymtWaveOn;\n"
                            "    half crymtRollerBasePS = IN.crymtWaveB.y * crymtWaveOn;\n"
                            "    half crymtSwashCollidePS = IN.crymtWaveB.z * crymtWaveOn;\n"
                            "    half crymtCurlBoostPS = IN.crymtWaveB.w * crymtWaveOn;\n"
                            "    float2 crymtWPfoam = IN.crymtWavePos.xy;\n"
                            "#else\n"
                            "    half crymtWaveCrest = 0, crymtWaveFront = 0, crymtSwashVelPS = 0, crymtRollerBasePS = 0, crymtSwashCollidePS = 0, crymtCurlBoostPS = 0;\n"
                            "    float2 crymtWPfoam = CryMT_WaterWorldXY(-IN.viewVec.xyz);\n"
                            "#endif\n"
                            "    half crymtTrailRaw = max(crymtFluid.z, 0.0);\n"
                            "    half crymtCoreRaw = max(crymtFlow.z + crymtAux.x * 0.14, 0.0);\n"
                            "    half crymtDiv = crymtSdfPS.w;\n"
                            "    half crymtStretch = saturate(crymtDiv * 0.45);\n"
                            "    half crymtConv = saturate(-crymtDiv * 0.55 + crymtSwashCollidePS * 0.85);\n"
                            "    half crymtBackwash = 0;\n"
                            "#if D3D10 && !%WAVE_DECAL\n"
                            "    {\n"
                            "      half bwDepthIn = saturate((depth - 0.002) * 80.0);\n"
                            "      half crymtBackSpd = saturate(max(-dot(crymtEffFlow, crymtShoreDirPS) * 0.65, saturate((-crymtSwashVelPS - 0.08) * 0.85)));\n"
                            "      half crymtBackFall = saturate((0.55 - crymtSwashVelPS) * 1.111) * saturate((0.24 - depth) * 4.545) * bwDepthIn;\n"
                            "      half crymtThinEdge = saturate((0.18 - depth) * 5.952) * bwDepthIn * saturate((2.5 - crymtAux.w) * 0.2);\n"
                            "      crymtBackSpd = saturate(max(crymtBackSpd, max(crymtBackFall * 0.78, crymtThinEdge * 0.65)));\n"
                            "      crymtBackwash = crymtBackSpd * saturate((3.5 - crymtAux.w) * 0.2) * IN.crymtShore.z * saturate((24.0 - IN.screenProj.w) * 0.05) * (1.0 - saturate(crymtSwashCollidePS * 1.4));\n"
                            "      if (!crymtFluidOn || dot(crymtShoreDirPS, crymtShoreDirPS) <= 1e-4)\n"
                            "        crymtBackwash = 0;\n"
                            "    }\n"
                            "#endif\n"
                            "    half fLarge = 0, mainR = 0, mainA = 0, subParH = 0;\n"
                            "    half2 mainN = 0, bubN = 0;\n"
                            "    if (crymtFluidOn)\n"
                            "    {\n"
                            "      float2 waveUvOff = bumpNormal.xy * 0.085 + crymtWaveN * 0.065;\n"
                            "      float2 uvMain = crymtWPfoam * 0.31 + waveUvOff;\n"
                            "      float2 duxM = ddx(uvMain), duyM = ddy(uvMain);\n"
                            "      float2 uvMacro = float2(crymtWPfoam.x * 0.7986 - crymtWPfoam.y * 0.6018, crymtWPfoam.x * 0.6018 + crymtWPfoam.y * 0.7986) * 0.045;\n"
                            "      float2 uvBub = crymtWPfoam * 1.05 + waveUvOff * 1.8;\n"
                            "      float2 duxB = ddx(uvBub) * 1.25, duyB = ddy(uvBub) * 1.25;\n"
                            "      half crymtFlowOn = saturate((dot(crymtEffFlow, crymtEffFlow) + crymtFluid.z * 0.05 - 0.0002) * 67.57);\n"
                            "      float2 crymtFlowClamped = clamp(crymtEffFlow, -2.2, 2.2) * crymtFlowOn;\n"
                            "      float2 flowVec = crymtFlowClamped - crymtShoreDirPS * (crymtBackwash * 0.55);\n"
                            "      float flowLen = length(flowVec);\n"
                            "      if (flowLen > 1.5)\n"
                            "        flowVec *= (1.5 / flowLen);\n"
                            "      float2 flowMain = -flowVec * 0.28;\n"
                            "      float2 flowMacro = -float2(crymtFlowClamped.x * 0.7986 - crymtFlowClamped.y * 0.6018, crymtFlowClamped.x * 0.6018 + crymtFlowClamped.y * 0.7986) * 0.026;\n"
                            "      float2 flowBub = -flowVec * 0.42;\n"
                            "      half pm0 = frac(crymtFlowTime * 0.24);\n"
                            "      half pm1 = frac(pm0 + 0.5);\n"
                            "      half pmw = abs(pm0 * 2.0 - 1.0);\n"
                            "      half la = tex2D(foamSamplerSec, uvMacro + flowMacro * (pm0 - 0.5)).b;\n"
                            "      half lb = tex2D(foamSamplerSec, uvMacro + flowMacro * (pm1 - 0.5)).b;\n"
                            "      fLarge = lerp(la, lb, pmw);\n"
                            "      float2 macroWarp = float2(fLarge - 0.5, 0.5 - fLarge) * 0.055;\n"
                            "      half4 mA = CryMT_FoamStoch3(foamSampler, uvMain + macroWarp + flowMain * (pm0 - 0.5), duxM, duyM);\n"
                            "      half4 mB = CryMT_FoamStoch3(foamSampler, uvMain + macroWarp + flowMain * (pm1 - 0.5), duxM, duyM);\n"
                            "      half invPh = rsqrt(pmw * pmw + (1.0 - pmw) * (1.0 - pmw));\n"
                            "      half4 mainMix = lerp(mA, mB, pmw);\n"
                            "      mainMix.r = saturate(0.5 + (mainMix.r - 0.5) * invPh);\n"
                            "      mainMix.a = saturate(0.42 + (mainMix.a - 0.42) * invPh);\n"
                            "      mainMix.gb = saturate(0.5 + (mainMix.gb - 0.5) * lerp(1.0, invPh, 0.65));\n"
                            "      float2 parOff = -viewVec.xy * (0.045 / max(viewVec.z, 0.35));\n"
                            "      subParH = tex2Dgrad(foamSampler, uvMain + macroWarp + parOff + flowMain * (pm0 - 0.5), duxM, duyM).a;\n"
                            "      half4 bubS = half4(0.5, 0.5, 0.5, 0.5);\n"
                            "      if (crymtBubDist > 0.01)\n"
                            "      {\n"
                            "        half pf0 = frac(crymtFlowTime * 0.34 + 0.23);\n"
                            "        half pf1 = frac(pf0 + 0.5);\n"
                            "        half pfw = abs(pf0 * 2.0 - 1.0);\n"
                            "        half4 bA = tex2Dgrad(foamSamplerSec, uvBub + flowBub * (pf0 - 0.5), duxB, duyB);\n"
                            "        half4 bB = tex2Dgrad(foamSamplerSec, uvBub + flowBub * (pf1 - 0.5) + float2(0.37, 0.61), duxB, duyB);\n"
                            "        bubS = lerp(bA, bB, pfw);\n"
                            "      }\n"
                            "      mainR = mainMix.r;\n"
                            "      mainA = mainMix.a;\n"
                            "      mainN = mainMix.gb * 2.0 - 1.0;\n"
                            "      bubN = (bubS.rg * 2.0 - 1.0) * crymtNearBub;\n"
                            "      fBubble = lerp(bubS.a, max(bubS.a, bubS.b), saturate((IN.screenProj.w - 10.0) * 0.05556) * 0.55);\n"
                            "      half crymtSunLum = dot(g_PS_SunColor.xyz, half3(0.299, 0.587, 0.114));\n"
                            "      half crymtDayW = saturate((crymtSunLum - 0.25) * 1.053);\n"
                            "      half crymtBackLit = pow(saturate(dot(-viewVec, normalize(g_PS_SunLightDir.xyz + crymtSpecNormal * 0.50))), 3.0);\n"
                            "      half crymtCurlBoost = crymtCurlBoostPS * IN.crymtShore.z;\n"
                            "      half crymtShallowSssW = saturate((depth - 0.06) * 5.556) * saturate((0.95 - depth) * 1.667) * saturate(1.0 - (crymtFluid.z + crymtFlow.z) * 0.85);\n"
                            "      half crymtCrestThin = saturate((max(crymtFluid.w, 0.0) + crymtAux.x * 0.24 + crymtWaveCrest * 0.14 + crymtWaveFront * 0.61 + crymtCurlBoost * 0.35 - 0.05) * 4.348) * saturate((depth - 0.06) * 3.846);\n"
                            "      half3 crymtSssSun = min(g_PS_SunColor.xyz, half3(2.0, 2.0, 2.0));\n"
                            "      half3 crymtSssEnv = normalize(max(g_PS_SkyColor.xyz, half3(0.02, 0.03, 0.04)));\n"
                            "      half3 crymtSssBaseHue = lerp(half3(0.09, 0.44, 0.46), half3(0.04, 0.62, 0.48), saturate(crymtWaveFront + crymtCurlBoost * 0.65));\n"
                            "      crymtSssBaseHue = lerp(crymtSssBaseHue, half3(0.18, 0.58, 0.42), crymtShallowSssW * 0.72);\n"
                            "      half3 crymtSssHue = crymtSssBaseHue * (0.45 + 0.55 * crymtSssEnv);\n"
                            "      half3 crymtSss = crymtSssHue * crymtSssSun * lerp(0.14, 1.0, crymtDayW) * lerp(0.18, 1.0, crymtWsMod) * saturate(g_PS_SunLightDir.z * 3.0) * (1.0 + crymtShallowSssW * 0.25);\n"
                            "      final.xyz += crymtSss * crymtCrestThin * (0.08 + 0.72 * crymtBackLit + 0.45 * crymtWaveFront * crymtBackLit + 0.42 * crymtCurlBoost * crymtBackLit);\n"
                            "    }\n"
                            "    half crymtSurfShade = lerp(lerp(0.62, 0.86, fFresnel), 1.0, lerp(1.0, crymtWsVis, crymtWsStr * 0.72));\n"
                            "    crymtSurfShade = lerp(1.0, crymtSurfShade, saturate(depth * 8.3333));\n"
                            "    final.xyz *= crymtSurfShade;\n"
                            "    half crymtRollerAmt = 0;\n"
                            "    half crymtFarShoreFoam = 0;\n"
                            "#if D3D10 && !%WAVE_DECAL\n"
                            "    crymtRollerAmt = crymtRollerBasePS * IN.crymtShore.z;\n"
                            "    if (crymtFluidOn)\n"
                            "    {\n"
                            "      half crymtFarOut = (1.0 - IN.crymtShore.z) * saturate((220.0 - IN.screenProj.w) * 0.01);\n"
                            "      if (crymtFarOut > 0.005 && depth > 0.002 && depth < 0.38)\n"
                            "      {\n"
                            "        float crymtFarPh = sin(depth * -5.0 - crymtFlowTime * 1.8 + fLarge * 2.4);\n"
                            "        half crymtFarLine = saturate((0.16 - depth) * 6.897) * saturate(depth * 125.0) * (0.55 + 0.45 * saturate(crymtFarPh));\n"
                            "        half crymtFarWash = saturate((0.36 - depth) * 3.571) * saturate((depth - 0.01) * 16.67) * saturate((crymtFarPh - 0.15) * 1.429) * 0.65;\n"
                            "        crymtFarShoreFoam = crymtFarOut * max(crymtFarLine, crymtFarWash) * 0.82;\n"
                            "      }\n"
                            "    }\n"
                            "#endif\n"
                            "    half crymtCapMask = saturate((fLarge * 0.62 + mainR * 0.48 - 0.28) * 2.0);\n"
                            "    half crymtCrestDens = crymtWaveFront * saturate((crymtWaveCrest - 0.24) * 2.083) * (0.45 + 0.48 * crymtCapMask);\n"
                            "    half swashFrontLip = 0;\n"
                            "    half behindLipClear = 0;\n"
                            "#if D3D10 && !%WAVE_DECAL\n"
                            "    if (crymtFluidOn && crymtSwashVelPS > 0.05)\n"
                            "    {\n"
                            "      half lipAdv = saturate((crymtSwashVelPS - 0.05) * 3.704) * IN.crymtShore.z;\n"
                            "      half lipShore = saturate((crymtAux.w + 3.0) * 0.5556) * saturate((2.0 - crymtAux.w) * 0.5882);\n"
                            "      half lipDepth = saturate((depth - 0.0015) * 80.0) * saturate((0.075 - depth) * 22.22);\n"
                            "      swashFrontLip = lipDepth * lipShore * lipAdv * lerp(0.55, 1.15, saturate((fLarge * 0.55 + mainR * 0.45 - 0.18) * 1.852));\n"
                            "      behindLipClear = saturate((depth - 0.065) * 15.38) * saturate((0.32 - depth) * 7.143) * lipShore * lipAdv;\n"
                            "    }\n"
                            "#endif\n"
                            "    half trailEff = crymtTrailRaw * (1.0 - behindLipClear * 0.42);\n"
                            "    half bubbleZone = saturate(max(crymtRollerAmt * 1.15 + crymtCrestDens * 0.95 + swashFrontLip * 0.90 + crymtCoreRaw * 0.72, saturate(1.2 - crymtSdfPS.z) * saturate(crymtCoreRaw + crymtCrestDens + 0.25)) * crymtBubDist);\n"
                            "    half swirlZone = saturate(trailEff * 0.95 + crymtBackwash * 0.85 + behindLipClear * 0.55) * (1.0 - bubbleZone * 0.65);\n"
                            "    half zoneMix = bubbleZone / max(bubbleZone + swirlZone + 1e-4, 1e-4);\n"
                            "    half foamDens = clamp(trailEff * 0.78 + crymtCoreRaw * 0.95 + crymtRollerAmt * 1.05 + crymtCrestDens + crymtFarShoreFoam * 0.90 + swashFrontLip * 0.85 + crymtConv * 0.12 - crymtStretch * 0.06, 0.0, 1.25);\n"
                            "    half foamD = saturate(foamDens);\n"
                            "    half swirlH = lerp(mainR, mainA, saturate((1.0 - foamD) * 0.35 + swirlZone * 0.25));\n"
                            "    half bubH = saturate(fBubble * 0.92 + mainA * 0.14);\n"
                            "    half localDetailW = saturate(max(bubbleZone, saturate((1.4 - crymtSdfPS.z) * 0.8696) * crymtBubDist));\n"
                            "    half baseH = lerp(swirlH, bubH, zoneMix * localDetailW);\n"
                            "    half distSoft = saturate((IN.screenProj.w - 45.0) * 0.01053);\n"
                            "    half foamHeight = saturate(baseH * lerp(0.62, 1.22, fLarge) + (fLarge - 0.5) * 0.16);\n"
                            "    foamHeight = lerp(foamHeight, 0.5, distSoft * 0.28);\n"
                            "    half subHeight = saturate(lerp(foamHeight, subParH * lerp(0.68, 1.20, fLarge), 0.65));\n"
                            "    half foamThr = lerp(0.88, 0.06, foamD);\n"
                            "    half foamEdge = lerp(0.065, 0.14, foamD) + distSoft * 0.06;\n"
                            "    half subThr = max(foamThr - 0.14, 0.02);\n"
                            "    half depthSoftFade = saturate((depth - 0.0015) * 222.2);\n"
                            "    half foamVis = saturate((foamD - 0.02) * 9.091) * depthSoftFade;\n"
                            "    half invEdge = 0.5 / max(foamEdge, 1e-3);\n"
                            "    half stSub = saturate((subHeight - subThr) * (invEdge * 0.5556) + 0.5);\n"
                            "    half foamSubMask = stSub * stSub * (3.0 - 2.0 * stSub) * foamVis;\n"
                            "    half stTop = saturate((foamHeight - foamThr) * invEdge + 0.5);\n"
                            "    half foamTopMask = stTop * stTop * (3.0 - 2.0 * stTop) * foamVis;\n"
                            "    half edgeFringe = (1.0 - saturate((foamD - 0.45) * 2.857)) * crymtNearBub;\n"
                            "    foamTopMask *= lerp(1.0, saturate((fBubble + foamHeight * 0.55 - 0.04) * 2.632), edgeFringe * 0.35);\n"
                            "    foamTopMask = saturate(max(foamTopMask, crymtFarShoreFoam * saturate((foamHeight - 0.28) * 2.703)));\n"
                            "    crymtFoamCover = saturate(max(foamTopMask, foamSubMask * 0.45));\n"
                            "    half crymtDenseFoam = saturate(foamTopMask * saturate((foamD - 0.45) * 2.5));\n"
                            "    half mainNW = lerp(0.85, 0.32, zoneMix) * (0.85 + 0.45 * crymtDenseFoam);\n"
                            "    half bubNW = lerp(0.35, 1.35, zoneMix) * (0.70 + 0.45 * bubbleZone);\n"
                            "    half3 crymtFoamN = normalize(half3(crymtWaveN * 0.95 + crymtNorm * 0.32 + mainN * mainNW + bubN * bubNW, 1.0));\n"
                            "    half rawNdotL = dot(crymtFoamN, g_PS_SunLightDir.xyz);\n"
                            "    half crymtFoamNdotL = saturate(rawNdotL * 0.78 + 0.22);\n"
                            "    half crymtLitCrest = saturate((rawNdotL - 0.20) * 1.429) * saturate((foamHeight - 0.35) * 1.887);\n"
                            "    half creaseDepth = saturate((foamHeight - 0.08) * 1.429) * (0.68 + 0.32 * crymtFoamN.z);\n"
                            "    half3 coolTint = lerp(half3(0.74, 0.89, 0.96), half3(0.96, 0.98, 1.00), creaseDepth);\n"
                            "    half3 warmSunTint = lerp(half3(0.95, 0.97, 1.00), half3(1.04, 1.01, 0.96), crymtLitCrest);\n"
                            "    half crymtRimA = saturate(1.0 - abs(dot(viewVec, crymtFoamN)));\n"
                            "    half crymtRimGlow = crymtRimA * crymtRimA * crymtFoamNdotL * crymtDenseFoam * 0.16;\n"
                            "    half3 crymtFoamSun = min(g_PS_SunColor.xyz, half3(2.0, 2.0, 2.0)) * saturate(g_PS_SunLightDir.z * 2.5);\n"
                            "    half3 crymtFoamLit = g_PS_SkyColor.xyz * coolTint * (0.58 * lerp(0.55, 1.0, creaseDepth)) + crymtFoamSun * warmSunTint * crymtWsMod * (crymtFoamNdotL * 0.72 + crymtRimGlow);\n"
                            "    half3 crymtHalfV = normalize(viewVec + g_PS_SunLightDir.xyz);\n"
                            "    half3 fNDx = ddx(crymtFoamN), fNDy = ddy(crymtFoamN);\n"
                            "    half foamVar = saturate(max(dot(fNDx, fNDx), dot(fNDy, fNDy)) * 2.5);\n"
                            "    half wetExp = lerp(28.0, 8.0, foamVar);\n"
                            "    half wetPow = pow(saturate(dot(crymtHalfV, crymtFoamN)), wetExp);\n"
                            "    half wetSheen = wetPow / (1.0 + foamVar * 2.2) * foamTopMask * lerp(0.28, 0.55, crymtDenseFoam);\n"
                            "    half bubSpark = (wetPow * wetPow) / (1.0 + foamVar * 4.5) * saturate((fBubble - 0.16) * 1.786) * lerp(0.35, 1.0, bubbleZone) * crymtNearBub * saturate(crymtFoamCover * (3.5 - 2.5 * crymtFoamCover));\n"
                            "    half3 rawFoamSpec = (crymtFoamSun * 2.0) * (wetSheen * 0.22 + bubSpark * 0.85);\n"
                            "    crymtFoamSpecRaw = rawFoamSpec / (1.0 + rawFoamSpec * 0.14);\n"
                            "    half3 crymtSubLit = lerp(crymtFoamLit, crymtFoamLit * half3(0.76, 0.92, 0.96), 0.55);\n"
                            "    half crymtStockFoamW = 1.0;\n"
                            "#if D3D10 && !%WAVE_DECAL\n"
                            "    if (crymtFluidOn)\n"
                            "      crymtStockFoamW = 0.0;\n"
                            "#endif\n"
                            "    final += (g_PS_SkyColor.xyz + g_PS_SunColor.xyz * crymtWsMod) * cFoamFinal * crymtStockFoamW; // CryMT\n"
                            "    subAer = saturate(foamSubMask * 0.55 + crymtDenseFoam * 0.45);\n"
                            "    half3 aerLight = g_PS_SkyColor.xyz * 0.55 + crymtFoamSun * (0.28 + 0.32 * crymtFoamNdotL) * crymtWsMod;\n"
                            "    refractColor = lerp(refractColor, lerp(refractColor, half3(0.45, 0.82, 0.86) * aerLight, 0.65), subAer * 0.48);\n"
                            "    refractColor *= (1.0 - crymtDenseFoam * 0.24);\n"
                            "    final.xyz = lerp(final.xyz, refractColor * crymtSurfShade, subAer * saturate(fFresnel * 1.15) * 0.72);\n"
                            "    final.xyz *= (1.0 - crymtDenseFoam * saturate((0.85 - depth) * 1.299) * 0.18);\n"
                            "    final.xyz = lerp(final.xyz, crymtSubLit, foamSubMask * lerp(0.28, 0.38, foamD));\n"
                            "    final.xyz = lerp(final.xyz, crymtFoamLit, foamTopMask * lerp(0.84, 0.95, crymtDenseFoam)); // CryMT 3D-lit two-layer foam\n") &&
                    Replace(water, "  final.xyz += vSunGlow.xyz * fShadowOccl * SunMultiplier; \n",
                            "  if (max(vSunGlow.r, max(vSunGlow.g, vSunGlow.b)) > 1e-4)\n"
                            "    fShadowOccl *= CryMT_WaterSunVis(IN.screenProj, g_PS_SunLightDir) * crymtWsMod; // CryMT: sun occluded by terrain/objects\n"
                            "  half crymtRimShadow = fShadowOccl;\n"
                            "  fShadowOccl *= (1.0 - saturate(crymtFoamCover * 0.92 + subAer * 0.35)); // CryMT mute specular under foam\n"
                            "  final.xyz += vSunGlow.xyz * fShadowOccl * SunMultiplier + crymtFoamSpecRaw * crymtRimShadow; \n"
                            "  half crymtDbgW = 0.78 * step(0.001, crymtFadePS);\n"
                            "  if (crymtFluidDbg >= 2.5 && crymtFluidDbg < 3.5)\n"
                            "    final.xyz = lerp(final.xyz, half3(saturate(crymtFluid.w * 0.9), saturate((crymtFluid.w - crymtFlow.w) * 2.0), saturate(crymtFlow.w * 0.9)), crymtDbgW); // CryMT dbg obstacles\n"
                            "  else if (crymtFluidDbg >= 3.5 && crymtFluidDbg < 4.5)\n"
                            "  {\n"
                            "    half3 crymtDbgWave = half3(saturate(crymtFluid.w * 1.8), saturate(length(crymtFlow.xy) * 0.6), saturate(-crymtFluid.w * 1.8)) + saturate(crymtAux.x) * half3(0.75, 0.70, 0.45);\n"
                            "    final.xyz = lerp(final.xyz, crymtDbgWave, crymtDbgW); // CryMT dbg waves/flow/collision\n"
                            "  }\n"
                            "  else if (crymtFluidDbg >= 4.5)\n"
                            "    final.xyz = lerp(final.xyz, half3(saturate(crymtFlow.z * 2.2), saturate((crymtFluid.z + crymtFlow.z) * 1.4), saturate(crymtFluid.z * 2.2)), crymtDbgW); // CryMT dbg foam\n") &&
                    Replace(water, "  final.xyz = lerp( refractColor, final.xyz, softIntersect * saturate(IN.screenProj.w));",
                            "  half crymtShallowPow = pow(saturate(depth * (1.0 / 0.18)), 1.35);\n"
                            "  half crymtSoftEdge = softIntersect * crymtShallowPow;\n"
                            "  half crymtEdgeAlpha = max(crymtSoftEdge, crymtFoamCover * saturate((depth - 0.003) * 23.81));\n"
                            "  final.xyz = lerp( refractColor, final.xyz, crymtEdgeAlpha * saturate(IN.screenProj.w));") &&
                    // Interactive shallow-water caustics driven by CryMT_WaterFluid + advected UV + WaterShadow (CommonCausticsPass.cfi).
                    Replace(causticsPass, "sampler2D wavesSampler = sampler_state\n",
                            std::string(kWaterFluidDecl) + kWaterShadowDecl + "sampler2D wavesSampler = sampler_state\n") &&
                    Replace(causticsPass, "  OUT.vSunTS.w = 1;//fHighlightAtten;\n",
                            "  OUT.vSunTS.w = 1;//fHighlightAtten;\n"
                            "  OUT.vPosition.xyz -= g_VS_WorldViewPos.xyz; // CryMT posFromEye for interactive caustics\n") &&
                    Replace(causticsPass, "  float2 wave = FetchNormalMap( wavesSampler, IN.waveTC.xy).xy;                                                \n"
                                          "  wave.xy += FetchNormalMap( wavesSampler, IN.waveTC.wz).xy;                                                 // 1 alu\n  \n"
                                          "  // put in normalized range (with constant scale)\n"
                                          "  wave.xy = wave.xy*0.04 - 0.04;                                                                    // 1 alu\n  \n"
                                          "  half3 causticMapR = 1.0;\n\n"
                                          "  causticMapR.xy = FetchNormalMap( wavesSampler, IN.causticTC0.xy + wave.xy);     // 1 tex + 2 alu\n"
                                          "  causticMapR.xy += FetchNormalMap( wavesSampler, IN.causticTC0.wz + wave.xy).xy;     // 1 tex + 3 alu\n  \n"
                                          "  half2 causticHighFreq = 0;\n"
                                          "  causticHighFreq = FetchNormalMap( wavesSampler, IN.causticTC1.xy + wave.xy ).xy;   // 1 tex  + 1 alu\n"
                                          "  causticHighFreq += FetchNormalMap( wavesSampler, IN.causticTC1.wz + wave.xy ).xy;   // 1 tex  + 2 alu\n",
                            "  half crymtCDbg = 0, crymtCTime = 0;\n"
                            "  half4 crymtCF = CryMT_WaterFluid(IN.vPosition.xyz, crymtCDbg);\n"
                            "  half4 crymtCFlow = CryMT_WaterFluidFlow(IN.vPosition.xyz, crymtCTime);\n"
                            "  half4 crymtCAux = CryMT_WaterFluidAux(IN.vPosition.xyz);\n"
                            "  float2 wave = 0;\n"
                            "  half3 causticMapR = 1.0;\n"
                            "  half2 causticHighFreq = 0;\n"
                            "  if (crymtCDbg > 0.5 && crymtCDbg < 2.5 && dot(crymtCFlow.xy, crymtCFlow.xy) > 0.0004)\n"
                            "  {\n"
                            "    float2 crymtCVel = -crymtCFlow.xy * 0.055;\n"
                            "    float cp0 = frac(crymtCTime * 0.35);\n"
                            "    float cp1 = frac(cp0 + 0.5);\n"
                            "    half cpw = abs(cp0 * 2.0 - 1.0);\n"
                            "    float2 crymtAdv0 = crymtCVel * (cp0 - 0.5);\n"
                            "    float2 crymtAdv1 = crymtCVel * (cp1 - 0.5);\n"
                            "    float2 w0 = FetchNormalMap( wavesSampler, IN.waveTC.xy + crymtAdv0).xy + FetchNormalMap( wavesSampler, IN.waveTC.wz + crymtAdv0).xy;\n"
                            "    float2 w1 = FetchNormalMap( wavesSampler, IN.waveTC.xy + crymtAdv1).xy + FetchNormalMap( wavesSampler, IN.waveTC.wz + crymtAdv1).xy;\n"
                            "    wave.xy = lerp(w0, w1, cpw) * 0.04 - 0.04;\n"
                            "    half2 c0 = FetchNormalMap( wavesSampler, IN.causticTC0.xy + wave.xy + crymtAdv0) + FetchNormalMap( wavesSampler, IN.causticTC0.wz + wave.xy + crymtAdv0).xy;\n"
                            "    half2 c1 = FetchNormalMap( wavesSampler, IN.causticTC0.xy + wave.xy + crymtAdv1) + FetchNormalMap( wavesSampler, IN.causticTC0.wz + wave.xy + crymtAdv1).xy;\n"
                            "    causticMapR.xy = lerp(c0, c1, cpw);\n"
                            "    half2 h0 = FetchNormalMap( wavesSampler, IN.causticTC1.xy + wave.xy + crymtAdv0 * 2.0 ).xy + FetchNormalMap( wavesSampler, IN.causticTC1.wz + wave.xy + crymtAdv0 * 2.0 ).xy;\n"
                            "    half2 h1 = FetchNormalMap( wavesSampler, IN.causticTC1.xy + wave.xy + crymtAdv1 * 2.0 ).xy + FetchNormalMap( wavesSampler, IN.causticTC1.wz + wave.xy + crymtAdv1 * 2.0 ).xy;\n"
                            "    causticHighFreq = lerp(h0, h1, cpw);\n"
                            "  }\n"
                            "  else\n"
                            "  {\n"
                            "    wave.xy = FetchNormalMap( wavesSampler, IN.waveTC.xy).xy;\n"
                            "    wave.xy += FetchNormalMap( wavesSampler, IN.waveTC.wz).xy;\n"
                            "    wave.xy = wave.xy*0.04 - 0.04;\n"
                            "    causticMapR.xy = FetchNormalMap( wavesSampler, IN.causticTC0.xy + wave.xy);\n"
                            "    causticMapR.xy += FetchNormalMap( wavesSampler, IN.causticTC0.wz + wave.xy).xy;\n"
                            "    causticHighFreq = FetchNormalMap( wavesSampler, IN.causticTC1.xy + wave.xy ).xy;\n"
                            "    causticHighFreq += FetchNormalMap( wavesSampler, IN.causticTC1.wz + wave.xy ).xy;\n"
                            "  }\n") &&
                    Replace(causticsPass, "  causticMapR.xy = ( causticMapR.xy + bumpColor.xy * 0.25) ;     // just perturb xy, saves about 5 alu\n",
                            "  causticMapR.xy = ( causticMapR.xy + bumpColor.xy * 0.25) ;     // just perturb xy, saves about 5 alu\n"
                            "  if (crymtCDbg > 0.5 && crymtCDbg < 2.5)\n"
                            "    causticMapR.xy += crymtCF.xy * 1.5; // CryMT interactive caustics\n") &&
                    Replace(causticsPass, "  OUT.Color.xyz *= CausticParams.y;\n",
                            "  OUT.Color.xyz *= CausticParams.y;\n"
                            "  {\n"
                            "    half crymtCWsStr = 0, crymtCWsFl = 0.34;\n"
                            "    half crymtCWsVis = CryMT_WaterShadow(IN.vPosition.xyz, crymtCWsStr, crymtCWsFl);\n"
                            "    OUT.Color.xyz *= lerp(1.0, lerp(0.12, 1.0, crymtCWsVis), crymtCWsStr);\n"
                            "    OUT.Color *= smoothstep(55.0, 20.0, length(IN.vPosition.xyz)) * smoothstep(0.05, 0.25, g_PS_SunLightDir.z);\n"
                            "    if (crymtCDbg > 0.5 && crymtCDbg < 2.5)\n"
                            "    {\n"
                            "      half crymtCFade = CryMT_WaterFluidFade(IN.vPosition.xyz);\n"
                            "      half crymtFocus = clamp(1.0 + crymtCF.w * 2.2 + crymtCAux.x * 0.85 - length(crymtCF.xy) * 0.35, 0.55, 1.95);\n"
                            "      OUT.Color *= lerp(1.0, smoothstep(0.02, 0.25, crymtCAux.z) * crymtFocus, crymtCFade) * saturate(1.0 - (crymtCF.z + crymtCFlow.z) * 0.85);\n"
                            "    }\n"
                            "  }\n") &&
                    // Wet glossy receding sand band along shoreline in Terrain.cfx (TerrainPS & TerrainLayerPS).
                    Replace(terrain, "sampler2D baseMapSampler = sampler_state\n",
                            std::string(kRiverWetDecl) + kWaterFluidDecl + kWetEnvDecl + "sampler2D baseMapSampler = sampler_state\n") &&
                    Replace(terrain, "  float4 vNormal    : TEXCOORDN; // w contain baked shadows fading\n",
                            "  float4 vNormal    : TEXCOORDN; // w contain baked shadows fading\n"
                            "  float3 crymtRelPos : TEXCOORDN; // CryMT world pos minus eye\n") &&
                    Replace(terrain, "  OUT.vNormal.xyz = vertPassPos.Normal.xyz;\n",
                            "  OUT.vNormal.xyz = vertPassPos.Normal.xyz;\n"
                            "  OUT.crymtRelPos = vertPassPos.WorldPos.xyz - g_VS_WorldViewPos.xyz;\n") &&
                    Replace(terrain, "  // material color is offseted from base\n"
                                     "  pPass.cDiffuseMap.xyz = max(0, baseColor.xyz + (pPass.cDiffuseMap-0.5f) * DetailTextureStrength);\n",
                            "  // material color is offseted from base\n"
                            "  pPass.cDiffuseMap.xyz = max(0, baseColor.xyz + (pPass.cDiffuseMap-0.5f) * DetailTextureStrength);\n"
                            "  half4 crymtWetAuxB = CryMT_WaterFluidAux(pPass.IN.vView.xyz);\n"
                            "  half crymtWetActB = 0;\n"
                            "  float crymtOceanRelZB = CryMT_WaterOceanRelZ(crymtWetActB);\n"
                            "  float crymtHAboveB = pPass.IN.vView.z - crymtOceanRelZB;\n"
                            "  float crymtDepthB = -crymtHAboveB;\n"
                            "  float crymtDistB = length(pPass.IN.vView.xyz);\n"
                            "  half crymtWetFadeB = CryMT_WaterWetFade(pPass.IN.vView.xyz);\n"
                            "  float crymtSDB = lerp(-crymtHAboveB / 0.14, crymtWetAuxB.w, crymtWetFadeB);\n"
                            "  CryMT_SwashEval crymtSwB = CryMT_EvalSwash(pPass.IN.vView.xyz, crymtSDB, 24.0, 0.0, 0);\n"
                            "  half crymtDistFadeB = smoothstep(240.0, 120.0, crymtDistB) * crymtWetActB;\n"
                            "  half crymtSlopeB = smoothstep(0.62, 0.88, pPass.IN.vNormal.z);\n"
                            "  half crymtUnderFadeB = smoothstep(2.60, 0.25, crymtDepthB) * lerp(1.0, 0.68, smoothstep(0.0, 0.35, crymtDepthB));\n"
                            "  half crymtSimDarkB = smoothstep(0.04, 0.52, crymtWetAuxB.y);\n"
                            "  half crymtLumB = dot(pPass.cDiffuseMap.rgb, half3(0.3, 0.59, 0.11));\n"
                            "  half crymtNVarB = length(pPass.vNormal.xy - pPass.IN.vNormal.xy);\n"
                            "  half crymtMicroHB = saturate(crymtLumB * 1.15 - crymtNVarB * 0.35 + 0.12);\n"
                            "  half crymtPoreShiftB = lerp(0.18, -0.10, crymtMicroHB);\n"
                            "  half crymtOcDarkB = saturate(lerp(crymtSwB.wetDark, crymtSimDarkB, crymtWetFadeB) + crymtPoreShiftB * 0.18) * crymtDistFadeB * crymtUnderFadeB * crymtSlopeB;\n"
                            "  half crymtRivDarkB = 0;\n"
                            "#if D3D10\n"
                            "  CryMT_RiverWet crymtRwB = CryMT_RiverWetInfo(pPass.IN.vView.xyz);\n"
                            "  if (crymtRwB.edge > 0.005)\n"
                            "  {\n"
                            "    float crymtRivSurfB = crymtRwB.localRelZ + clamp(crymtRwB.riverEta, -0.20, 0.35);\n"
                            "    float crymtHAboveRB = pPass.IN.vView.z - crymtRivSurfB;\n"
                            "    float crymtNEdgeRB = (CryMT_WaterWetNoise(pPass.IN.vView.xyz * 0.45) - 0.5) * 0.08;\n"
                            "    float crymtMaxRHB = lerp(0.16, 0.38, saturate(crymtRwB.wetMask + length(crymtRwB.riverFlow) * 0.25)) + crymtNEdgeRB + crymtPoreShiftB * 0.05;\n"
                            "    half crymtChanRB = smoothstep(-2.8, -0.35, crymtRwB.bankSDF) * crymtRwB.edge;\n"
                            "    crymtRivDarkB = smoothstep(crymtMaxRHB, crymtMaxRHB - 0.16, crymtHAboveRB) * smoothstep(-1.4, -0.02, crymtHAboveRB) * crymtChanRB * crymtSlopeB;\n"
                            "  }\n"
                            "#endif\n"
                            "  half crymtWetDarkB = max(crymtOcDarkB, crymtRivDarkB);\n"
                            "  half3 crymtWetColB = pow(max(pPass.cDiffuseMap.xyz, half3(1e-4, 1e-4, 1e-4)), 1.42) * half3(0.80, 0.74, 0.66);\n"
                            "  pPass.cDiffuseMap.xyz = lerp(pPass.cDiffuseMap.xyz, crymtWetColB, crymtWetDarkB);\n"
                            "  pPass.vNormal = normalize(lerp(pPass.vNormal, pPass.IN.vNormal.xyz, crymtWetDarkB * 0.18));\n"
                            "#if D3D10\n"
                            "  half crymtPudB = 0, crymtRimB = 0; half2 crymtRipNB = 0;\n"
                            "  CryMT_EvalRainPuddle(vfViewPos.xyz + pPass.IN.vView.xyz, pPass.IN.vNormal.xyz, pPass.IN.screenProj, crymtDistB, crymtPudB, crymtRimB, crymtRipNB);\n"
                            "  if (crymtRimB > 0.005)\n"
                            "  {\n"
                            "    pPass.cDiffuseMap.xyz *= lerp(1.0, 0.62, crymtRimB * (1.0 - 0.25 * crymtPudB));\n"
                            "    pPass.fSpecPow = lerp(pPass.fSpecPow, max(pPass.fSpecPow, 80.0), crymtRimB * 0.7);\n"
                            "  }\n"
                            "  if (crymtPudB > 0.005)\n"
                            "  {\n"
                            "    pPass.vNormal = normalize(lerp(pPass.vNormal, normalize(half3(crymtRipNB.xy, 1.0)), crymtPudB * 0.95));\n"
                            "    pPass.fSpecPow = lerp(pPass.fSpecPow, 2400.0, crymtPudB);\n"
                            "    pPass.cGlossMap.xyz = lerp(pPass.cGlossMap.xyz, half3(1, 1, 1), crymtPudB);\n"
                            "    pPass.crymtPuddle = crymtPudB;\n"
                            "  }\n"
                            "#endif\n") &&
                    Replace(terrain, "void frag_custom_end(inout fragPass pPass, inout half3 cFinal)\n{\n#if !%_RT_AMBIENT  \n  cFinal *= pPass.fAlpha;\n#endif\n}\n",
                            "void frag_custom_end(inout fragPass pPass, inout half3 cFinal)\n"
                            "{\n"
                            "#if %_RT_AMBIENT\n"
                            "  half4 crymtWetAuxE = CryMT_WaterFluidAux(pPass.IN.vView.xyz);\n"
                            "  half crymtWetActE = 0;\n"
                            "  float crymtOceanRelZE = CryMT_WaterOceanRelZ(crymtWetActE);\n"
                            "  float crymtHAboveE = pPass.IN.vView.z - crymtOceanRelZE;\n"
                            "  float crymtDepthE = -crymtHAboveE;\n"
                            "  float crymtDistE = length(pPass.IN.vView.xyz);\n"
                            "  half crymtWetFadeE = CryMT_WaterWetFade(pPass.IN.vView.xyz);\n"
                            "  float crymtSDE = lerp(-crymtHAboveE / 0.14, crymtWetAuxE.w, crymtWetFadeE);\n"
                            "  CryMT_SwashEval crymtSwE = CryMT_EvalSwash(pPass.IN.vView.xyz, crymtSDE, 24.0, 0.0, 0);\n"
                            "  half crymtDistFadeE = smoothstep(240.0, 120.0, crymtDistE) * crymtWetActE;\n"
                            "  half crymtSlopeE = smoothstep(0.62, 0.88, pPass.IN.vNormal.z);\n"
                            "  half crymtSimSheenE = smoothstep(0.50, 0.96, crymtWetAuxE.y);\n"
                            "  half crymtOcSheenE = saturate(lerp(crymtSwE.wetSheen, crymtSimSheenE, crymtWetFadeE)) * crymtDistFadeE * crymtSlopeE * smoothstep(0.20, -0.08, crymtDepthE);\n"
                            "  half crymtRivSheenE = 0;\n"
                            "#if D3D10\n"
                            "  CryMT_RiverWet crymtRwE = CryMT_RiverWetInfo(pPass.IN.vView.xyz);\n"
                            "  if (crymtRwE.edge > 0.005)\n"
                            "  {\n"
                            "    float crymtRivSurfE = crymtRwE.localRelZ + clamp(crymtRwE.riverEta, -0.20, 0.35);\n"
                            "    float crymtHAboveRE = pPass.IN.vView.z - crymtRivSurfE;\n"
                            "    float crymtNEdgeRE = (CryMT_WaterWetNoise(pPass.IN.vView.xyz * 0.45) - 0.5) * 0.08;\n"
                            "    half crymtChanRE = smoothstep(-2.8, -0.35, crymtRwE.bankSDF) * crymtRwE.edge;\n"
                            "    crymtRivSheenE = smoothstep(0.11 + crymtNEdgeRE * 0.5, -0.02, crymtHAboveRE) * smoothstep(-0.45, 0.0, crymtHAboveRE) * crymtChanRE * crymtSlopeE;\n"
                            "  }\n"
                            "#endif\n"
                            "  half crymtWetSheenE = max(crymtOcSheenE, crymtRivSheenE);\n"
                            "  if (crymtWetSheenE > 0.005)\n"
                            "  {\n"
                            "    half crymtLumE = dot(pPass.cDiffuseMap.rgb, half3(0.3, 0.59, 0.11));\n"
                            "    half crymtNVarE = length(pPass.vNormal.xy - pPass.IN.vNormal.xy);\n"
                            "    half crymtMicroHE = saturate(crymtLumE * 1.15 - crymtNVarE * 0.35 + 0.12);\n"
                            "    half crymtDaySheenE = smoothstep(0.12, 0.55, dot(g_PS_SunColor.xyz + g_PS_SkyColor.xyz, half3(0.299, 0.587, 0.114)));\n"
                            "    half3 crymtWetNE = normalize(lerp(pPass.vNormal, pPass.IN.vNormal.xyz, crymtWetSheenE * lerp(0.68, 0.24, crymtMicroHE)));\n"
                            "    half crymtWNdotV = saturate(dot(pPass.vView, crymtWetNE));\n"
                            "    half crymtWFres = 0.03 + 0.97 * pow(1.0 - crymtWNdotV, 4.5);\n"
                            "    half3 crymtWR = reflect(-pPass.vView, crymtWetNE);\n"
                            "    crymtWR = normalize(half3(crymtWR.xy, max(crymtWR.z, 0.02)));\n"
                            "    half3 crymtWEnv = CryMT_WetEnv(crymtWR, lerp(2.8, 1.35, crymtWetSheenE), min(g_PS_SkyColor.xyz, half3(1.15, 1.15, 1.15)));\n"
                            "    half crymtWVis = saturate(pPass.IN.Color.a * lerp(0.42, 1.0, 1.0 - pPass.cShadowOcclMap.x));\n"
                            "    half3 crymtWH = normalize(pPass.vView + g_PS_SunLightDir.xyz);\n"
                            "    half crymtWNdotH = saturate(dot(crymtWetNE, crymtWH));\n"
                            "    half3 crymtWSun = min(g_PS_SunColor.xyz, half3(3.0, 3.0, 3.0)) * (1.0 - pPass.cShadowOcclMap.x) * saturate(g_PS_SunLightDir.z * 4.0);\n"
                            "    half crymtWSpec = pow(crymtWNdotH, 48.0) * 0.05 + pow(crymtWNdotH, 190.0) * 0.92 * (1.0 - 0.45 * crymtMicroHE);\n"
                            "    half crymtReflW = saturate(crymtWFres * 1.15) * crymtWetSheenE * lerp(0.12, 0.45, crymtDaySheenE);\n"
                            "    cFinal = lerp(cFinal, crymtWEnv * crymtWVis, crymtReflW) + crymtWSun * crymtWSpec * crymtWetSheenE;\n"
                            "    if (crymtOcSheenE > 0.005 && crymtDaySheenE > 0.05)\n"
                            "    {\n"
                            "      half crymtSandStrE = CryMT_SandBackStreaks(pPass.IN.vView.xyz, crymtWetAuxE.y, crymtWetFadeE, crymtDepthE, crymtSwE.swashVel);\n"
                            "      if (crymtSandStrE > 0.004)\n"
                            "      {\n"
                            "        half3 crymtStrLitE = (min(g_PS_SkyColor.xyz, half3(1.0, 1.0, 1.0)) * lerp(0.20, 0.60, crymtDaySheenE) + crymtWSun * 0.42) * crymtWVis;\n"
                            "        cFinal = lerp(cFinal, crymtStrLitE, saturate(crymtSandStrE * lerp(0.08, 0.42, crymtDaySheenE) * crymtDaySheenE));\n"
                            "      }\n"
                            "    }\n"
                            "  }\n"
                            "#else\n"
                            "  cFinal *= pPass.fAlpha;\n"
                            "#endif\n"
                            "}\n") &&
                    Replace(terrain, "pixout TerrainPS(vert2fragTerrain IN)\n{\n  pixout OUT = (pixout)0;\n",
                            "pixout CryMT_TerrainBody(vert2fragTerrain IN, out float4 crymtPudK, out float4 crymtPudDir)\n{\n  pixout OUT = (pixout)0;\n  crymtPudK = 0;\n  crymtPudDir = 0;\n") &&
                    Replace(terrain, "#include \"TerrainValidations.cfi\"\n",
                            std::string("#include \"TerrainValidations.cfi\"\n") + kEnvSamplerDecl + kGiCoreDecl + kSssCoreDecl + kEnvBoxDecl + kRainPuddleDecl) &&
                    Replace(terrain, "  half3 vColor = \n\t\tbaseColor.xyz * (\n",
                            "  half4 crymtWetAuxT = CryMT_WaterFluidAux(IN.crymtRelPos);\n"
                            "  half crymtWetActT = 0;\n"
                            "  float crymtOceanRelZT = CryMT_WaterOceanRelZ(crymtWetActT);\n"
                            "  float crymtHAboveT = IN.crymtRelPos.z - crymtOceanRelZT;\n"
                            "  float crymtDepthT = -crymtHAboveT;\n"
                            "  float crymtDistT = length(IN.crymtRelPos);\n"
                            "  half crymtWetFadeT = CryMT_WaterWetFade(IN.crymtRelPos);\n"
                            "  float crymtSDT = lerp(-crymtHAboveT / 0.14, crymtWetAuxT.w, crymtWetFadeT);\n"
                            "  CryMT_SwashEval crymtSwT = CryMT_EvalSwash(IN.crymtRelPos, crymtSDT, 24.0, 0.0, 0);\n"
                            "  half crymtDistFadeT = smoothstep(240.0, 120.0, crymtDistT) * crymtWetActT;\n"
                            "  half crymtSlopeT = smoothstep(0.62, 0.88, terrainNormal.z);\n"
                            "  half crymtUnderFadeT = smoothstep(2.60, 0.25, crymtDepthT) * lerp(1.0, 0.68, smoothstep(0.0, 0.35, crymtDepthT));\n"
                            "  half crymtSimDarkT = smoothstep(0.04, 0.52, crymtWetAuxT.y);\n"
                            "  half crymtLumT = dot(baseColor.xyz, half3(0.3, 0.59, 0.11));\n"
                            "  half crymtNVarT = length(terrainNormal.xy - IN.vNormal.xy);\n"
                            "  half crymtMicroHT = saturate(crymtLumT * 1.15 - crymtNVarT * 0.35 + 0.12);\n"
                            "  half crymtPoreShiftT = lerp(0.18, -0.10, crymtMicroHT);\n"
                            "  half crymtOcDarkT = saturate(lerp(crymtSwT.wetDark, crymtSimDarkT, crymtWetFadeT) + crymtPoreShiftT * 0.18) * crymtDistFadeT * crymtUnderFadeT * crymtSlopeT;\n"
                            "  half crymtRivDarkT = 0;\n"
                            "  half crymtRivSheenT = 0;\n"
                            "#if D3D10\n"
                            "  CryMT_RiverWet crymtRwT = CryMT_RiverWetInfo(IN.crymtRelPos);\n"
                            "  if (crymtRwT.edge > 0.005)\n"
                            "  {\n"
                            "    float crymtRivSurfT = crymtRwT.localRelZ + clamp(crymtRwT.riverEta, -0.20, 0.35);\n"
                            "    float crymtHAboveRT = IN.crymtRelPos.z - crymtRivSurfT;\n"
                            "    float crymtNEdgeRT = (CryMT_WaterWetNoise(IN.crymtRelPos * 0.45) - 0.5) * 0.08;\n"
                            "    float crymtMaxRHT = lerp(0.16, 0.38, saturate(crymtRwT.wetMask + length(crymtRwT.riverFlow) * 0.25)) + crymtNEdgeRT + crymtPoreShiftT * 0.05;\n"
                            "    half crymtChanRT = smoothstep(-2.8, -0.35, crymtRwT.bankSDF) * crymtRwT.edge;\n"
                            "    crymtRivDarkT = smoothstep(crymtMaxRHT, crymtMaxRHT - 0.16, crymtHAboveRT) * smoothstep(-1.4, -0.02, crymtHAboveRT) * crymtChanRT * crymtSlopeT;\n"
                            "    crymtRivSheenT = smoothstep(0.11 + crymtNEdgeRT * 0.5, -0.02, crymtHAboveRT) * smoothstep(-0.45, 0.0, crymtHAboveRT) * crymtChanRT * crymtSlopeT;\n"
                            "  }\n"
                            "#endif\n"
                            "  half crymtWetDarkT = max(crymtOcDarkT, crymtRivDarkT);\n"
                            "  half3 crymtWetColT = pow(max(baseColor.xyz, half3(1e-4, 1e-4, 1e-4)), 1.42) * half3(0.80, 0.74, 0.66);\n"
                            "  baseColor.xyz = lerp(baseColor.xyz, crymtWetColT, crymtWetDarkT);\n"
                            "  terrainNormal = normalize(lerp(terrainNormal, IN.vNormal.xyz, crymtWetDarkT * 0.18));\n"
                            "  half crymtPudT = 0, crymtRimT = 0; half2 crymtRipNT = 0;\n"
                            "#if D3D10\n"
                            "  CryMT_EvalRainPuddle(vfViewPos.xyz + IN.crymtRelPos, IN.vNormal.xyz, IN.screenProj, crymtDistT, crymtPudT, crymtRimT, crymtRipNT);\n"
                            "  if (crymtRimT > 0.005)\n"
                            "    baseColor.xyz *= lerp(1.0, 0.62, crymtRimT * (1.0 - 0.25 * crymtPudT));\n"
                            "  if (crymtPudT > 0.005)\n"
                            "    terrainNormal = normalize(lerp(terrainNormal, normalize(half3(crymtRipNT.xy, 1.0)), crymtPudT * 0.95));\n"
                            "#endif\n"
                            "  half crymtSimSheenT = smoothstep(0.50, 0.96, crymtWetAuxT.y);\n"
                            "  half crymtOcSheenT = saturate(lerp(crymtSwT.wetSheen, crymtSimSheenT, crymtWetFadeT)) * crymtDistFadeT * crymtSlopeT * smoothstep(0.20, -0.08, crymtDepthT);\n"
                            "  half crymtWetSheenT = max(crymtOcSheenT, crymtRivSheenT);\n"
                            "  half3 vColor = \n\t\tbaseColor.xyz * (\n") &&
                    Replace(terrain, "  ComputeGlobalFogPS(vColor.xyz, IN.vNormal.w);\n",
                            "  if (crymtWetSheenT > 0.005)\n"
                            "  {\n"
                            "    half crymtDaySheenT = smoothstep(0.12, 0.55, dot(g_PS_SunColor.xyz + g_PS_SkyColor.xyz, half3(0.299, 0.587, 0.114)));\n"
                            "    half3 crymtWTView = normalize(-IN.crymtRelPos);\n"
                            "    half3 crymtWetNT = normalize(lerp(terrainNormal, IN.vNormal.xyz, crymtWetSheenT * lerp(0.68, 0.24, crymtMicroHT)));\n"
                            "    half crymtWTFres = 0.03 + 0.97 * pow(1.0 - saturate(dot(crymtWTView, crymtWetNT)), 4.5);\n"
                            "    half3 crymtWTR = reflect(-crymtWTView, crymtWetNT);\n"
                            "    crymtWTR = normalize(half3(crymtWTR.xy, max(crymtWTR.z, 0.02)));\n"
                            "    half3 crymtWTEnv = CryMT_WetEnv(crymtWTR, lerp(2.8, 1.35, crymtWetSheenT), min(g_PS_SkyColor.xyz, half3(1.15, 1.15, 1.15)));\n"
                            "    half crymtWTVis = saturate(IN.Color.a * vAO.x * vAO.y * vAO.w * lerp(0.42, 1.0, 1.0 - shadowOccl.x));\n"
                            "    half3 crymtWTH = normalize(crymtWTView + g_PS_SunLightDir.xyz);\n"
                            "    half crymtWTNdotH = saturate(dot(crymtWetNT, crymtWTH));\n"
                            "    half3 crymtWTSun = min(g_PS_SunColor.xyz, half3(3.0, 3.0, 3.0)) * (1.0 - shadowOccl.x) * saturate(g_PS_SunLightDir.z * 4.0);\n"
                            "    half crymtWTSpec = pow(crymtWTNdotH, 48.0) * 0.05 + pow(crymtWTNdotH, 190.0) * 0.92 * (1.0 - 0.45 * crymtMicroHT);\n"
                            "    half crymtReflWT = saturate(crymtWTFres * 1.15) * crymtWetSheenT * lerp(0.12, 0.45, crymtDaySheenT);\n"
                            "    vColor = lerp(vColor, crymtWTEnv * crymtWTVis, crymtReflWT) + crymtWTSun * crymtWTSpec * crymtWetSheenT;\n"
                            "    if (crymtOcSheenT > 0.005 && crymtDaySheenT > 0.05)\n"
                            "    {\n"
                            "      half crymtSandStrT = CryMT_SandBackStreaks(IN.crymtRelPos, crymtWetAuxT.y, crymtWetFadeT, crymtDepthT, crymtSwT.swashVel);\n"
                            "      if (crymtSandStrT > 0.004)\n"
                            "      {\n"
                            "        half3 crymtStrLitT = (min(g_PS_SkyColor.xyz, half3(1.0, 1.0, 1.0)) * lerp(0.20, 0.60, crymtDaySheenT) + crymtWTSun * 0.42) * crymtWTVis;\n"
                            "        vColor = lerp(vColor, crymtStrLitT, saturate(crymtSandStrT * lerp(0.08, 0.42, crymtDaySheenT) * crymtDaySheenT));\n"
                            "      }\n"
                            "    }\n"
                            "  }\n"
                            "#if D3D10\n"
                            "  if (crymtPudT > 0.005)\n"
                            "  {\n"
                            "    half3 crymtPTView = normalize(-IN.crymtRelPos);\n"
                            "    half3 crymtPTR = normalize(reflect(-crymtPTView, terrainNormal));\n"
                            "    crymtPTR = normalize(half3(crymtPTR.xy, max(crymtPTR.z, 0.02)));\n"
                            "    half3 crymtPTEnv = texCUBElod(CryMT_EnvSampler, float4(CryMT_BoxDir(CryMT_EnvSampler, crymtPTR, IN.crymtRelPos), 0.15)).rgb;\n"
                            "    half crymtPTF = (0.02 + 0.98 * pow(max(1.0 - saturate(dot(crymtPTView, terrainNormal)), 0.0), 5.0)) * crymtPudT;\n"
                            "    vColor = lerp(vColor, crymtPTEnv, crymtPTF * 0.92);\n"
                            "    crymtPudK = float4(crymtPTF.xxx * 0.92, 0.03);\n"
                            "    crymtPudDir = float4(crymtPTR, 1.0);\n"
                            "  }\n"
                            "#endif\n"
                            "  ComputeGlobalFogPS(vColor.xyz, IN.vNormal.w);\n") &&
                    Replace(terrain, "pixout TerrainLayerPS(vert2fragLayer IN)\n",
                            "#if D3D10\n"
                            "struct pixout_cryter\n{\n  float4 Color : COLOR0;\n  float4 ReflK : COLOR3;\n  float4 ReflDir : COLOR4;\n};\n"
                            "pixout_cryter CryMT_TerrainPS(vert2fragTerrain IN)\n{\n"
                            "  float4 k, d;\n  pixout c = CryMT_TerrainBody(IN, k, d);\n"
                            "  pixout_cryter o;\n  o.Color = c.Color;\n  o.ReflK = k;\n  o.ReflDir = d;\n  return o;\n}\n"
                            "#else\n"
                            "pixout CryMT_TerrainPS(vert2fragTerrain IN)\n{\n  float4 k, d;\n  return CryMT_TerrainBody(IN, k, d);\n}\n"
                            "#endif\n\n"
                            "pixout TerrainLayerPS(vert2fragLayer IN)\n") &&
                    Replace(terrain, "    PixelShader = compile ps_Auto TerrainPS() TerrainPS;\n",
                            "    PixelShader = compile ps_Auto CryMT_TerrainPS() TerrainPS;\n") &&
                    // Rivers and lakes (WaterVols.cfx): reflection, 2-phase spline flow, obstacle deflection, Beer-Lambert + SSS,
                    // 3D porous foam + 256x256 local interactive layer (still keeps CryMT_WaterVolCore -> WaterSurfacePS bias mask).
                    Replace(waterVols, "\nsampler2D envMapSamplerRefl\n<\n",
                            "\n" + std::string(kWaterShadowDecl) + kWaterEnvDecl + kRiverFluidDecl + "sampler2D envMapSamplerRefl\n<\n") &&
                    Replace(waterVols, "  float4 viewVec   : TEXCOORDN;  \n\n#if %_RT_FOG",
                            "  float4 viewVec   : TEXCOORDN;  \n  float4 crymtRiverTC : TEXCOORDN;\n  float3 crymtWorldXY : TEXCOORDN;\n\n#if %_RT_FOG") &&
                    Replace(waterVols, "v2fReflect WaterSurfaceVS(a2v IN)\n", "v2fReflect CryMT_WaterVolVS(a2v IN)\n") &&
                    Replace(waterVols, "  // Output projected coordinates\n  OUT.projTC = HPosToScreenTC(OUT.Position);\n",
                            "  // Output projected coordinates\n  OUT.projTC = HPosToScreenTC(OUT.Position);\n"
                            "  float crymtSpd = WavesSpeed;\n#if %NO_FLOW\n  crymtSpd = 0;\n#endif\n"
                            "  OUT.crymtRiverTC = float4(IN.baseTC.xy, vPos.z, crymtSpd);\n"
                            "  OUT.crymtWorldXY = float3(vPos.xy, max(WavesTilling, 0.25));\n") &&
                    Replace(waterVols, "  int nQuality = GetShaderQuality(); \n  half3 viewVec= normalize(-IN.viewVec.xyz);  \n\n  //////////////////////////////////////////////////////////////////////////////////////////////////\n  // generate bump",
                            "  int nQuality = GetShaderQuality(); \n  half3 viewVec= normalize(-IN.viewVec.xyz);  \n\n"
                            "  float fA = 1;  \n"
                            "  float4 depthLookupTC = IN.projTC;\n"
                            "  float sceneDepth = GetSceneDepth(depthLookupTC);\n"
                            "  float waterDepth = depthLookupTC.w;\n"
                            "  float crymtInvCos = 1.0 / max(dot( viewVec, cameraFrontVector ), 0.1);\n"
                            "  float depth = max( sceneDepth - waterDepth, 0 ) * crymtInvCos;\n"
                            "  half softIntersect = saturate( SoftIntersectionFactor * depth );\n"
                            "  half crymtAllowFlow = 1.0;\n#if %NO_FLOW\n  crymtAllowFlow = 0.0;\n#endif\n"
                            "  float crymtAbsViewZ = max(abs(viewVec.z), 0.12);\n"
                            "  CryMT_RiverInfo crymtR = CryMT_RiverAnalyze(IN.viewVec.xyz, IN.crymtRiverTC, IN.projTC, waterDepth, depth, crymtInvCos, crymtAbsViewZ, PS_NearFarClipDist.y, sceneDepthSampler, nQuality, crymtAllowFlow);\n"
                            "  float crymtT = CryMT_RiverTime(OceanGenParams.w);\n"
                            "  half crymtWsStr = 0, crymtWsFloor = 0.30;\n"
                            "  half crymtWsVis = CryMT_WaterShadow(IN.viewVec.xyz, crymtWsStr, crymtWsFloor);\n"
                            "  half crymtFlowMix = 0;\n"
                            "  half2 crymtMicroN = 0;\n\n"
                            "  //////////////////////////////////////////////////////////////////////////////////////////////////\n  // generate bump") &&
                    Replace(waterVols, "    // Simple offset mapping - use pom for very hi-spec\n    half height = (tex2D(waterVolumeHeightSampler, IN.Wave0.xy*0.33).w*2-1);\n\n    float cam_wave = 0;\n    if( nQuality == QUALITY_HIGH )\n    {\n      float l = length(IN.viewVec.xyz);\n      cam_wave = sin(l*10-OceanGenParams.w*5) * saturate(1 - (l/2.5));\n    }\n\n    float2 vDisp =(height+cam_wave) * viewVec.xy * 0.1;//*fVariation;\n    fVariation = tex2D(waterVolumeHeightSampler, IN.Wave0.xy*0.05 + vDisp).w;\n    fVariation += tex2D(waterVolumeHeightSampler, IN.Wave0.xy*0.1 + fVariation+  vDisp).w;",
                            "    // CryMT: stable world-space variation (no camera-centered cam_wave ring)\n    fVariation = 0.85 + 0.35 * CryMT_RiverNoise(IN.crymtWorldXY.xy * 0.22);") &&
                    Replace(waterVols, "    // swap bump depending on quality settings\n    float4 n0 = tex2D(waterVolumeHeightSampler, IN.Wave0.xy*0.33 + vDisp)*2-1;\n    float4 n1 = tex2D(waterVolumeHeightSampler, IN.Wave0.xy*0.57 + vDisp)*2-1;\n    float4 n2 = tex2D(waterVolumeHeightSampler, IN.Wave0.xy*0.959 + vDisp)*2-1;\n\n    bumpNormal.xyz = n0;\n    bumpNormal.xy += n1.xy ;\n    bumpNormal.xyz = normalize( bumpNormal.xyz );\n\n    bumpNormal.xy += n2.xy ;\n    bumpNormal.xyz = normalize( bumpNormal.xyz  * half3(BumpScale.xx*fVariation, 1));",
                            "    // CryMT: 2-octave CFD flow-map ripples + high-rate micro-ripples + smooth flowMix\n"
                            "    float crymtSpd = (crymtAllowFlow > 0.5) ? clamp(crymtR.flowSpeed, 0.0, 3.5) : 0.0;\n"
                            "    crymtFlowMix = smoothstep(0.02, 0.25, crymtSpd);\n"
                            "    half crymtActiveFlow = (crymtAllowFlow > 0.5) ? crymtFlowMix : 0.0;\n"
                            "    float2 crymtDef = crymtR.uvDeflect * 0.14;\n"
                            "    float crymtAdv = (0.35 + crymtSpd * 0.65) * crymtFlowMix;\n"
                            "    float crymtSimLen = length(crymtR.simVel);\n"
                            "    half crymtSimFlowW = saturate(crymtSimLen * 1.5) * crymtR.simMask;\n"
                            "    float crymtCycA = frac(crymtT * (0.24 + crymtSpd * 0.14));\n"
                            "    float crymtCycB = frac(crymtCycA + 0.5);\n"
                            "    half crymtWB = abs(crymtCycA * 2.0 - 1.0);\n"
                            "    float crymtCyc2A = frac(crymtT * (0.33 + crymtSpd * 0.19));\n"
                            "    float crymtCyc2B = frac(crymtCyc2A + 0.5);\n"
                            "    half crymtWB2 = abs(crymtCyc2A * 2.0 - 1.0);\n"
                            "    float2 crymtFlowVec = (crymtAllowFlow > 0.5) ? lerp(crymtR.effFlowDir * (crymtAdv * 2.40), crymtR.simVel * 0.95 + crymtR.effFlowDir * (crymtAdv * 0.85), crymtSimFlowW * 0.78) : (crymtR.simVel * 0.85);\n"
                            "    float2 crymtFlowStep = crymtFlowVec * lerp(1.0, 1.30, crymtActiveFlow);\n"
                            "    float2 crymtFlowStep2 = crymtFlowStep * 0.73;\n"
                            "    float2 crymtShift1A = crymtFlowStep * (crymtCycA - 0.5);\n"
                            "    float2 crymtShift1B = crymtFlowStep * (crymtCycB - 0.5);\n"
                            "    float2 crymtShift2A = crymtFlowStep2 * (crymtCyc2A - 0.5);\n"
                            "    float2 crymtShift2B = crymtFlowStep2 * (crymtCyc2B - 0.5);\n"
                            "    float2 crymtBaseM = IN.crymtWorldXY.xy;\n"
                            "    float crymtScale0 = lerp(0.16, 0.30, crymtActiveFlow);\n"
                            "    float crymtScale1 = lerp(0.34, 0.68, crymtActiveFlow);\n"
                            "    float2 crymtPondDrift0 = float2(crymtT * 0.04, crymtT * 0.025) * (1.0 - crymtFlowMix);\n"
                            "    float2 crymtPondDrift1 = float2(-crymtT * 0.055, crymtT * 0.035) * (1.0 - crymtFlowMix);\n"
                            "    float4 n0 = lerp(tex2D(waterVolumeHeightSampler, (crymtBaseM - crymtShift1A) * crymtScale0 + crymtPondDrift0 + crymtDef),\n"
                            "                     tex2D(waterVolumeHeightSampler, (crymtBaseM - crymtShift1B) * crymtScale0 + crymtPondDrift0 + crymtDef + float2(0.37, 0.61)), crymtWB) * 2 - 1;\n"
                            "    float4 n1 = lerp(tex2D(waterVolumeHeightSampler, (crymtBaseM - crymtShift2A) * crymtScale1 - crymtPondDrift1 + crymtDef * 1.2 + float2(0.19, 0.43)),\n"
                            "                     tex2D(waterVolumeHeightSampler, (crymtBaseM - crymtShift2B) * crymtScale1 - crymtPondDrift1 + crymtDef * 1.2 + float2(0.67, 0.89)), crymtWB2) * 2 - 1;\n"
                            "    half crymtDist = length(IN.viewVec.xyz);\n"
                            "    float crymtMp0 = frac(crymtT * (0.42 + crymtSpd * 0.22 + crymtSimLen * 0.10));\n"
                            "    float crymtMp1 = frac(crymtMp0 + 0.5);\n"
                            "    half crymtMpw = abs(crymtMp0 * 2.0 - 1.0);\n"
                            "    half2 crymtMicA = tex2D(waterVolumeHeightSampler, (crymtBaseM - crymtFlowStep * (crymtMp0 - 0.5)) * 1.35 + crymtPondDrift1).xy * 2.0 - 1.0;\n"
                            "    half2 crymtMicB = tex2D(waterVolumeHeightSampler, (crymtBaseM - crymtFlowStep * (crymtMp1 - 0.5)) * 1.35 + crymtPondDrift1 + float2(0.41, 0.73)).xy * 2.0 - 1.0;\n"
                            "    crymtMicroN = lerp(crymtMicA, crymtMicB, crymtMpw) * (0.34 * smoothstep(28.0, 3.0, crymtDist) * saturate(crymtActiveFlow + crymtSimFlowW));\n"
                            "    half2 crymtProcN = CryMT_RiverRippleNormal(crymtBaseM, (crymtAllowFlow > 0.5) ? crymtR.effFlowDir : float2(1, 0), crymtFlowMix, crymtSpd, crymtT, crymtR.simVel, crymtR.simCurl, crymtDist);\n"
                            "    half crymtTurbulence = 1.0 + crymtR.bowImpact * 1.15 + crymtR.riverSlope * 0.95;\n"
                            "    half crymtEffBumpScale = lerp(BumpScale, max(BumpScale, 0.22), crymtActiveFlow * 0.85);\n"
                            "    bumpNormal.xyz = float3(n0.xy * 0.44 + n1.xy * 0.38, 1.0);\n"
                            "    bumpNormal.xy = bumpNormal.xy * crymtTurbulence + crymtProcN * (0.72 * crymtTurbulence) + crymtMicroN * 0.45;\n"
                            "    bumpNormal.xyz = normalize(bumpNormal.xyz * half3(crymtEffBumpScale.xx * fVariation, 1));\n") &&
                    Replace(waterVols, "  half3 sunNormal= bumpNormal.xyz;      \n  // Clamp max bump to 0.15\n  bumpNormal.xyz = sunNormal.xyz;",
                            "  half2 crymtReflSimB = clamp(crymtR.simNormal, -0.75, 0.75) * 0.85;\n"
                            "  bumpNormal.xy += crymtReflSimB + crymtMicroN * 0.25;\n"
                            "  half crymtBNLen = length(bumpNormal.xy);\n"
                            "  if (crymtBNLen > 0.55)\n"
                            "    bumpNormal.xy *= (0.55 / crymtBNLen);\n"
                            "  bumpNormal.xyz = normalize(bumpNormal.xyz);\n"
                            "  half2 crymtRefrBump = clamp(bumpNormal.xy, -0.26, 0.26);\n"
                            "  half2 crymtRiverCapN = 0;\n"
                            "  {\n"
                            "    half crymtSimNLen = length(crymtR.simNormal);\n"
                            "    half crymtRiverCapAmt = smoothstep(0.05, 0.30, crymtSimNLen) * smoothstep(22.0, 2.5, length(IN.viewVec.xyz));\n"
                            "    if (crymtRiverCapAmt > 0.004 && crymtSimNLen > 1e-4)\n"
                            "      crymtRiverCapN = (crymtR.simNormal / crymtSimNLen) * (sin(crymtR.simEta * 58.0 - crymtT * 7.5) * 0.16 * crymtRiverCapAmt);\n"
                            "  }\n"
                            "  half3 crymtSpecNormal = normalize(half3(bumpNormal.xy * 1.25 + clamp(crymtR.simNormal, -0.85, 0.85) * 1.75 + crymtMicroN * 0.45 + crymtRiverCapN, max(bumpNormal.z, 0.45)));\n"
                            "  half3 sunNormal = crymtSpecNormal;") &&
                    Replace(waterVols, "  half fInsideReflection = (1 - saturate(1000.0 * (NdotI+0.1)));",
                            "  half fInsideReflection = (viewVec.z > 0.05) ? 0.0 : (1 - saturate(1000.0 * (NdotI+0.1))); // CryMT: no false inside-reflection above water") &&
                    Replace(waterVols, "  float2 refrTC = bumpNormal.xy;", "  float2 refrTC = crymtRefrBump;") &&
                    Replace(waterVols, "refrTC *= fRefractionMask.x * fRefractionMask.y * fRefractionMask.z;",
                            "refrTC = clamp(refrTC * (fRefractionMask.x * fRefractionMask.y * fRefractionMask.z), -0.018, 0.018); // CryMT: clamp chromatic dispersion") &&
                    Replace(waterVols, "  //////////////////////////////////////////////////////////////////////////////////////////////////\n  // water edge softness\n  //////////////////////////////////////////////////////////////////////////////////////////////////\n\n  float fA = 1;  \n\tfloat4 depthLookupTC = IN.projTC;\n \tfloat sceneDepth = GetSceneDepth(depthLookupTC);  \n \tfloat waterDepth = depthLookupTC.w;\n \tfloat depth = max( sceneDepth - waterDepth, 0 ) / dot( viewVec, cameraFrontVector ); \t\n \thalf softIntersect = saturate( SoftIntersectionFactor * depth );",
                            "  // CryMT: water edge depth already evaluated above for flow obstacle analysis") &&
                    Replace(waterVols, "#endif\n\n  //////////////////////////////////////////////////////////////////////////////////////////////////\n  // Compute coeficients",
                            "#endif\n  reflectColor = CryMT_WaterReflection(half4(reflectColor, 1), viewVec, bumpNormal.xyz, IN.projTC, screenMapSampler, sceneDepthSampler).rgb; // CryMT\n\n"
                            "  //////////////////////////////////////////////////////////////////////////////////////////////////\n  // Compute coeficients") &&
                    Replace(waterVols, "    refrTC *= (RefrBumpScale+ 0.25*fInsideReflection)*softIntersect* (saturate(0.0005/IN.viewVec.w)); // Difraction amount always 0.1",
                            "    refrTC *= (RefrBumpScale+ 0.25*fInsideReflection)*softIntersect*smoothstep(0.01, 0.18, depth)*(saturate(0.0005/IN.viewVec.w)); // CryMT: clean shallow edge") &&
                    Replace(waterVols, "    refrTC *= RefrBumpScale * (saturate(0.0005/IN.viewVec.w)); // Difraction amount always 0.1",
                            "    refrTC = clamp(refrTC * RefrBumpScale * softIntersect * smoothstep(0.01, 0.18, depth) * (saturate(0.0005/IN.viewVec.w)), -0.018, 0.018); // CryMT: clean shallow edge") &&
                    Replace(waterVols, "    half RdoTL = saturate( dot(vReflect.xyz, g_PS_SunLightDir)); //*selfshadowK;\n\n    half sunSpecular = pow( RdoTL , 512);                        ",
                            "    half3 crymtSpecRefl = 2 * dot(viewVec, crymtSpecNormal) * crymtSpecNormal - viewVec;\n"
                            "    half RdoTL = saturate( dot(crymtSpecRefl.xyz, g_PS_SunLightDir)); //*selfshadowK;\n\n"
                            "    half sunSpecular = pow( RdoTL , 512) + pow( RdoTL , 64.0) * 0.18;") &&
                    Replace(waterVols, "    reflectColor.xyz += vSunGlow.xyz;                    \n",
                            "    if (max(vSunGlow.r, max(vSunGlow.g, vSunGlow.b)) > 1e-4)\n"
                            "      vSunGlow.xyz *= CryMT_WaterSunVis(IN.projTC, g_PS_SunLightDir) * lerp(1.0, crymtWsVis, crymtWsStr); // CryMT\n"
                            "    reflectColor.xyz += vSunGlow.xyz;                    \n") &&
                    Replace(waterVols, "  half3 final = refractColor.xyz +  reflectColor * fFresnel ;\n",
                            "  half3 crymtSunCol = 0, crymtSkyCol = max(g_PS_SkyColor.xyz * 0.65, half3(0.26, 0.28, 0.30));\n"
                            "#if %SUN_SHADING\n  crymtSunCol = g_PS_SunColor.xyz; crymtSkyCol = g_PS_SkyColor.xyz;\n#endif\n"
                            "  half3 crymtReflTmp = reflectColor * fFresnel;\n"
                            "  half crymtFoamSup = 1.0;\n"
                            "  half3 final = refractColor.xyz + crymtReflTmp;\n"
                            "  float crymtDepthVert = depth * crymtAbsViewZ;\n"
                            "  CryMT_RiverFoamData crymtFTex = CryMT_RiverFoamTexGloss(waterGlossMapSampler, IN.crymtWorldXY.xy, crymtR.effFlowDir, crymtT, crymtR.flowSpeed, crymtR.simVel, crymtR.simCurl, length(IN.viewVec.xyz), saturate(crymtR.leeWake * 1.2 + crymtR.riverSlope * 1.1), crymtAllowFlow, g_PS_SunLightDir);\n"
                            "  CryMT_RiverOpticsAndFoam(crymtR, IN.crymtRiverTC.xy, IN.crymtWorldXY.xy, depth, crymtDepthVert, softIntersect, refractColor.xyz, crymtSunCol + crymtSkyCol,\n"
                            "                           g_PS_SunLightDir, crymtSunCol, crymtSkyCol, crymtWsVis, crymtWsStr, crymtWsFloor,\n"
                            "                           1.0, bumpNormal.xyz, 0.0, crymtT, crymtFTex, crymtReflTmp, final, crymtFoamSup);\n") &&
                    Replace(waterVols, "    VertexShader = compile vs_Auto WaterSurfaceVS();\n", "    VertexShader = compile vs_Auto CryMT_WaterVolVS();\n") &&
                    // Sun shadows in water volumes (ocean & lakes/rivers: WaterVolume.cfx).
                    Replace(waterVolume, "sampler2D sceneDepthSampler = sampler_state\n", std::string(kWaterShadowDecl) + "sampler2D sceneDepthSampler = sampler_state\n") &&
                    Replace(waterVolume, "  float waterVolumeFog = exp2( -cFogColorDensity.w * volumeDepth / dot( normalize( IN.viewDir ), -cameraFrontVector ) );\n  \n  OUT.Color = half4( cFogColorDensity.xyz, waterVolumeFog );",
                            "  float waterVolumeFog = exp2( -cFogColorDensity.w * volumeDepth / dot( normalize( IN.viewDir ), -cameraFrontVector ) );\n"
                            "  half crymtWsStr = 0, crymtWsFloor = 0.50;\n"
                            "  float2 crymtWsUv = IN.hPosTexProj.xy / max(IN.hPosTexProj.w, 1e-5);\n"
                            "  float crymtRayLen = volumeDepth / max(dot(normalize(IN.viewDir), -cameraFrontVector), 0.1);\n"
                            "  half crymtWsVis = CryMT_WaterVolumeShadow(IN.viewDir.xyz, normalize(IN.viewDir), crymtRayLen, cFogColorDensity.w, crymtWsUv, crymtWsStr, crymtWsFloor); // CryMT\n"
                            "  half3 crymtShade = lerp(half3(crymtWsFloor * 0.80, crymtWsFloor * 0.96, min(crymtWsFloor * 1.18, 0.92)), half3(1.0, 1.0, 1.0), crymtWsVis);\n"
                            "  OUT.Color = half4( cFogColorDensity.xyz * lerp(half3(1.0, 1.0, 1.0), crymtShade, crymtWsStr), waterVolumeFog );") &&
                    Replace(waterVolume, "\tfloat a = exp2( -fogDensity * ( volumeDepth + max(0, waterLevel - pixelWorldPos.z ) ) );\n\t\n\tcol += fogColorShallow * a * saturate( 0.1 * volumeDepth );",
                            "\tfloat a = exp2( -fogDensity * ( volumeDepth + max(0, waterLevel - pixelWorldPos.z ) ) );\n\t\n\tcol += fogColorShallow * a * saturate( 0.1 * volumeDepth );\n"
                            "\thalf crymtWsStr = 0, crymtWsFloor = 0.50;\n"
                            "\tfloat2 crymtWsUv = IN.hPosTexProj.xy / max(IN.hPosTexProj.w, 1e-5);\n"
                            "\thalf crymtWsVis = CryMT_WaterVolumeShadow(IN.viewDir.xyz, viewDirNorm, volumeDepth, fogDensity, crymtWsUv, crymtWsStr, crymtWsFloor); // CryMT\n"
                            "\thalf3 crymtShade = lerp(half3(crymtWsFloor * 0.80, crymtWsFloor * 0.96, min(crymtWsFloor * 1.18, 0.92)), half3(1.0, 1.0, 1.0), crymtWsVis);\n"
                            "\tcol *= lerp(half3(1.0, 1.0, 1.0), crymtShade, crymtWsStr);") &&
                    // A material's own cube map at the level of its gloss (the engine's copy holds GGX by level).
                    Replace(frag, "pPass.cEnvironment = GetEnvironmentCMap(envMapSamplerCUBE, pPass.vReflVec.xyz);",
                            "#if D3D10\n"
                            "      pPass.crymtBoxDir = CryMT_BoxDir(envMapSamplerCUBE, pPass.vReflVec.xyz, pPass.IN.vView.xyz); // CryMT box projection (kEnvBoxDecl)\n"
                            "#endif\n"
                            "      half4 crymtOwn4 = texCUBElod(envMapSamplerCUBE, float4(pPass.crymtBoxDir, 6 * sqrt(sqrt(2 / (pPass.fSpecPow + 2))))); // CryMT\n"
                            "      pPass.cEnvironment = crymtOwn4.xyz;\n"
                            "      pPass.crymtGlossEnv = crymtOwn4.a;\n"
                            "      pPass.crymtEnvCube = half4(pPass.cEnvironment, sqrt(sqrt(2 / (pPass.fSpecPow + 2)))); // CryMT materials SSR") &&
                    Replace(frag, "#include \"CommonRAM.cfi\"\n",
                            std::string("#include \"CommonRAM.cfi\"\n") + kEnvSamplerDecl + kGiCoreDecl + kSssCoreDecl + kFPlusDecl + kPbrLite + kEnvBoxDecl + kRainPuddleDecl +
                                "#ifdef CRYMT_IS_GLASS\n" + kPVolDecl + kWaterShadowDecl + "#endif\n#ifdef CRYMT_IS_SKIN\n" + kWaterShadowDecl + "#endif\n") && // PBR-lite before frag_final_composition (its Fresnel)
                    Replace(frag, "  frag_quality_setup( pPass );\n",
                            "  frag_quality_setup( pPass );\n"
                            "#ifdef CRYMT_IS_GLASS\n"
                            "  CryMT_PVol crymtGlassVol = CryMT_PVolAt(pPass.IN.vView.xyz);\n"
                            "#endif\n") &&
                    // The environment's lookup direction (box projection, kEnvBoxDecl): the plain reflection until a lookup projects it.
                    Replace(frag, "pPass.vReflVec = (2.0 * pPass.fNdotE * pPass.vNormal.xyz) - pPass.vView.xyz;",
                            "pPass.vReflVec = (2.0 * pPass.fNdotE * pPass.vNormal.xyz) - pPass.vView.xyz; pPass.crymtBoxDir = pPass.vReflVec.xyz; // CryMT") &&
                    // The sun's shadow mask with CryMT's screen-space shadows, also beyond the shadow maps.
                    Replace(frag, "    pPass.cShadowOcclMap = tex2Dproj(shadowOccludeMapSampler, pPass.IN.screenProj.xyzw);",
                            "#ifdef CRYMT_IS_GLASS\n"
                            "    pPass.cShadowOcclMap = 0;\n"
                            "    pPass.crymtMaskRed = 0;\n"
                            "#else\n"
                            "    pPass.cShadowOcclMap = tex2Dproj(shadowOccludeMapSampler, pPass.IN.screenProj.xyzw);\n"
                            "    pPass.crymtMaskRed = pPass.cShadowOcclMap.x; // CryMT: the mask's red without the sun's screen-space shadows\n"
                            "    pPass.cShadowOcclMap.x = CryMT_SunShadow(pPass.cShadowOcclMap.x, pPass.IN.screenProj); // CryMT: screen-space shadows\n"
                            "#endif") &&
                    // The mask's red is the sun's only where the sun is drawn: in a room without it the first shadow casting
                    // lamp's. The sun's screen-space shadows lay on the lamp's light there (Outpost's cave, the user,
                    // 2026-11-25): a lamp takes the mask as the engine made it.
                    Replace(frag, "    // make shadowed areas more interesting\n",
                            "    half4 crymtMask = pPass.cShadowOcclMap; // CryMT\n"
                            "    if (nType != LT_DIRECTIONAL)\n"
                            "      crymtMask.x = pPass.crymtMaskRed;\n"
                            "    // make shadowed areas more interesting\n") &&
                    Replace(frag, "    half fOcclShadow = saturate( 1 - dot(pPass.cShadowOcclMap, ShadowChanMask) + 0.05);", "    half fOcclShadow = saturate( 1 - dot(crymtMask, ShadowChanMask) + 0.05);") &&
                    Replace(frag, "      fOcclShadow = saturate( 1 - dot(pPass.cShadowOcclMap, ShadowChanMask)); ", "      fOcclShadow = saturate( 1 - dot(crymtMask, ShadowChanMask)); ") &&
                    Replace(terrain, "    shadowOccl = tex2Dproj(shadowOccludeMapSampler, IN.screenProj.xyzw);",
                            "    shadowOccl = tex2Dproj(shadowOccludeMapSampler, IN.screenProj.xyzw);\n"
                            "    shadowOccl.x = CryMT_SunShadow(shadowOccl.x, IN.screenProj); // CryMT: screen-space shadows") &&
                    // The single-pass loop's light count is a float's bits under D3D10 (CryMT_LightsNum): vegetation's
                    // back shading divides by it (before fragLib is included, so the conversion is written out here).
                    Replace(vegetation, "  if (LightsNum_DB)\n    fOccFactor = pPass.pCustom.fOcclShadowAcc / LightsNum_DB;\n",
                            "  if (LightsNum_DB)\n  #if D3D10\n    fOccFactor = saturate(pPass.pCustom.fOcclShadowAcc / max((LightsNum_DB < 0 || LightsNum_DB > 64) ? "
                            "asfloat(LightsNum_DB) : (float)LightsNum_DB, 1.0)); // CryMT: the count is a float's bits under D3D10\n"
                            "  #else\n    fOccFactor = pPass.pCustom.fOcclShadowAcc / LightsNum_DB;\n  #endif\n") &&
                    // Grass (and leaves far away) take the terrain's colour lit by the sun and the sky: the sky's part with the GI, as
                    // the terrain itself has it. Without it grass in the GI's shade kept the open sky's light: pale against the
                    // ground (the user: "трава в тени ... не освещается корректно"; CRYMT_GRASSTERRAIN_SHADERS=0: not).
                    (!grassTerrain ||
                     (Replace(vegetation, "half4 GetTerrainColor(sampler2D s, float2 terrainTC, float fTerrNdotL, float shadowOccl, float fSkyBr, float SSAOVal)",
                              "half4 GetTerrainColor(sampler2D s, float2 terrainTC, float fTerrNdotL, float shadowOccl, float fSkyBr, float SSAOVal, half3 crymtSky)") &&
                      Replace(vegetation, "g_PS_SkyColor.xyz * fSkyAccess); ", "crymtSky * fSkyAccess); // CryMT GI: the sky's light with the GI\n") &&
                      Replace(vegetation, "pPass.cShadowOcclMap.x, OutdoorAOFragInfo.r, pPass.cAOMapVal);", "pPass.cShadowOcclMap.x, OutdoorAOFragInfo.r, pPass.cAOMapVal, pPass.crymtSkyGi);"))) &&
                    Replace(vegetation, "#include \"VegetationValidations.cfi\"\n",
                            std::string("#include \"VegetationValidations.cfi\"\n") + kGiCoreDecl + kSssCoreDecl + kRainPuddleDecl) &&
                    Replace(vegetation, "  if (pPass.nQuality != QUALITY_LOW)\n    pPass.cGlossMap = tex2D(glossMapSampler, pPass.IN.baseTC.xy);\n#endif  \n}",
                            "  if (pPass.nQuality != QUALITY_LOW)\n    pPass.cGlossMap = tex2D(glossMapSampler, pPass.IN.baseTC.xy);\n#endif  \n"
                            "#if D3D10\n"
                            "  {\n"
                            "    float2 cryWPxy = vfViewPos.xy + pPass.IN.vView.xy;\n"
                            "    pPass.cDiffuseMap.rgb *= CryMT_FloraVar(cryWPxy);\n"
                            "    if (CryMT_RainFlag(4.0))\n"
                            "    {\n"
                            "      half cryFWet = CryMT_RainWet() * saturate(1.0 - CryMT_RoofMask(pPass.IN.screenProj) * 1.4);\n"
                            "      if (cryFWet > 0.005)\n"
                            "      {\n"
                            "        pPass.cDiffuseMap.rgb *= lerp(1.0, 0.85, cryFWet);\n"
                            "        pPass.cGlossMap.rgb = lerp(pPass.cGlossMap.rgb, max(pPass.cGlossMap.rgb, half3(0.75, 0.75, 0.75)), cryFWet * 0.65);\n"
                            "      }\n"
                            "    }\n"
                            "  }\n"
                            "#endif\n}") &&
                    Replace(vegetation, "  cFinal.xyz *= pPass.pCustom.cColor0.w; // apply vegetation brightnesss * AO\n",
                            "#if D3D10\n"
                            "  if (CryMT_RainFlag(4.0))\n"
                            "  {\n"
                            "    half cryFWetE = CryMT_RainWet() * saturate(1.0 - CryMT_RoofMask(pPass.IN.screenProj) * 1.4);\n"
                            "    if (cryFWetE > 0.005)\n"
                            "    {\n"
                            "      half cryFNoV = saturate(dot(pPass.vView, pPass.vNormal));\n"
                            "      half cryFFr = 0.03 + 0.97 * pow(max(1.0 - cryFNoV, 0.0), 4.5);\n"
                            "      half cryFUp = saturate(pPass.vNormal.z * 0.5 + 0.5);\n"
                            "      half3 cryFSky = min(g_PS_SkyColor.xyz, half3(1.1, 1.1, 1.1)) * (0.45 + 0.55 * fOccFactor);\n"
                            "      cFinal.xyz += cryFSky * (cryFFr * cryFWetE * cryFUp * 0.22);\n"
                            "    }\n"
                            "  }\n"
                            "#endif\n"
                            "  cFinal.xyz *= pPass.pCustom.cColor0.w; // apply vegetation brightnesss * AO\n") &&
                    // Forward+ test: the single-pass light loop also takes CryMT's tile lamps (kFPlusDecl). With
                    // CRYMT_FPLUS_SHADERS=0 (tests) only the loop's light count is fixed.
                    (fplusLoop ? Replace(frag, dbLoop, kFPlusLoop) &&
                                     Replace(frag, "#if %DYN_BRANCHING\n    // We can't index constants in cycle, so get light/shadow info from the texture\n"
                                                   "    WorldLightPos = tex2Dlod(LightInfoSampler_DB, float4(tcLI, 0, 0));\n"
                                                   "    half4 Diffuse = tex2Dlod(LightInfoSampler_DB, float4(tcLI.x+tcIterParam, tcLI.y, 0, 0));\n"
                                                   "    half4 Specular = Diffuse;\n    Specular.xyz *= Diffuse.w;\n"
                                                   "    half4 ShadowChanMask = tex2Dlod(LightInfoSampler_DB, float4(tcLI.x+tcIterParam*3, tcLI.y, 0, 0));\n"
                                                   "    float nType = tex2Dlod(LightInfoSampler_DB, float4(tcLI.x+tcIterParam*2, tcLI.y, 0, 0)).w;\n#else\n",
                                             kFPlusLight)
                               : Replace(frag, dbLoop,
                                         "#if %DYN_BRANCHING\n  float2 tcLI = LightInfoTC_DB.xy;\n  float tcIter = LightInfoTC_DB.z;\n"
                                         "  float tcIterParam = LightInfoTC_DB.w;\n  for (int i=0; i<CryMT_LightsNum(LightsNum_DB); i++, tcLI.x+=tcIter) // CryMT: the count\n#else\n")) &&
                    // The environment reflection on materials without their own (not vegetation or terrain): composed as
                    // the engine composes its own (shaded by the light reaching the surface, times the gloss map and the
                    // specular colour), Schlick's fresnel; Metal stronger (it defines CRYMT_ENV_STRENGTH).
                    Replace(frag, "  // do custom pass setup\n  frag_custom_begin(pPass);", kEnvAll) &&
                    // PBR-lite's parts in fragLib (CRYMT_PBRLITE_SHADERS: all, aa, fresnel, env, none; env: the environment's
                    // shape and the specular in shadow).
                    (!pbrAA || Replace(frag, "  // do custom pass setup\n  frag_custom_begin(pPass);", std::string("  // do custom pass setup\n  frag_custom_begin(pPass);") + kPbrLiteAA)) &&
                    (!pbrFresnel || Replace(frag, "  half3 cSpecular = pPass.cSpecularAcc.xyz * pPass.cGlossMap.xyz;                    // 2 alu\n",
                                            std::string("  half3 cSpecular = pPass.cSpecularAcc.xyz * pPass.cGlossMap.xyz;                    // 2 alu\n"
                                                        "  cSpecular = CryMT_SpecFresnel(cSpecular, pPass.cSpecularAcc.xyz, pPass.fNdotE, pPass.fSpecPow, ") +
                                                (pbrLight ? "pPass.crymtSpecL, pPass.crymtSpecW, pPass.cGlossMap.xyz, pPass.crymtLightPbr.y" : "0, 0, 0, 0") +
                                                "); // CryMT PBR-lite\n")) &&
                    // The materials' SSR: its fields in the real struct fragPass (shadeLib.cfi's), always (kEnvAll fills one).
                    Replace(shadeLib, "  half3 cEnvironment;    // environment map\n",
                            "  half3 cEnvironment;    // environment map\n"
                              "  half4 crymtEnvCube;    // CryMT materials SSR: the cube's radiance the reflection took (a: its level / 6)\n"
                              "  half4 crymtReflK;      // ... k (rgb) and that roughness, for the back end's pass\n"
                              "  half4 crymtReflDir;    // ... the reflection's direction (its length the light the environment is shaded by; w 1)\n"
                              "  half crymtGlossEnv;    // ... the cube's alpha: 2 where Illum's gloss map counts (A)\n"
                              "  half crymtMaskRed;     // CryMT: the shadow mask's red without the sun's screen-space shadows\n"
                              "  half3 crymtSkyGi;      // CryMT GI: the sky's ambient with the GI (grass's share of the terrain's colour)\n"
                              "  half3 crymtBoxDir;     // CryMT: the environment's lookup direction, projected on the camera's room (kEnvBoxDecl)\n") &&
                    // ... k and the direction at the composition, and Illum / Metal writing them out (CRYMT_MATSSR_SHADERS=0: not).
                    (!matSsrShaders ||
                     (Replace(frag, "    pPass.cSpecularAcc.xyz += pPass.cEnvironment.xyz;                                // 1 alu        \n",
                              "    pPass.crymtReflK = CryMT_ReflK(pPass.cEnvironment.xyz * lerp(pPass.cGlossMap.xyz, 1, CryMT_SpecFresnelWeight(pPass.fNdotE, pPass.fSpecPow)) *\n"
                              "                                   MatSpecColor.xyz, pPass.crymtEnvCube); // CryMT materials SSR\n"
                              "    pPass.crymtReflDir = half4(normalize(pPass.vReflVec.xyz) * CryMT_ReflLight(pPass.cAmbientAcc.xyz + pPass.cDiffuseAcc.xyz),\n"
                              "                               CryMT_ReflAbove(pPass.vReflVec.xyz, pPass.mTangentToWS[2], pPass.vNormal.xyz));\n"
                              "    pPass.cSpecularAcc.xyz += pPass.cEnvironment.xyz;                                // 1 alu        \n") &&
                      Replace(frag, "      pPass.cEnvironment = GetEnvironment2DMap(envMapSampler, pPass.vReflVec.xy);      \n",
                              "      pPass.cEnvironment = GetEnvironment2DMap(envMapSampler, pPass.vReflVec.xy);      \n"
                              "#if D3D10\n"
                              "      if (CryMT_EnvCubeFor2D()) // CryMT: the engine's cube in their place (the materials' SSR takes its part)\n"
                              "      {\n"
                              "        half crymtLod2 = 3; // as the 2D map made from the cube (RunEnv2D: level 3, GGX alpha 0.25): the game reads 2D maps without a level by the power\n"
                              "        pPass.crymtBoxDir = CryMT_BoxDir(CryMT_EnvSampler, pPass.vReflVec.xyz, pPass.IN.vView.xyz); // CryMT box projection\n"
                              "        pPass.cEnvironment = texCUBElod(CryMT_EnvSampler, float4(pPass.crymtBoxDir, crymtLod2)).rgb;\n"
                              "        pPass.crymtEnvCube = half4(pPass.cEnvironment, crymtLod2 / 6);\n"
                              "      }\n"
                              "#endif\n") &&
                      Replace(illum, "pixout IlluminationPS(vert2FragGeneral IN)\n", std::string(kReflPS_Illum) + "pixout IlluminationPS(vert2FragGeneral IN)\n") &&
                      Replace(illum, "    PixelShader = compile ps_Auto IlluminationPS() GeneralPS;\n", "    PixelShader = compile ps_Auto CryMT_IlluminationPS() GeneralPS;\n") &&
                      Replace(metal, "pixout MetalPS(vert2FragGeneral IN)\n", std::string(kReflPS_Metal) + "pixout MetalPS(vert2FragGeneral IN)\n") &&
                      Replace(metal, "    PixelShader = compile ps_Auto MetalPS() GeneralPS;\n", "    PixelShader = compile ps_Auto CryMT_MetalPS() GeneralPS;\n") &&
                      // Cloth (the nanosuit): the reflection in its own composition, its SSR data (kClothEnv, kClothEnvLevel)
                      Replace(cloth, "  pPass.fSpecPow *= pPass.cGlossMap.w;  \n  pPass.cGlossMap.w = 1;\n",
                              std::string("  pPass.fSpecPow *= pPass.cGlossMap.w;  \n  pPass.cGlossMap.w = 1;\n") + kClothEnvLevel) &&
                      Replace(frag, "  frag_custom_end(pPass, cOut.xyz);\n", std::string("  frag_custom_end(pPass, cOut.xyz);\n") + kCustomEnv) &&
                      Replace(cloth, "pixout ClothPS(vert2FragGeneral IN)\n", std::string(kReflPS_Cloth) + "pixout ClothPS(vert2FragGeneral IN)\n") &&
                      Replace(cloth, "    PixelShader = compile ps_3_0 ClothPS() GeneralPS;\n", "    PixelShader = compile ps_3_0 CryMT_ClothPS() GeneralPS;\n") &&
                      Replace(cloth, "    PixelShader = compile ps_Auto ClothPS() GeneralPS;\n", "    PixelShader = compile ps_Auto CryMT_ClothPS() GeneralPS;\n") &&
                      // The wet layer (rain): the engine's cube in place of its grey sheen texture, its SSR data (kWetDecl)
                      Replace(wet, "sampler2D envMapSampler = sampler_state\n", std::string(kWetDecl) + "sampler2D envMapSampler = sampler_state\n") &&
                      Replace(wet, "pixout WetPS(vtxCommonOut IN)\n{\n  pixout OUT;  \n",
                              "pixout CryMT_WetBody(vtxCommonOut IN, out float4 crymtK, out float4 crymtDir)\n{\n  pixout OUT;  \n  crymtK = 0;\n  crymtDir = 0;\n") &&
                      Replace(wet, "  envMap = saturate(envMap *2-1) * fFresnel;\n",
                              "  envMap = saturate(envMap *2-1) * fFresnel;\n  envMap = CryMT_WetEnv(envMap, vReflectionWS, vNormal, IN.tcBase.w, fFresnel, crymtK, crymtDir); // CryMT\n") &&
                      Replace(wet, "  half4 cFinal = 0;\n", "  crymtK.rgb *= fOcclShadowAcc * WetMultiplier; // CryMT\n  half4 cFinal = 0;\n") &&
                      Replace(wet, "//////////////////////////////// technique ////////////////\n", std::string(kWetPS) + "//////////////////////////////// technique ////////////////\n") &&
                      Replace(wet, "    PixelShader = compile ps_Auto WetPS() GeneralPS;\n", "    PixelShader = compile ps_Auto CryMT_WetPS() GeneralPS;\n") &&
                      // CommonRainPass.cfi (the rain layer pass on materials): dynamic engine cube + SSR instead of frost_refl2.dds
                      Replace(rainPass, "sampler2D rainEnvMap = sampler_state\n", std::string(kRainDecl) + "sampler2D rainEnvMap = sampler_state\n") &&
                      Replace(rainPass, "pixout Common_RainLayerPS(vtxCommonOut IN)\n{\n  pixout OUT;\n",
                              "pixout CryMT_RainBody(vtxCommonOut IN, out float4 crymtK, out float4 crymtDir)\n{\n  pixout OUT;\n  crymtK = 0;\n  crymtDir = 0;\n") &&
                      Replace(rainPass, "  // Attenuate wet amount at distance\n  OUT.screenProj.z *= (1-saturate(OUT.screenProj.w*0.005));\n",
                              "  // CryMT: smooth per-pixel radial rain attenuation in PS (no per-mesh seam)\n") &&
                      Replace(rainPass, "  half fWetBlendAmount = IN.screenProj.z;\n",
                              "  half fWetBlendAmount = IN.screenProj.z * (1.0 - smoothstep(90.0, 250.0, length(IN.vView.xyz))); // CryMT: smooth radial fade\n") &&
                      Replace(rainPass, "  half4 cWaves = tex2D(rainWavesMap, IN.tcBase.wz);\n",
                              "  half4 cWaves = CryMT_RainWaves(rainWavesMap, IN.tcBase.wz); // CryMT: stochastic rain ripples\n") &&
                      Replace(rainPass, "  envMap *= fFresnel;\n",
                              "  envMap *= fFresnel;\n  envMap = CryMT_RainEnv(envMap, vReflectionWS, fFresnel, crymtK, crymtDir); // CryMT\n") &&
                      Replace(rainPass, "  cFinal *= fWetBlendAmount;\n",
                              "  cFinal *= fWetBlendAmount;\n"
                              "  crymtK.rgb *= cDiffuse * IN.vNormal.w * fWetBlendAmount; // CryMT\n"
                              "  crymtDir.xyz *= clamp(dot(cDiffuse, float3(0.2126, 0.7152, 0.0722)), 0.0156, 32);\n"
                              "#if %_RT_NEAREST\n  if (crymtDir.w > 0)\n    crymtDir.w += 2;\n#endif\n") &&
                      Replace(rainPass, "//////////////////////////////// technique ////////////////\n\ntechnique RainPass\n",
                              std::string(kRainPS) + "//////////////////////////////// technique ////////////////\n\ntechnique RainPass\n") &&
                      Replace(rainPass, "    PixelShader = compile ps_Auto Common_RainLayerPS() RainLayerPS;\n",
                              "    PixelShader = compile ps_Auto CryMT_RainLayerPS() RainLayerPS;\n"))) &&
                    // Local FogVolume volumetric GI + sun shadows (CryMT_FogVolume, CRYMT_VFOG_VOLUMES)
                    (!vfogShaders ||
                     (Replace(fogVol, "sampler2D sceneDepthSampler = sampler_state\n",
                              std::string(kFogVolDecl) + "sampler2D sceneDepthSampler = sampler_state\n") &&
                      Replace(fogVol, "pixout FogVolumeEllipsoidPS(", "pixout CryMT_FogVolumeEllipsoidCompositePS(") &&
                      Replace(fogVol, "    PixelShader = compile ps_Auto FogVolumeEllipsoidPS();\n",
                              "    PixelShader = compile ps_Auto CryMT_FogVolumeEllipsoidCompositePS();\n") &&
                      Replace(fogVol, "pixout FogVolumeBoxPS(", "pixout CryMT_FogVolumeBoxCompositePS(") &&
                      Replace(fogVol, "    PixelShader = compile ps_Auto FogVolumeBoxPS();\n",
                              "    PixelShader = compile ps_Auto CryMT_FogVolumeBoxCompositePS();\n") &&
                      Replace(fogVol, "    SrcBlend = SrcAlpha;\n    DestBlend = InvSrcAlpha;\n    AlphaBlendEnable = true;\n    ColorWriteEnable = RED|GREEN|BLUE;\n\n    PixelShader = compile ps_Auto CryMT_FogVolumeEllipsoidCompositePS();",
                              "    SrcBlend = One;\n    DestBlend = InvSrcAlpha;\n    AlphaBlendEnable = true;\n    ColorWriteEnable = RED|GREEN|BLUE;\n\n    PixelShader = compile ps_Auto CryMT_FogVolumeEllipsoidCompositePS();") &&
                      Replace(fogVol, "    SrcBlend = SrcAlpha;\n    DestBlend = InvSrcAlpha;\n    AlphaBlendEnable = true;\n\n    ColorWriteEnable = RED|GREEN|BLUE;\n\n    PixelShader = compile ps_Auto CryMT_FogVolumeBoxCompositePS();",
                              "    SrcBlend = One;\n    DestBlend = InvSrcAlpha;\n    AlphaBlendEnable = true;\n\n    ColorWriteEnable = RED|GREEN|BLUE;\n\n    PixelShader = compile ps_Auto CryMT_FogVolumeBoxCompositePS();") &&
                      Replace(fogVol, "\tfloat fog = 1 - exp2( -globalDensity.y * fogInt );\t\t\t\n\tOUT.Color = float4( fogColor.xyz, fog );\n",
                              "\tfloat3 sun = CryMT_FogSun(IN.hPosTexProj, tS * cameraLookDirInWS, dist, cameraLookDirInWS, heightFallOffDirScaled, sceneDepth, fogInt);\n"
                              "\tfloat fog = saturate(1 - exp2( -globalDensity.y * fogInt ));\n\tOUT.Color = float4( fogColor.xyz * fog + sun, fog );\n") &&
                      Replace(fogVol, "\tfloat fog = 1 - exp2( -globalDensity.y * fogInt );\n\tOUT.Color = float4( fogColor.xyz, fog );\n",
                              "\tfloat3 sun = CryMT_FogSun(IN.hPosTexProj, tS * cameraLookDirInWS, dist, cameraLookDirInWS, heightFallOffDirScaled, sceneDepth, fogInt);\n"
                              "\tfloat fog = saturate(1 - exp2( -globalDensity.y * fogInt ));\n\tOUT.Color = float4( fogColor.xyz * fog + sun, fog );\n"))) &&
                    (!pbrEnv ||
                     // the field in the real struct fragPass, shadeLib.cfi's (fragLib.cfi's is documentation inside a comment)
                     (Replace(shadeLib, "  half3 cEnvironment;    // environment map\n",
                              "  half3 cEnvironment;    // environment map\n  half crymtSunEnv;      // CryMT PBR-lite: the share of the environment's sun hidden (its shadow)\n") &&
                      Replace(frag, "      fOcclShadow = saturate( 1 - dot(crymtMask, ShadowChanMask));                    // 1 alu\n",
                              "      fOcclShadow = saturate( 1 - dot(crymtMask, ShadowChanMask));                    // 1 alu\n"
                              "    half crymtSpecShadow = CryMT_SpecShadow(saturate(1 - dot(crymtMask, ShadowChanMask)), fOcclShadow); // CryMT PBR-lite\n"
                              "#ifdef CRYMT_IS_GLASS\n"
                              "    if (nType == LT_DIRECTIONAL)\n"
                              "    {\n"
                              "      half crymtGlassVoxSun = CryMT_GIParticleSun(1.0, crymtGlassVol);\n"
                              "#if %_RT_NEAREST\n"
                              "      half crymtGlassBiasScale = 0.0;\n"
                              "#else\n"
                              "      half crymtGlassBiasScale = 1.0;\n"
                              "#endif\n"
                              "      half crymtGlassCsmSun = CryMT_GlassShadow(pPass.IN.vView.xyz, pPass.mTangentToWS[2], pPass.vNormal.xyz, WorldLightPos.xyz, crymtGlassBiasScale);\n"
                              "      fOcclShadow = min(crymtGlassVoxSun, crymtGlassCsmSun);\n"
                              "      crymtSpecShadow = 1.0;\n"
                              "    }\n"
                              "#endif\n") &&
                      Replace(frag, "      pLight.fOcclShadow = fOcclShadow;\n",
                              "#if D3D10\n"
                              "#ifndef CRYMT_IS_GLASS\n"
                              "#if !%GRASS && !%LEAVES\n"
                              "      int crymtMsMode = CryMT_MicroShadowMode();\n"
                              "      if (crymtMsMode > 0)\n"
                              "      {\n"
                              "        half crymtIsSkin = pPass.crymtLightPbr.w > 1.5 ? 1.0 : 0.0;\n"
                              "        half crymtSkinPbr3p = 0.0;\n"
                              "#if !%_RT_NEAREST\n"
                              "        crymtSkinPbr3p = (crymtIsSkin > 0.5 && pPass.crymtLightPbr.x > 0.5) ? 1.0 : 0.0;\n"
                              "#endif\n"
                              "        half crymtMsNdl = (crymtSkinPbr3p > 0.5)\n"
                              "          ? saturate(dot(vAmbientNormal.xyz, vLight.xyz) * 0.75 + 0.12)\n"
                              "          : (crymtIsSkin > 0.5 ? (dot(vAmbientNormal.xyz, vLight.xyz) * 0.5 + 0.5) : fNdotL);\n"
                              "        half crymtMAo = pPass.crymtPbr.z > 0.5\n"
                              "          ? pPass.crymtPbr.y\n"
                              "          : lerp(1.0, saturate(pPass.cBumpMap.z), crymtSkinPbr3p > 0.5 ? 0.30 : (crymtIsSkin > 0.5 ? 0.18 : 0.35));\n"
                              "        half crymtScreenMs = 1.0;\n"
                              "        if (crymtMsMode == 3)\n"
                              "        {\n"
                              "          half crymtGiOpen = saturate(1.0 - CryMT_GIShare(CryMT_GI(pPass.IN.screenProj).w));\n"
                              "#if %_RT_NEAREST\n"
                              "          crymtMAo *= lerp(1.0, crymtGiOpen, 0.85);\n"
                              "#else\n"
                              "          crymtMAo *= lerp(1.0, crymtGiOpen, 0.40);\n"
                              "#endif\n"
                              "        }\n"
                              "        else\n"
                              "        {\n"
                              "          half crymtLocalGtao = CryMT_LocalGtao(pPass.IN.screenProj);\n"
                              "#if %_RT_NEAREST\n"
                              "          half crymt1pGtaoW = 0.75;\n"
                              "          half crymt1pGtao = lerp(1.0, max(crymtLocalGtao, 0.18), crymt1pGtaoW);\n"
                              "          if (crymtMsMode == 2)\n"
                              "          {\n"
                              "            half crymtGiOpen = saturate(1.0 - CryMT_GIShare(CryMT_GI(pPass.IN.screenProj).w));\n"
                              "            half crymtRoof = CryMT_RoofMask(pPass.IN.screenProj);\n"
                              "            crymtMAo *= lerp(lerp(1.0, crymtGiOpen, 0.85), crymt1pGtao, crymtRoof);\n"
                              "          }\n"
                              "          else\n"
                              "          {\n"
                              "            crymtMAo *= crymt1pGtao;\n"
                              "          }\n"
                              "#else\n"
                              "          half crymtAngleW = (crymtSkinPbr3p > 0.5)\n"
                              "            ? lerp(1.0, 0.08, smoothstep(0.10, 0.62, crymtMsNdl))\n"
                              "            : lerp(1.0, 0.45, smoothstep(0.15, 0.80, crymtMsNdl));\n"
                              "          half crymtGtaoOcc = saturate(1.0 - crymtLocalGtao);\n"
                              "          half crymtWorldStr = crymtSkinPbr3p > 0.5 ? 0.72 : (crymtIsSkin > 0.5 ? 0.28 : (pPass.crymtPbr.z > 0.5 ? 0.45 : 0.60));\n"
                              "          crymtScreenMs = 1.0 - crymtGtaoOcc * crymtAngleW * crymtWorldStr;\n"
                              "          if (crymtSkinPbr3p > 0.5)\n"
                              "            crymtMAo *= lerp(1.0, crymtLocalGtao, 0.35 * (1.0 - smoothstep(0.25, 0.75, crymtMsNdl)));\n"
                              "#endif\n"
                              "        }\n"
                              "        half crymtMsRaw = CryMT_MicroShadow(crymtMAo, crymtMsNdl) * crymtScreenMs;\n"
                              "        half crymtSkinSideW = smoothstep(0.80, 0.15, crymtMsNdl);\n"
                              "        half crymtMsMul = (crymtSkinPbr3p > 0.5) ? lerp(1.0, crymtMsRaw, 0.18 + 0.57 * crymtSkinSideW) : crymtMsRaw;\n"
                              "        fOcclShadow *= crymtMsMul;\n"
                              "      }\n"
                              "#endif\n"
                              "      if (nType != LT_DIRECTIONAL)\n"
                              "        fOcclShadow *= (1.0 - CryMT_LocalContactShadow(pPass.IN.screenProj) * 0.85);\n"
                              "#ifdef CRYMT_IS_SKIN\n"
                              "      if (pPass.crymtLightPbr.x > 0.5 && pPass.crymtLightPbr.y > 0.001)\n"
                              "      {\n"
                              "        if (nType == LT_DIRECTIONAL)\n"
                              "        {\n"
                              "          half crySunT = CryMT_SkinSunTrans(pPass.IN.vView.xyz);\n"
                              "          pPass.crymtLightPbr.z = (crySunT >= 0.0) ? crySunT : fOcclShadow;\n"
                              "        }\n"
                              "        else\n"
                              "        {\n"
                              "          half cryLocVis = saturate(1.0 - dot(crymtMask, ShadowChanMask));\n"
                              "          if (cryLocVis < 0.99 && dot(ShadowChanMask, half4(1, 1, 1, 1)) > 0.01)\n"
                              "          {\n"
                              "            float2 cryScrUv = pPass.IN.screenProj.xy / max(pPass.IN.screenProj.w, 1e-4);\n"
                              "            float cryDist = max(length(pPass.IN.vView.xyz), 0.7);\n"
                              "            float cryRad = clamp(0.032 / cryDist, 0.006, 0.036);\n"
                              "            float2 cryRx = float2(cryRad * 0.56, 0.0);\n"
                              "            float2 cryRy = float2(0.0, cryRad);\n"
                              "            float2 cryRd = float2(cryRad * 0.40, cryRad * 0.70);\n"
                              "            half cryNb = 0.0;\n"
                              "            cryNb = max(cryNb, saturate(1.0 - dot(tex2Dlod(shadowOccludeMapSampler, float4(cryScrUv + cryRx, 0, 0)), ShadowChanMask)));\n"
                              "            cryNb = max(cryNb, saturate(1.0 - dot(tex2Dlod(shadowOccludeMapSampler, float4(cryScrUv - cryRx, 0, 0)), ShadowChanMask)));\n"
                              "            cryNb = max(cryNb, saturate(1.0 - dot(tex2Dlod(shadowOccludeMapSampler, float4(cryScrUv + cryRy, 0, 0)), ShadowChanMask)));\n"
                              "            cryNb = max(cryNb, saturate(1.0 - dot(tex2Dlod(shadowOccludeMapSampler, float4(cryScrUv - cryRy, 0, 0)), ShadowChanMask)));\n"
                              "            cryNb = max(cryNb, saturate(1.0 - dot(tex2Dlod(shadowOccludeMapSampler, float4(cryScrUv + cryRd, 0, 0)), ShadowChanMask)));\n"
                              "            cryNb = max(cryNb, saturate(1.0 - dot(tex2Dlod(shadowOccludeMapSampler, float4(cryScrUv - cryRd, 0, 0)), ShadowChanMask)));\n"
                              "            cryLocVis = max(cryLocVis, cryNb * 0.65);\n"
                              "          }\n"
                              "          pPass.crymtLightPbr.z = cryLocVis;\n"
                              "        }\n"
                              "      }\n"
                              "#endif\n"
                              "#endif\n"
                              "#endif\n"
                              "      pLight.fOcclShadow = fOcclShadow;\n      pLight.cSpecular.xyz *= crymtSpecShadow; // CryMT PBR-lite: no highlight in shadow\n") &&
                      Replace(frag, "    if (pPass.bParallaxOcclusionMapping)\n    {\n      float3 light = mul(pPass.mTangentToWS, vLight.xyz);\n",
                              "    if (nType == LT_DIRECTIONAL) // CryMT PBR-lite: the sun in the environment hidden in its shadow\n"
                              "#ifdef CRYMT_IS_GLASS\n"
                              "      pPass.crymtSunEnv = CryMT_SunEnvOcc(fOcclShadow, pPass.vReflVec, vLight, pPass.fSpecPow);\n"
                              "#else\n"
                              "      pPass.crymtSunEnv = CryMT_SunEnvOcc(saturate(1 - dot(crymtMask, ShadowChanMask)), pPass.vReflVec, vLight, pPass.fSpecPow);\n"
                              "#endif\n\n"
                              "    if (pPass.bParallaxOcclusionMapping)\n    {\n      float3 light = mul(pPass.mTangentToWS, vLight.xyz);\n") &&
                      Replace(frag, "    pPass.cEnvironment.xyz *= ( pPass.cAmbientAcc.xyz + pPass.cDiffuseAcc.xyz ) ;                 // 2 alu\n",
                              "    pPass.cEnvironment.xyz *= ( pPass.cAmbientAcc.xyz + pPass.cDiffuseAcc.xyz ) ;                 // 2 alu\n"
                              "    pPass.cEnvironment.xyz *= (1 - pPass.crymtSunEnv) * CryMT_EnvShape(pPass.cGlossMap.xyz * MatSpecColor.xyz, pPass.fNdotE,\n"
                              "                                                                     CryMT_EnvPow(pPass.fSpecPow, pPass.crymtEnvCube), pPass.vReflVec,\n"
                              "                                                                     pPass.mTangentToWS[2], pPass.vNormal); // CryMT PBR-lite\n"))) &&
                    // Illum's lights (kLightPbr; 2026-11-19, the PBR agreement): their switches in fragPass (shadeLib's real
                    // struct), set by fragLib after frag_custom_begin where Illum marked the pass; Smith G and N.L on Illum's
                    // lobe; the Fresnel per light by its half vector (its white share kept apart for the composition's
                    // CryMT_SpecFresnel; only with the composition's Fresnel patch); energy conservation of the diffuse.
                    (!pbrLight ||
                     (Replace(shadeLib, "  half3 cEnvironment;    // environment map\n",
                              "  half3 cEnvironment;    // environment map\n"
                              "  half4 crymtLightPbr;   // CryMT PBR-lite, Illum's lights: x Smith G and N.L, y the Fresnel per light, z energy conservation (1 on); w 1=Illum, 2=HumanSkin\n"
                              "  half3 crymtSpecL;      // ... the lights' specular without its Fresnel share\n"
                              "  half3 crymtSpecW;      // ... that share (towards white)\n"
                              "  half4 crymtPbr;        // CryMT: the .pbr companion (CryMT_PbrRA): x roughness, y AO, z 1 when there is one\n"
                              "  half4 crymtTruePbr;    // CryMT True PBR v2: x r_aa, y 1/stockBrightness, z isTruePbr, w specAA variance\n"
                              "  half  crymtSkinCurv;   // CryMT: geometric screen-space curvature for HumanSkin\n"
                              "  half  crymtSkinSpecMul; // CryMT: HumanSkin SpecularStrenght (copied in HumanSkin frag_custom_begin)\n"
                              "  half3 crymtSkinParams; // CryMT: HumanSkin (DiffusionAmount, SubsurfaceStrenght, RimStrenght)\n"
                              "  half3 crymtSkinAlbPbr; // CryMT: HumanSkin diffuse map with gentler Melanin for linear SkinPBR\n"
                              "  half3 crymtSkinSssTex; // CryMT: HumanSkin raw unscaled subsurface map\n") &&
                      Replace(shadeLib, "//////////////////////////////// Cook-Torrance model ////////////////////////",
                              std::string(kLightPbr) + "//////////////////////////////// Cook-Torrance model ////////////////////////") &&
                      Replace(illum, "void frag_custom_begin( inout fragPass pPass )\n{\n",
                              "void frag_custom_begin( inout fragPass pPass )\n{\n  pPass.crymtLightPbr.w = 1; // CryMT PBR-lite: Illum's lights (fragLib sets their switches)\n") &&
                      Replace(illum, "  pLight.fNdotL = saturate(pLight.fNdotL);\n  \n  half3 cDiffuse = pLight.cDiffuse.xyz * pLight.fNdotL;                                            // 1 alu\n  half fSpec = Phong(pPass.vReflVec, pLight.vLight,  pPass.fSpecPow); // 4 alu",
                              "  pLight.fNdotL = saturate(pLight.fNdotL);\n"
                              "#if D3D10\n"
                              "  if (pPass.crymtTruePbr.z > 0.5)\n"
                              "  {\n"
                              "    half3 cryH = normalize(pPass.vView.xyz + pLight.vLight.xyz);\n"
                              "    half cryNoV = max(saturate(pPass.fNdotE), 1e-4);\n"
                              "    half cryNoL = pLight.fNdotL;\n"
                              "    half cryNoH = saturate(dot(pPass.vNormal.xyz, cryH));\n"
                              "    half cryVoH = saturate(dot(pPass.vView.xyz, cryH));\n"
                              "    half cryR = pPass.crymtTruePbr.x;\n"
                              "    float crySb = 1.0 / max((float)pPass.crymtTruePbr.y, 1e-3);\n"
                              "    float3 cryF0Lin = pow(saturate((float3)pPass.cGlossMap.xyz * (float3)MatSpecColor.xyz * (float)pPass.crymtTruePbr.y), 2.2);\n"
                              "    half3 cryF0 = (half3)cryF0Lin;\n"
                              "    half3 cryF = CryMT_SchlickF90(cryF0, cryVoH);\n"
                              "    half2 cryAB = (half2)CryMT_EnvBRDF_AB(cryR, cryNoV);\n"
                              "    half3 cryMS = 1.0 + cryF0 * (1.0 / max(cryAB.x + cryAB.y, 0.1) - 1.0);\n"
                              "    half cryDV = CryMT_GGX_DV(cryNoH, cryNoV, cryNoL, cryR);\n"
                              "    half cryBurley = CryMT_BurleyDiffuse(cryNoV, cryNoL, cryVoH, cryR);\n"
                              "    float cryAtten = (float)pLight.fOcclShadow * pow(saturate((float)pLight.fFallOff), 2.2);\n"
                              "    float3 cryDiffLightLin = pow(max((float3)pLight.cDiffuse.xyz * (float3)pLight.cFilter * crySb, 0.0), 2.2);\n"
                              "    float3 cryDiffLin = cryDiffLightLin * ((float)cryNoL * (float)cryBurley * saturate(1.0 - (float3)cryF) * cryAtten);\n"
                              "    float3 crySpecLightLin = pow(max((float3)pLight.cSpecular.xyz * (float3)pLight.cFilter * crySb, 0.0), 2.2);\n"
                              "    float3 crySpecLin = crySpecLightLin * ((float)cryDV * (float3)cryF * (float3)cryMS * (float)cryNoL * 3.14159265 * cryAtten);\n"
                              "    pPass.cDiffuseAcc.xyz += (half3)cryDiffLin;\n"
                              "    pPass.cSpecularAcc.xyz += (half3)crySpecLin;\n"
                              "    return;\n"
                              "  }\n"
                              "#endif\n"
                              "  half3 cDiffuse = pLight.cDiffuse.xyz * pLight.fNdotL;                                            // 1 alu\n  half fSpec = Phong(pPass.vReflVec, pLight.vLight,  pPass.fSpecPow); // 4 alu\n"
                              "  if (pPass.crymtLightPbr.x > 0.5) // CryMT PBR-lite: Smith G and N.L on the lobe (Phong's: alpha^2 = 2 / (4 n + 2))\n"
                              "    fSpec *= CryMT_SmithNL(dot(pPass.vNormal.xyz, pLight.vLight.xyz), pPass.fNdotE, 2 / (4 * max(pPass.fSpecPow, 0) + 2));") &&
                      (!pbrFresnel ||
                       Replace(illum, "  pPass.cSpecularAcc.xyz += cSpecular.xyz * cK.xyz;",
                               "  // CryMT PBR-lite: the Fresnel per light (V.H): its white share apart, the rest times the specular colour later\n"
                               "  half crymtW = pPass.crymtLightPbr.y > 0.5 ? CryMT_FresnelW(pPass.vView.xyz, pLight.vLight.xyz) : 0;\n"
                               "  pPass.crymtSpecL += cSpecular.xyz * cK.xyz * (1 - crymtW);\n"
                               "  pPass.crymtSpecW += cSpecular.xyz * cK.xyz * crymtW;\n"
                               "  pPass.cSpecularAcc.xyz += cSpecular.xyz * cK.xyz * (1 - crymtW);")) &&
                      Replace(frag, "  half3 cDiffuse = ( pPass.cAmbientAcc.xyz + pPass.cDiffuseAcc.xyz ) * pPass.cDiffuseMap.xyz;  // 3 alu",
                              "  pPass.cAmbientAcc.xyz *= lerp(1, pPass.crymtPbr.y, pPass.crymtPbr.z); // CryMT: the .pbr's AO on the indirect light\n"
                              "  half3 cDiffuse = ( pPass.cAmbientAcc.xyz + pPass.cDiffuseAcc.xyz ) * pPass.cDiffuseMap.xyz;  // 3 alu\n"
                              "  if (pPass.crymtLightPbr.z > 0.5) // CryMT PBR-lite: energy conservation\n"
                              "    cDiffuse *= CryMT_DiffuseKeep(pPass.cGlossMap.xyz * MatSpecColor.xyz, pPass.fNdotE, pPass.fSpecPow);") &&
                      Replace(frag, "  if (pPass.bAlphaGlow)\n  {\n    cOut.xyz += pPass.cDiffuseMap.w * pPass.cDiffuseMap.xyz * pPass.fAlphaGlow_Multiplier;\n  }\n",
                              "  if (pPass.bAlphaGlow)\n  {\n    cOut.xyz += pPass.cDiffuseMap.w * pPass.cDiffuseMap.xyz * pPass.fAlphaGlow_Multiplier;\n  }\n"
                              "#if D3D10\n  if (pPass.crymtLightPbr.w > 0.5 && pPass.crymtLightPbr.w < 1.5)\n"
                              "    cOut.xyz += CryMT_PbrEmissive(pPass.IN.baseTC.xy); // CryMT: .pbr emissive (_emis.dds / scalar value * nits)\n#endif\n"))) &&
                    // The terrain's and decals' parallax occlusion mapping (kPom).
                    Replace(frag, "half4 frag_shared_output(inout fragPass pPass)\n{", std::string(kPom) + "half4 frag_shared_output(inout fragPass pPass)\n{") &&
                    Replace(frag, "   \tfloat2 offsetBest = ParallaxOcclusionMap(bumpTC.xy, lodBump, viewDir, 15, dispAmount);\n",
                            "   \tfloat2 offsetBest = CryMT_POMOld() ? ParallaxOcclusionMap(bumpTC.xy, lodBump, viewDir, 15, dispAmount)\n"
                            "                                       : CryMT_POM(bumpTC.xy, lodBump, viewDir, dispAmount); // CryMT\n") &&
                    Replace(metal, "  pPass.pCustom.vSurfaceRoughness = pPass.IN.baseTC.wz;\n",
                            std::string("  pPass.pCustom.vSurfaceRoughness = pPass.IN.baseTC.wz;\n") + kMetalEnvLevel) &&
                    Replace(frag, "  // do custom pass setup\n  frag_custom_begin(pPass);", std::string("  // do custom pass setup\n  frag_custom_begin(pPass);") + kEnvLevelAgain) &&
                    // The .pbr companion's roughness (Illum): inserted after kEnvLevelAgain's text so it runs before it (the
                    // environment is read again at this roughness) and before PBR-lite's specular AA.
                    (!pbrLight || Replace(frag, "  // do custom pass setup\n  frag_custom_begin(pPass);",
                                          std::string("  // do custom pass setup\n  frag_custom_begin(pPass);") + kPbrRoughness)) &&
                    // A (kGlossEnv) + pre-setup (derivatives + CryMT_LightPbrFlags): inserted last, so pre-setup runs first before kGlossEnv -> kPbrRoughness -> kEnvLevelAgain -> kPbrLiteAA.
                    (!pbrLight || Replace(frag, "  // do custom pass setup\n  frag_custom_begin(pPass);",
                                          std::string("  // do custom pass setup\n  frag_custom_begin(pPass);") + kPbrPreSetup + kGlossEnv)) &&
                    // True PBR v2 and updated HumanSkin final composition (runs before legacy PBR-lite composition).
                    (!pbrLight || Replace(frag, "void frag_final_composition( inout fragPass pPass, inout half3 cFinal )\n{  \n",
                                          "void frag_final_composition( inout fragPass pPass, inout half3 cFinal )\n{  \n"
                                          "#if D3D10\n"
                                          "  if (pPass.crymtTruePbr.z > 0.5)\n"
                                          "  {\n"
                                          "    float crySb = 1.0 / max((float)pPass.crymtTruePbr.y, 1e-3);\n"
                                          "    float3 cryF0Lin = pow(saturate((float3)pPass.cGlossMap.xyz * (float3)MatSpecColor.xyz * (float)pPass.crymtTruePbr.y), 2.2);\n"
                                          "    half3 cryF0 = (half3)cryF0Lin;\n"
                                          "    half cryR = pPass.crymtTruePbr.x;\n"
                                          "    half cryNoV = max(saturate(pPass.fNdotE), 1e-4);\n"
                                          "    float2 cryAB = CryMT_EnvBRDF_AB(cryR, cryNoV);\n"
                                          "    half cryF90 = saturate(dot(cryF0, half3(0.3333, 0.3333, 0.3333)) / 0.02);\n"
                                          "    half3 cryFibl = cryF0 * cryAB.x + cryF90 * cryAB.y;\n"
                                          "    half3 cryMS = 1.0 + cryF0 * (1.0 / max(cryAB.x + cryAB.y, 0.1) - 1.0);\n"
                                          "    float3 cryAlbSrgb = saturate((float3)pPass.cDiffuseMap.xyz * (pPass.nQuality != QUALITY_LOW ? (float3)MatDifColor.xyz * (float)pPass.crymtTruePbr.y : 1.0));\n"
                                          "    float3 cryAlbLin = pow(cryAlbSrgb, 2.2);\n"
                                          "    float3 cryAmbLin = pow(max((float3)pPass.cAmbientAcc.xyz * crySb, 0.0), 2.2) * (float)pPass.crymtPbr.y * saturate(1.0 - (float3)cryFibl * (float3)cryMS);\n"
                                          "    float3 cryDiffLin = (cryAmbLin + max((float3)pPass.cDiffuseAcc.xyz, 0.0)) * cryAlbLin;\n"
                                          "    float3 crySpecLin = max((float3)pPass.cSpecularAcc.xyz, 0.0);\n"
                                          "    float3 cryBaseLin = cryDiffLin + crySpecLin;\n"
                                          "#if %_RT_AMBIENT\n"
                                          "#if %_RT_NEAREST\n"
                                          "    half cryAoMicro = saturate(pPass.crymtPbr.y * saturate(pPass.cAOMapVal) * CryMT_LocalGtao(pPass.IN.screenProj));\n"
                                          "#else\n"
                                          "    half cryAoMicro = saturate(pPass.crymtPbr.y * CryMT_LocalGtao(pPass.IN.screenProj));\n"
                                          "#endif\n"
                                          "    half crySpecOcc = saturate(pow(max(cryNoV + cryAoMicro, 1e-4), exp2(-16.0 * cryR - 1.0)) - 1.0 + cryAoMicro);\n"
                                          "    if (!CryMT_MatSsrActive())\n"
                                          "    {\n"
                                          "      half4 cryGiF = CryMT_GI(pPass.IN.screenProj);\n"
                                          "      if (CryMT_GIFlags(cryGiF.w) > 0.5)\n"
                                          "      {\n"
                                          "        half cryGiOcc = smoothstep(0.12, 0.92, CryMT_GIShare(cryGiF.w));\n"
                                          "        half crySkyLum = max(dot((float3)g_PS_SkyColor.xyz, float3(0.2126, 0.7152, 0.0722)), 0.05);\n"
                                          "        half cryGiRatio = saturate(dot((float3)cryGiF.xyz, float3(0.2126, 0.7152, 0.0722)) / crySkyLum);\n"
                                          "        half cryMacroVis = saturate((1.0 - cryGiOcc) + cryGiRatio * 0.65);\n"
                                          "#if %_TT3_TCUBE\n"
                                          "        half cryBoxW = CryMT_BoxStrength(envMapSamplerCUBE, pPass.IN.vView.xyz);\n"
                                          "#else\n"
                                          "        half cryBoxW = CryMT_BoxStrength(CryMT_EnvSampler, pPass.IN.vView.xyz);\n"
                                          "#endif\n"
                                          "        crySpecOcc *= lerp(lerp(cryMacroVis * cryMacroVis, cryMacroVis, cryR), 1.0, cryBoxW);\n"
                                          "      }\n"
                                          "    }\n"
                                          "    float3 cryNg = pPass.mTangentToWS[2];\n"
                                          "    float cryLng = dot(cryNg, cryNg);\n"
                                          "    half cryHoriz = 1.0;\n"
                                          "    if (cryLng > 1e-6)\n"
                                          "    {\n"
                                          "      cryNg *= (dot(cryNg, pPass.vNormal.xyz) < 0 ? -1 : 1) * rsqrt(cryLng);\n"
                                          "      half cryH = saturate(1.0 + 1.3 * dot(normalize(pPass.vReflVec.xyz), cryNg));\n"
                                          "      cryHoriz = cryH * cryH;\n"
                                          "    }\n"
                                          "    float3 cryEnvW = max((float3)(cryFibl * cryMS * crySpecOcc * cryHoriz * (1.0 - pPass.crymtSunEnv)), 0.0);\n"
                                          "    float3 cryEnvG = max((float3)pPass.cEnvironment.xyz, 0.0);\n"
                                          "    float3 cryEnvLin = pow(cryEnvG, 2.2) * cryEnvW; // cube = rendered scene radiance (1x), no crySb (lights only)\n"
                                          "    float3 cryNoEnvG = pow(max(cryBaseLin, 0.0), 1.0 / 2.2);\n"
                                          "    float3 cryWithEnvG = pow(max(cryBaseLin + cryEnvLin, 0.0), 1.0 / 2.2);\n"
                                          "    float3 cryEnvSafe = max(cryEnvG, 0.5);\n"
                                          "    float3 cryWithSafeG = pow(max(cryBaseLin + pow(cryEnvSafe, 2.2) * cryEnvW, 0.0), 1.0 / 2.2);\n"
                                          "    float3 cryReflKG = max((cryWithSafeG - cryNoEnvG) / cryEnvSafe, 0.0);\n"
                                          "    pPass.crymtReflK = half4(min((half3)cryReflKG, 8.0), cryR);\n"
                                          "    pPass.crymtReflDir = half4(normalize(pPass.vReflVec.xyz), CryMT_ReflAbove(pPass.vReflVec.xyz, pPass.mTangentToWS[2], pPass.vNormal.xyz));\n"
                                          "    cFinal.xyz += (half3)cryWithEnvG;\n"
                                          "#else\n"
                                          "    cFinal.xyz += (half3)pow(max(cryBaseLin, 0.0), 1.0 / 2.2);\n"
                                          "#endif\n"
                                          "    return;\n"
                                          "  }\n"
                                          "  if (pPass.crymtLightPbr.w > 1.5 && pPass.crymtLightPbr.x > 0.5)\n"
                                          "  {\n"
                                          "    float skPbrAo = lerp(1.0, (float)pPass.crymtPbr.y, (float)pPass.crymtPbr.z);\n"
                                          "    float skCavOcc = saturate((float)pPass.crymtSkinCurv);\n"
                                          "    float3 skMatDif = (pPass.nQuality != QUALITY_LOW) ? (float3)MatDifColor.xyz : float3(1.0, 1.0, 1.0);\n"
                                          "    float3 skAmbTerm = (float3)pPass.cAmbientAcc.xyz * skCavOcc;\n"
                                          "    float3 skDiffuseG = max((skAmbTerm + (float3)pPass.cDiffuseAcc.xyz) * (float3)pPass.cDiffuseMap.xyz * skMatDif, 0.0);\n"
                                          "    float3 skDiffLin = pow(skDiffuseG, 2.2);\n"
                                          "    float3 skSpecLin = max((float3)pPass.cSpecularAcc.xyz, 0.0) * lerp(1.0, skCavOcc, 0.65);\n"
                                          "#if !%_RT_FOG\n"
                                          "    skSpecLin *= (float)CryMT_GISpecular(pPass.IN.screenProj);\n"
                                          "#endif\n"
                                          "    float3 skTotalG = pow(max(skDiffLin + skSpecLin, 0.0), 1.0 / 2.2);\n"
                                          "    float skPoreAo = pPass.bDiffuseBump ? clamp(dot((float3)pPass.vNormalDiffuse.xyz, (float3)pPass.vNormal.xyz), 0.20, 1.0) : 1.0;\n"
                                          "    float skAmbL = dot(max(skAmbTerm, 0.0), float3(0.2126, 0.7152, 0.0722));\n"
                                          "    float skDifL = dot(max((float3)pPass.cDiffuseAcc.xyz, 0.0), float3(0.2126, 0.7152, 0.0722));\n"
                                          "    float skAmbShare = skAmbL / (skAmbL + skDifL + 1e-3);\n"
                                          "    float skDirShare = 1.0 - skAmbShare;\n"
                                          "    float3 skAlbDemodG = clamp((float3)pPass.cDiffuseMap.xyz * lerp(1.0, skPoreAo, 0.85 * skAmbShare + 0.15) * lerp(1.0, skPbrAo, 0.55 * skAmbShare), 0.0, 1.0);\n"
                                          "    float skPoreMicro = 1.0;\n"
                                          "    if (!pPass.bDiffuseBump)\n"
                                          "    {\n"
                                          "      float3 skNgF = (float3)pPass.mTangentToWS[2];\n"
                                          "      float skNgFL2 = dot(skNgF, skNgF);\n"
                                          "      skNgF = (skNgFL2 > 1e-6) ? (skNgF * rsqrt(skNgFL2)) : (float3)pPass.vNormal.xyz;\n"
                                          "      float skNdotNg = clamp(dot((float3)pPass.vNormal.xyz, skNgF), 0.55, 1.0);\n"
                                          "      float skAmbMicro = lerp(1.0, skNdotNg, 0.75);\n"
                                          "      float skSunMicro = (pPass.crymtSkinAlbPbr.y > 1e-4)\n"
                                          "        ? clamp((float)pPass.crymtSkinAlbPbr.x / (float)pPass.crymtSkinAlbPbr.y, 0.70, 1.35)\n"
                                          "        : 1.0;\n"
                                          "      skPoreMicro = clamp(lerp(skAmbMicro, skSunMicro * lerp(1.0, skAmbMicro, 0.35), skDirShare), 0.70, 1.35);\n"
                                          "    }\n"
                                          "    float3 skAlbLin = clamp(pow(skAlbDemodG, 2.2) * pow(skPoreMicro, 0.95), 0.0, 3.8);\n"
                                          "    float skDiffAmt = saturate((float)pPass.crymtSkinParams.x);\n"
                                          "    float skRawSss = saturate((float)pPass.crymtSkinParams.y);\n"
                                          "    float skSssAmt = saturate(skRawSss * 0.60 + saturate((skDiffAmt - 0.30) / 0.70) * 0.45);\n"
                                          "    pPass.crymtReflK = half4(min((half3)skSpecLin, 16384.0), 0.0);\n"
                                          "    pPass.crymtReflDir = half4((half3)skAlbLin, (half)(-(0.05 + 0.95 * skSssAmt)));\n"
                                          "    cFinal.xyz += (half3)skTotalG;\n"
                                          "    return;\n"
                                          "  }\n"
                                          "#endif\n")) &&
                    Replace(metal, "void frag_custom_begin(inout fragPass pPass)\n{\n",
                            "void frag_custom_begin(inout fragPass pPass)\n{\n  // CryMT: Metal's environment reflection at 1.0 (fragLib's is 0.35; no preprocessor: CryFX failed on it)\n"
                            "  if (pPass.nReflectionMapping == 3)\n    pPass.cEnvironment *= 2.85;\n") &&
                    Replace(frag, "  // custom ambient pass\n  frag_custom_ambient(pPass, amb);", kGiAmbient) &&
                    Replace(frag, "  half3 cSpecular = pPass.cSpecularAcc.xyz * pPass.cGlossMap.xyz;                    // 2 alu",
                            "  half3 cSpecular = pPass.cSpecularAcc.xyz * pPass.cGlossMap.xyz;                    // 2 alu\n#if !%_RT_FOG\n  cSpecular *= CryMT_GISpecular(pPass.IN.screenProj); // CryMT GI: specular occlusion (lights and environment map)\n#endif") &&
                    // The baked occlusion (RAM, sky accessibility) and the SSAO term mixed by the GI's flags.
                    Replace(frag, "    amb.xyz\t*=\tpPass.cBumpMap.z*RamTex;", "    amb.xyz\t*=\tCryMT_GIBakedMix(pPass.IN.screenProj, pPass.cBumpMap.z*RamTex, 2);") &&
                    Replace(frag, "    amb.xyz *= GetSkyAmount(", "    amb.xyz *= CryMT_GIBakedMix(pPass.IN.screenProj, GetSkyAmount(") &&
                    Replace(frag, "    pPass.IN.screenProj.xyzw);\n #else", "    pPass.IN.screenProj.xyzw), 4);\n #else") &&
                    Replace(frag, "#if !%_RT_FOG // Skip alpha blended objects",
                            "#ifndef CRYMT_IS_GLASS\n#if !%_RT_FOG // Skip alpha blended objects") &&
                    Replace(frag, "    pPass.cAmbientAcc.xyz += ((1.f-vAO.z)*8.f); // positive fill lights\n  }\n#endif",
                            "    pPass.cAmbientAcc.xyz += ((1.f-vAO.z)*8.f); // positive fill lights\n  }\n#endif\n#endif") &&
                    Replace(frag, "    pPass.cAOMapVal = vAO.x*vAO.y*vAO.w;",
                            "  #if %GRASS\n    pPass.cAOMapVal = vAO.x * CryMT_GITerrainAOMix(pPass.IN.screenProj, vAO.y) * vAO.w; // CryMT GI: grass keeps the engine's SSAO\n  #elif %LEAVES\n    pPass.cAOMapVal = CryMT_LeavesSSAOMix(pPass.IN.screenProj, vAO.x) * CryMT_GITerrainAOMix(pPass.IN.screenProj, vAO.y) * vAO.w; // CryMT GI: leaves by the panel's mode\n  #elif %_RT_NEAREST\n    #ifdef CRYMT_IS_SKIN\n      #if D3D10\n        pPass.cAOMapVal = CryMT_SkinPbrOn() ? (vAO.x * vAO.w) : (vAO.x * CryMT_GITerrainAOMix(pPass.IN.screenProj, vAO.y) * vAO.w);\n      #else\n        pPass.cAOMapVal = vAO.x * CryMT_GITerrainAOMix(pPass.IN.screenProj, vAO.y) * vAO.w;\n      #endif\n    #else\n      pPass.cAOMapVal = vAO.x * CryMT_GITerrainAOMix(pPass.IN.screenProj, vAO.y) * vAO.w; // CryMT GI: keep engine SSAO on 1P weapon/hands\n    #endif\n  #else\n    pPass.cAOMapVal = CryMT_GISSAOMix(pPass.IN.screenProj, vAO.x) * CryMT_GITerrainAOMix(pPass.IN.screenProj, vAO.y) * vAO.w; // CryMT GI\n  #endif") &&
                    Replace(terrain, "AmbientOp.xyz * IN.Color.a * (vAO.x * vAO.y * vAO.w)); // ambient",
                            "CryMT_GIAmbient(AmbientOp.xyz * CryMT_GIBakedMix(IN.screenProj, IN.Color.a, 16), IN.screenProj) * "
                            "(CryMT_GISSAOMix(IN.screenProj, vAO.x) * CryMT_GITerrainAOMix(IN.screenProj, vAO.y) * vAO.w)); // ambient (CryMT GI)") &&
                    // The deferred shadows rebuild a pixel's point where the jittered depth's point lies (CryMT_JitterPixels).
                    Replace(shadowMask, "float4 vBasisMagnitudes\t: PB_TempData[14];\n", std::string("float4 vBasisMagnitudes\t: PB_TempData[14];\n") + kJitterDecl) &&
                    Replace(shadowMask, "    P0 = CalcHomogeneousPos(SceneDepth, IN.WPos.xy);",
                            "    P0 = CalcHomogeneousPos(SceneDepth, IN.WPos.xy - CryMT_JitterPixels(IN.ScreenTC.xy)); // CryMT: the DLAA jitter") &&
                    // Blended particles (smoke, dust) take the GI for their ambient.
                    Replace(particles, "pixout ParticlePS(v2f IN)\n",
                            std::string(kPVolDecl) + "pixout CryMT_ParticleCore(v2f IN)\n") &&
                    Replace(particles, "  pixout OUT;\n  int nQuality = GetShaderQuality();\n",
                            "  pixout OUT;\n  int nQuality = GetShaderQuality();\n  CryMT_PVol cryVol = CryMT_PVolAt(IN.vView.xyz); // CryMT: the GI volumes at this particle\n") &&
                    Replace(particles, "  #if %_RT_AMBIENT\n    cDiffAcc.xyz += Ambient.xyz;\n    finalColor.xyz += Ambient.xyz;      \n  #endif\n",
                            "  #if %_RT_AMBIENT\n    half3 cryAmbient = Ambient.xyz;\n  #if %_RT_ALPHABLEND\n    cryAmbient = CryMT_GIParticleAmbient(cryAmbient, cryVol, IN.Color.a); // CryMT GI: smoke and dust\n  #endif\n    cDiffAcc.xyz += cryAmbient;\n    finalColor.xyz += cryAmbient;\n  #endif\n") &&
                    Replace(particles, "      // Shadow occlusion\n      half fShadow = saturate( 1-dot(shadowOccl, ShadowChanMask) );\n",
                            "      // Shadow occlusion\n      half fShadow = saturate( 1-dot(shadowOccl, ShadowChanMask) );\n    #if %_RT_ALPHABLEND\n      if (nType == LT_DIRECTIONAL)\n        fShadow = CryMT_GIParticleSun(fShadow, cryVol); // CryMT: the sun's visibility at the particle\n    #endif\n") &&
                    Replace(particles, "    PixelShader = compile ps_Auto ParticlePS() GeneralPS;    \n",
                            "    PixelShader = compile ps_Auto CryMT_ParticlePS() GeneralPS;    \n") &&
                    Replace(particles, "    PixelShader = compile ps_Auto ParticlePS() GeneralPS; \n",
                            "    PixelShader = compile ps_Auto CryMT_ParticlePS() GeneralPS; \n") &&
                    // The z-prepass marks alpha-tested surfaces (the foliage mask).
                    Replace(zpass, "pixout Common_ZPassPS(vert2fragZ IN)\n{\n\tpixout OUT = (pixout)0;\n",
                            "// CryMT: the z-prepass also marks alpha-tested surfaces (leaves, grass, nets) in a second target that CryMT's back\n// end binds (without it the output goes nowhere): contact shadows and GTAO leave them out as occluders.\n#if D3D10\nstruct pixout_cryzpass\n{\n  float4 Color : COLOR0;\n  float4 Foliage : COLOR1;\n  float4 Velocity : COLOR2; // CryMT: wind-bent vegetation's screen move (CryMT_ZPassPS below)\n};\n#else\nstruct pixout_cryzpass\n{\n  float4 Color : COLOR0;\n};\n#endif\n\npixout_cryzpass CryMT_ZPassCore(vert2fragZ IN)\n{\n\tpixout_cryzpass OUT = (pixout_cryzpass)0;\n") &&
                    Replace(zpass, "\t\t#if %_RT_ALPHATEST\n\t\t\tfloat baseColor = tex2D(diffuseMapSampler, IN.baseTC.xy).w;\n",
                            "\t\t#if %_RT_ALPHATEST\n\t\t\tfloat baseColor = tex2D(diffuseMapSampler, IN.baseTC.xy).w;\n#if D3D10\n  #if %GRASS\n\t\t\tOUT.Foliage = 0.6; // CryMT: grass (keeps the engine's SSAO, see fragLib)\n  #else\n\t\t\tOUT.Foliage = 1; // CryMT\n  #endif\n#endif\n") &&
                    Replace(zpass, "//////////////////////////////// technique ////////////////\n\ntechnique ZPass",
                            "// The engine's own z-prepass pixel shader (Methagen.cfx names it): CryMT_ZPassPS without the foliage mask. The ZPass\n// technique below uses CryMT_ZPassPS: the precompiled shared cache (ShaderCache.pak) holds Common_ZPassPS by name\n// and kept the unpatched one.\npixout Common_ZPassPS(vert2fragZ IN)\n{\n  pixout OUT;\n  OUT.Color = CryMT_ZPassCore(IN).Color;\n  return OUT;\n}\n\n" + std::string(kZPassVelocity) + "//////////////////////////////// technique ////////////////\n\ntechnique ZPass") &&
                    Replace(zpass, "compile ps_3_0 Common_ZPassPS() ZPS;",
                            "compile ps_3_0 CryMT_ZPassPS() ZPS;") &&
                    Replace(zpass, "compile ps_Auto Common_ZPassPS() ZPS;",
                            "compile ps_Auto CryMT_ZPassPS() ZPS;") &&
                    Replace(zpass, "compile vs_3_0 Common_ZPassVS() ZVS;", "compile vs_3_0 CryMT_ZPassVS() ZVS;") &&
                    Replace(zpass, "compile vs_Auto Common_ZPassVS() ZVS;", "compile vs_Auto CryMT_ZPassVS() ZVS;") &&
                    // DLSS's bias mask from water and particles (kWaterMask, kWaterVolsMask, kParticleMask).
                    Replace(water, "pixout WaterPS(v2fWater IN)\n", "pixout CryMT_WaterCore(v2fWater IN)\n") &&
                    Replace(water, "//////////////////////////////// technique ////////////////\n\ntechnique Water\n",
                            std::string(kWaterMask) + "//////////////////////////////// technique ////////////////\n\ntechnique Water\n") &&
                    Replace(waterVols, "pixout WaterSurfacePS(v2fReflect IN)\n", "pixout CryMT_WaterVolCore(v2fReflect IN)\n") &&
                    Replace(waterVols, "//////////////////////////////// technique ////////////////\n\ntechnique General\n",
                            std::string(kWaterVolsMask) + "//////////////////////////////// technique ////////////////\n\ntechnique General\n") &&
                    // Glass (Glass.cfx): isolate from background screen-space AO/shadows/GI, add 3D GI + voxel sun shadow (CryMT_PVolAt),
                    // VisArea box projection + roughness mip LOD, %_RT_NEAREST depth-aware frosted refraction blur, Beer-Lambert
                    // absorption, and reactive/bias mask.
                    // Note: frag_custom_begin in Glass.cfx precedes #include "fragLib.cfi", so declare CRYMT_IS_GLASS + box/env helpers after VertexLib.cfi.
                    Replace(glass, "#include \"VertexLib.cfi\"\n",
                            std::string("#define CRYMT_IS_GLASS 1\n#include \"VertexLib.cfi\"\n") + kEnvSamplerDecl + kGiCoreDecl + kEnvBoxDecl + kPbrLite) &&
                    Replace(glass,
                            "  half3 cRefraction;     // refraction map\n"
                            "};",
                            "  half3 cRefraction;     // refraction map\n"
                            "  half3 cGlassAmb;       // CryMT: 3D GI ambient for True PBR Glass (no double cAmbient*cEnv)\n"
                            "};") &&
                    Replace(glass,
                            "sampler2D envMapSamplerRefr\n"
                            "{\n"
                            "  Texture = $SceneTarget;\n"
                            "  MinFilter = POINT;\n"
                            "  MagFilter = POINT;\n"
                            "  MipFilter = POINT;  \n"
                            "  AddressU = Clamp;\n"
                            "  AddressV = Clamp;   \n"
                            "};\n",
                            std::string("sampler2D envMapSamplerRefr\n"
                                        "{\n"
                                        "  Texture = $SceneTarget;\n"
                                        "  MinFilter = POINT;\n"
                                        "  MagFilter = POINT;\n"
                                        "  MipFilter = POINT;  \n"
                                        "  AddressU = Clamp;\n"
                                        "  AddressV = Clamp;   \n"
                                        "};\n\n") + kGlassFrostedDecl) &&
                    Replace(glass,
                            "#if %GRADIENT_COLORING\n\n"
                            "  float GradientMultiplier\n"
                            "  <      \n"
                            "    psregister = PS_REG_PM_5.x;\n"
                            "    string UIName = \"Gradient multiplier\";      \n"
                            "    string UIWidget = \"slider\";\n"
                            "    float UIMin = 0.0;\n"
                            "    float UIMax = 10.0;\n"
                            "    float UIStep = 0.001;\n"
                            "  > = 1.0;\n\n"
                            "#endif\n",
                            "#if %GRADIENT_COLORING\n\n"
                            "  float GradientMultiplier\n"
                            "  <      \n"
                            "    psregister = PS_REG_PM_5.x;\n"
                            "    string UIName = \"Gradient multiplier\";      \n"
                            "    string UIWidget = \"slider\";\n"
                            "    float UIMin = 0.0;\n"
                            "    float UIMax = 10.0;\n"
                            "    float UIStep = 0.001;\n"
                            "  > = 1.0;\n\n"
                            "#endif\n\n"
                            "#if %REFRACTION_MAP\n\n"
                            "  float FrostedAmount\n"
                            "  <\n"
                            "    psregister = PS_REG_PM_5.y;\n"
                            "    string UIHelp = \"Set amount of frosted refraction blur and translucent scattering\";\n"
                            "    string UIName = \"Frosted amount\";\n"
                            "    string UIWidget = \"slider\";\n"
                            "    float UIMin = 0.0;\n"
                            "    float UIMax = 1.0;\n"
                            "    float UIStep = 0.01;\n"
                            "  > = 0.0;\n\n"
                            "  float FrostedDepthRange\n"
                            "  <\n"
                            "    psregister = PS_REG_PM_5.z;\n"
                            "    string UIHelp = \"Set characteristic thickness in meters for frosted blur and absorption\";\n"
                            "    string UIName = \"Frosted depth range\";\n"
                            "    string UIWidget = \"slider\";\n"
                            "    float UIMin = 0.01;\n"
                            "    float UIMax = 2.0;\n"
                            "    float UIStep = 0.01;\n"
                            "  > = 0.15;\n\n"
                            "#endif\n") &&
                    Replace(glass, "  pPass.cGlossMap = tex2D(glossMapSampler, pPass.IN.baseTC.xy);\n",
                            "  pPass.cGlossMap = tex2D(glossMapSampler, pPass.IN.baseTC.xy);\n"
                            "#if D3D10\n"
                            "  {\n"
                            "    float3 cryGlassDx = ddx(pPass.vNormal.xyz), cryGlassDy = ddy(pPass.vNormal.xyz);\n"
                            "    float cryGlassVar = min(2.0 * (dot(cryGlassDx, cryGlassDx) + dot(cryGlassDy, cryGlassDy)), 0.18);\n"
                            "    pPass.crymtPbr = CryMT_PbrRA(pPass.IN.baseTC.xy);\n"
                            "    if (pPass.crymtPbr.z > 0.5 && CryMT_TruePbrOn() && pPass.nQuality != QUALITY_LOW)\n"
                            "    {\n"
                            "      float cryGlassR = clamp(pPass.crymtPbr.x, 0.045, 1.0);\n"
                            "#if %REFRACTION_MAP\n"
                            "      if (FrostedAmount > 0.001)\n"
                            "        cryGlassR = max(cryGlassR, saturate(FrostedAmount) * 0.65);\n"
                            "#endif\n"
                            "      float cryGlassR2 = cryGlassR * cryGlassR;\n"
                            "      float cryGlassA2 = clamp(cryGlassR2 * cryGlassR2 + cryGlassVar, 0.0004, 1.0);\n"
                            "      float cryGlassRaa = pow(cryGlassA2, 0.25);\n"
                            "      float cryGlassSb = clamp(CryMT_PbrStockBrightness(pPass.IN.baseTC.xy), 0.1, 1.0);\n"
                            "      pPass.crymtTruePbr = half4(cryGlassRaa, 1.0 / cryGlassSb, 1.0, cryGlassVar);\n"
                            "      pPass.fSpecPow = 2.0 / max(cryGlassA2, 1e-4) - 2.0;\n"
                            "    }\n"
                            "  }\n"
                            "#endif\n"
                            "  half cryGlassLod = 6.0 * sqrt(sqrt(2.0 / (max(pPass.fSpecPow, 0.0) + 2.0)));\n"
                            "#if D3D10\n"
                            "  if (pPass.crymtTruePbr.z > 0.5)\n"
                            "    cryGlassLod = 6.0 * pPass.crymtTruePbr.x;\n"
                            "  else\n"
                            "#endif\n"
                            "  {\n"
                            "#if %GLOSS_MAP\n"
                            "    pPass.fSpecPow *= max(pPass.cGlossMap.w, 0.01);\n"
                            "#endif\n"
                            "    cryGlassLod = 6.0 * sqrt(sqrt(2.0 / (max(pPass.fSpecPow, 0.0) + 2.0)));\n"
                            "#if %REFRACTION_MAP\n"
                            "#if D3D10\n"
                            "    if (FrostedAmount > 0.001)\n"
                            "    {\n"
                            "      pPass.fSpecPow = lerp(pPass.fSpecPow, min(pPass.fSpecPow, 16.0), saturate(FrostedAmount) * 0.75);\n"
                            "      cryGlassLod = max(cryGlassLod, saturate(FrostedAmount) * 3.5);\n"
                            "    }\n"
                            "#endif\n"
                            "#endif\n"
                            "  }\n") &&
                    Replace(glass,
                            "  // load the environment map\n"
                            "  if( pPass.nReflectionMapping > 0 )",
                            "  // load the environment map\n"
                            "#if D3D10\n"
                            "  if (pPass.crymtTruePbr.z > 0.5)\n"
                            "  {\n"
                            "    #if %REALTIME_MIRROR_REFLECTION\n"
                            "      half fRecip = 1.0 / pPass.IN.screenProj.w;\n"
                            "      half2 reflNewst = pPass.IN.screenProj.xy*float2(-1, 1) * fRecip + pPass.cBumpMap.xy;\n"
                            "      pPass.cEnvironment = tex2D(envMapSampler, reflNewst);\n"
                            "    #elif %_TT3_TCUBE\n"
                            "      pPass.crymtBoxDir = CryMT_BoxDir(envMapSamplerCUBE, pPass.vReflVec.xyz, pPass.IN.vView.xyz);\n"
                            "      pPass.cEnvironment = texCUBElod(envMapSamplerCUBE, float4(pPass.crymtBoxDir, cryGlassLod)).xyz;\n"
                            "    #else\n"
                            "      pPass.crymtBoxDir = CryMT_BoxDir(CryMT_EnvSampler, pPass.vReflVec.xyz, pPass.IN.vView.xyz);\n"
                            "      pPass.cEnvironment = texCUBElod(CryMT_EnvSampler, float4(pPass.crymtBoxDir, cryGlassLod)).xyz;\n"
                            "    #endif\n"
                            "    pPass.nReflectionMapping = 3;\n"
                            "  }\n"
                            "  else\n"
                            "#endif\n"
                            "  if( pPass.nReflectionMapping > 0 )") &&
                    Replace(glass,
                            "  // Apply fresnel to environment map\n"
                            "  pPass.cEnvironment *= pPass.fFresnel * pPass.fReflection_Amount;     // 2 alu",
                            "  // Apply fresnel to environment map\n"
                            "#if D3D10\n"
                            "  if (pPass.crymtTruePbr.z < 0.5)\n"
                            "#endif\n"
                            "    pPass.cEnvironment *= pPass.fFresnel * pPass.fReflection_Amount;     // 2 alu") &&
                    Replace(glass,
                            "  half3 cSpecular = Phong(pPass.vReflVec, pLight.vLight, pPass.fSpecPow);                          // 4 alu  \n"
                            "  cSpecular *= pLight.cSpecular.xyz;                           // 2 alu \n"
                            "  \n"
                            "\n"
                            "  half3 cK = pLight.fOcclShadow * pLight.fFallOff * pLight.cFilter * NdotLBackLight;               // 2 alu \n"
                            "  \n"
                            "  pPass.cDiffuseAcc.xyz += cDiffuse.xyz * cK.xyz;                                                   // 1 alu\n"
                            "  pPass.cSpecularAcc.xyz += cSpecular.xyz * cK.xyz;                                                 // 1 alu ",
                            "#if D3D10\n"
                            "  if (pPass.crymtTruePbr.z > 0.5)\n"
                            "  {\n"
                            "    half cryNoL = saturate(pLight.fNdotL);\n"
                            "    half cryBackNoL = (pPass.nQuality == QUALITY_HIGH) ? (saturate(-pLight.fNdotL) * pPass.pCustom.fBackLightMul + cryNoL) : cryNoL;\n"
                            "    half3 cryH = normalize(pPass.vView.xyz + pLight.vLight.xyz);\n"
                            "    half cryNoV = max(saturate(pPass.fNdotE), 1e-4);\n"
                            "    half cryNoH = saturate(dot(pPass.vNormal.xyz, cryH));\n"
                            "    half cryVoH = saturate(dot(pPass.vView.xyz, cryH));\n"
                            "    half cryR = pPass.crymtTruePbr.x;\n"
                            "    float crySb = 1.0 / max((float)pPass.crymtTruePbr.y, 1e-3);\n"
                            "    float3 cryF0Lin = pow(saturate((float3)pPass.cGlossMap.xyz * (float3)MatSpecColor.xyz), 2.2);\n"
                            "    half3 cryF0 = (half3)cryF0Lin;\n"
                            "    half3 cryF = CryMT_SchlickF90(cryF0, cryVoH) * saturate((half)ReflectionAmount);\n"
                            "    half2 cryAB = (half2)CryMT_EnvBRDF_AB(cryR, cryNoV);\n"
                            "    half3 cryMS = 1.0 + cryF0 * (1.0 / max(cryAB.x + cryAB.y, 0.1) - 1.0);\n"
                            "    half cryDV = CryMT_GGX_DV(cryNoH, cryNoV, cryNoL, cryR);\n"
                            "    float cryAtten = (float)pLight.fOcclShadow * pow(saturate((float)pLight.fFallOff), 2.2);\n"
                            "    float3 cryDiffLightLin = pow(max((float3)pLight.cDiffuse.xyz * (float3)pLight.cFilter * crySb, 0.0), 2.2);\n"
                            "    float3 crySpecLightLin = pow(max((float3)pLight.cSpecular.xyz * (float3)pLight.cFilter * crySb, 0.0), 2.2);\n"
                            "    pPass.cDiffuseAcc.xyz += (half3)(cryDiffLightLin * ((float)cryBackNoL * saturate(1.0 - (float3)cryF) * cryAtten));\n"
                            "    pPass.cSpecularAcc.xyz += (half3)(crySpecLightLin * ((float)cryDV * (float3)cryF * (float3)cryMS * (float)cryNoL * 3.14159265 * cryAtten));\n"
                            "    return;\n"
                            "  }\n"
                            "#endif\n"
                            "  half3 cSpecular = Phong(pPass.vReflVec, pLight.vLight, pPass.fSpecPow);                          // 4 alu  \n"
                            "  cSpecular *= pLight.cSpecular.xyz;                           // 2 alu \n"
                            "  half3 cKDiff = pLight.fOcclShadow * pLight.fFallOff * pLight.cFilter * NdotLBackLight;\n"
                            "  half3 cKSpec = pLight.fOcclShadow * pLight.fFallOff * pLight.cFilter * saturate(pLight.fNdotL);\n"
                            "  pPass.cDiffuseAcc.xyz += cDiffuse.xyz * cKDiff.xyz;\n"
                            "  pPass.cSpecularAcc.xyz += cSpecular.xyz * cKSpec.xyz;") &&
                    Replace(glass, "        pPass.cEnvironment = GetEnvironmentCMap(envMapSamplerCUBE, pPass.vReflVec.xyz);    ",
                            "#if D3D10\n"
                            "        pPass.crymtBoxDir = CryMT_BoxDir(envMapSamplerCUBE, pPass.vReflVec.xyz, pPass.IN.vView.xyz);\n"
                            "        pPass.cEnvironment = texCUBElod(envMapSamplerCUBE, float4(pPass.crymtBoxDir, cryGlassLod)).xyz;\n"
                            "#else\n"
                            "        pPass.cEnvironment = GetEnvironmentCMap(envMapSamplerCUBE, pPass.vReflVec.xyz);\n"
                            "#endif") &&
                    Replace(glass, "        pPass.cEnvironment = GetEnvironment2DMap(envMapSampler, vReflectES.xy);      ",
                            "        pPass.cEnvironment = GetEnvironment2DMap(envMapSampler, vReflectES.xy);\n"
                            "#if D3D10\n"
                            "        if (CryMT_EnvCubeFor2D())\n"
                            "        {\n"
                            "          pPass.crymtBoxDir = CryMT_BoxDir(CryMT_EnvSampler, pPass.vReflVec.xyz, pPass.IN.vView.xyz);\n"
                            "          pPass.cEnvironment = texCUBElod(CryMT_EnvSampler, float4(pPass.crymtBoxDir, cryGlassLod)).xyz;\n"
                            "        }\n"
                            "#endif") &&
                    Replace(glass,
                            "  float2 refrNewst = (pPass.IN.screenProj.xy/pPass.IN.screenProj.w) + (pPass.cBumpMap.xy * pPass.pCustom.fRefrBumpScl);\n"
                            "  \n"
                            "\tpPass.pCustom.cRefraction = tex2D(envMapSamplerRefr, refrNewst ).xyz;\n"
                            "                                \n"
                            "  // Apply tint\n"
                            "  pPass.pCustom.cRefraction *= saturate( pPass.cDiffuseMap.xyz + (1 - pPass.pCustom.fTintAmnt)) ;  ",
                            "  float2 cryBaseUV = pPass.IN.screenProj.xy / pPass.IN.screenProj.w;\n"
                            "  float2 refrNewst = clamp(cryBaseUV + (pPass.cBumpMap.xy * pPass.pCustom.fRefrBumpScl), 0.001, 0.999);\n"
                            "  float glassZ = pPass.IN.screenProj.w;\n"
                            "  float cryIsNearest = 0.0;\n"
                            "#if %_RT_NEAREST\n"
                            "  glassZ *= PS_NearFarClipDist.z;\n"
                            "  cryIsNearest = 1.0;\n"
                            "#endif\n"
                            "#if D3D10\n"
                            "  [branch] if (FrostedAmount > 0.001)\n"
                            "  {\n"
                            "    pPass.pCustom.cRefraction = CryMT_GlassFrosted(\n"
                            "        envMapSamplerRefr, sceneDepthSamplerAO_,\n"
                            "        cryBaseUV, refrNewst, glassZ, pPass.IN.screenProj.w, pPass.cBumpMap.xy,\n"
                            "        FrostedAmount, FrostedDepthRange, pPass.cDiffuseMap.xyz, pPass.pCustom.fTintAmnt,\n"
                            "        PS_ScreenSize.xy, PS_NearFarClipDist.yz, cryIsNearest);\n"
                            "  }\n"
                            "  else\n"
                            "#endif\n"
                            "  {\n"
                            "    float bgZ = tex2D(sceneDepthSamplerAO_, refrNewst).r * PS_NearFarClipDist.y;\n"
                            "    if (bgZ < glassZ)\n"
                            "      refrNewst = clamp(cryBaseUV, 0.001, 0.999);\n"
                            "    pPass.pCustom.cRefraction = tex2D(envMapSamplerRefr, refrNewst).xyz;\n"
                            "    pPass.pCustom.cRefraction *= saturate(pPass.cDiffuseMap.xyz + (1 - pPass.pCustom.fTintAmnt));\n"
                            "  }") &&
                    Replace(glass,
                            "#elif %REFRACTION_MAP\n"
                            "  pPass.fAlpha *= 0.5;\n"
                            "#endif",
                            "#elif %REFRACTION_MAP\n"
                            "#if D3D10\n"
                            "  pPass.fAlpha *= lerp(0.5, 1.0, saturate(FrostedAmount));\n"
                            "#else\n"
                            "  pPass.fAlpha *= 0.5;\n"
                            "#endif\n"
                            "#endif") &&
                    Replace(glass,
                            "  pPass.cSpecularAcc.xyz += cAmbient.xyz * pPass.cEnvironment.xyz;\n"
                            "//endif\n"
                            "  \n"
                            "  pPass.cAmbientAcc.xyz = pPass.pCustom.cRefraction.xyz;  \n"
                            "}",
                            "  pPass.cEnvironment.xyz *= (1.0 - pPass.crymtSunEnv);\n"
                            "#if D3D10\n"
                            "  if (pPass.crymtTruePbr.z > 0.5)\n"
                            "  {\n"
                            "    pPass.pCustom.cGlassAmb = cAmbient.xyz;\n"
                            "    pPass.cAmbientAcc.xyz = pPass.pCustom.cRefraction.xyz;\n"
                            "    return;\n"
                            "  }\n"
                            "#endif\n"
                            "  pPass.cSpecularAcc.xyz += cAmbient.xyz * pPass.cEnvironment.xyz;\n"
                            "//endif\n"
                            "#if %REFRACTION_MAP\n"
                            "#if D3D10\n"
                            "  [branch] if (FrostedAmount > 0.001)\n"
                            "  {\n"
                            "    half3 cryFrostedScatterTint = lerp(half3(1.0, 1.0, 1.0), saturate(pPass.cDiffuseMap.xyz), saturate(pPass.pCustom.fTintAmnt));\n"
                            "    pPass.pCustom.cRefraction.xyz += (cAmbient.xyz + pPass.cDiffuseAcc.xyz * 0.35) * cryFrostedScatterTint * (FrostedAmount * 0.35);\n"
                            "  }\n"
                            "#endif\n"
                            "#endif\n"
                            "  pPass.cAmbientAcc.xyz = pPass.pCustom.cRefraction.xyz;  \n"
                            "}") &&
                    Replace(glass,
                            "void frag_custom_end(inout fragPass pPass, inout half3 cFinal)\n"
                            "{\n",
                            "void frag_custom_end(inout fragPass pPass, inout half3 cFinal)\n"
                            "{\n"
                            "#if D3D10\n"
                            "  if (pPass.crymtTruePbr.z > 0.5)\n"
                            "  {\n"
                            "    float crySb = 1.0 / max((float)pPass.crymtTruePbr.y, 1e-3);\n"
                            "    half cryR = pPass.crymtTruePbr.x;\n"
                            "    half cryNoV = max(saturate(pPass.fNdotE), 1e-4);\n"
                            "    float3 cryF0Lin = pow(saturate((float3)pPass.cGlossMap.xyz * (float3)MatSpecColor.xyz), 2.2);\n"
                            "    float2 cryAB = CryMT_EnvBRDF_AB(cryR, cryNoV);\n"
                            "    half cryF90 = saturate(dot((half3)cryF0Lin, half3(0.3333, 0.3333, 0.3333)) / 0.02);\n"
                            "    float3 cryMS = 1.0 + cryF0Lin * (1.0 / max(cryAB.x + cryAB.y, 0.1) - 1.0);\n"
                            "    float3 cryEnvF = saturate((cryF0Lin * cryAB.x + (float)cryF90 * cryAB.y) * cryMS * (float)saturate((half)ReflectionAmount));\n"
                            "    float3 cryTransW = saturate(1.0 - cryEnvF);\n"
                            "    float3 cryAlbLin = pow(saturate((float3)pPass.cDiffuseMap.xyz * (pPass.nQuality != QUALITY_LOW ? (float3)MatDifColor.xyz : 1.0)), 2.2);\n"
                            "    float3 cryAmbLin = pow(max((float3)pPass.pCustom.cGlassAmb * crySb, 0.0), 2.2) * (float)pPass.crymtPbr.y;\n"
                            "    float3 cryRefrLin = 0.0;\n"
                            "    float3 cryDiffLin = 0.0;\n"
                            "#if %REFRACTION_MAP\n"
                            "    cryRefrLin = pow(max((float3)pPass.cAmbientAcc.xyz, 0.0), 2.2) * cryTransW;\n"
                            "    if (FrostedAmount > 0.001)\n"
                            "    {\n"
                            "      float3 cryFstTint = lerp(float3(1.0, 1.0, 1.0), cryAlbLin, saturate((float)pPass.pCustom.fTintAmnt));\n"
                            "      cryRefrLin += (cryAmbLin + max((float3)pPass.cDiffuseAcc.xyz, 0.0) * 0.35) * cryFstTint * (saturate(FrostedAmount) * 0.35) * cryTransW;\n"
                            "    }\n"
                            "    cryDiffLin = max((float3)pPass.cDiffuseAcc.xyz, 0.0) * cryAlbLin * saturate((float)pPass.pCustom.fTintAmnt) * cryTransW;\n"
                            "#else\n"
                            "    cryDiffLin = (cryAmbLin + max((float3)pPass.cDiffuseAcc.xyz, 0.0)) * cryAlbLin * saturate((float)pPass.pCustom.fTintAmnt) * cryTransW;\n"
                            "    pPass.fAlpha = saturate(max(pPass.fAlpha, max(cryEnvF.r, max(cryEnvF.g, cryEnvF.b))));\n"
                            "#endif\n"
                            "    half cryAo = saturate(pPass.crymtPbr.y);\n"
                            "    half crySpecOcc = saturate(pow(max(cryNoV + cryAo, 1e-4), exp2(-16.0 * cryR - 1.0)) - 1.0 + cryAo);\n"
                            "#if %_TT3_TCUBE\n"
                            "    half cryBoxW = CryMT_BoxStrength(envMapSamplerCUBE, pPass.IN.vView.xyz);\n"
                            "#else\n"
                            "    half cryBoxW = CryMT_BoxStrength(CryMT_EnvSampler, pPass.IN.vView.xyz);\n"
                            "#endif\n"
                            "    half cryAmbLum = dot((float3)pPass.pCustom.cGlassAmb, float3(0.2126, 0.7152, 0.0722));\n"
                            "    half crySkyLum = max(dot((float3)g_PS_SkyColor.xyz, float3(0.2126, 0.7152, 0.0722)), 0.05);\n"
                            "    half cryMacroOcc = lerp(clamp(cryAmbLum / crySkyLum, 0.15, 1.0), 1.0, cryBoxW);\n"
                            "    crySpecOcc *= lerp(cryMacroOcc, 1.0, 0.25);\n"
                            "    float3 cryEnvLin = pow(max((float3)pPass.cEnvironment.xyz, 0.0), 2.2) * cryEnvF * (float)crySpecOcc;\n"
                            "    float3 crySpecLin = max((float3)pPass.cSpecularAcc.xyz, 0.0);\n"
                            "    cFinal.xyz = (half3)pow(max(cryRefrLin + cryDiffLin + crySpecLin + cryEnvLin, 0.0), 1.0 / 2.2);\n"
                            "    return;\n"
                            "  }\n"
                            "#endif\n") &&
                    Replace(glass, "pixout GlassPS(vert2FragGeneral IN)\n", "pixout CryMT_GlassCore(vert2FragGeneral IN)\n") &&
                    Replace(glass, "//////////////////////////////// technique ////////////////\n\ntechnique General\n",
                            std::string(kGlassMask) + "//////////////////////////////// technique ////////////////\n\ntechnique General\n") &&
                    // FrozenLayerWip.cfx: keep its own probe_env01.dds reflection (skip kEnvAll), smooth binary glitter threshold
                    // against DLAA/FSR subpixel parallax flicker, and apply CryMT GI + screen AO + sun SSS in DynamicFrozenPS.
                    Replace(frozenLayer, "#include \"fragLib.cfi\"\n", "#define CRYMT_IS_FROZEN 1\n#include \"fragLib.cfi\"\n") &&
                    Replace(frozenLayer,
                            "    pPass.pCustom.fBubbles *= (dot(pPass.pCustom.fBubbles, 0.333) > 0.2) ?20:1;\n",
                            "    pPass.pCustom.fBubbles *= lerp(1.0, 20.0, smoothstep(0.16, 0.24, dot(pPass.pCustom.fBubbles, 0.333)));\n") &&
                    Replace(frozenLayer,
                            "  half fShadowOcclMap = saturate(1.0 - tex2Dproj(shadowOccludeMapSampler, pPass.IN.screenProj.xyzw).x);  // 1 inst\n",
                            "  half crymtDynRawMask = tex2Dproj(shadowOccludeMapSampler, pPass.IN.screenProj.xyzw).x;\n"
                            "#if D3D10\n"
                            "  crymtDynRawMask = CryMT_SunShadow(crymtDynRawMask, pPass.IN.screenProj);\n"
                            "#endif\n"
                            "  half fShadowOcclMap = saturate(1.0 - crymtDynRawMask);\n") &&
                    Replace(frozenLayer,
                            "    pPass.pCustom.fBubbles *= (dot(pPass.pCustom.fBubbles, 0.333) > 0.06) ?5:1;          // 3 inst\n",
                            "    pPass.pCustom.fBubbles *= lerp(1.0, 5.0, smoothstep(0.045, 0.075, dot(pPass.pCustom.fBubbles, 0.333)));\n") &&
                    Replace(frozenLayer,
                            "  cFinal.xyz = fFrostAmountOrig * cDiffuseSpec * (pPass.pCustom.cColor0.xyz*fShadowOcclMap + g_PS_SkyColor.xyz);// * pPass.cEnvironment.xyz;\n",
                            "  half3 crymtDynSky = g_PS_SkyColor.xyz;\n"
                            "#if D3D10\n"
                            "  {\n"
                            "    half crymtCubeGiOn = tex2Dlod(CryMT_GISampler, float4(0, 0, 0, 0)).w < -1.0 ? 1.0 : 0.0;\n"
                            "    if (crymtCubeGiOn > 0.5)\n"
                            "    {\n"
                            "      half4 crymtCubeGi = tex2Dlod(CryMT_GISampler, float4(0.5, 0.5, 0, 0));\n"
                            "      crymtDynSky = crymtDynSky * (1.0 - saturate(crymtCubeGi.w)) + crymtCubeGi.xyz;\n"
                            "    }\n"
                            "    else\n"
                            "    {\n"
                            "      half4 crymtFrzGi = CryMT_GI(pPass.IN.screenProj);\n"
                            "      if (CryMT_GIFlags(crymtFrzGi.w) > 0.5)\n"
                            "      {\n"
                            "        crymtDynSky = CryMT_GIAmbient(crymtDynSky, pPass.IN.screenProj);\n"
                            "        if (pPass.nQuality == QUALITY_HIGH)\n"
                            "        {\n"
                            "          float4 crymtVAO = tex2D(sceneAOTarget, pPass.IN.screenProj.xy / pPass.IN.screenProj.w - float2(g_PS_SunColor.w, g_PS_SkyColor.w));\n"
                            "          crymtDynSky *= CryMT_GISSAOMix(pPass.IN.screenProj, crymtVAO.x) * CryMT_GITerrainAOMix(pPass.IN.screenProj, crymtVAO.y) * crymtVAO.w;\n"
                            "        }\n"
                            "      }\n"
                            "    }\n"
                            "  }\n"
                            "#endif\n"
                            "  cFinal.xyz = fFrostAmountOrig * cDiffuseSpec * (pPass.pCustom.cColor0.xyz*fShadowOcclMap + crymtDynSky);// * pPass.cEnvironment.xyz;\n") &&
                    // Ice.cfx: keep open-air turquoise self-shadow translucency 1:1 with vanilla, suppressing directional sun
                    // cScatterAcc only inside shadowed macro-cover (caves / roofs / DarkBox) when GI is active.
                    Replace(ice, "#include \"SubSurfScat.cfi\"\n",
                            std::string("#include \"SubSurfScat.cfi\"\n") + kGiCoreDecl + kSssCoreDecl) &&
                    Replace(ice, "#include \"fragLib.cfi\"\n", "#define CRYMT_IS_ICE 1\n#include \"fragLib.cfi\"\n") &&
                    Replace(ice,
                            "  //scattering component\n"
                            "  pPass.pCustom.cScatterAcc.xyz += pLight.cDiffuse.xyz * pPass.pCustom.ScatterFinalColor.xyz /** Ko.xyz */* pLight.fFallOff; /** kFresnelScatter */\n",
                            "  //scattering component (CryMT: suppress sun subsurface scatter only in shadow under macro roof/cave cover when GI is active)\n"
                            "  half cryIceScatKeep = 1.0;\n"
                            "#if D3D10\n"
                            "  if (pLight.nType == LT_DIRECTIONAL)\n"
                            "  {\n"
                            "    half4 cryIceGi = CryMT_GI(pPass.IN.screenProj);\n"
                            "    if (CryMT_GIFlags(cryIceGi.w) > 0.5)\n"
                            "    {\n"
                            "      half cryIceGiOcc = CryMT_GIShare(cryIceGi.w);\n"
                            "      half cryIceRoof = CryMT_RoofMask(pPass.IN.screenProj);\n"
                            "      half cryIceInShadow = 1.0 - smoothstep(0.06, 0.30, pLight.fOcclShadow);\n"
                            "      half cryIceMacroCover = saturate(max(cryIceRoof, smoothstep(0.82, 0.95, cryIceGiOcc)) * smoothstep(0.52, 0.80, cryIceGiOcc));\n"
                            "      cryIceScatKeep = 1.0 - cryIceMacroCover * cryIceInShadow;\n"
                            "    }\n"
                            "  }\n"
                            "#endif\n"
                            "  pPass.pCustom.cScatterAcc.xyz += pLight.cDiffuse.xyz * pPass.pCustom.ScatterFinalColor.xyz * (pLight.fFallOff * cryIceScatKeep);\n") &&
                    Replace(particles, "/////////////////////////////////\n// technique\n", std::string(kParticleMask) + "/////////////////////////////////\n// technique\n") &&
                    // Exact object motion from the motion blur pass (kMotionBlurExact), avoiding double 1/cryF scaling on skinned bones
                    // and enabling alpha-test clip in the motion blur PS.
                    Replace(motionBlur,
                            "  OUT.vVelocity = HPosToScreenTC( OUT.HPosition );\n"
                            "  OUT.vVelocityPrev = HPosToScreenTC( HPositionPrev );    \n",
                            "  OUT.vVelocity = HPosToScreenTC( OUT.HPosition );\n"
                            "  OUT.vVelocityPrev = HPosToScreenTC( HPositionPrev );    \n"
                            "#if D3D10 && !%_RT_INSTANCING_ATTR\n"
                            "  float4 cryVelBase = OUT.vVelocity;\n"
                            " #if %_RT_SKELETON_SSD\n"
                            "  float4x4 cryVP = g_VS_ViewProjZeroMatr;\n"
                            "  #if %_RT_OBJ_IDENTITY\n"
                            "    cryVP = g_VS_ViewProjMatr;\n"
                            "  #endif\n"
                            "  float3 cryPrevLocal = vertPassPosPrev.Position.xyz;\n"
                            "  float4 cryHCurrPrevBones = _pos_HPos(cryVP, vertPassPos.InstMatrix, float4(cryPrevLocal, 1.0));\n"
                            "  #if %_VT_DEPTH_OFFSET\n"
                            "    cryHCurrPrevBones = cryHCurrPrevBones * DecalZFightingRemedy.x + DecalZFightingRemedy.wwyw;\n"
                            "  #endif\n"
                            "  cryVelBase = HPosToScreenTC(cryHCurrPrevBones);\n"
                            " #endif\n"
                            "#endif\n") &&
                    Replace(motionBlur,
                            "  return OUT;            \n}\n",
                            "#if D3D10\n"
                            "  OUT.vNormalWS = 0;\n"
                            " #if !%_RT_INSTANCING_ATTR\n"
                            "  float cryF = AvgFogVolumeContrib.x;\n"
                            "  if (AvgFogVolumeContrib.y == -777 && cryF > 0.05)\n"
                            "  {\n"
                            "    OUT.vNormalWS = (OUT.vVelocityPrev - (1 - cryF) * cryVelBase) / cryF;\n"
                            "    float cryVisF = (AvgFogVolumeContrib.w > 0.0) ? saturate(AvgFogVolumeContrib.w) : saturate(cryF);\n"
                            "    OUT.vVelocityPrev = lerp(OUT.vVelocity, OUT.vNormalWS, cryVisF);\n"
                            "  }\n"
                            "  if (AvgFogVolumeContrib.y == -777 && AvgFogVolumeContrib.z > 0.5)\n"
                            "    OUT.baseTC.w = -abs(OUT.baseTC.w) - 1.0;\n"
                            " #endif\n"
                            "#endif\n"
                            "  return OUT;            \n}\n") &&
                    Replace(motionBlur,
                            "#if %_RT_ALPHATEST\n"
                            "  //float baseColor = tex2D(diffuseMapSampler, IN.baseTC.xy).w;\n"
                            "  //clip( baseColor.w - 0.01);  \n"
                            "#endif\n",
                            "#if %_RT_ALPHATEST\n"
                            "  float cryAlpha = tex2D(diffuseMapSampler, IN.baseTC.xy).w;\n"
                            "  clip(cryAlpha - 0.35);\n"
                            "#endif\n") &&
                    Replace(motionBlur, "//////////////////////////////// technique ////////////////\n\ntechnique MotionBlurPass\n",
                            std::string(kMotionBlurExact) + "//////////////////////////////// technique ////////////////\n\ntechnique MotionBlurPass\n") &&
                    Replace(motionBlur, "    VertexShader = compile vs_Auto Common_MotionBlurPassVS() MotionBlurVS;\n",
                            "    VertexShader = compile vs_Auto CryMT_MotionBlurPassVS() MotionBlurVS;\n") &&
                    Replace(motionBlur, "    PixelShader = compile ps_Auto Common_MotionBlurPassPS() MotionBlurPS;\n",
                            "    PixelShader = compile ps_Auto CryMT_MotionBlurPassPS() MotionBlurPS;\n") &&
                    Replace(motionBlur, "    ZWriteEnable = true;\n",
                            "    ZWriteEnable = false;\n") &&
                    // Volumetric clouds in SkyHDR (both %CRYMT_VOLUMETRIC_CLOUDS for modded materials and stock permutation for vanilla).
                    Replace(skyHdrExt,
                            "  Name = %BILINEAR_FP16\n",
                            "  Name = %BILINEAR_FP16\n") &&
                    [&]() {
                        if (skyHdrExt.find("%CRYMT_VOLUMETRIC_CLOUDS") == std::string::npos)
                            skyHdrExt += "\nProperty\n{\n  Name = %CRYMT_VOLUMETRIC_CLOUDS\n  Mask = 0x2\n"
                                         "  Property    (Volumetric Clouds)\n"
                                         "  Description (Render world-space volumetric clouds in SkyHDR)\n}\n";
                        return true;
                    }() &&
                    Replace(skyHdr,
                            "sampler2D moonSampler : register(s2);\n",
                            "sampler2D moonSampler : register(s2);\n\n"
                            "#if D3D10\n"
                            "#ifdef %CRYMT_VOLUMETRIC_CLOUDS\n" + std::string(kSkyHdrCloudControls) + "\n#endif\n"
                            "#include \"CryMTVolumetricClouds.cfi\"\n"
                            "#endif\n") &&
                    Replace(skyHdr,
                            "pixout SkyHDRPS(v2f_hdr IN)\n{\n  pixout OUT;\n",
                            "struct CryMT_SkyHDRIn\n{\n#if D3D10\n  float4 WPos     : SV_POSITION;\n#else\n  float4 Position : POSITION;\n#endif\n  float2 baseTC   : TEXCOORD0;\n  float3 skyDir   : TEXCOORD1;\n  float2 moonTC   : TEXCOORD2;\n};\n\n"
                            "struct CryMT_CloudOutput\n{\n  float4 Color : COLOR0;\n#if D3D10\n  float4 Layer : COLOR1;\n#endif\n};\n\n"
                            "CryMT_CloudOutput CryMT_SkyHDRPS(CryMT_SkyHDRIn IN)\n{\n  CryMT_CloudOutput OUT = (CryMT_CloudOutput)0;\n") &&
                    Replace(skyHdr,
                            "#ifndef %_RT_HDR_MODE\t\n",
                            "#if D3D10\n"
                            "  float4 cloudFrame = CryMT_CloudFrame(0.0);\n"
                            "  [branch]\n"
                            "  if (cloudFrame.w == 7492.0)\n"
                            "  {\n"
                            "    float mieDiffuse = pow(max(miePart_g2_1, 0.000001), -1.5);\n"
                            "    float3 mieLobe = max(ColorMie.xyz * SkyDome_PartialMieInScatteringConst * max(miePhase - mieDiffuse, 0.0), 0.0);\n"
                            "    float3 cloudAerialSky = max(Color.xyz - mieLobe, 0.0);\n"
                            "    float3 cloudSky = max(cloudAerialSky, 0.0);\n"
                            "    float cloudDaylight = max(cloudSky.r, max(cloudSky.g, cloudSky.b));\n"
                            "#ifdef %CRYMT_VOLUMETRIC_CLOUDS\n"
                            "    float4 cryMatP0 = float4(CloudCoverage, CloudBaseHeight, CloudThickness, CloudDensity);\n"
                            "    float4 cryMatP1 = float4(CloudWindSpeed, CloudScale, CloudSteps, 1.0);\n"
                            "    float4 cryMatP2 = float4(CloudLight, CloudAmbient, CloudTemporal, CloudRim);\n"
                            "    bool cryHasMat = true;\n"
                            "#else\n"
                            "    float4 cryMatP0 = 0.0;\n"
                            "    float4 cryMatP1 = 0.0;\n"
                            "    float4 cryMatP2 = 0.0;\n"
                            "    bool cryHasMat = false;\n"
                            "#endif\n"
                            "    Color.xyz = CryMT_RenderVolumetricClouds(Color.xyz, PS_WorldViewPos.xyz, skyDir,\n"
                            "      normalize(SkyDome_SunDirection), cloudDaylight * float3(3.2, 3.1, 2.95), cloudSky * 1.32,\n"
                            "      cloudAerialSky, cloudFrame, floor(IN.WPos.xy), cryMatP0, cryMatP1, cryMatP2, cryHasMat, OUT.Layer);\n"
                            "  }\n"
                            "#endif\n"
                            "#ifndef %_RT_HDR_MODE\t\n") &&
                    Replace(skyHdr,
                            "\tHDROutput( OUT, Color, 1 );\t\n",
                            "\tpixout encoded;\n\tHDROutput( encoded, Color, 1 );\n\tOUT.Color = encoded.Color;\n") &&
                    Replace(skyHdr,
                            "    PixelShader = compile ps_Auto SkyHDRPS();\n",
                            "    PixelShader = compile ps_Auto CryMT_SkyHDRPS();\n") &&
                    // Stars occluded by clouds at night.
                    Replace(stars,
                            "struct g2f\n{\n  float4 Position  : POSITION;\n  float2 QuadPos   : TEXCOORD;\n  float4 Color     : COLOR;\n};\n",
                            "#include \"CryMTCloudTransmission.cfi\"\n\n"
                            "struct g2f\n{\n  float4 Position  : POSITION;\n  float2 QuadPos   : TEXCOORD;\n  float4 Color     : COLOR;\n  float4 CloudClip : TEXCOORD1;\n};\n") &&
                    Replace(stars,
                            "  \tOut.Color = In[0].Color;\n",
                            "  \tOut.Color = In[0].Color;\n  \tOut.CloudClip = Out.Position;\n") &&
                    Replace(stars,
                            "\tHDROutput(OUT, float4(colFinal, scale), 1);\n",
                            "#if D3D10\n"
                            "\tfloat2 cloudUV = (IN.CloudClip.xy / IN.CloudClip.w) * float2(0.5, -0.5) + 0.5;\n"
                            "\tfloat cloudOpacity = tex2Dlod(CryMT_CloudSkyMaskSampler, float4(cloudUV, 0, 0)).a;\n"
                            "\tcolFinal *= CryMT_CloudTransmission(cloudOpacity);\n"
                            "#endif\n"
                            "\tHDROutput(OUT, float4(colFinal, scale), 1);\n") &&
                    Replace(stars, "void StarsGS(", "void CryMT_CloudStarsGS(") &&
                    Replace(stars, "pixout StarsPS(g2f IN)", "pixout CryMT_CloudStarsPS(g2f IN)") &&
                    Replace(stars, "pixout StarsPS(v2f IN)", "pixout CryMT_CloudStarsPS(v2f IN)") &&
                    Replace(stars, "GeometryShader = compile gs_4_0 StarsGS();", "GeometryShader = compile gs_4_0 CryMT_CloudStarsGS();") &&
                    Replace(stars, "PixelShader = compile ps_Auto StarsPS();", "PixelShader = compile ps_Auto CryMT_CloudStarsPS();") &&
                    // VolumetricFog.cfi: expose skyTransmission multiplier for the sun disk haze.
                    Replace(volFog,
                            "GetVolumetricFogColorSkyLightBased( in float3 worldPos, in float3 cameraToWorldPos, in float sceneDepth )\n",
                            "CryMT_FogWithCloudTransmission( in float3 worldPos, in float3 cameraToWorldPos, in float sceneDepth, in float skyTransmission )\n") &&
                    Replace(volFog,
                            "slHazeColPartialMieInScatter * miePhase * saturate( ( sceneDepth - 1 ) * fog )",
                            "slHazeColPartialMieInScatter * miePhase * (skyTransmission * saturate( ( sceneDepth - 1 ) * fog ))") &&
                    Replace(volFog,
                            "float4 \nGetVolumetricFogColorSkyLightBased( in float3 worldPos )\n",
                            "float4\nGetVolumetricFogColorSkyLightBased( in float3 worldPos, in float3 cameraToWorldPos, in float sceneDepth )\n{\n"
                            "  return CryMT_FogWithCloudTransmission(worldPos, cameraToWorldPos, sceneDepth, 1.0);\n}\n\n"
                            "float4 \nGetVolumetricFogColorSkyLightBased( in float3 worldPos )\n") &&
                    // PostEffects.cfx: attenuate vanilla SunShafts in SunShaftsMaskGenPS (before radial blur) with sky-only mask taps.
                    Replace(postEffects,
                            "pixout SunShaftsMaskGenPS(vtxOutTexToTex IN)\n",
                            "#include \"CryMTCloudTransmission.cfi\"\n\npixout CryMT_CloudSunShaftsMaskGenPS(vtxOutTexToTex IN)\n") &&
                    Replace(postEffects,
                            "    half sceneDepth4 = tex2D(_tex0, IN.baseTC4.xy).r;    \n"
                            "    sceneDepth = (sceneDepth0 + sceneDepth1 + sceneDepth2 + sceneDepth3 + sceneDepth4) * 0.2;\n",
                            "    half sceneDepth4 = tex2D(_tex0, IN.baseTC4.xy).r;    \n"
                            "#if D3D10\n"
                            "    float ca0 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC0.xy, 0, 0)).a;\n"
                            "    float ca1 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC1.xy, 0, 0)).a;\n"
                            "    float ca2 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC2.xy, 0, 0)).a;\n"
                            "    float ca3 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC3.xy, 0, 0)).a;\n"
                            "    float ca4 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC4.xy, 0, 0)).a;\n"
                            "    float cw0 = ca0 >= 0.999 ? 1.0 : 0.0, ct0 = CryMT_CloudTransmission(ca0);\n"
                            "    float cw1 = ca1 >= 0.999 ? 1.0 : 0.0, ct1 = CryMT_CloudTransmission(ca1);\n"
                            "    float cw2 = ca2 >= 0.999 ? 1.0 : 0.0, ct2 = CryMT_CloudTransmission(ca2);\n"
                            "    float cw3 = ca3 >= 0.999 ? 1.0 : 0.0, ct3 = CryMT_CloudTransmission(ca3);\n"
                            "    float cw4 = ca4 >= 0.999 ? 1.0 : 0.0, ct4 = CryMT_CloudTransmission(ca4);\n"
                            "    float cwSum = cw0 + cw1 + cw2 + cw3 + cw4;\n"
                            "    float cfb = cwSum > 0.5 ? (cw0 * ct0 + cw1 * ct1 + cw2 * ct2 + cw3 * ct3 + cw4 * ct4) / cwSum : 1.0;\n"
                            "    sceneDepth0 = saturate(sceneDepth0) * (half)(cw0 > 0.5 ? ct0 : cfb);\n"
                            "    sceneDepth1 = saturate(sceneDepth1) * (half)(cw1 > 0.5 ? ct1 : cfb);\n"
                            "    sceneDepth2 = saturate(sceneDepth2) * (half)(cw2 > 0.5 ? ct2 : cfb);\n"
                            "    sceneDepth3 = saturate(sceneDepth3) * (half)(cw3 > 0.5 ? ct3 : cfb);\n"
                            "    sceneDepth4 = saturate(sceneDepth4) * (half)(cw4 > 0.5 ? ct4 : cfb);\n"
                            "#endif\n"
                            "    sceneDepth = (sceneDepth0 + sceneDepth1 + sceneDepth2 + sceneDepth3 + sceneDepth4) * 0.2;\n") &&
                    Replace(postEffects,
                            "  else\n  {\n    sceneDepth = tex2D(_tex0, IN.baseTC0.xy).r;\n    scene = tex2D(_tex1, IN.baseTC0.xy);\n  }\n",
                            "  else\n  {\n    sceneDepth = tex2D(_tex0, IN.baseTC0.xy).r;\n"
                            "#if D3D10\n"
                            "    float ca0 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC0.xy, 0, 0)).a;\n"
                            "    float ct = ca0 >= 0.999 ? CryMT_CloudTransmission(ca0) : -1.0;\n"
                            "    if (ct < 0.0)\n"
                            "    {\n"
                            "      float ca1 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC1.xy, 0, 0)).a;\n"
                            "      float ca2 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC2.xy, 0, 0)).a;\n"
                            "      float ca3 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC3.xy, 0, 0)).a;\n"
                            "      float ca4 = tex2Dlod(CryMT_CloudShaftMaskSampler, float4(IN.baseTC4.xy, 0, 0)).a;\n"
                            "      float w1 = ca1 >= 0.999 ? 1.0 : 0.0, w2 = ca2 >= 0.999 ? 1.0 : 0.0, w3 = ca3 >= 0.999 ? 1.0 : 0.0, w4 = ca4 >= 0.999 ? 1.0 : 0.0;\n"
                            "      float ws = w1 + w2 + w3 + w4;\n"
                            "      ct = ws > 0.5 ? (w1 * CryMT_CloudTransmission(ca1) + w2 * CryMT_CloudTransmission(ca2) + w3 * CryMT_CloudTransmission(ca3) + w4 * CryMT_CloudTransmission(ca4)) / ws : 1.0;\n"
                            "    }\n"
                            "    sceneDepth = saturate(sceneDepth) * (half)ct;\n"
                            "#endif\n"
                            "    scene = tex2D(_tex1, IN.baseTC0.xy);\n  }\n") &&
                    Replace(postEffects,
                            "PixelShader = compile ps_Auto SunShaftsMaskGenPS();",
                            "PixelShader = compile ps_Auto CryMT_CloudSunShaftsMaskGenPS();") &&
                    // The GI in the fog (kVFogDecl) + cloud solar disk attenuation (CryMT_FogWithCloudTransmission).
                    (!vfogShaders ||
                    (Replace(postProcess, "void FogPassCommon (in vert2fragFog IN, out half sceneDepth, out half4 localFogColor, out half3 worldPos, out half3 cameraToWorldPos)\n",
                            "#include \"CryMTCloudTransmission.cfi\"\n\n" + std::string(kVFogDecl) +
                            "void FogPassCommon (in vert2fragFog IN, out half sceneDepth, out half4 localFogColor, out half3 worldPos, out half3 cameraToWorldPos, out float skyTransmission)\n") &&
                    Replace(postProcess, "  localFogColor = GetVolumetricFogColor(worldPos, cameraToWorldPos, sceneDepth);\n",
                            "  skyTransmission = 1.0;\n"
                            "#if D3D10\n"
                            "#if %_RT_SKYLIGHT_BASED_FOG\n"
                            "  float cloudOpacity = tex2Dlod(CryMT_CloudSkyMaskSampler, float4(IN.baseTC.xy, 0, 0)).a;\n"
                            "  skyTransmission = sceneDepth >= 0.999 ? CryMT_CloudTransmission(cloudOpacity) : 1.0;\n"
                            "  localFogColor = CryMT_FogWithCloudTransmission(worldPos, cameraToWorldPos, sceneDepth, skyTransmission);\n"
                            "#else\n"
                            "  localFogColor = GetVolumetricFogColor(worldPos, cameraToWorldPos, sceneDepth);\n"
                            "#endif\n"
                            "#else\n"
                            "  localFogColor = GetVolumetricFogColor(worldPos, cameraToWorldPos, sceneDepth);\n"
                            "#endif\n") &&
                    Replace(postProcess, "pixout FogPassPS(vert2fragFog IN)\n", "pixout CryMT_FogPassPS(vert2fragFog IN)\n") &&
                    Replace(postProcess, "\tFogPassCommon(IN, sceneDepth, localFogColor, worldPos, cameraToWorldPos);\n\t\n\tlocalFogColor.a = 1.0 - localFogColor.a;\n",
                            "\tfloat skyTransmission = 1.0;\n"
                            "\tFogPassCommon(IN, sceneDepth, localFogColor, worldPos, cameraToWorldPos, skyTransmission);\n"
                            "\tCryMT_VFog(IN.baseTC.xy, cameraToWorldPos, sceneDepth, localFogColor, skyTransmission); // CryMT: GI + cloud disk in fog\n"
                            "\t\n\tlocalFogColor.a = 1.0 - localFogColor.a;\n") &&
                    Replace(postProcess, "    PixelShader = compile PROFILE_PS FogPassPS();\n", "    PixelShader = compile PROFILE_PS CryMT_FogPassPS();\n"))) &&
                    // The tone mapping to compare (kTonemapDecl): after the engine's curve, from the same exposed value.
                    (!tonemapShaders ||
                    (Replace(postProcess, "pixout HDRFinalScenePS(vert2frag IN)\n", std::string(kTonemapDecl) + "pixout CryMT_HDRFinalScenePS(vert2frag IN)\n") &&
                    Replace(postProcess, "#ifndef %SEPARATE_FP16\n  half fAdaptedLum = tex2D(lumMap, float2(0.5f, 0.5f)).x;\n#else  \n  half fAdaptedLum = tex2D(lumMap, float2(0.5f, 0.5f)).x;\n#endif\n",
                            "#ifndef %SEPARATE_FP16\n  half fAdaptedLum = tex2D(lumMap, float2(0.5f, 0.5f)).x;\n#else  \n  half fAdaptedLum = tex2D(lumMap, float2(0.5f, 0.5f)).x;\n#endif\n"
                            "  half3 crymtNoise = tex2D(noiseMap, IN.baseTCRnd.xy).xyz;\n"
                            "  float2 crymtRainOff = 0;\n  half crymtRainHi = 0;\n  CryMT_VisorRain(IN.baseTC.xy, crymtRainOff, crymtRainHi);\n"
                            "  if (abs(crymtRainOff.x) + abs(crymtRainOff.y) > 1e-6)\n"
                            "    vSample = tex2D(baseMap, saturate(IN.baseTC.xy + crymtRainOff));\n") &&
                    Replace(postProcess, "(0.5+0.5*tex2D(noiseMap,IN.baseTCRnd.xy).xyz)", "(0.5+0.5*crymtNoise)") &&
                    Replace(postProcess, "\t  vSample.rgb = lerp((fLum * float3(0.8f,0.8f,1.4f)) + tex2D(noiseMap,IN.baseTCRnd.xy).xyz * fLum * float3(0.8f,0.8f,1.4f), vSample.rgb, saturate(5.0f*fLum));\n",
                            "\t  vSample.rgb = CryMT_BlueShift(vSample.rgb, fLum, crymtNoise, fAdaptedLum); // CryMT\n") &&
                    Replace(postProcess, "\t\tvSample.xyz = 1 - exp( -fAdaptedLumDest * vSample.xyz ); \n",
                            "\t\thalf3 cryPre = vSample.xyz; // CryMT\n\t\tvSample.xyz = 1 - exp( -fAdaptedLumDest * vSample.xyz ); \n"
                            "\t\tvSample.xyz = CryMT_Tonemap(vSample.xyz, cryPre, fAdaptedLumDest); // CryMT: the panel's tone mapping\n") &&
                    Replace(postProcess, "  vSample.rgb = half3(\tdot(tmpSample, HDRColorMatrix[0]), dot(tmpSample, HDRColorMatrix[1]), dot(tmpSample, HDRColorMatrix[2]) );\n  \n  OUT.Color = vSample;\n",
                            "  vSample.rgb = half3(\tdot(tmpSample, HDRColorMatrix[0]), dot(tmpSample, HDRColorMatrix[1]), dot(tmpSample, HDRColorMatrix[2]) );\n  \n"
                            "  vSample.rgb = saturate(vSample.rgb + crymtRainHi);\n"
                            "  vSample.rgb = CryMT_Deband(IN.baseTC.xy, vSample.rgb);\n"
                            "  OUT.Color = vSample;\n") &&
                    Replace(postProcess, "    PixelShader = compile PROFILE_PS HDRFinalScenePS();\n", "    PixelShader = compile PROFILE_PS CryMT_HDRFinalScenePS();\n"))) &&
                    // Rivers (WaterSurface.cfx): engine cube/SSR reflection, 2-phase spline flow, obstacle deflection,
                    // Beer-Lambert + shallow SSS, 3D porous foam + 256x256 local interactive layer.
                    Replace(waterSurface, "sampler2D screenMapSampler = sampler_state\n",
                            std::string(kWaterShadowDecl) + kWaterEnvDecl + kRiverFluidDecl + "sampler2D screenMapSampler = sampler_state\n") &&
                    Replace(waterSurface, "  float4 viewVec   : TEXCOORDN;  \n\n  float4 Color     : COLOR0;",
                            "  float4 viewVec   : TEXCOORDN;  \n  float4 crymtRiverTC : TEXCOORDN;\n  float2 crymtWorldXY : TEXCOORDN;\n\n  float4 Color     : COLOR0;") &&
                    Replace(waterSurface, "v2fReflect WaterSurfaceVS(a2v IN)\n", "v2fReflect CryMT_WaterSurfaceVS(a2v IN)\n") &&
                    Replace(waterSurface, "\tOUT.Position.z *= cViewerColorToWaterPlane;",
                            "  float crymtSpd = WavesSpeed;\n#if %NO_FLOW\n  crymtSpd = 0;\n#endif\n"
                            "  OUT.crymtRiverTC = float4(IN.baseTC.xy, vPos.z, crymtSpd);\n  OUT.crymtWorldXY = vPos.xy;\n\tOUT.Position.z *= cViewerColorToWaterPlane;") &&
                    Replace(waterSurface, "  int nQuality = GetShaderQuality(); \n\n  half3 cSunShading = 1.0;",
                            "  int nQuality = GetShaderQuality(); \n\n  half3 cSunShading = 1.0;") &&
                    Replace(waterSurface, "  /////////////////////////////////////////////////////////////////////             \n  // Generate normal map from 4 normal map layers",
                            "  half3 viewVec= normalize(IN.viewVec.xyz);\n"
                            "  float4 depthLookupTC = IN.projTC;\n"
                            "  float sceneDepth = DecodeSceneDepth( sceneDepthSampler, depthLookupTC );\n"
                            "  float waterDepth = depthLookupTC.w;\n"
                            "  float crymtInvCos = 1.0 / max(dot( viewVec, cameraFrontVector ), 0.1);\n"
                            "  float depth = max( sceneDepth - waterDepth, 0 ) * crymtInvCos;\n"
                            "  float softIntersect = saturate( SoftIntersectionFactor * depth );\n"
                            "  half crymtAllowFlow = 1.0;\n#if %NO_FLOW\n  crymtAllowFlow = 0.0;\n#endif\n"
                            "  float crymtAbsViewZ = max(abs(viewVec.z), 0.12);\n"
                            "  CryMT_RiverInfo crymtR = CryMT_RiverAnalyze(-IN.viewVec.xyz, IN.crymtRiverTC, IN.projTC, waterDepth, depth, crymtInvCos, crymtAbsViewZ, PS_NearFarClipDist.y, sceneDepthSampler, nQuality, crymtAllowFlow);\n"
                            "  half crymtWsStr = 0, crymtWsFloor = 0.30;\n"
                            "  half crymtWsVis = CryMT_WaterShadow(-IN.viewVec.xyz, crymtWsStr, crymtWsFloor);\n"
                            "  float crymtT = CryMT_RiverTime(OceanGenParams.w);\n"
                            "  half crymtFlowMix = 0;\n"
                            "  half2 crymtProcN = 0;\n"
                            "  half2 crymtMicroN = 0;\n\n"
                            "  /////////////////////////////////////////////////////////////////////             \n  // Generate normal map from 4 normal map layers") &&
                    Replace(waterSurface, "    // merge big waves\n    bumpColorA.xy = tex2D(bumpMapSampler, IN.Wave0.xy).xy;           \n    bumpColorB.xy = tex2D(bumpMapSampler, IN.Wave0.wz).xy;           \n    \n    bumpLowFreq.xy = (bumpColorA + bumpColorB)*BigWavesScale - BigWavesScale;                       // 2 alu  \n\n    // merge small waves\n    bumpColorC.xy = tex2D(bumpMapSampler, IN.Wave1.xy).xy;\n    bumpColorD.xy = tex2D(bumpMapSampler, IN.Wave1.wz).xy;\n    \n    bumpHighFreq.xy = (bumpColorC.xy + bumpColorD.xy)*SmallWavesScale - SmallWavesScale;            // 2 alu",
                            "    float crymtSpd = (crymtAllowFlow > 0.5) ? clamp(crymtR.flowSpeed, 0.0, 3.5) : 0.0;\n"
                            "    crymtFlowMix = smoothstep(0.02, 0.25, crymtSpd);\n"
                            "    half crymtActiveFlow = (crymtAllowFlow > 0.5) ? crymtFlowMix : 0.0;\n"
                            "    half crymtDist = length(IN.viewVec.xyz);\n"
                            "    crymtProcN = (nQuality > QUALITY_LOW) ? CryMT_RiverRippleNormal(IN.crymtWorldXY.xy, (crymtAllowFlow > 0.5) ? crymtR.effFlowDir : float2(1, 0), crymtFlowMix, crymtSpd, crymtT, crymtR.simVel, crymtR.simCurl, crymtDist) : half2(0, 0);\n"
                            "    if (nQuality > QUALITY_LOW)\n    {\n"
                            "      float2 crymtDef = crymtR.uvDeflect * 0.14;\n"
                            "      float crymtAdv = (0.35 + crymtSpd * 0.65) * crymtFlowMix;\n"
                            "      float crymtSimLen = length(crymtR.simVel);\n"
                            "      half crymtSimFlowW = saturate(crymtSimLen * 1.5) * crymtR.simMask;\n"
                            "      float crymtCycA = frac(crymtT * (0.24 + crymtSpd * 0.14));\n"
                            "      float crymtCycB = frac(crymtCycA + 0.5);\n"
                            "      half crymtWB = abs(crymtCycA * 2.0 - 1.0);\n"
                            "      float crymtCyc2A = frac(crymtT * (0.33 + crymtSpd * 0.19));\n"
                            "      float crymtCyc2B = frac(crymtCyc2A + 0.5);\n"
                            "      half crymtWB2 = abs(crymtCyc2A * 2.0 - 1.0);\n"
                            "      float2 crymtFlowVec = (crymtAllowFlow > 0.5) ? lerp(crymtR.effFlowDir * (crymtAdv * 2.40), crymtR.simVel * 0.95 + crymtR.effFlowDir * (crymtAdv * 0.85), crymtSimFlowW * 0.78) : (crymtR.simVel * 0.85);\n"
                            "      float2 crymtFlowStep = crymtFlowVec * lerp(1.0, 1.30, crymtActiveFlow);\n"
                            "      float2 crymtFlowStep2 = crymtFlowStep * 0.73;\n"
                            "      float2 crymtShift1A = crymtFlowStep * (crymtCycA - 0.5);\n"
                            "      float2 crymtShift1B = crymtFlowStep * (crymtCycB - 0.5);\n"
                            "      float2 crymtShift2A = crymtFlowStep2 * (crymtCyc2A - 0.5);\n"
                            "      float2 crymtShift2B = crymtFlowStep2 * (crymtCyc2B - 0.5);\n"
                            "      float2 crymtBaseM = IN.crymtWorldXY.xy;\n"
                            "      float2 crymtPondDrift0 = float2(crymtT * 0.04, crymtT * 0.025) * (1.0 - crymtFlowMix);\n"
                            "      float2 crymtPondDrift1 = float2(-crymtT * 0.055, crymtT * 0.035) * (1.0 - crymtFlowMix);\n"
                            "      bumpColorA.xy = tex2D(bumpMapSampler, (crymtBaseM - crymtShift1A) * 0.24 + crymtPondDrift0 + crymtDef).xy;\n"
                            "      bumpColorB.xy = tex2D(bumpMapSampler, (crymtBaseM - crymtShift1B) * 0.24 + crymtPondDrift0 + crymtDef + float2(0.37, 0.61)).xy;\n"
                            "      bumpLowFreq.xy = (bumpColorA + bumpColorB) * BigWavesScale - BigWavesScale;\n"
                            "      bumpColorC.xy = tex2D(bumpMapSampler, (crymtBaseM - crymtShift2A) * 0.52 - crymtPondDrift1 + crymtDef * 1.2 + float2(0.19, 0.43)).xy;\n"
                            "      bumpColorD.xy = tex2D(bumpMapSampler, (crymtBaseM - crymtShift2B) * 0.52 - crymtPondDrift1 + crymtDef * 1.2 + float2(0.67, 0.89)).xy;\n"
                            "      bumpHighFreq.xy = ((bumpColorC.xy + bumpColorD.xy) * SmallWavesScale - SmallWavesScale) * (1.0 + crymtR.bowImpact * 1.15 + crymtR.riverSlope * 0.95);\n"
                            "      bumpLowFreq.xy = lerp(bumpLowFreq.xy, (bumpColorA.xy * (1.0 - crymtWB) + bumpColorB.xy * crymtWB) * (BigWavesScale * 2.0) - BigWavesScale, crymtFlowMix * 0.65);\n"
                            "      bumpHighFreq.xy = lerp(bumpHighFreq.xy, (bumpColorC.xy * (1.0 - crymtWB2) + bumpColorD.xy * crymtWB2) * (SmallWavesScale * 2.0) - SmallWavesScale, crymtFlowMix * 0.65);\n"
                            "      float crymtMp0 = frac(crymtT * (0.42 + crymtSpd * 0.22 + crymtSimLen * 0.10));\n"
                            "      float crymtMp1 = frac(crymtMp0 + 0.5);\n"
                            "      half crymtMpw = abs(crymtMp0 * 2.0 - 1.0);\n"
                            "      half2 crymtMicA = tex2D(bumpMapSampler, (crymtBaseM - crymtFlowStep * (crymtMp0 - 0.5)) * 1.25 + crymtPondDrift1).xy * 2.0 - 1.0;\n"
                            "      half2 crymtMicB = tex2D(bumpMapSampler, (crymtBaseM - crymtFlowStep * (crymtMp1 - 0.5)) * 1.25 + crymtPondDrift1 + float2(0.41, 0.73)).xy * 2.0 - 1.0;\n"
                            "      crymtMicroN = lerp(crymtMicA, crymtMicB, crymtMpw) * (0.34 * smoothstep(28.0, 3.0, crymtDist) * saturate(crymtActiveFlow + crymtSimFlowW));\n"
                            "    }\n    else\n    {\n"
                            "      bumpColorA.xy = tex2D(bumpMapSampler, IN.Wave0.xy).xy;\n"
                            "      bumpColorB.xy = tex2D(bumpMapSampler, IN.Wave0.wz).xy;\n"
                            "      bumpLowFreq.xy = (bumpColorA + bumpColorB)*BigWavesScale - BigWavesScale;\n"
                            "      bumpColorC.xy = tex2D(bumpMapSampler, IN.Wave1.xy).xy;\n"
                            "      bumpColorD.xy = tex2D(bumpMapSampler, IN.Wave1.wz).xy;\n"
                            "      bumpHighFreq.xy = (bumpColorC.xy + bumpColorD.xy)*SmallWavesScale - SmallWavesScale;\n"
                            "    }") &&
                    Replace(waterSurface, "    bumpNormal.xy *= BumpScale;                                                                     // 1 alu\n",
                            "    bumpNormal.xy *= lerp(BumpScale, max(BumpScale, 0.22), crymtActiveFlow * 0.85);                 // CryMT\n") &&
                    Replace(waterSurface, "  half3 sunNormal= bumpNormal.xyz;      \n  \n  half3 viewVec= normalize(IN.viewVec.xyz);  \n    \n  // Clamp max bump to 0.15\n  bumpNormal.xyz = sunNormal.xyz;\n  bumpNormal.xy *= 0.15;",
                            "  half2 crymtReflSimB = clamp(crymtR.simNormal, -0.75, 0.75) * 0.85;\n"
                            "  bumpNormal.xy += crymtReflSimB + clamp(crymtProcN, -0.35, 0.35) * 0.38 + crymtMicroN * 0.25;\n"
                            "  half crymtBNLen = length(bumpNormal.xy);\n"
                            "  if (crymtBNLen > 0.55)\n"
                            "    bumpNormal.xy *= (0.55 / crymtBNLen);\n"
                            "  bumpNormal.xyz = normalize(bumpNormal.xyz);\n"
                            "  half2 crymtRefrBump = clamp(bumpNormal.xy, -0.26, 0.26);\n"
                            "  half2 crymtRiverCapN = 0;\n"
                            "  {\n"
                            "    half crymtSimNLen = length(crymtR.simNormal);\n"
                            "    half crymtRiverCapAmt = smoothstep(0.05, 0.30, crymtSimNLen) * smoothstep(22.0, 2.5, length(IN.viewVec.xyz));\n"
                            "    if (crymtRiverCapAmt > 0.004 && crymtSimNLen > 1e-4)\n"
                            "      crymtRiverCapN = (crymtR.simNormal / crymtSimNLen) * (sin(crymtR.simEta * 58.0 - crymtT * 7.5) * 0.16 * crymtRiverCapAmt);\n"
                            "  }\n"
                            "  half3 sunNormal = normalize(half3(bumpNormal.xy * 1.25 + clamp(crymtR.simNormal, -0.85, 0.85) * 1.75 + crymtMicroN * 0.45 + crymtRiverCapN, max(bumpNormal.z, 0.45)));\n"
                            "  bumpNormal.xy *= 0.42;") &&
                    Replace(waterSurface, "    reflectColor = tex2D(envMapSampler, vReflect.xy).xyz * cSunShading;  \n  #endif\n\n#endif\n",
                            std::string("    reflectColor = tex2D(envMapSampler, vReflect.xy).xyz * cSunShading;  \n  #endif\n\n#endif\n") + kRiverReflection) &&
                    Replace(waterSurface, "  float2 refrTC = bumpNormal.xy * 0.1;",
                            "  float2 refrTC = clamp(crymtRefrBump * 0.1 * softIntersect * smoothstep(0.01, 0.18, depth), -0.018, 0.018);") &&
                    Replace(waterSurface, "  half3 final = lerp(refractColor.xyz, ReflectionAmount * reflectColor, TransparencyRatio * fFresnel) ;",
                            "  half3 crymtReflAmt = ReflectionAmount * reflectColor * TransparencyRatio * fFresnel;\n"
                            "  half3 final = lerp(refractColor.xyz, ReflectionAmount * reflectColor, TransparencyRatio * fFresnel);") &&
                    Replace(waterSurface, "  half sunSpecular = pow( RdoTL , SunShinePow );                        ",
                            "  half sunSpecular = pow( RdoTL , SunShinePow ) + pow( RdoTL , 64.0 ) * 0.18;") &&
                    Replace(waterSurface, "  final.xyz += vSunGlow.xyz;                    \n",
                            "  if (max(vSunGlow.r, max(vSunGlow.g, vSunGlow.b)) > 1e-4)\n"
                            "    vSunGlow.xyz *= CryMT_WaterSunVis(IN.projTC, g_PS_SunLightDir) * lerp(1.0, crymtWsVis, crymtWsStr); // CryMT\n"
                            "  final.xyz += vSunGlow.xyz;                    \n") &&
                    Replace(waterSurface, "  /////////////////////////////////////////////////////////////////////             \n  // water edge softness\n\tfloat4 depthLookupTC = IN.projTC;\n \tfloat sceneDepth = DecodeSceneDepth( sceneDepthSampler, depthLookupTC );  \n \tfloat waterDepth = depthLookupTC.w;\n \tfloat depth = max( sceneDepth - waterDepth, 0 ) / dot( viewVec, cameraFrontVector ); \t\n \tfloat softIntersect = saturate( SoftIntersectionFactor * depth );\n \t \t\n \tfA *= softIntersect;",
                            "  fA *= softIntersect;\n  half crymtExtraFoam = 0;") &&
                    Replace(waterSurface, "  half3 cFoamFinal = foam * fFoamLuminance * cSunShading;\n\n  final.xyz += cFoamFinal *FoamMultiplier;                    \n\n#endif\n\n  }",
                            "  crymtExtraFoam = saturate(foam * fFoamLuminance);\n\n#endif\n\n  }\n"
                            "  half crymtFoamSup = 1.0;\n"
                            "  half3 crymtReflDummy = crymtReflAmt;\n"
                            "  float crymtDepthVert = depth * crymtAbsViewZ;\n"
                            "  CryMT_RiverFoamData crymtFTex = CryMT_RiverFoamTexProc(IN.crymtWorldXY, crymtR.effFlowDir, crymtT, crymtR.flowSpeed, crymtR.simVel, crymtR.simCurl, length(IN.viewVec.xyz), saturate(crymtR.leeWake * 1.2 + crymtR.riverSlope * 1.1), crymtAllowFlow, g_PS_SunLightDir);\n"
                            "  CryMT_RiverOpticsAndFoam(crymtR, IN.crymtRiverTC.xy, IN.crymtWorldXY, depth, crymtDepthVert, softIntersect, refractColor.xyz, cSunShading,\n"
                            "                           g_PS_SunLightDir, g_PS_SunColor.xyz, g_PS_SkyColor.xyz, crymtWsVis, crymtWsStr, crymtWsFloor,\n"
                            "                           FoamMultiplier, sunNormal.xyz, crymtExtraFoam, crymtT, crymtFTex, crymtReflDummy, final, crymtFoamSup);\n") &&
                    Replace(waterSurface, "pixout WaterSurfacePS(v2fReflect IN)\n", "pixout CryMT_WaterSurfacePS(v2fReflect IN)\n") &&
                    Replace(waterSurface, "    VertexShader = compile vs_Auto WaterSurfaceVS();\n", "    VertexShader = compile vs_Auto CryMT_WaterSurfaceVS();\n") &&
                    Replace(waterSurface, "    PixelShader = compile ps_Auto WaterSurfacePS();\n", "    PixelShader = compile ps_Auto CryMT_WaterSurfacePS();\n") &&
                    // Skin and eyes: marked for the old contact shadows in place of SSS (kSkinZPass, CRYMT_SSS_OLDNEAR).
                    Replace(skin, "        \"TechniqueZ=ZPass;\"\n", "        \"TechniqueZ=CryMT_SkinZPass;\"\n") &&
                    Replace(skin, "#include \"CommonZPass.cfi\"\n", std::string("#include \"CommonZPass.cfi\"\n") + kSkinZPass) &&
                    (!pbrLight ||
                     (Replace(skin, "void frag_unify_parameters( inout fragPass pPass )\n",
                              std::string("#define CRYMT_IS_SKIN 1\n") + kEnvSamplerDecl + kGiCoreDecl + kEnvBoxDecl + kPbrLite +
                              "#if D3D10\n"
                              "Texture2D CryMT_SkinLutTex : register(t21);\n"
                              "#endif\n\n"
                              "void frag_unify_parameters( inout fragPass pPass )\n") &&
                      Replace(skin, "void frag_custom_begin(inout fragPass pPass)\n{\n",
                              "void frag_custom_begin(inout fragPass pPass)\n{\n"
                              "  pPass.crymtLightPbr.w = 2; // CryMT: HumanSkin mark\n"
                              "  pPass.crymtSkinSpecMul = SpecularStrenght; // CryMT: shared copy for fragLib (pCustom is shader-specific)\n"
                              "  pPass.crymtSkinParams = half3(DiffusionAmount, saturate(pPass.IN.baseTC.z * 0.5), clamp(pPass.IN.baseTC.w * 0.25, 0.0, 2.0));\n"
                              "  pPass.crymtSkinAlbPbr = half3(0.0, 0.0, 0.0);\n") &&
                      Replace(skin,
                              "  // Pre-process skin diffuse map color\n"
                              "  pPass.cDiffuseMap.xyz = SkinSinthesys(pPass.cDiffuseMap.xyz, Melanin);\n",
                              "  // Pre-process skin diffuse map color (keep 100% authored 2007 Melanin)\n"
                              "  pPass.cDiffuseMap.xyz = SkinSinthesys(pPass.cDiffuseMap.xyz, Melanin);\n") &&
                      Replace(skin,
                              "  // Fetch sub-surface map\n"
                              "  pPass.pCustom.cSubsurfaceMap = tex2D(subsurfaceMapSampler, pPass.IN.baseTC.xy);\n"
                              "  // Apply sub-surface multiplier\n",
                              "  // Fetch sub-surface map\n"
                              "  pPass.pCustom.cSubsurfaceMap = tex2D(subsurfaceMapSampler, pPass.IN.baseTC.xy);\n"
                              "  pPass.crymtSkinSssTex = pPass.pCustom.cSubsurfaceMap.xyz;\n"
                              "  // Apply sub-surface multiplier\n") &&
                      Replace(skin,
                              "  pPass.pCustom.cSubsurfaceMap.xyz *= pPass.pCustom.fSubsurfaceMultiplier;  \n",
                              "  pPass.pCustom.cSubsurfaceMap.xyz *= pPass.pCustom.fSubsurfaceMultiplier;  \n"
                              "#if D3D10\n"
                              "  if (CryMT_SkinPbrOn())\n"
                              "  {\n"
                              "    float3 skDiffSafe = saturate((float3)pPass.cDiffuseMap.xyz);\n"
                              "    float skToneScale = clamp(dot(skDiffSafe, float3(0.3333, 0.3333, 0.3333)) / 0.38, 0.55, 1.15);\n"
                              "    half skSssMulNorm = clamp(pPass.pCustom.fSubsurfaceMultiplier * 0.50, 0.35, 1.05);\n"
                              "    half3 skDermalFloor = (half3)(float3(0.11, 0.065, 0.042) * skToneScale) * skSssMulNorm;\n"
                              "    pPass.pCustom.cSubsurfaceMap.xyz = max(pPass.pCustom.cSubsurfaceMap.xyz, skDermalFloor);\n"
                              "  }\n"
                              "#endif\n") &&
                      Replace(skin,
                              "  // Output constant fresnel term (using pow2 and bias = 0)\n"
                              "  pPass.pCustom.fFresnel =  GetFresnelTex( pPass.fNdotE , 0 ).y;",
                              "  // Output constant fresnel term (using pow2 and bias = 0)\n"
                              "#if D3D10\n"
                              "  {\n"
                              "    half skFn = 1.0 - saturate(pPass.fNdotE);\n"
                              "    pPass.pCustom.fFresnel = skFn * skFn;\n"
                              "  }\n"
                              "#else\n"
                              "  pPass.pCustom.fFresnel =  GetFresnelTex( pPass.fNdotE , 0 ).y;\n"
                              "#endif") &&
                      Replace(skin,
                              "    #if %ENVIRONMENT_MAP         \n"
                              "      #if %_TT3_TCUBE    \n"
                              "        cReflectMap =  GetEnvironmentCMap(envMapSamplerCUBE, pPass.vReflVec.xyz);\n"
                              "      #else    \n"
                              "        // Xform reflection to eye-space (required for correct spherical env. mapping...)\n"
                              "        float3 vReflectES = ( mul( (float3x3)mCamera, pPass.vReflVec.xyz ) );                                 // 3 alu\n"
                              "        \n"
                              "        float m = - 2.828 * sqrt( vReflectES.z + 1.0 );                                                 // 3 alu\n"
                              "        vReflectES.xy = (vReflectES.xy / m ) + 0.5;                                                     // 2 alu  \n"
                              "        \n"
                              "        cReflectMap.xyz = GetEnvironment2DMap(envMapSampler, vReflectES.xy).xyz;        \n"
                              "      #endif    \n",
                              "    #if %ENVIRONMENT_MAP         \n"
                              "      #if !D3D10 || !%WRINKLE_BLENDING\n"
                              "      #if %_TT3_TCUBE    \n"
                              "        cReflectMap =  GetEnvironmentCMap(envMapSamplerCUBE, pPass.vReflVec.xyz);\n"
                              "      #else    \n"
                              "        // Xform reflection to eye-space (required for correct spherical env. mapping...)\n"
                              "        float3 vReflectES = ( mul( (float3x3)mCamera, pPass.vReflVec.xyz ) );                                 // 3 alu\n"
                              "        \n"
                              "        float m = - 2.828 * sqrt( vReflectES.z + 1.0 );                                                 // 3 alu\n"
                              "        vReflectES.xy = (vReflectES.xy / m ) + 0.5;                                                     // 2 alu  \n"
                              "        \n"
                              "        cReflectMap.xyz = GetEnvironment2DMap(envMapSampler, vReflectES.xy).xyz;        \n"
                              "      #endif    \n"
                              "      #endif    \n") &&
                      Replace(skin,
                              "    pPass.pCustom.cRim =smoothstep_opt_tex(0.5, pPass.pCustom.fFresnel) * pPass.pCustom.fRimMultiplier * cReflectMap;",
                              "#if D3D10\n"
                              "    pPass.pCustom.cRim = smoothstep_opt(0.5, pPass.pCustom.fFresnel) * pPass.pCustom.fRimMultiplier * cReflectMap;\n"
                              "#else\n"
                              "    pPass.pCustom.cRim =smoothstep_opt_tex(0.5, pPass.pCustom.fFresnel) * pPass.pCustom.fRimMultiplier * cReflectMap;\n"
                              "#endif") &&
                      Replace(skin,
                              "      #endif    \n"
                              "    #endif  \n"
                              "      \n"
                              "    // Pre-computed rim term\n",
                              "      #endif    \n"
                              "#if D3D10\n"
                              "      if (CryMT_SkinPbrOn())\n"
                              "      {\n"
                              "        float3 skRimDir = CryMT_BoxDir(CryMT_EnvSampler, pPass.vReflVec.xyz, pPass.IN.vView.xyz);\n"
                              "        half4 skLiveEnv = texCUBElod(CryMT_EnvSampler, float4(skRimDir, 5.0));\n"
                              "        float3 skEnvG = (skLiveEnv.a > 0.5 || dot(skLiveEnv.rgb, half3(1.0, 1.0, 1.0)) > 1e-4)\n"
                              "                          ? max((float3)skLiveEnv.rgb, 0.0) : max((float3)cReflectMap.xyz, 0.0);\n"
                              "        float3 skEnvLin = pow(skEnvG, 2.2);\n"
                              "        float skEnvLum = dot(skEnvLin, float3(0.2126, 0.7152, 0.0722));\n"
                              "        float3 skEnvDesat = lerp(float3(skEnvLum, skEnvLum, skEnvLum), skEnvLin, 0.18);\n"
                              "        float3 skEnvNorm = lerp(float3(1.0, 1.0, 1.0), clamp(skEnvDesat / max(skEnvLum, 0.04), 0.78, 1.22), saturate(skEnvLum * 250.0));\n"
                              "        cReflectMap.xyz = (half3)lerp(float3(1.0, 1.0, 1.0), skEnvNorm, 0.16 * saturate(skEnvLum * 2.5));\n"
                              "      }\n"
                              "#endif\n"
                              "    #endif  \n"
                              "      \n"
                              "    // Pre-computed rim term\n") &&
                      Replace(skin,
                              "  // Subsurface scattering aproximation (just simple wrapped diffuse shading)    \n"
                              "  half fWrappedNdotL = saturate( (pLight.fNdotL*0.5 + 0.5)  );\n"
                              "  \n"
                              "  pLight.fNdotL = saturate( pLight.fNdotL );\n",
                              "  half cryRawNdotL = pLight.fNdotL;\n"
                              "  // Subsurface scattering aproximation (just simple wrapped diffuse shading)    \n"
                              "  half fWrappedNdotL = saturate( (pLight.fNdotL*0.5 + 0.5)  );\n"
                              "  \n"
                              "  pLight.fNdotL = saturate( pLight.fNdotL );\n") &&
                      Replace(skin,
                              "  pPass.cDiffuseAcc.xyz += cDiffuse.xyz * cK;                                                       // 1 alu  \n"
                              "  pPass.cSpecularAcc.xyz += (cSpecular.xyz + cRim) * cK;                                            // 2 alu  \n",
                              "#if D3D10\n"
                              "  if (pPass.crymtLightPbr.x > 0.5)\n"
                              "  {\n"
                              "    // CryMT HumanSkin 2007+ direct specular: Dual-Lobe Kelemen-Beckmann + dry Peach-Fuzz + live cRim (0 in shadow/collar).\n"
                              "    float skSb = 1.0 / max((float)pPass.crymtTruePbr.y, 1e-3);\n"
                              "    float skFall = pow(saturate((float)pLight.fFallOff), 2.2);\n"
                              "    float3 skSpecLight_lin = pow(max((float3)pLight.cSpecular.xyz * (float3)pLight.cFilter * skSb, 0.0), 2.2);\n"
                              "    float3 skDiffLight_lin = pow(max((float3)pLight.cDiffuse.xyz * (float3)pLight.cFilter * skSb, 0.0), 2.2);\n"
                              "    float skR1 = (float)pPass.crymtTruePbr.x;\n"
                              "    float skR2 = clamp(skR1 * 0.62, 0.36, 0.55);\n"
                              "    float skNoV = max(saturate((float)pPass.fNdotE), 1e-4);\n"
                              "    float3 skNgRaw = (float3)pPass.mTangentToWS[2];\n"
                              "    float skNgLen2 = dot(skNgRaw, skNgRaw);\n"
                              "    // Do NOT flip skNg by vNormal sign: mTangentToWS[2] is the true vertex normal!\n"
                              "    float3 skNg = (skNgLen2 > 1e-6) ? (skNgRaw * rsqrt(skNgLen2)) : (float3)pPass.vNormal.xyz;\n"
                              "    float skNoL_geom = smoothstep(0.02, 0.18, dot(skNg, (float3)pLight.vLight.xyz));\n"
                              "    float skNoL_sharp = saturate(dot((float3)pPass.vNormal.xyz, (float3)pLight.vLight.xyz));\n"
                              "    float skNoL_spec = skNoL_sharp * skNoL_geom;\n"
                              "    float skNoH = saturate((float)fNdotH);\n"
                              "    float skVoH = saturate(dot((float3)pPass.vView.xyz, (float3)vHalf.xyz));\n"
                              "    float skCav = saturate((float)pPass.crymtSkinCurv);\n"
                              "    float skCav2 = skCav * skCav;\n"
                              "    float skRawSh = saturate((float)pLight.fOcclShadow);\n"
                              "    float skSpecSh = smoothstep(0.22, 0.80, skRawSh) * skRawSh;\n"
                              "    // Dual-Lobe Kelemen-Beckmann (dry frontal pores, no 1024 silhouette explosion)\n"
                              "    float skD = 0.92 * CryMT_SkinBeckmannD(skNoH, skR1) + 0.08 * CryMT_SkinBeckmannD(skNoH, skR2);\n"
                              "    float skF0 = 0.022;\n"
                              "    float skOmR = 1.0 - skR1;\n"
                              "    float skF90 = lerp(0.08, 0.28, skOmR * skOmR);\n"
                              "    float skFc = 1.0 - skVoH;\n"
                              "    float skFc2 = skFc * skFc;\n"
                              "    float skFc5 = skFc2 * skFc2 * skFc;\n"
                              "    float skFres = skF0 + (skF90 - skF0) * skFc5 * skCav2;\n"
                              "    float skKelemen = skD * skFres / max(4.0 * skVoH * skVoH, 0.45);\n"
                              "    float skGlossLum = dot((float3)pPass.cGlossMap.xyz, float3(0.3333, 0.3333, 0.3333));\n"
                              "    float skMatSpecLum = (pPass.nQuality != QUALITY_LOW) ? dot((float3)MatSpecColor.xyz, float3(0.3333, 0.3333, 0.3333)) : 0.22;\n"
                              "    float skSpecMask = (pPass.crymtPbr.z > 0.5)\n"
                              "      ? min(clamp(skGlossLum / 0.192, 0.35, 0.95) * clamp((float)pPass.pCustom.fSpecularMultiplier / 0.30, 0.55, 0.95), 0.88)\n"
                              "      : clamp(smoothstep(0.01, 0.10, skGlossLum) * (0.22 + 0.78 * saturate(skGlossLum * 1.45)) *\n"
                              "              clamp(skMatSpecLum / 0.24, 0.50, 1.25) * clamp((float)pPass.pCustom.fSpecularMultiplier / 0.38, 0.45, 1.20) * 0.82, 0.0, 0.80);\n"
                              "    float3 skSpec_lin = skSpecLight_lin * (skKelemen * skSpecMask * skNoL_spec * 3.14159265 * skSpecSh * skFall);\n"
                              "    // Dry Peach-Fuzz / Velvet Sheen strictly on lit contour (0 head-on, 0 in shadow/collar)\n"
                              "    float skOmV = 1.0 - skNoV;\n"
                              "    float skFuzz2 = skOmV * skOmV;\n"
                              "    float skFuzzView = skFuzz2 * skFuzz2 * skOmV;\n"
                              "    float skVdotML = saturate(dot((float3)pPass.vView.xyz, -(float3)pLight.vLight.xyz));\n"
                              "    float skFuzzFwd = lerp(0.65, 1.35, skVdotML * skVdotML);\n"
                              "    float skFuzzMask = saturate(0.35 + skGlossLum);\n"
                              "    float3 skFuzzTint = lerp(float3(1.0, 1.0, 1.0), max(pow(saturate((float3)pPass.cDiffuseMap.xyz), 2.2), float3(0.18, 0.14, 0.11)), 0.18);\n"
                              "    skSpec_lin += skDiffLight_lin * skFuzzTint * (0.035 * skFuzzMask * skFuzzView * skFuzzFwd * skNoL_spec * skSpecSh * skCav2 * skFall);\n"
                              "    // Lit-only dielectric rim (0 in shadow/airplane interior; light-colored when ENVIRONMENT_MAP is off, <=0.16 desat env tint when on)\n"
                              "    float skRimPow = max((float)RimPow, 0.5);\n"
                              "    float3 skRimRaw = max((float3)pPass.pCustom.cRim, 0.0);\n"
                              "    float skRimPeak = max(skRimRaw.x, max(skRimRaw.y, skRimRaw.z));\n"
                              "    float3 skRimEnvTint = lerp(float3(1.0, 1.0, 1.0), skRimRaw / max(skRimPeak, 1e-4), saturate(skRimPeak * 1000.0));\n"
                              "    float skRimX = saturate((float)pPass.pCustom.fFresnel * 2.0);\n"
                              "    float skRimFres = skRimX * skRimX * (3.0 - 2.0 * skRimX);\n"
                              "    float skRimAmt = min((float)pPass.pCustom.fRimMultiplier, 4.5) * (skGlossLum * skMatSpecLum);\n"
                              "    float skRimCap = 0.045 * (1.0 - 0.45 * skR1);\n"
                              "    float skRimF = skRimCap * (skRimAmt / (skRimAmt + 0.35));\n"
                              "    skSpec_lin += skSpecLight_lin * skRimEnvTint *\n"
                              "                  (skRimF * 3.14159265 * skRimFres * pow(max(skNoH, 1e-4), skRimPow) * skNoL_spec * skSpecSh * skCav2 * skFall);\n"
                              "    // Soft sculptural directional shading (~48% N.L roll-off with warm terminator blood band)\n"
                              "    float skDirW = smoothstep(-0.35, 0.85, (float)cryRawNdotL);\n"
                              "    float skNlPos = saturate((float)cryRawNdotL);\n"
                              "    float skNlG = (skNlPos > 1e-4) ? min(pow(skNlPos, 0.68) * 1.10, 1.0) : 0.0;\n"
                              "    float skTermBand = smoothstep(-0.40, 0.05, (float)cryRawNdotL) * (1.0 - smoothstep(0.02, 0.45, (float)cryRawNdotL));\n"
                              "    float3 skSssCol = max((float3)pPass.pCustom.cSubsurfaceMap.xyz, 0.0);\n"
                              "    float skSubSh = skRawSh * 0.93 + 0.07;\n"
                              "    float3 skDirCurve = saturate(lerp(skSssCol * (0.42 * skDirW * skSubSh), float3(skNlG, skNlG, skNlG) * skRawSh,\n"
                              "                                      smoothstep(-0.02, 0.32, (float)cryRawNdotL)) +\n"
                              "                                 skSssCol * (0.22 * skTermBand * skRawSh));\n"
                              "    cDiffuse.xyz = (half3)lerp((float3)cDiffuse.xyz, skDirCurve * (float3)pLight.cDiffuse.xyz, 0.50);\n"
                              "    // Backlighting translucency (ears / nose / fingers against sun, 0 under cap visor on flat forehead)\n"
                              "    if (pPass.crymtLightPbr.y > 0.001)\n"
                              "    {\n"
                              "      float3 skTransN = pPass.bDiffuseBump ? normalize((float3)pPass.vNormalDiffuse.xyz) : (float3)pPass.vNormal.xyz;\n"
                              "      float3 transH = normalize((float3)pLight.vLight.xyz + skTransN * 0.25);\n"
                              "      float vDotTrans = saturate(dot((float3)pPass.vView.xyz, -transH));\n"
                              "      float backLit = 0.72 * pow(max(vDotTrans, 1e-4), 3.2) + 0.28 * skVdotML;\n"
                              "      float backMask = saturate((0.12 - (float)cryRawNdotL) / 0.55);\n"
                              "      float3 sssRaw = saturate((float3)pPass.crymtSkinSssTex);\n"
                              "      float thinChroma = saturate((sssRaw.r - max(sssRaw.g, sssRaw.b) * 1.12) * 3.2);\n"
                              "      float thinW = (thinChroma * thinChroma) * smoothstep(0.24, 0.34, sssRaw.r);\n"
                              "      float thinMask = lerp(0.12 * skRawSh, 1.0, thinW);\n"
                              "      float rawSss = clamp((float)pPass.pCustom.fSubsurfaceMultiplier, 0.0, 1.5);\n"
                              "      float3 sssRuby = float3(sssRaw.r, sssRaw.r * 0.22 + sssRaw.g * 0.18, sssRaw.r * 0.07 + sssRaw.b * 0.10);\n"
                              "      float3 skMatDifComp = (pPass.nQuality != QUALITY_LOW) ? max((float3)MatDifColor.xyz, float3(0.25, 0.25, 0.25)) : float3(1.0, 1.0, 1.0);\n"
                              "      float3 skAlbComp = 1.0 / (skMatDifComp * max(sqrt(max((float3)pPass.cDiffuseMap.xyz, float3(0.08, 0.06, 0.05))), float3(0.22, 0.22, 0.22)));\n"
                              "      float transVis = saturate((float)pPass.crymtLightPbr.z) * thinMask;\n"
                              "      float3 transAdd = (float3)pLight.cDiffuse.xyz * sssRuby * skAlbComp * (rawSss * backLit * backMask * transVis * (float)pPass.crymtLightPbr.y * 2.8);\n"
                              "      cDiffuse.xyz += (half3)min(transAdd, 16.0);\n"
                              "    }\n"
                              "    if (!pPass.bDiffuseBump)\n"
                              "    {\n"
                              "      float skDiffW = dot(max((float3)(cDiffuse.xyz * cK), 0.0), float3(0.2126, 0.7152, 0.0722));\n"
                              "      float skSharpW = saturate(dot((float3)pPass.vNormal.xyz, (float3)pLight.vLight.xyz) * 0.72 + 0.28);\n"
                              "      float skSmoothW = max(saturate(dot(skNg, (float3)pLight.vLight.xyz) * 0.72 + 0.28), 0.14);\n"
                              "      pPass.crymtSkinAlbPbr.x += (half)(skDiffW * skSharpW);\n"
                              "      pPass.crymtSkinAlbPbr.y += (half)(skDiffW * skSmoothW);\n"
                              "    }\n"
                              "    pPass.cDiffuseAcc.xyz += cDiffuse.xyz * cK;\n"
                              "    pPass.cSpecularAcc.xyz += (half3)min(skSpec_lin, 16384.0);\n"
                              "    return;\n"
                              "  }\n"
                              "#endif\n"
                              "  pPass.cDiffuseAcc.xyz += cDiffuse.xyz * cK;                                                       // 1 alu  \n"
                              "  pPass.cSpecularAcc.xyz += (cSpecular.xyz + cRim) * cK;                                            // 2 alu  \n") &&
                      Replace(skin, "pixout SkinPS(vert2FragGeneral IN)\n", std::string(kReflPS_Skin) + "pixout SkinPS(vert2FragGeneral IN)\n") &&
                      Replace(skin, "    PixelShader = compile ps_Auto SkinPS() GeneralPS;\n", "    PixelShader = compile ps_Auto CryMT_SkinPS() GeneralPS;\n"))) &&
                    Replace(eye, "        \"TechniqueZ=ZPass;\"", "        \"TechniqueZ=CryMT_EyeZPass;\"") &&
                    Replace(eye, "#include \"CommonZPass.cfi\"\n", std::string("#include \"CommonZPass.cfi\"\n") + kEyeZPass) &&
                    // The bending can be asked for an earlier time (default 0: every other caller as before).
                    Replace(modificator, "float _DetailBending(float3 worldPos, inout float4 vPos, float3 vNormal, float4 vVertexInfo, float4 vBendParams, float4 vBendDetailParams)",
                            "float _DetailBending(float3 worldPos, inout float4 vPos, float3 vNormal, float4 vVertexInfo, float4 vBendParams, float4 vBendDetailParams, float fTimeShift = 0)") &&
                    Replace(modificator, "  float fTime = g_VS_AnimGenParams.z;  \n",
                            "  float fTime = g_VS_AnimGenParams.z - fTimeShift; // CryMT: as fTimeShift seconds before (motion vectors)\n") &&
                    Replace(modificator, "float _VTBending(inout float4 vPos, float4 BendInfo, inout float3 vNormal, inout float4 Color, float3 worldPos, float4 vBendDetailParams, float bendDetailBranchAmplitudeVal)",
                            "float _VTBending(inout float4 vPos, float4 BendInfo, inout float3 vNormal, inout float4 Color, float3 worldPos, float4 vBendDetailParams, float bendDetailBranchAmplitudeVal, float fTimeShift = 0)") &&
                    Replace(modificator, "  colorVariation = _DetailBending(worldPos, vPos, vNormal.xyz, vVertexInfo, vBendParams, vBendDetailParams);",
                            "  colorVariation = _DetailBending(worldPos, vPos, vNormal.xyz, vVertexInfo, vBendParams, vBendDetailParams, fTimeShift);") &&
                    Replace(modificator, "void _VTModify(inout float4 inPos, float3 vNorm, float4x4 InstMatrix, streamPos IN, bool bRelativeToCam, int nType)",
                            "void _VTModify(inout float4 inPos, float3 vNorm, float4x4 InstMatrix, streamPos IN, bool bRelativeToCam, int nType, float fTimeShift = 0, float4 vBendBefore = float4(0, 0, 0, 0), bool bBendBefore = false)") &&
                    // The instance's main bending as it was (the CPU's wave in PI_BendInfo moves it, not the shader's time).
                    Replace(modificator, "    vBendingInfo  = BendInfo;\n  #endif\n #endif\n    float3 worldPos = float3(InstMatrix[0].w, InstMatrix[1].w, InstMatrix[2].w);\n",
                            "    vBendingInfo  = BendInfo;\n  #endif\n    if (bBendBefore)\n      vBendingInfo = vBendBefore; // CryMT: the instance's bending 1/60 s before, from the CPU (motion vectors)\n #endif\n    float3 worldPos = float3(InstMatrix[0].w, InstMatrix[1].w, InstMatrix[2].w);\n") &&
                    Replace(modificator, "    _VTBending(inPos, vBendingInfo, vNorm.xyz, vColor, worldPos, vBendDetailParams, bendDetailBranchAmplitudeVal);",
                            "    _VTBending(inPos, vBendingInfo, vNorm.xyz, vColor, worldPos, vBendDetailParams, bendDetailBranchAmplitudeVal, fTimeShift);") &&
                    Replace(modificator, "float4 _pos_Modificators(float4x4 VPMatrix, float4x4 InstMatrix, inout streamPos IN, bool bRelativeToCam=true, bool bPrevFrame=false)",
                            "float4 _pos_Modificators(float4x4 VPMatrix, float4x4 InstMatrix, inout streamPos IN, bool bRelativeToCam=true, bool bPrevFrame=false, float fTimeShift=0, float4 vBendBefore=float4(0, 0, 0, 0), bool bBendBefore=false)") &&
                    Replace(modificator, "   _VTModify(InPos, vNorm, InstMatrix, IN, bRelativeToCam, nType);",
                            "   _VTModify(InPos, vNorm, InstMatrix, IN, bRelativeToCam, nType, fTimeShift, vBendBefore, bBendBefore);") &&
                    Replace(modificator,
                            "float4 _SkinningPrevPosition(float2x4 SkinQuatL[MAX_NUM_BONES_PER_GROUP], float4 BoneIndices, float4 Weights, inout float4 InPos)\n"
                            "{\n"
                            "#if %_RT_SKELETON_SSD\n"
                            "  int4 Indices = D3DCOLORtoUBYTE4( BoneIndices ).zyxw;\n",
                            "float4 _SkinningPrevPosition(float2x4 SkinQuatL[MAX_NUM_BONES_PER_GROUP], float4 BoneIndices, float4 Weights, inout float4 InPos)\n"
                            "{\n"
                            "#if %_RT_SKELETON_SSD\n"
                            "#ifdef D3D10\n"
                            "  int4 Indices = D3DCOLORtoUBYTE4( BoneIndices ).xyzw;\n"
                            "  Weights.xz = Weights.zx;\n"
                            "#else\n"
                            "  int4 Indices = D3DCOLORtoUBYTE4( BoneIndices ).zyxw;\n"
                            "#endif\n") &&
                    Replace(modificator,
                            "float4 _SkinningPrevPosition(float2x4 SkinQuatS[MAX_NUM_BONES_PER_GROUP], float4 BoneIndices, float4 Weights, float4 BoneSpace, inout float4 InPos)\n"
                            "{\n"
                            "#if %_RT_SKELETON_SSD\n"
                            "  int4 Indices = D3DCOLORtoUBYTE4( BoneIndices ).zyxw;\n",
                            "float4 _SkinningPrevPosition(float2x4 SkinQuatS[MAX_NUM_BONES_PER_GROUP], float4 BoneIndices, float4 Weights, float4 BoneSpace, inout float4 InPos)\n"
                            "{\n"
                            "#if %_RT_SKELETON_SSD\n"
                            "#ifdef D3D10\n"
                            "  int4 Indices = D3DCOLORtoUBYTE4( BoneIndices ).xyzw;\n"
                            "  Weights.xz = Weights.zx;\n"
                            "#else\n"
                            "  int4 Indices = D3DCOLORtoUBYTE4( BoneIndices ).zyxw;\n"
                            "#endif\n") &&
                    Replace(modificator,
                            "    //if( bPrevFrame == false )\n"
                            "      _SkinningPositionTangent(_g_SkinQuat, IN.BlendIndices, IN.BlendWeights, IN.BoneSpace, InPos, IN.Tangent, IN.Binormal, IN.ObjToTangentSpace);    \n"
                            "    //else      \n"
                            "     // _SkinningPrevPosition(_g_SkinQuat, IN.BlendIndices, IN.BlendWeights, IN.BoneSpace, InPos);    \n",
                            "    if( bPrevFrame == false )\n"
                            "      _SkinningPositionTangent(_g_SkinQuat, IN.BlendIndices, IN.BlendWeights, IN.BoneSpace, InPos, IN.Tangent, IN.Binormal, IN.ObjToTangentSpace);    \n"
                            "    else      \n"
                            "      _SkinningPrevPosition(_g_SkinQuat, IN.BlendIndices, IN.BlendWeights, IN.BoneSpace, InPos);    \n") &&
                    Replace(modificator, "float4 Pos_VS_Terrain(float fOffsetZ, float4x4 VPMatrix, inout streamPos IN, bool bSG=false)",
                            std::string(kBendBefore) + "float4 Pos_VS_Terrain(float fOffsetZ, float4x4 VPMatrix, inout streamPos IN, bool bSG=false)") &&
                    // Contact shadows in the sun's mask (not the terrain's variance pass).
                    Replace(shadowMask, "  fInShadow = (1-fInShadow) * saturate(fFadeF); //TODO: remove saturate\n",
                            "  fInShadow = (1-fInShadow) * saturate(fFadeF); //TODO: remove saturate\n  #if !%_RT_VARIANCE_SM\n    fInShadow = max(fInShadow, CryMT_ContactShadow(IN.WS_ViewVect, SceneDepth, IN.ScreenTC.xy, IN.WPos.xy)); // CryMT: contact shadows\n  #endif\n") &&
                    // Shoreline/river dynamic object wetting in Illum.cfx (0..0.60m wave band, rocks & pilings; +1.2m pier deck stays dry).
                    Replace(shadeLib, "  half3 cEnvironment;    // environment map\n",
                            "  half3 cEnvironment;    // environment map\n  half2 crymtWet;        // CryMT: shoreline/river object wetting (dark, gloss)\n  half crymtPuddle;      // CryMT: rain puddle mask (0..1)\n") &&
                    Replace(illum, "#include \"LightmapCommon.cfi\"\n",
                            std::string("#include \"LightmapCommon.cfi\"\n") + kGiCoreDecl + kSssCoreDecl + kRainPuddleDecl) &&
                    Replace(illum, "sampler2D diffuseMapSampler_Decal\n",
                            std::string("#if !%DECAL && !%CHARACTER_DECAL\n") + kRiverWetDecl + kWaterFluidDecl + "#endif\nsampler2D diffuseMapSampler_Decal\n") &&
                    Replace(illum, "  pPass.fAlpha = fAlpha;\n}\n",
                            "#if D3D10 && !%DECAL && !%CHARACTER_DECAL\n"
                            "  pPass.crymtWet = CryMT_ObjWetFactor(pPass.IN.vView.xyz, pPass.vNormal.xyz);\n"
                            "  half crymtWetMax = max(pPass.crymtWet.x, pPass.crymtWet.y);\n"
                            "  if (crymtWetMax > 0.005)\n"
                            "  {\n"
                            "    half crymtGlossLuma = dot(pPass.cGlossMap.rgb, half3(0.33, 0.34, 0.33));\n"
                            "    half crymtPorosity = saturate(1.15 - crymtGlossLuma * 0.75) * saturate(1.0 - pPass.fSpecPow / 85.0);\n"
                            "    half crymtDarkW = pPass.crymtWet.x;\n"
                            "    half crymtGlossW = pPass.crymtWet.y;\n"
                            "    half3 crymtWetDiff = pow(max(pPass.cDiffuseMap.rgb, half3(1e-4, 1e-4, 1e-4)), 1.0 + 0.45 * crymtDarkW * crymtPorosity);\n"
                            "    pPass.cDiffuseMap.rgb = lerp(pPass.cDiffuseMap.rgb, crymtWetDiff * lerp(1.0, 0.56, crymtPorosity), crymtDarkW * 0.90);\n"
                            "    pPass.fSpecPow = lerp(pPass.fSpecPow, max(pPass.fSpecPow, 58.0), crymtGlossW * 0.85);\n"
                            "    pPass.cGlossMap.rgb = lerp(pPass.cGlossMap.rgb, max(pPass.cGlossMap.rgb, half3(0.38, 0.38, 0.38)), crymtGlossW * 0.70);\n"
                            "    half crymtWFr = 0.04 + 0.96 * pow(1.0 - saturate(pPass.fNdotE), 4.5);\n"
                            "    pPass.cEnvironment.rgb *= lerp(1.0, 1.0 + crymtWFr * 2.05, crymtGlossW);\n"
                            "  }\n"
                            "#if !%_RT_NEAREST && !%_RT_SKINNING\n"
                            "  {\n"
                            "    half cryPud = 0, cryRim = 0; half2 cryRipN = 0;\n"
                            "    float cryPDist = length(pPass.IN.vView.xyz);\n"
                            "    CryMT_EvalRainPuddle(vfViewPos.xyz + pPass.IN.vView.xyz, pPass.mTangentToWS[2], pPass.IN.screenProj, cryPDist, cryPud, cryRim, cryRipN);\n"
                            "    if (cryRim > 0.005)\n"
                            "    {\n"
                            "      pPass.cDiffuseMap.rgb *= lerp(1.0, 0.62, cryRim * (1.0 - 0.25 * cryPud));\n"
                            "      pPass.fSpecPow = lerp(pPass.fSpecPow, max(pPass.fSpecPow, 80.0), cryRim * 0.7);\n"
                            "    }\n"
                            "    if (cryPud > 0.005)\n"
                            "    {\n"
                            "      pPass.vNormal = normalize(lerp(pPass.vNormal, normalize(half3(cryRipN.xy, 1.0)), cryPud * 0.95));\n"
                            "      pPass.fSpecPow = lerp(pPass.fSpecPow, 2400.0, cryPud);\n"
                            "      pPass.cGlossMap.rgb = lerp(pPass.cGlossMap.rgb, half3(1, 1, 1), cryPud);\n"
                            "      pPass.crymtPuddle = cryPud;\n"
                            "    }\n"
                            "  }\n"
                            "#endif\n"
                            "#endif\n"
                            "  pPass.fAlpha = fAlpha;\n}\n") &&
                    Replace(illum, "void frag_custom_end( inout fragPass pPass, inout half3 cFinal )\n{\n      \n}\n",
                            "void frag_custom_end( inout fragPass pPass, inout half3 cFinal )\n{\n"
                            "#if D3D10 && !%DECAL && !%CHARACTER_DECAL && %_RT_AMBIENT\n"
                            "  if (pPass.crymtWet.y > 0.005)\n"
                            "  {\n"
                            "    half crymtWNdotV = saturate(dot(pPass.vView, pPass.vNormal));\n"
                            "    half crymtWFres = 0.03 + 0.97 * pow(1.0 - crymtWNdotV, 4.5);\n"
                            "    half crymtWUp = saturate(pPass.vNormal.z * 0.5 + 0.55);\n"
                            "    half3 crymtWSky = min(g_PS_SkyColor.xyz, half3(1.1, 1.1, 1.1)) * (0.38 + 0.62 * (1.0 - pPass.cShadowOcclMap.x));\n"
                            "    cFinal += crymtWSky * (crymtWFres * pPass.crymtWet.y * crymtWUp * 0.28);\n"
                            "  }\n"
                            "#endif\n"
                            "}\n");
    if (!ok)
        return T(L"шейдеры игры не той версии, патч не применён", L"the game's shaders differ, patch not applied");
    std::string dds(144, '\0');
    const unsigned int header[] = {0x20534444, 124, 0x100F, 1, 4, 16, 0, 1};
    memcpy(&dds[0], header, sizeof(header));
    const unsigned int pf[] = {32, 0x41, 0, 32, 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000, 0x1000};
    memcpy(&dds[76], pf, sizeof(pf));
    const std::wstring pak = g_game + L"Game\\" + kPak;
    // The frame texture's placeholder: 16x1, texels 0..14 zero (no jitter, no contact shadows, no previous frame for the
    // water without CryMT), the last 5A5A5A5A (the mark).
    std::string jitter(192, '\0');
    const unsigned int jheader[] = {0x20534444, 124, 0x100F, 1, 16, 64, 0, 1};
    memcpy(&jitter[0], jheader, sizeof(jheader));
    memcpy(&jitter[76], pf, sizeof(pf));
    memset(&jitter[188], 0x5A, 4);
    // The foliage mask's placeholder: 2x1, the first texel zero, the second A5A5A5A5 (the mark).
    std::string foliage(136, '\0');
    const unsigned int fheader[] = {0x20534444, 124, 0x100F, 1, 2, 8, 0, 1};
    memcpy(&foliage[0], fheader, sizeof(fheader));
    memcpy(&foliage[76], pf, sizeof(pf));
    memset(&foliage[132], 0xA5, 4);
    // The particles' occlusion volume placeholder: 2x1, the first texel zero (cell size 0: no change), the second 3C3C3C3C.
    std::string pvol = foliage;
    memset(&pvol[132], 0x3C, 4);
    // The Forward+ test's placeholder: 2x1, the first texel zero (off), the second 6B6B6B6B.
    std::string fplus = foliage;
    memset(&fplus[132], 0x6B, 4);
    // The water reflection cube's placeholder: a 2x2 cube (A8R8G8B8, 6 faces), alpha 0 everywhere (the planar reflection
    // stays); face 0's second texel 003D3D3D (the mark).
    std::string waterEnv(128 + 6 * 16, '\0');
    const unsigned int wheader[] = {0x20534444, 124, 0x100F, 2, 2, 8, 0, 1};
    memcpy(&waterEnv[0], wheader, sizeof(wheader));
    memcpy(&waterEnv[76], pf, sizeof(pf));
    const unsigned int wcaps[] = {0x1008, 0xFE00}; // complex texture; cube map with all six faces
    memcpy(&waterEnv[108], wcaps, sizeof(wcaps));
    waterEnv[128 + 4] = waterEnv[128 + 5] = waterEnv[128 + 6] = 0x3D;
    // The depth pyramid's placeholder (the water's SSR): 2x1, red zero in both texels in either byte order (no surface),
    // the second texel 007C007C (the mark).
    std::string hiz = foliage;
    memset(&hiz[132], 0, 4);
    hiz[133] = hiz[135] = 0x7C;
    // The previous frame's scene for the water's SSR: 2x1, the first texel zero, the second 4E4E4E4E (the mark).
    std::string ssrPrev = foliage;
    memset(&ssrPrev[132], 0x4E, 4);
    // The particle layer for the water's SSR: 2x1, the first texel zero, the second 4F4F4F4F (the mark).
    std::string ssrPart = foliage;
    memset(&ssrPart[132], 0x4F, 4);
    // The blur pyramid's placeholder (the water's rough SSR): 2x1, the mark 50505050; zero alpha in the first texel: the
    // water takes the sharp scene without it.
    std::string ssrBlur = foliage;
    memset(&ssrBlur[132], 0x50, 4);
    // The screen-space shadows' placeholder: 2x1, the first texel zero (no shadow), the second 005C005C (the mark: its
    // red is zero in either byte order, as fragLib reads the whole screen from it).
    std::string sss = foliage;
    memset(&sss[132], 0, 4);
    sss[133] = sss[135] = 0x5C;
    // The .pbr companion's placeholder (Illum, CryMT_PbrSampler): 2x1, the first texel zero (alpha 0: no companion), the
    // second 53535353 (the mark); the back end binds a material's _ra.dds in its place.
    std::string pbr = foliage;
    memset(&pbr[132], 0x53, 4);
    // The RGBA32F structured runtime flags/params placeholder (CryMT_ParamsTex): 2x1, first texel zero (active=0), second 59595959.
    std::string params = foliage;
    memset(&params[132], 0x59, 4);
    // Pre-integrated skin LUT placeholder: 2x1, first texel zero, second 7A7A7A7A.
    std::string skinLut = foliage;
    memset(&skinLut[132], 0x7A, 4);
    // The environment reflection's placeholder: a 4x4 cube (A8R8G8B8, 6 faces), black; face 0's second texel E7000000.
    // The GI in the fog's placeholder: a 4x1x2 volume (A8R8G8B8), all zero (the engine's fog as it is).
    std::string vfog(128 + 32, '\0');
    const unsigned int vheader[] = {0x20534444, 124, 0x80100F, 1, 4, 16, 2, 1}; // + DDSD_DEPTH; depth 2
    memcpy(&vfog[0], vheader, sizeof(vheader));
    memcpy(&vfog[76], pf, sizeof(pf));
    const unsigned int vcaps[] = {0x1008, 0x200000}; // complex texture; volume
    memcpy(&vfog[108], vcaps, sizeof(vcaps));
    // Its parameters' placeholder: 2x1, all zero (no mark: the engine's fog). The back end fills the slot by name.
    std::string vfogParams = foliage;
    memset(&vfogParams[132], 0, 4);
    std::string env(128 + 6 * 64, '\0');
    const unsigned int eheader[] = {0x20534444, 124, 0x100F, 4, 4, 16, 0, 1};
    memcpy(&env[0], eheader, sizeof(eheader));
    memcpy(&env[76], pf, sizeof(pf));
    const unsigned int ecaps[] = {0x1008, 0xFE00}; // complex texture; cube map with all six faces
    memcpy(&env[108], ecaps, sizeof(ecaps));
    env[128 + 4 + 3] = static_cast<char>(0xE7);
    std::string foamLog;
    std::string foamLace = LoadCustomFoamDds(L"water_foam_lace.dds", foamLog, &MakeWaterFoamLaceDds);
    std::string foamBubbles = LoadCustomFoamDds(L"water_foam_bubbles.dds", foamLog, &MakeWaterFoamBubblesDds);
    WriteAll(g_dir + L"cache\\water_foam_lace.dds", foamLace);
    WriteAll(g_dir + L"cache\\water_foam_bubbles.dds", foamBubbles);
    WriteAll(g_dir + L"cache\\gi_install_log.txt", foamLog);
    std::vector<std::pair<std::string, std::string>> fullEntries = {
        {"Shaders/HWScripts/CryFX/fragLib.cfi", Crlf(frag)},
        {"Shaders/HWScripts/CryFX/Terrain.cfx", Crlf(terrain)},
        {"Shaders/HWScripts/CryFX/ShadowMaskGen.cfx", Crlf(shadowMask)},
        {"Shaders/HWScripts/CryFX/CommonZPass.cfi", Crlf(zpass)},
        {"Shaders/HWScripts/CryFX/Particles.cfi", Crlf(particles)},
        {"Shaders/HWScripts/CryFX/Metal.cfx", Crlf(metal)},
        {"Shaders/HWScripts/CryFX/Vegetation.cfx", Crlf(vegetation)},
        {"Shaders/HWScripts/CryFX/Water.cfx", Crlf(water)},
        {"Shaders/HWScripts/CryFX/WaterVols.cfx", Crlf(waterVols)},
        {"Shaders/HWScripts/CryFX/Glass.cfx", Crlf(glass)},
        {"Shaders/HWScripts/CryFX/FrozenLayerWip.cfx", Crlf(frozenLayer)},
        {"Shaders/HWScripts/CryFX/Ice.cfx", Crlf(ice)},
        {"Shaders/HWScripts/CryFX/ModificatorVT.cfi", Crlf(modificator)},
        {"Shaders/HWScripts/CryFX/CommonMotionBlurPass.cfi", Crlf(motionBlur)},
        {"Shaders/HWScripts/CryFX/PostProcess.cfx", Crlf(postProcess)},
        {"Shaders/HWScripts/CryFX/HumanSkin.cfx", Crlf(skin)},
        {"Shaders/HWScripts/CryFX/Eye.cfx", Crlf(eye)},
        {"Shaders/HWScripts/CryFX/WaterSurface.cfx", Crlf(waterSurface)},
        {"Shaders/HWScripts/CryFX/shadeLib.cfi", Crlf(shadeLib)},
        {"Shaders/HWScripts/CryFX/Illum.cfx", Crlf(illum)},
        {"Shaders/HWScripts/CryFX/Cloth.cfx", Crlf(cloth)},
        {"Shaders/HWScripts/CryFX/WetLayer.cfx", Crlf(wet)},
        {"Shaders/HWScripts/CryFX/CommonRainPass.cfi", Crlf(rainPass)},
        {"Shaders/HWScripts/CryFX/AmbientOcclusion.cfx", Crlf(ao)},
        {"Shaders/HWScripts/CryFX/FogVolume.cfx", Crlf(fogVol)},
        {"Shaders/HWScripts/CryFX/WaterVolume.cfx", Crlf(waterVolume)},
        {"Shaders/HWScripts/CryFX/CommonCausticsPass.cfi", Crlf(causticsPass)},
        {"Shaders/HWScripts/CryFX/CryMTCloudTransmission.cfi", Crlf(kCloudTransmissionCfi)},
        {"Shaders/HWScripts/CryFX/CryMTVolumetricClouds.cfi", Crlf(kVolumetricCloudsCfi)},
        {"Shaders/HWScripts/CryFX/SkyHDR.cfx", Crlf(skyHdr)},
        {"Shaders/SkyHDR.ext", Crlf(skyHdrExt)},
        {"Shaders/HWScripts/CryFX/Stars.cfx", Crlf(stars)},
        {"Shaders/HWScripts/CryFX/VolumetricFog.cfi", Crlf(volFog)},
        {"Shaders/HWScripts/CryFX/PostEffects.cfx", Crlf(postEffects)},
        {"Textures/CryMT/vfog.dds", vfog},
        {"Textures/CryMT/vfogp.dds", vfogParams},
        {"Textures/CryMT/waterenv.dds", waterEnv},
        {"Textures/CryMT/hiz.dds", hiz},
        {"Textures/CryMT/ssrprev.dds", ssrPrev},
        {"Textures/CryMT/ssrpart.dds", ssrPart},
        {"Textures/CryMT/ssrblur.dds", ssrBlur},
        {"Textures/CryMT/env.dds", env},
        {"Textures/CryMT/gi.dds", dds},
        {"Textures/CryMT/jitter.dds", jitter},
        {"Textures/CryMT/foliage.dds", foliage},
        {"Textures/CryMT/pvol.dds", pvol},
        {"Textures/CryMT/fplus.dds", fplus},
        {"Textures/CryMT/sss.dds", sss},
        {"Textures/CryMT/pbr.dds", pbr},
        {"Textures/CryMT/params.dds", params},
        {"Textures/CryMT/skinlut.dds", skinLut},
        {"Textures/CryMT/water_foam_lace.dds", foamLace},
        {"Textures/CryMT/water_foam_bubbles.dds", foamBubbles}};
    AppendCryMtSdkHeaders(fullEntries, true);
    fullEntries.push_back({kCrymtPakManifestName, CrymtFormatPakManifest("full", CrymtHashPakEntries(fullEntries))});
    if (!WriteStoredZip(pak, fullEntries))
        return T(L"не удалось записать Game\\zzCryMT.pak", L"could not write Game\\zzCryMT.pak");
    // The presets' paks (the user, 2026-11-18: the presets other than Full keep the game's own shaders); the loader
    // (DbgHelpProxy PlacePak) puts the right one in Game\ at each start: CryMT\paks\zzCryMT.pak = this whole one (the GI,
    // Full), zzCryMT_dlaa.pak = MT + DLAA's: the game's own sources with only what DLAA needs - the bias mask (the ocean,
    // rivers' and lakes' surface, particles), the shadow mask's jitter, the exact object motion and the vegetation's
    // bending motion (the motion blur pass, ModificatorVT and the z-prepass as in the whole pak: without the z-prepass's
    // patch the bending motion and the bias mask were off). Vanilla, MT and MT + DX12 run without a pak.
    std::string waterL = Lf(ReadAll(tmp + L"\\" + kWater)), waterVolsL = Lf(ReadAll(tmp + L"\\" + kWaterVols)),
                glassL = Lf(ReadAll(tmp + L"\\" + kGlass)),
                particlesL = Lf(ReadAll(tmp + L"\\" + kParticles)), shadowMaskL = Lf(ReadAll(tmp + L"\\" + kShadowMask));
    const bool liteOk =
        Replace(waterL, "pixout WaterPS(v2fWater IN)\n", "pixout CryMT_WaterCore(v2fWater IN)\n") &&
        Replace(waterL, "//////////////////////////////// technique ////////////////\n\ntechnique Water\n",
                std::string(kWaterMask) + "//////////////////////////////// technique ////////////////\n\ntechnique Water\n") &&
        Replace(waterVolsL, "pixout WaterSurfacePS(v2fReflect IN)\n", "pixout CryMT_WaterVolCore(v2fReflect IN)\n") &&
        Replace(waterVolsL, "//////////////////////////////// technique ////////////////\n\ntechnique General\n",
                std::string(kWaterVolsMask) + "//////////////////////////////// technique ////////////////\n\ntechnique General\n") &&
        Replace(glassL,
                "sampler2D envMapSamplerRefr\n"
                "{\n"
                "  Texture = $SceneTarget;\n"
                "  MinFilter = POINT;\n"
                "  MagFilter = POINT;\n"
                "  MipFilter = POINT;  \n"
                "  AddressU = Clamp;\n"
                "  AddressV = Clamp;   \n"
                "};\n",
                std::string("sampler2D envMapSamplerRefr\n"
                            "{\n"
                            "  Texture = $SceneTarget;\n"
                            "  MinFilter = POINT;\n"
                            "  MagFilter = POINT;\n"
                            "  MipFilter = POINT;  \n"
                            "  AddressU = Clamp;\n"
                            "  AddressV = Clamp;   \n"
                            "};\n\n") + kGlassFrostedDecl) &&
        Replace(glassL,
                "#if %GRADIENT_COLORING\n\n"
                "  float GradientMultiplier\n"
                "  <      \n"
                "    psregister = PS_REG_PM_5.x;\n"
                "    string UIName = \"Gradient multiplier\";      \n"
                "    string UIWidget = \"slider\";\n"
                "    float UIMin = 0.0;\n"
                "    float UIMax = 10.0;\n"
                "    float UIStep = 0.001;\n"
                "  > = 1.0;\n\n"
                "#endif\n",
                "#if %GRADIENT_COLORING\n\n"
                "  float GradientMultiplier\n"
                "  <      \n"
                "    psregister = PS_REG_PM_5.x;\n"
                "    string UIName = \"Gradient multiplier\";      \n"
                "    string UIWidget = \"slider\";\n"
                "    float UIMin = 0.0;\n"
                "    float UIMax = 10.0;\n"
                "    float UIStep = 0.001;\n"
                "  > = 1.0;\n\n"
                "#endif\n\n"
                "#if %REFRACTION_MAP\n\n"
                "  float FrostedAmount\n"
                "  <\n"
                "    psregister = PS_REG_PM_5.y;\n"
                "    string UIHelp = \"Set amount of frosted refraction blur and translucent scattering\";\n"
                "    string UIName = \"Frosted amount\";\n"
                "    string UIWidget = \"slider\";\n"
                "    float UIMin = 0.0;\n"
                "    float UIMax = 1.0;\n"
                "    float UIStep = 0.01;\n"
                "  > = 0.0;\n\n"
                "  float FrostedDepthRange\n"
                "  <\n"
                "    psregister = PS_REG_PM_5.z;\n"
                "    string UIHelp = \"Set characteristic thickness in meters for frosted blur and absorption\";\n"
                "    string UIName = \"Frosted depth range\";\n"
                "    string UIWidget = \"slider\";\n"
                "    float UIMin = 0.01;\n"
                "    float UIMax = 2.0;\n"
                "    float UIStep = 0.01;\n"
                "  > = 0.15;\n\n"
                "#endif\n") &&
        Replace(glassL,
                "  float2 refrNewst = (pPass.IN.screenProj.xy/pPass.IN.screenProj.w) + (pPass.cBumpMap.xy * pPass.pCustom.fRefrBumpScl);\n"
                "  \n"
                "\tpPass.pCustom.cRefraction = tex2D(envMapSamplerRefr, refrNewst ).xyz;\n"
                "                                \n"
                "  // Apply tint\n"
                "  pPass.pCustom.cRefraction *= saturate( pPass.cDiffuseMap.xyz + (1 - pPass.pCustom.fTintAmnt)) ;  ",
                "  float2 cryBaseUV = pPass.IN.screenProj.xy / pPass.IN.screenProj.w;\n"
                "  float2 refrNewst = clamp(cryBaseUV + (pPass.cBumpMap.xy * pPass.pCustom.fRefrBumpScl), 0.001, 0.999);\n"
                "  float glassZ = pPass.IN.screenProj.w;\n"
                "  float cryIsNearest = 0.0;\n"
                "#if %_RT_NEAREST\n"
                "  glassZ *= PS_NearFarClipDist.z;\n"
                "  cryIsNearest = 1.0;\n"
                "#endif\n"
                "#if D3D10\n"
                "  [branch] if (FrostedAmount > 0.001)\n"
                "  {\n"
                "    pPass.pCustom.cRefraction = CryMT_GlassFrosted(\n"
                "        envMapSamplerRefr, sceneDepthSamplerAO_,\n"
                "        cryBaseUV, refrNewst, glassZ, pPass.IN.screenProj.w, pPass.cBumpMap.xy,\n"
                "        FrostedAmount, FrostedDepthRange, pPass.cDiffuseMap.xyz, pPass.pCustom.fTintAmnt,\n"
                "        PS_ScreenSize.xy, PS_NearFarClipDist.yz, cryIsNearest);\n"
                "  }\n"
                "  else\n"
                "#endif\n"
                "  {\n"
                "    float bgZ = tex2D(sceneDepthSamplerAO_, refrNewst).r * PS_NearFarClipDist.y;\n"
                "    if (bgZ < glassZ)\n"
                "      refrNewst = clamp(cryBaseUV, 0.001, 0.999);\n"
                "    pPass.pCustom.cRefraction = tex2D(envMapSamplerRefr, refrNewst).xyz;\n"
                "    pPass.pCustom.cRefraction *= saturate(pPass.cDiffuseMap.xyz + (1 - pPass.pCustom.fTintAmnt));\n"
                "  }") &&
        Replace(glassL,
                "#elif %REFRACTION_MAP\n"
                "  pPass.fAlpha *= 0.5;\n"
                "#endif",
                "#elif %REFRACTION_MAP\n"
                "#if D3D10\n"
                "  pPass.fAlpha *= lerp(0.5, 1.0, saturate(FrostedAmount));\n"
                "#else\n"
                "  pPass.fAlpha *= 0.5;\n"
                "#endif\n"
                "#endif") &&
        Replace(glassL,
                "  half3 cK = pLight.fOcclShadow * pLight.fFallOff * pLight.cFilter * NdotLBackLight;               // 2 alu \n"
                "  \n"
                "  pPass.cDiffuseAcc.xyz += cDiffuse.xyz * cK.xyz;                                                   // 1 alu\n"
                "  pPass.cSpecularAcc.xyz += cSpecular.xyz * cK.xyz;                                                 // 1 alu ",
                "  half3 cKDiff = pLight.fOcclShadow * pLight.fFallOff * pLight.cFilter * NdotLBackLight;\n"
                "  half3 cKSpec = pLight.fOcclShadow * pLight.fFallOff * pLight.cFilter * saturate(pLight.fNdotL);\n"
                "  pPass.cDiffuseAcc.xyz += cDiffuse.xyz * cKDiff.xyz;\n"
                "  pPass.cSpecularAcc.xyz += cSpecular.xyz * cKSpec.xyz;") &&
        Replace(glassL,
                "  pPass.cAmbientAcc.xyz = pPass.pCustom.cRefraction.xyz;  \n"
                "}",
                "#if %REFRACTION_MAP\n"
                "#if D3D10\n"
                "  [branch] if (FrostedAmount > 0.001)\n"
                "  {\n"
                "    half3 cryFrostedScatterTint = lerp(half3(1.0, 1.0, 1.0), saturate(pPass.cDiffuseMap.xyz), saturate(pPass.pCustom.fTintAmnt));\n"
                "    pPass.pCustom.cRefraction.xyz += (cAmbient.xyz + pPass.cDiffuseAcc.xyz * 0.35) * cryFrostedScatterTint * (FrostedAmount * 0.35);\n"
                "  }\n"
                "#endif\n"
                "#endif\n"
                "  pPass.cAmbientAcc.xyz = pPass.pCustom.cRefraction.xyz;  \n"
                "}") &&
        Replace(glassL, "pixout GlassPS(vert2FragGeneral IN)\n", "pixout CryMT_GlassCore(vert2FragGeneral IN)\n") &&
        Replace(glassL, "//////////////////////////////// technique ////////////////\n\ntechnique General\n",
                std::string(kGlassMask) + "//////////////////////////////// technique ////////////////\n\ntechnique General\n") &&
        Replace(particlesL, "pixout ParticlePS(v2f IN)\n", "pixout CryMT_ParticleCore(v2f IN)\n") &&
        Replace(particlesL, "    PixelShader = compile ps_Auto ParticlePS() GeneralPS;    \n", "    PixelShader = compile ps_Auto CryMT_ParticlePS() GeneralPS;    \n") &&
        Replace(particlesL, "    PixelShader = compile ps_Auto ParticlePS() GeneralPS; \n", "    PixelShader = compile ps_Auto CryMT_ParticlePS() GeneralPS; \n") &&
        Replace(particlesL, "/////////////////////////////////\n// technique\n", std::string(kParticleMask) + "/////////////////////////////////\n// technique\n") &&
        Replace(shadowMaskL, "float4 vBasisMagnitudes\t: PB_TempData[14];\n", std::string("float4 vBasisMagnitudes\t: PB_TempData[14];\n") + kJitterDecl) &&
        Replace(shadowMaskL, "    P0 = CalcHomogeneousPos(SceneDepth, IN.WPos.xy);",
                "    P0 = CalcHomogeneousPos(SceneDepth, IN.WPos.xy - CryMT_JitterPixels(IN.ScreenTC.xy)); // CryMT: the DLAA jitter");
    const std::wstring paks = g_dir + L"paks";
    CreateDirectoryW(paks.c_str(), nullptr);
    std::vector<std::pair<std::string, std::string>> liteEntries = {
        {"Shaders/HWScripts/CryFX/Water.cfx", Crlf(waterL)},
        {"Shaders/HWScripts/CryFX/WaterVols.cfx", Crlf(waterVolsL)},
        {"Shaders/HWScripts/CryFX/Glass.cfx", Crlf(glassL)},
        {"Shaders/HWScripts/CryFX/Particles.cfi", Crlf(particlesL)},
        {"Shaders/HWScripts/CryFX/ShadowMaskGen.cfx", Crlf(shadowMaskL)},
        {"Shaders/HWScripts/CryFX/CommonZPass.cfi", Crlf(zpass)}, // the bending motion's VS, the bias mask's size (the foliage mask)
        {"Shaders/HWScripts/CryFX/ModificatorVT.cfi", Crlf(modificator)},
        {"Shaders/HWScripts/CryFX/CommonMotionBlurPass.cfi", Crlf(motionBlur)},
        {"Textures/CryMT/jitter.dds", jitter},
        {"Textures/CryMT/foliage.dds", foliage},
        {"Textures/CryMT/sss.dds", sss}};
    AppendCryMtSdkHeaders(liteEntries, false);
    liteEntries.push_back({kCrymtPakManifestName, CrymtFormatPakManifest("dlaa", CrymtHashPakEntries(liteEntries))});
    if (!liteOk || !WriteStoredZip(paks + L"\\zzCryMT_dlaa.pak", liteEntries))
        DeleteFileW((paks + L"\\zzCryMT_dlaa.pak").c_str()); // the loader then gives DLAA the whole pak
    std::vector<std::pair<std::string, std::string>> sdkEntries;
    AppendCryMtSdkHeaders(sdkEntries, true);
    if (!WriteStoredZip(paks + L"\\zzCryMT_sdk.pak", sdkEntries))
        DeleteFileW((paks + L"\\zzCryMT_sdk.pak").c_str());
    CopyFileW(pak.c_str(), (paks + L"\\" + kPak).c_str(), FALSE);
    // Loose copies from earlier versions: -DEVMODE would read them before the pak.
    DeleteFileW((g_game + L"Game\\" + kFragLib).c_str());
    DeleteFileW((g_game + L"Game\\" + kTerrain).c_str());
    DeleteFileW((g_game + L"Game\\" + kPlaceholder).c_str());
    RemoveDirectoryW((g_game + L"Game\\Textures\\CryMT").c_str());
    return {};
}

void RemoveGi(bool removePaksCache)
{
    if (removePaksCache)
    {
        // The presets' paks the loader takes from (DbgHelpProxy PlacePak).
        DeleteFileW((g_dir + L"paks\\" + kPak).c_str());
        DeleteFileW((g_dir + L"paks\\zzCryMT_dlaa.pak").c_str());
        DeleteFileW((g_dir + L"paks\\zzCryMT_sdk.pak").c_str());
    }
    if (!Exists(g_game + L"Game\\" + kPlaceholder) && !Exists(g_game + L"Game\\" + kPak))
        return;
    DeleteFileW((g_game + L"Game\\" + kPak).c_str());
    DeleteFileW((g_game + L"Game\\" + kFragLib).c_str());
    DeleteFileW((g_game + L"Game\\" + kTerrain).c_str());
    DeleteFileW((g_game + L"Game\\" + kPlaceholder).c_str());
    RemoveDirectoryW((g_game + L"Game\\Textures\\CryMT").c_str());
    const std::wstring backup = g_dir + L"cache\\usershaders_backup";
    if (Exists(backup))
        RestoreTree(UserShaders(), backup);
}

} // namespace

std::wstring CryMTInstallGiShaders(const std::wstring& dir, const std::wstring& game, bool russian)
{
    std::lock_guard<std::mutex> lock(g_shaderMutex);
    g_dir = dir;
    g_game = game;
    g_ru = russian;
    g_patchFailed.clear();
    const std::wstring err = InstallGi();
    if (!err.empty() && !g_patchFailed.empty())
        WriteAll(g_dir + L"cache\\gi_install_error.txt", g_patchFailed);
    return err;
}

void CryMTRemoveGiShaders(const std::wstring& dir, const std::wstring& game, bool removePaksCache)
{
    std::lock_guard<std::mutex> lock(g_shaderMutex);
    g_dir = dir;
    g_game = game;
    RemoveGi(removePaksCache);
}
