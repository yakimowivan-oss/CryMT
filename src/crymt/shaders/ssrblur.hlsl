// CryMT: the previous frame's scene copied with a first-person mask in alpha (copyScene) and halved level by level for
// rough reflections (Device::RunSsrBlur): level 0 half the scene's size from the scene (downFirst), each next one from
// the one before (downNext); 2x2 means of clean non-weapon texels (NaN, infinite, negative and weapon ones left out,
// bright ones capped as the pass caps them).
// A C++ raw string literal: D3D12Backend.cpp includes it as kSsrBlurShader (tools\prof\shader_check.py compiles it).
R"CRYMT(
Texture2D<float4> src : register(t0);
Texture2D<float> hwDepth : register(t1);
RWTexture2D<float4> dst : register(u0);
RWTexture2D<float4> prev : register(u1);
cbuffer Constants : register(b0)
{
    uint2 dstSize;
    uint2 srcSize;
    uint maskWeapon;
    uint _pad;
};

float4 Clean(float4 c)
{
    return c.a > 0.5 && all(c.rgb >= 0) && all(c.rgb < 65504) ? float4(min(c.rgb, 64), 1) : 0;
}

float4 CleanMip(float4 c)
{
    return c.a > 0.001 && all(c.rgb >= 0) && all(c.rgb < 65504) ? float4(min(c.rgb, 64) * c.a, c.a) : 0;
}

[numthreads(8, 8, 1)]
void downFirst(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= dstSize))
        return;
    float4 sum = 0;
    [unroll] for (uint k = 0; k < 4; k++)
        sum += Clean(src[min(id.xy * 2 + uint2(k & 1, k >> 1), srcSize - 1)]);
    dst[id.xy] = float4(sum.w > 0 ? sum.rgb / sum.w : 0, sum.w * 0.25);
}

[numthreads(8, 8, 1)]
void downNext(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= dstSize))
        return;
    float4 sum = 0;
    [unroll] for (uint k = 0; k < 4; k++)
        sum += CleanMip(prev[min(id.xy * 2 + uint2(k & 1, k >> 1), srcSize - 1)]);
    dst[id.xy] = float4(sum.w > 0.001 ? sum.rgb / sum.w : 0, sum.w * 0.25);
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
