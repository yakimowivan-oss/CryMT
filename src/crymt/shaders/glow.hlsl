// CryMT's glow resolve (Device::RunGlow, d3d12/glow.inc): the half-size copy of the engine's glow target (RGBA8, drawn with
// the camera's jitter), from which its post-processing makes the halos, resolved over time. The jitter is taken out (the
// copy sampled where the jitter moved its content), the history fetched along the motion vectors (UV, current ->
// previous). The history holds the mean and, in alpha, the mean change against it: a pixel that only flickers with the
// jitter (a light smaller than a pixel) keeps its mean, a change beyond that (a lamp switched) is taken at once. Where the
// picture moves, the history is held inside this frame's 3x3 neighbourhood (moving lights may have no motion vectors).
// A C++ raw string literal: D3D12Backend.cpp includes it as kGlowShader.
R"CRYMT(
Texture2D<float4> glowTex : register(t0);
Texture2D<float4> historyTex : register(t1); // rgb the mean, a the mean change
Texture2D<float2> motionTex : register(t2);  // full size, UV
RWTexture2D<float4> historyOut : register(u0);
RWTexture2D<float4> outTex : register(u1);
SamplerState linearClamp : register(s0);
cbuffer Constants : register(b0)
{
    float2 size;     // pixels of the copy
    float2 invSize;
    float2 jitter;   // its pixels: how far the jitter moved this frame's image
    float reset;
    float hasMotion;
    float2 fullSize;
    float slow;      // this frame's share while the change is the jitter's
    float fast;      // ... beyond that
    float devScale;  // how many mean changes are still the jitter's
    float devFloor;
    float mode;      // 1: temporal with 3x3 variance clamp, 2: spatial de-jittered (no trails)
    float devCap;    // upper cap on accumulated history deviation h.a
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(size)))
        return;
    const float2 uv = (float2(id.xy) + 0.5) * invSize;
    const float2 activeMax = min(size, ceil(fullSize * 0.5));
    const float2 uvMin = 0.5 * invSize;
    const float2 uvMax = max(uvMin, (activeMax - 0.5) * invSize);
    const float2 activeUvMax = activeMax * invSize;
    const float2 at = clamp(uv + jitter * invSize, uvMin, uvMax);
    const float4 cur = glowTex.SampleLevel(linearClamp, at, 0);

    if (mode > 1.5)
    {
        float3 sum = 0.0;
        float wsum = 0.0;
        [unroll] for (int y = -1; y <= 1; y++)
            [unroll] for (int x = -1; x <= 1; x++)
            {
                const float2 sampleUv = clamp(uv + float2(x, y) * invSize, uvMin, uvMax);
                const float3 c = glowTex.SampleLevel(linearClamp, sampleUv, 0).rgb;
                const float2 off = float2(x, y) - jitter;
                const float w = exp(-2.29 * dot(off, off));
                sum += c * w;
                wsum += w;
            }
        const float3 spatial = sum / max(wsum, 1.0e-5);
        historyOut[id.xy] = float4(spatial, 0.0);
        outTex[id.xy] = float4(spatial, cur.a);
        return;
    }

    // The scene may be smaller than the targets (an editor's viewport, at their top left): 2x2 max-length motion dilation.
    float2 motion = float2(0.0, 0.0);
    if (hasMotion > 0.5)
    {
        const int2 basePx = int2(id.xy) * 2;
        const int2 maxPx = max(int2(fullSize) - 1, int2(0, 0));
        float bestLen2 = -1.0;
        [unroll] for (int oy = 0; oy <= 1; oy++)
            [unroll] for (int ox = 0; ox <= 1; ox++)
            {
                const int2 p = clamp(basePx + int2(ox, oy), int2(0, 0), maxPx);
                const float2 m = motionTex.Load(int3(p, 0));
                if (all(isfinite(m)))
                {
                    const float len2 = dot(m, m);
                    if (len2 > bestLen2)
                    {
                        bestLen2 = len2;
                        motion = m;
                    }
                }
            }
        motion *= fullSize;
    }
    const float2 prevUv = uv + motion * 0.5 * invSize;
    float3 result = cur.rgb;
    float dev = 0.0;
    if (reset < 0.5 && all(prevUv >= 0.0) && all(prevUv <= activeUvMax))
    {
        float4 h = historyTex.SampleLevel(linearClamp, prevUv, 0);
        const float moved = length(motion);
        float3 lo = cur.rgb, hi = cur.rgb, m1 = 0.0, m2 = 0.0;
        [unroll] for (int y = -1; y <= 1; y++)
            [unroll] for (int x = -1; x <= 1; x++)
            {
                const float3 c = glowTex.SampleLevel(linearClamp, clamp(at + float2(x, y) * invSize, uvMin, uvMax), 0).rgb;
                lo = min(lo, c);
                hi = max(hi, c);
                m1 += c;
                m2 += c * c;
            }
        const float3 mean = m1 / 9.0;
        const float3 sigma = sqrt(max(m2 / 9.0 - mean * mean, 0.0));
        const float gamma = lerp(1.5, 1.0, saturate(moved * 0.5));
        const float3 bmin = max(lo, mean - gamma * sigma);
        const float3 bmax = min(hi, mean + gamma * sigma);
        h.rgb = clamp(h.rgb, bmin, bmax);

        const float prevDev = clamp(h.a, 0.0, devCap);
        const float3 d = abs(cur.rgb - h.rgb);
        const float diff = max(d.r, max(d.g, d.b));
        const float expected = devScale * prevDev + devFloor;
        float share = lerp(slow, fast, saturate((diff - expected) / max(expected, 1.0e-3)));

        const float lCur = dot(cur.rgb, float3(0.299, 0.587, 0.114));
        const float lHist = dot(h.rgb, float3(0.299, 0.587, 0.114));
        const float drop = max(lHist - lCur, 0.0);
        const float dropBoost = saturate((drop - max(0.25 * lHist, 0.015)) / max(0.35 * lHist, 0.02));
        share = max(share, lerp(0.0, 0.85, dropBoost));
        if (moved > 0.25)
            share = max(share, lerp(slow, 0.45, saturate((moved - 0.25) / 2.0)));

        result = lerp(h.rgb, cur.rgb, share);
        dev = min(lerp(prevDev, min(diff, devCap), dropBoost > 0.5 ? 0.5 : slow), devCap);
    }
    historyOut[id.xy] = float4(result, dev);
    outTex[id.xy] = float4(result, cur.a);
}
)CRYMT"
