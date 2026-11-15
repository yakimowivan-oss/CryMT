// CryMT: the previous frame's scene halved level by level for the materials' rough reflections (Device::RunSsrBlur):
// level 0 half the scene's size from the scene (downFirst), each next one from the one before (downNext); 2x2 means of
// the clean texels (NaN, infinite and negative ones left out, bright ones capped as the pass caps them).
// A C++ raw string literal: D3D12Backend.cpp includes it as kSsrBlurShader (tools\prof\shader_check.py compiles it).
R"CRYMT(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
RWTexture2D<float4> prev : register(u1);
cbuffer Constants : register(b0)
{
    uint2 dstSize;
    uint2 srcSize;
};

float4 Clean(float4 c)
{
    return all(c.rgb >= 0) && all(c.rgb < 65504) ? float4(min(c.rgb, 64), 1) : 0;
}

[numthreads(8, 8, 1)]
void downFirst(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= dstSize))
        return;
    float4 sum = 0;
    [unroll] for (uint k = 0; k < 4; k++)
        sum += Clean(src[min(id.xy * 2 + uint2(k & 1, k >> 1), srcSize - 1)]);
    dst[id.xy] = float4(sum.w > 0 ? sum.rgb / sum.w : 0, 1);
}

[numthreads(8, 8, 1)]
void downNext(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= dstSize))
        return;
    float4 sum = 0;
    [unroll] for (uint k = 0; k < 4; k++)
        sum += Clean(prev[min(id.xy * 2 + uint2(k & 1, k >> 1), srcSize - 1)]);
    dst[id.xy] = float4(sum.w > 0 ? sum.rgb / sum.w : 0, 1);
}
)CRYMT"
