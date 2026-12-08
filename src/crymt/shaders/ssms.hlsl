// CryMT: Screen Space Multiple Scattering (after OCASM/SSMS): prefilter by fog depth + Karis weights, 6-level bloom/diffusion pyramid, composite.
// A C++ raw string literal: D3D12Backend.cpp includes it as kSsmsShader (tools\prof\shader_check.py compiles it with fxc).
R"CRYMT(
Texture2D<float4> srcTex : register(t0);
Texture2D<float> depthTex : register(t1);
Texture2D<float4> auxTex : register(t2);
RWTexture2D<float4> outTex : register(u0);
SamplerState linearClamp : register(s0);

cbuffer C : register(b0)
{
  float4 toWorldX;
  float4 toWorldY;
  float4 toWorldZ;
  float4 fogParams; // x atmosphere scale, y density at viewer, z unused, w artist offset
  float4 proj;      // x 1/proj._11, y 1/proj._22, z proj._33, w proj._43
  float4 size;      // xy dst size, zw 1/src size
  float4 params;    // x strength, y radius blend, z maxDensity, w hazeDensity
  float4 params2;   // x hazeReach, y hasFog (0/1), zw unused
};

float HazeDepth(float t, float reach)
{
  float b = clamp(t - 0.5 * reach, 0.0, 0.5 * reach);
  return min(t, 0.5 * reach) + b - b * b / max(reach, 0.001);
}

float FogExponent(float3 c)
{
  float fogInt = 1.0;
  if (abs(c.z) > 0.01)
  {
    float t = fogParams.x * c.z;
    fogInt *= (1.0 - exp(-t)) / t;
  }
  return fogInt * length(c) * fogParams.y - fogParams.w;
}

float FogFactor(float2 uv, float hwDepth)
{
  if (hwDepth < 0.1)
    return -1.0;
  float z = hwDepth < 0.9999 ? proj.w / max(hwDepth + proj.z, 1e-6) : 4096.0;
  z = clamp(z, 0.05, 4096.0);
  float3 dirV = normalize(float3((uv.x * 2.0 - 1.0) * proj.x, (1.0 - uv.y * 2.0) * proj.y, -1.0));
  float dist = z / max(-dirV.z, 0.05);
  float3 dir = normalize(float3(dot(dirV, toWorldX.xyz), dot(dirV, toWorldY.xyz), dot(dirV, toWorldZ.xyz)));
  float x = (params2.y > 0.5 ? max(FogExponent(dir * dist), 0.0) : 0.0) + params.w * HazeDepth(dist, params2.x);
  return 1.0 - exp2(-max(x, 0.0));
}

[numthreads(8, 8, 1)]
void prefilter(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= (uint)size.x || id.y >= (uint)size.y)
    return;
  int2 srcMax = max(int2(1.0 / size.z + 0.5, 1.0 / size.w + 0.5) - 1, int2(0, 0));
  float3 sumCol = 0;
  float sumW = 0;
  [unroll] for (int oy = 0; oy < 2; oy++)
  {
    [unroll] for (int ox = 0; ox < 2; ox++)
    {
      int2 p = min(int2(id.xy) * 2 + int2(ox, oy), srcMax);
      float2 uv = (float2(p) + 0.5) * size.zw;
      float3 c = min(max(srcTex.Load(int3(p, 0)).rgb, 0.0), 64.0);
      float hw = depthTex.Load(int3(p, 0));
      float ff = FogFactor(uv, hw);
      float valid = ff < 0.0 ? 0.0 : 1.0;
      float fw = (ff <= 0.005) ? 0.0 : pow(saturate(ff), 0.55);
      sumCol += c * (fw * valid);
      sumW += valid;
    }
  }
  outTex[id.xy] = float4(sumCol * 0.25, sumW * 0.25);
}

[numthreads(8, 8, 1)]
void down(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= (uint)size.x || id.y >= (uint)size.y)
    return;
  float2 uv = (id.xy + 0.5) / size.xy;
  float2 t = size.zw;
  float4 A = srcTex.SampleLevel(linearClamp, uv + float2(-2, -2) * t, 0);
  float4 B = srcTex.SampleLevel(linearClamp, uv + float2( 0, -2) * t, 0);
  float4 C = srcTex.SampleLevel(linearClamp, uv + float2( 2, -2) * t, 0);
  float4 D = srcTex.SampleLevel(linearClamp, uv + float2(-1, -1) * t, 0);
  float4 E = srcTex.SampleLevel(linearClamp, uv + float2( 1, -1) * t, 0);
  float4 F = srcTex.SampleLevel(linearClamp, uv + float2(-2,  0) * t, 0);
  float4 G = srcTex.SampleLevel(linearClamp, uv, 0);
  float4 H = srcTex.SampleLevel(linearClamp, uv + float2( 2,  0) * t, 0);
  float4 I = srcTex.SampleLevel(linearClamp, uv + float2(-1,  1) * t, 0);
  float4 J = srcTex.SampleLevel(linearClamp, uv + float2( 1,  1) * t, 0);
  float4 K = srcTex.SampleLevel(linearClamp, uv + float2(-2,  2) * t, 0);
  float4 L = srcTex.SampleLevel(linearClamp, uv + float2( 0,  2) * t, 0);
  float4 M = srcTex.SampleLevel(linearClamp, uv + float2( 2,  2) * t, 0);
  float4 o = (D + E + I + J) * 0.125
           + (A + B + G + F) * 0.03125
           + (B + C + H + G) * 0.03125
           + (F + G + L + K) * 0.03125
           + (G + H + M + L) * 0.03125;
  outTex[id.xy] = max(o, 0.0);
}

[numthreads(8, 8, 1)]
void up(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= (uint)size.x || id.y >= (uint)size.y)
    return;
  float2 uv = (id.xy + 0.5) / size.xy;
  float2 t = size.zw;
  float4 low = srcTex.SampleLevel(linearClamp, uv + float2(-1, -1) * t, 0) * (1.0 / 16.0)
             + srcTex.SampleLevel(linearClamp, uv + float2( 0, -1) * t, 0) * (2.0 / 16.0)
             + srcTex.SampleLevel(linearClamp, uv + float2( 1, -1) * t, 0) * (1.0 / 16.0)
             + srcTex.SampleLevel(linearClamp, uv + float2(-1,  0) * t, 0) * (2.0 / 16.0)
             + srcTex.SampleLevel(linearClamp, uv, 0)                      * (4.0 / 16.0)
             + srcTex.SampleLevel(linearClamp, uv + float2( 1,  0) * t, 0) * (2.0 / 16.0)
             + srcTex.SampleLevel(linearClamp, uv + float2(-1,  1) * t, 0) * (1.0 / 16.0)
             + srcTex.SampleLevel(linearClamp, uv + float2( 0,  1) * t, 0) * (2.0 / 16.0)
             + srcTex.SampleLevel(linearClamp, uv + float2( 1,  1) * t, 0) * (1.0 / 16.0);
  float4 high = auxTex.Load(int3(id.xy, 0));
  float r = params.y;
  outTex[id.xy] = max(high + low * (0.45 + 0.50 * r), 0.0);
}

[numthreads(8, 8, 1)]
void composite(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= (uint)size.x || id.y >= (uint)size.y)
    return;
  float4 scene = srcTex.Load(int3(id.xy, 0));
  float hw = depthTex.Load(int3(id.xy, 0));
  if (hw < 0.1)
  {
    outTex[id.xy] = scene;
    return;
  }
  float2 uv = (id.xy + 0.5) / size.xy;
  float ff = FogFactor(uv, hw);
  float4 m = auxTex.SampleLevel(linearClamp, uv, 0);
  if (m.a <= 1e-4)
  {
    outTex[id.xy] = scene;
    return;
  }
  float3 scat = m.rgb / max(m.a, 0.05);
  // Pure luminous multiple-scattering halo: never dims bright emitters/particles,
  // and produces zero blur on uniform fog/horizon where scat <= scene.
  float3 halo = max(scat - scene.rgb, 0.0);
  float haloLuma = dot(halo, float3(0.2126, 0.7152, 0.0722));
  float brightBoost = lerp(0.65, 2.60, smoothstep(0.03, 0.25, haloLuma));
  float nearKeep = max(smoothstep(0.01, 0.20, max(ff, 0.0)), smoothstep(0.10, 0.45, haloLuma) * 0.70);
  float gain = params.x * brightBoost * nearKeep;
  outTex[id.xy] = float4(scene.rgb + halo * gain, scene.a);
}
)CRYMT"
