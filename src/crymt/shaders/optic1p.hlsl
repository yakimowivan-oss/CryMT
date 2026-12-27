// CryMT: 1P viewmodel lighting (GI + GTAO + CSM sun shadow + Roof/LocalGtao) and HDR color+depth composite for OpticScope mode.
R"CRYMT(
Texture2D<float4> tColor : register(t0);
Texture2D<float>  tDepth : register(t1);

struct PsOut
{
  float4 color : SV_Target0;
  float  depth : SV_Depth;
};

float4 vsMain(uint id : SV_VertexID) : SV_Position
{
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

PsOut psMain(float4 pos : SV_Position)
{
  int3 p = int3(pos.xy, 0);
  float dep = tDepth.Load(p);
  float4 col = tColor.Load(p);
  if (dep >= 0.999999 || col.a < -0.5)
    discard;
  PsOut o;
  o.color = float4(col.rgb, 1.0);
  o.depth = dep;
  return o;
}

Texture2D<float>  tDepth1p     : register(t0);
Texture2D<float4> tCamGi       : register(t1);
Texture2D<float>  tWaterShadow : register(t2);
RWTexture2D<float4> outGi      : register(u0);
RWTexture2D<float4> outShadow  : register(u1);
RWTexture2D<float4> outSss     : register(u2);

cbuffer Optic1pLitC : register(b0)
{
  float4 sizeInvProj; // xy: fullW, fullH; zw: 1/proj00, 1/proj11
  float4 depthParams; // x: proj22, y: proj32, z: gtao1pRadius (m), w: gtao1pStr
  float4 flagsParams; // x: gtaoStrength, y: gtaoOn, z: giOn, w: giFlags (0 or 2)
  float4 toWorldX;
  float4 toWorldY;
  float4 toWorldZ;
};

static const float kWeaponDepth = 0.1;
static const float kBayer4[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};

float3 ViewPosAt1p(float2 uv, float d)
{
  float z = depthParams.y / (d + depthParams.x);
  return float3(float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0) * sizeInvProj.zw * z, z);
}

float WSFloat1p(int x)
{
  return tWaterShadow.Load(int3(x, 2048, 0));
}

float Sample1pSunVis(float3 posFromEye)
{
  float magic = WSFloat1p(67);
  if (magic < 4242.5 || magic > 4243.5)
    return 1.0;
  float count = WSFloat1p(64);
  float str = WSFloat1p(65);
  if (count < 0.5 || str <= 0.001)
    return 1.0;
  float res = 1.0;
  [loop] for (int c = 0; c < 4; c++)
  {
    if (c >= (int)count)
      break;
    int base = c * 16;
    float4 clip = float4(
      posFromEye.x * WSFloat1p(base + 0) + posFromEye.y * WSFloat1p(base + 4) + posFromEye.z * WSFloat1p(base + 8) + WSFloat1p(base + 12),
      posFromEye.x * WSFloat1p(base + 1) + posFromEye.y * WSFloat1p(base + 5) + posFromEye.z * WSFloat1p(base + 9) + WSFloat1p(base + 13),
      posFromEye.x * WSFloat1p(base + 2) + posFromEye.y * WSFloat1p(base + 6) + posFromEye.z * WSFloat1p(base + 10) + WSFloat1p(base + 14),
      posFromEye.x * WSFloat1p(base + 3) + posFromEye.y * WSFloat1p(base + 7) + posFromEye.z * WSFloat1p(base + 11) + WSFloat1p(base + 15));
    if (clip.w > 0.0)
    {
      float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
      if (all(uv > 0.015) && all(uv < 0.985) && clip.z > 0.0 && clip.z < 1.0)
      {
        int tx = (c == 1 || c == 3) ? 1024 : 0;
        int ty = (c >= 2) ? 1024 : 0;
        float2 t = uv * 1024.0;
        float2 i0 = floor(t);
        float2 f = t - i0;
        float3 wx = float3(0.5 * (1.0 - f.x) * (1.0 - f.x), 0.75 - (f.x - 0.5) * (f.x - 0.5), 0.5 * f.x * f.x);
        float3 wy = float3(0.5 * (1.0 - f.y) * (1.0 - f.y), 0.75 - (f.y - 0.5) * (f.y - 0.5), 0.5 * f.y * f.y);
        int3 ix = clamp(int3((int)i0.x - 1, (int)i0.x, (int)i0.x + 1), 0, 1023);
        int3 iy = clamp(int3((int)i0.y - 1, (int)i0.y, (int)i0.y + 1), 0, 1023);
        float lit = 0.0;
        lit += wy.x * (wx.x * (clip.z <= tWaterShadow.Load(int3(tx + ix.x, ty + iy.x, 0)) ? 1.0 : 0.0)
                     + wx.y * (clip.z <= tWaterShadow.Load(int3(tx + ix.y, ty + iy.x, 0)) ? 1.0 : 0.0)
                     + wx.z * (clip.z <= tWaterShadow.Load(int3(tx + ix.z, ty + iy.x, 0)) ? 1.0 : 0.0));
        lit += wy.y * (wx.x * (clip.z <= tWaterShadow.Load(int3(tx + ix.x, ty + iy.y, 0)) ? 1.0 : 0.0)
                     + wx.y * (clip.z <= tWaterShadow.Load(int3(tx + ix.y, ty + iy.y, 0)) ? 1.0 : 0.0)
                     + wx.z * (clip.z <= tWaterShadow.Load(int3(tx + ix.z, ty + iy.y, 0)) ? 1.0 : 0.0));
        lit += wy.z * (wx.x * (clip.z <= tWaterShadow.Load(int3(tx + ix.x, ty + iy.z, 0)) ? 1.0 : 0.0)
                     + wx.y * (clip.z <= tWaterShadow.Load(int3(tx + ix.y, ty + iy.z, 0)) ? 1.0 : 0.0)
                     + wx.z * (clip.z <= tWaterShadow.Load(int3(tx + ix.z, ty + iy.z, 0)) ? 1.0 : 0.0));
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

[numthreads(8, 8, 1)]
void optic1pLighting(uint3 id : SV_DispatchThreadID)
{
  float2 fullSize = sizeInvProj.xy;
  if (id.x >= (uint)fullSize.x || id.y >= (uint)fullSize.y)
    return;
  float d0 = tDepth1p.Load(int3(id.xy, 0));
  if (d0 <= 0.0 || d0 >= kWeaponDepth)
  {
    outGi[id.xy] = float4(0.0, 0.0, 0.0, flagsParams.z > 0.5 ? flagsParams.w : 0.0);
    outShadow[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
    outSss[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
    return;
  }
  int2 lim = int2(fullSize) - 1;
  int2 px = int2(id.xy);
  float2 uv = (px + 0.5) / fullSize;
  float3 P = ViewPosAt1p(uv, d0 * 10.0);
  int2 pxR = min(px + int2(1, 0), lim), pxL = max(px - int2(1, 0), 0);
  int2 pxD = min(px + int2(0, 1), lim), pxU = max(px - int2(0, 1), 0);
  float dr = tDepth1p.Load(int3(pxR, 0)), dl = tDepth1p.Load(int3(pxL, 0));
  float dd = tDepth1p.Load(int3(pxD, 0)), du = tDepth1p.Load(int3(pxU, 0));
  bool okR = dr > 0.0 && dr < kWeaponDepth, okL = dl > 0.0 && dl < kWeaponDepth;
  bool okD = dd > 0.0 && dd < kWeaponDepth, okU = du > 0.0 && du < kWeaponDepth;
  float3 N = float3(0.0, 0.0, -1.0);
  bool haveN = false;
  if ((okR || okL) && (okD || okU))
  {
    float3 pr = okR ? ViewPosAt1p((pxR + 0.5) / fullSize, dr * 10.0) : 0.0;
    float3 pl = okL ? ViewPosAt1p((pxL + 0.5) / fullSize, dl * 10.0) : 0.0;
    float3 pd = okD ? ViewPosAt1p((pxD + 0.5) / fullSize, dd * 10.0) : 0.0;
    float3 pu = okU ? ViewPosAt1p((pxU + 0.5) / fullSize, du * 10.0) : 0.0;
    float3 dx = (okR && okL) ? (abs(pr.z - P.z) < abs(P.z - pl.z) ? pr - P : P - pl) : (okR ? pr - P : P - pl);
    float3 dy = (okD && okU) ? (abs(pd.z - P.z) < abs(P.z - pu.z) ? pd - P : P - pu) : (okD ? pd - P : P - pu);
    float3 cr = cross(dx, dy);
    float len2 = dot(cr, cr);
    if (len2 > 1e-12)
    {
      N = cr * rsqrt(len2);
      if (dot(N, P) > 0.0)
        N = -N;
      haveN = true;
    }
  }
  float4 camGi = float4(0.0, 0.0, 0.0, 0.0);
  float roof = 0.0;
  if (flagsParams.z > 0.5)
  {
    camGi = tCamGi.Load(int3(0, 0, 0));
    roof = saturate(tCamGi.Load(int3(7, 0, 0)).x);
    if (haveN)
    {
      float3 Ne = float3(N.xy, -N.z);
      float3 Nw = normalize(float3(dot(Ne, toWorldX.xyz), dot(Ne, toWorldY.xyz), dot(Ne, toWorldZ.xyz)));
      float3 n2 = Nw * Nw;
      camGi = n2.x * tCamGi.Load(int3(Nw.x >= 0.0 ? 1 : 2, 0, 0)) +
              n2.y * tCamGi.Load(int3(Nw.y >= 0.0 ? 3 : 4, 0, 0)) +
              n2.z * tCamGi.Load(int3(Nw.z >= 0.0 ? 5 : 6, 0, 0));
    }
  }
  float ao = 0.0;
  if (haveN && flagsParams.y > 0.5 && flagsParams.x > 0.001 && depthParams.w > 0.001)
  {
    float gR = depthParams.z > 0.0 ? depthParams.z : 0.032;
    float2 gRUv = min(gR / (P.z * sizeInvProj.zw) * 0.5, 0.025);
    float radiusPx = length(gRUv * fullSize);
    if (radiusPx >= 2.0)
    {
      float rot = (kBayer4[(id.x & 3) + (id.y & 3) * 4] + 0.5) / 16.0;
      float stepNoise = frac(rot * 7.0 + 0.37);
      float3 Vv = normalize(-P);
      float minS = 1.0 / radiusPx;
      float falloffMul = -1.0 / (gR * 0.615), falloffAdd = 0.385 / 0.615 + 1.0;
      float vis = 0.0;
      [unroll] for (int k = 0; k < 4; k++)
      {
        float a = (k + rot) * (3.14159265 / 4.0);
        float2 dir = float2(cos(a), sin(a));
        float3 dvec = ViewPosAt1p(uv + dir / fullSize, d0 * 10.0) - P;
        float3 ortho = dvec - dot(dvec, Vv) * Vv;
        float3 axis = normalize(cross(ortho, Vv));
        float3 pn = N - axis * dot(N, axis);
        float pnLen = length(pn);
        float cosN = saturate(dot(pn, Vv) / max(pnLen, 1e-5));
        float n = (dot(ortho, pn) < 0.0 ? -1.0 : 1.0) * acos(cosN);
        float low0 = cos(n + 1.5707963), low1 = cos(n - 1.5707963);
        float hc0 = low0, hc1 = low1;
        [unroll] for (int st = 0; st < 6; st++)
        {
          float sN = (st + stepNoise) / 6.0;
          sN = sN * sN + minS;
          float2 offset = dir * gRUv * sN;
          [unroll] for (int side = 0; side < 2; side++)
          {
            float2 suv = uv + (side == 0 ? offset : -offset);
            if (any(suv < 0.0) || any(suv > 1.0))
              continue;
            int2 spx = min(int2(suv * fullSize), lim);
            float sd = tDepth1p.Load(int3(spx, 0));
            if (sd <= 0.0 || sd >= kWeaponDepth)
              continue;
            float3 dv = ViewPosAt1p((spx + 0.5) / fullSize, sd * 10.0) - P;
            float dist = length(dv);
            float wgt = saturate(dist * falloffMul + falloffAdd);
            float shc = lerp(side == 0 ? low0 : low1, dot(dv / max(dist, 1e-5), Vv), wgt);
            if (side == 0)
              hc0 = max(hc0, shc);
            else
              hc1 = max(hc1, shc);
          }
        }
        float h0 = -acos(clamp(hc1, -1.0, 1.0)), h1 = acos(clamp(hc0, -1.0, 1.0));
        h0 = n + clamp(h0 - n, -1.5707963, 1.5707963);
        h1 = n + clamp(h1 - n, -1.5707963, 1.5707963);
        float sinN = sin(n);
        vis += pnLen * ((cosN + 2.0 * h0 * sinN - cos(2.0 * h0 - n)) + (cosN + 2.0 * h1 * sinN - cos(2.0 * h1 - n))) * 0.25;
      }
      float rawAo = saturate(1.0 - vis * 0.25) * depthParams.w;
      ao = saturate(rawAo * flagsParams.x);
    }
  }
  if (flagsParams.z > 0.5)
  {
    float share = saturate(camGi.a);
    outGi[id.xy] = float4(camGi.rgb * (1.0 - ao), 1.0 - (1.0 - share) * (1.0 - ao) + flagsParams.w);
  }
  else
    outGi[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
  // CryMT_SSSSampler layout: r=sunCS(0), g=localCS(0), b=roofMask, a=0.5 + 0.5*localGtao.
  outSss[id.xy] = float4(0.0, 0.0, roof, 0.5 + 0.5 * (1.0 - ao));
  // 1P CSM sun shadow: shadowOccludeMap convention is 0 = lit, 1 = shadowed (1.0 - sunVis).
  float3 Pe = float3(P.xy, -P.z);
  float3 posFromEye = float3(dot(Pe, toWorldX.xyz), dot(Pe, toWorldY.xyz), dot(Pe, toWorldZ.xyz));
  float sunVis = Sample1pSunVis(posFromEye);
  outShadow[id.xy] = float4(saturate(1.0 - sunVis), 0.0, 0.0, 0.0);
}
)CRYMT"
