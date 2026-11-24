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
    float2 pad;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(size)))
        return;
    const float2 uv = (float2(id.xy) + 0.5) * invSize;
    const float2 at = uv + jitter * invSize;
    const float4 cur = glowTex.SampleLevel(linearClamp, at, 0);
    // The scene may be smaller than the targets (an editor's viewport, at their top left): its motion in its own pixels.
    const int2 full = int2(id.xy) * 2 + 1;
    const float2 motion = hasMotion > 0.5 && all(full < int2(fullSize)) ? motionTex.Load(int3(full, 0)) * fullSize : float2(0.0, 0.0);
    const float2 prevUv = uv + motion * 0.5 * invSize;
    float3 result = cur.rgb;
    float dev = 0.0;
    if (reset < 0.5 && all(prevUv >= 0.0) && all(prevUv <= 1.0))
    {
        float4 h = historyTex.SampleLevel(linearClamp, prevUv, 0);
        const float moved = length(motion);
        if (moved > 0.25)
        {
            float3 lo = cur.rgb, hi = cur.rgb;
            [unroll] for (int y = -1; y <= 1; y++)
                [unroll] for (int x = -1; x <= 1; x++)
                {
                    const float3 c = glowTex.SampleLevel(linearClamp, at + float2(x, y) * invSize, 0).rgb;
                    lo = min(lo, c);
                    hi = max(hi, c);
                }
            h.rgb = lerp(h.rgb, clamp(h.rgb, lo - 0.02, hi + 0.02), saturate(moved - 0.25));
        }
        const float3 d = abs(cur.rgb - h.rgb);
        const float diff = max(d.r, max(d.g, d.b));
        const float expected = devScale * h.a + devFloor;
        const float share = lerp(slow, fast, saturate((diff - expected) / max(expected, 1.0e-3)));
        result = lerp(h.rgb, cur.rgb, share);
        dev = lerp(h.a, diff, slow);
    }
    historyOut[id.xy] = float4(result, dev);
    outTex[id.xy] = float4(result, cur.a);
}
)CRYMT"
