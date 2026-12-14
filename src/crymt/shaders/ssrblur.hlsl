// CryMT: the previous frame's scene copied with a first-person mask in alpha (copyScene) and halved level by level for
// rough reflections (Device::RunSsrBlur): level 0 half the scene's size from the scene (downFirst: 4x4 tent + Karis
// luma weighting via point Load so weapon pixels & NaN never leak), each next level via 13-tap Jimenez tent from mip m-1
// (downNext), preserving the weapon mask in alpha.
// A C++ raw string literal: D3D12Backend.cpp includes it as kSsrBlurShader (tools\prof\shader_check.py compiles it).
R"CRYMT(
Texture2D<float4> src : register(t0);
Texture2D<float> hwDepth : register(t1);
RWTexture2D<float4> dst : register(u0);
RWTexture2D<float4> prev : register(u1);
SamplerState linearClamp : register(s0);
cbuffer Constants : register(b0)
{
    uint2 dstSize;
    uint2 srcSize;
    uint maskWeapon;
    uint _pad;
};

float Luma(float3 c)
{
    return dot(c, float3(0.299, 0.587, 0.114));
}

float4 Clean(float4 c)
{
    return c.a > 0.5 && all(c.rgb >= 0) && all(c.rgb < 65504) ? float4(min(c.rgb, 64), 1) : 0;
}

float4 KarisGroup(float4 a, float4 b, float4 c, float4 d, float gw, out float outAlpha)
{
    float4 sum = a + b + c + d;
    outAlpha = sum.a * 0.25;
    if (sum.a <= 0.001)
        return 0;
    float3 mean = sum.rgb / sum.a;
    float kw = gw / (1.0 + Luma(mean));
    return float4(mean * kw, kw);
}

[numthreads(8, 8, 1)]
void downFirst(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= dstSize))
        return;
    const int2 base = int2(id.xy) * 2;
    const int2 lim = int2(srcSize) - 1;
    // 4x4 neighborhood around the 2x2 child block (weights [1,3,3,1] -> 5 overlapping 2x2 Karis groups).
    float4 s[16];
    [unroll] for (int y = 0; y < 4; y++)
        [unroll] for (int x = 0; x < 4; x++)
            s[y * 4 + x] = Clean(src.Load(int3(clamp(base + int2(x - 1, y - 1), 0, lim), 0)));
    float a0, a1, a2, a3, a4;
    float4 g0 = KarisGroup(s[5], s[6], s[9], s[10], 0.500, a0);
    float4 g1 = KarisGroup(s[0], s[1], s[4], s[5],  0.125, a1);
    float4 g2 = KarisGroup(s[2], s[3], s[6], s[7],  0.125, a2);
    float4 g3 = KarisGroup(s[8], s[9], s[12], s[13], 0.125, a3);
    float4 g4 = KarisGroup(s[10], s[11], s[14], s[15], 0.125, a4);
    float4 col = g0 + g1 + g2 + g3 + g4;
    float alpha = 0.500 * a0 + 0.125 * (a1 + a2 + a3 + a4);
    dst[id.xy] = float4(col.w > 1e-5 ? col.rgb / col.w : 0, alpha);
}

float4 CleanSample(float2 uv)
{
    float4 c = src.SampleLevel(linearClamp, uv, 0);
    return c.a > 0.001 && all(c.rgb >= 0) && all(c.rgb < 65504) ? float4(min(c.rgb, 64), saturate(c.a)) : 0;
}

[numthreads(8, 8, 1)]
void downNext(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= dstSize))
        return;
    const float2 invSrc = 1.0 / max(float2(srcSize), 1.0);
    const float2 uv = (float2(id.xy) * 2.0 + 1.0) * invSrc;
    const float2 d1 = invSrc;
    const float2 d2 = invSrc * 2.0;
    // 13-tap Jimenez tent filter preserving alpha mask.
    float3 rgb = 0;
    float wSum = 0;
    float aSum = 0;
    const float2 offs[13] = {
        float2(0, 0),
        float2(-d1.x, -d1.y), float2(d1.x, -d1.y), float2(-d1.x, d1.y), float2(d1.x, d1.y),
        float2(-d2.x, 0), float2(d2.x, 0), float2(0, -d2.y), float2(0, d2.y),
        float2(-d2.x, -d2.y), float2(d2.x, -d2.y), float2(-d2.x, d2.y), float2(d2.x, d2.y)
    };
    const float wts[13] = {
        0.125,
        0.125, 0.125, 0.125, 0.125,
        0.0625, 0.0625, 0.0625, 0.0625,
        0.03125, 0.03125, 0.03125, 0.03125
    };
    [unroll] for (int i = 0; i < 13; i++)
    {
        float4 c = CleanSample(uv + offs[i]);
        float w = wts[i];
        rgb += c.rgb * (w * c.a);
        wSum += w * c.a;
        aSum += w * c.a;
    }
    dst[id.xy] = float4(wSum > 1e-5 ? rgb / wSum : 0, aSum);
}

[numthreads(8, 8, 1)]
void copyScene(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= dstSize))
        return;
    const float4 c = src.Load(int3(id.xy, 0));
    float keep = 1;
    if (maskWeapon != 0)
    {
        const int2 p = int2(id.xy);
        const int2 lim = int2(srcSize) - 1;
        const float d0 = hwDepth.Load(int3(clamp(p, 0, lim), 0));
        const float d1 = hwDepth.Load(int3(clamp(p + int2(1, 0), 0, lim), 0));
        const float d2 = hwDepth.Load(int3(clamp(p - int2(1, 0), 0, lim), 0));
        const float d3 = hwDepth.Load(int3(clamp(p + int2(0, 1), 0, lim), 0));
        const float d4 = hwDepth.Load(int3(clamp(p - int2(0, 1), 0, lim), 0));
        if (min(d0, min(min(d1, d2), min(d3, d4))) < 0.1)
            keep = 0;
    }
    dst[id.xy] = float4(c.rgb, keep);
}
)CRYMT"
