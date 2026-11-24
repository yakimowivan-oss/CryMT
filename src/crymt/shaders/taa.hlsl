// CryMT's TAA (Device::RunTaa, d3d12/taa.inc): temporal anti-aliasing at the scene's hand-over, on the HDR colour before
// post-processing, where DLAA and FSR run, with their inputs: the camera jitter (Halton 2,3), CryMT's motion vectors (UV
// units, current -> previous) and the depth. Per pixel: the 3x3 neighbourhood's moments in YCoCg of Karis-tonemapped
// colour (c / (1 + luma): bright pixels do not dominate), the motion of the nearest depth there (an object's edge moves
// with it), the history fetched there with a Catmull-Rom filter (5 bilinear taps), clipped towards the neighbourhood's
// variance box (mean +- gamma sigma, inside its min/max), and mixed with this frame by 1 - feedback (more of this frame
// where the bias mask marks water and particles). This frame's value is the 3x3 neighbourhood filtered at the pixel's
// own centre (Gaussian weights by each sample's distance with the jitter taken out: steady from frame to frame, as
// Unreal's TAA). The first-person weapon (depth under 0.1, its own camera) often has no motion vectors (the engine's
// motion blur pass gives them): there a tighter box and more of this frame, no ghost of its sway.
// Still pixels (2026-11-25): a line thinner than a pixel is missed by every sample of the 3x3 neighbourhood in many of the
// jitter's frames; the box then holds the background alone and cut the line out of the history again and again. The
// history's alpha keeps the mean change of the pixel against its history while it stands still (0 where it moved): a
// change within a few of those is the jitter's, the history is kept as it is and this frame mixed in by staticShare; a
// greater one (a light, a shadow, something uncovered) takes the box as before.
// Written to the history for the next frame; the scene's output is the history sharpened (sharpen: AMD's contrast-
// adaptive sharpening, CAS, MIT, on the Karis-tonemapped colour; the history itself stays unsharpened).
// A C++ raw string literal: D3D12Backend.cpp includes it as kTaaShader.
R"CRYMT(
Texture2D<float4> colorTex : register(t0);   // this frame (HDR, jittered)
Texture2D<float4> historyTex : register(t1); // the previous output (HDR)
Texture2D<float2> motionTex : register(t2);  // UV units, current -> previous
Texture2D<float> depthTex : register(t3);    // device depth, 0 near .. 1 far
Texture2D<float> biasTex : register(t4);     // water, particles: towards this frame (when biasOn)
RWTexture2D<float4> outTex : register(u0);
RWTexture2D<float4> historyOut : register(u1);
SamplerState linearClamp : register(s0);
cbuffer Constants : register(b0)
{
    float2 size;      // pixels
    float2 invSize;
    float reset;      // 1: no usable history (camera cut, first frame, a gap)
    float feedback;   // the history's share where it fits (0.9)
    float gamma;      // the variance box's half width in sigmas
    float biasOn;     // 1: biasTex is bound
    float debug;      // 1: red where the history was clipped, green where it is used as is
    float speedScale; // more of this frame per pixel of motion
    float2 jitter;    // pixels: how far the jitter moved this frame's image (+x right, +y down)
    float sharpness;  // sharpen: 0..1
    float writeOut;   // main: 1 writes the scene's output too (no sharpen pass: debug, sharpness 0)
    float staticShare; // this frame's share on still pixels whose change is the jitter's (0: off)
    float devScale;    // how many mean changes against the history are still the jitter's
};
static const float kWeaponDepth = 0.1;

float Luma(float3 c)
{
    return dot(c, float3(0.299, 0.587, 0.114));
}
// Karis's tonemap by the largest channel, not the luma: every channel stays under 1, so the sharpening's saturate cuts
// nothing (by the luma a bright saturated sky's blue went over 1 and was cut: the sky's tint changed with TAA on).
float MaxChannel(float3 c)
{
    return max(c.r, max(c.g, c.b));
}
float3 Tonemap(float3 c)
{
    return c * rcp(1.0 + MaxChannel(c));
}
float3 InvTonemap(float3 c)
{
    return c * rcp(max(1.0 - MaxChannel(c), 1.0e-4));
}
float3 RgbToYCoCg(float3 c)
{
    return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25)));
}
float3 YCoCgToRgb(float3 c)
{
    return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z);
}

// The history at uv through a Catmull-Rom filter: its 4x4 taps folded into 5 bilinear ones (the corners dropped).
float3 SampleHistory(float2 uv)
{
    const float2 pos = uv * size;
    const float2 tc1 = floor(pos - 0.5) + 0.5;
    const float2 f = pos - tc1;
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const float2 w3 = f * f * (-0.5 + 0.5 * f);
    const float2 w12 = w1 + w2;
    const float2 tc0 = (tc1 - 1.0) * invSize;
    const float2 tc3 = (tc1 + 2.0) * invSize;
    const float2 tc12 = (tc1 + w2 / w12) * invSize;
    const float4 wt = float4(w12.x * w0.y, w0.x * w12.y, w12.x * w12.y, w3.x * w12.y);
    const float wb = w12.x * w3.y;
    float3 c = historyTex.SampleLevel(linearClamp, float2(tc12.x, tc0.y), 0).rgb * wt.x;
    c += historyTex.SampleLevel(linearClamp, float2(tc0.x, tc12.y), 0).rgb * wt.y;
    c += historyTex.SampleLevel(linearClamp, float2(tc12.x, tc12.y), 0).rgb * wt.z;
    c += historyTex.SampleLevel(linearClamp, float2(tc3.x, tc12.y), 0).rgb * wt.w;
    c += historyTex.SampleLevel(linearClamp, float2(tc12.x, tc3.y), 0).rgb * wb;
    return max(c / (wt.x + wt.y + wt.z + wt.w + wb), 0.0);
}

// The point on the segment from the box's centre to h that is inside the box (Playdead's clip, INSIDE 2016).
float3 ClipToBox(float3 bmin, float3 bmax, float3 h)
{
    const float3 centre = 0.5 * (bmax + bmin);
    const float3 extents = 0.5 * (bmax - bmin) + 1.0e-5;
    const float3 offset = h - centre;
    const float3 units = abs(offset / extents);
    const float most = max(units.x, max(units.y, units.z));
    return most > 1.0 ? centre + offset / most : h;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(size)))
        return;
    const int2 p = int2(id.xy);
    const int2 last = int2(size) - 1;
    float3 m1 = 0.0, m2 = 0.0, cmin = 1.0e9, cmax = -1.0e9, filtered = 0.0;
    float wsum = 0.0;
    float nearest = 2.0;
    int2 nearestAt = p;
    [unroll] for (int y = -1; y <= 1; y++)
        [unroll] for (int x = -1; x <= 1; x++)
        {
            const int2 q = clamp(p + int2(x, y), int2(0, 0), last);
            const float3 c = RgbToYCoCg(Tonemap(max(colorTex.Load(int3(q, 0)).rgb, 0.0)));
            // The sample shows the scene at its own centre moved by the jitter: its distance to this pixel's centre.
            const float2 off = float2(x, y) - jitter;
            const float w = exp(-2.29 * dot(off, off));
            filtered += c * w;
            wsum += w;
            m1 += c;
            m2 += c * c;
            cmin = min(cmin, c);
            cmax = max(cmax, c);
            const float d = depthTex.Load(int3(q, 0));
            if (d < nearest)
            {
                nearest = d;
                nearestAt = q;
            }
        }
    const float3 centre = filtered / wsum;
    const float4 source = colorTex.Load(int3(p, 0));
    const float2 motion = motionTex.Load(int3(nearestAt, 0));
    const float2 prevUv = (float2(p) + 0.5) * invSize + motion;
    const bool weapon = nearest < kWeaponDepth;
    float3 result = centre;
    float dev = 0.0;
    float3 debugColour = float3(0.0, 0.0, 1.0); // blue: no history
    if (reset < 0.5 && all(prevUv >= 0.0) && all(prevUv <= 1.0))
    {
        const float3 mean = m1 / 9.0;
        const float3 sigma = sqrt(max(m2 / 9.0 - mean * mean, 0.0));
        const float g = weapon ? min(gamma, 0.75) : gamma;
        const float3 bmin = max(cmin, mean - g * sigma);
        const float3 bmax = min(cmax, mean + g * sigma);
        const float3 history = RgbToYCoCg(Tonemap(SampleHistory(prevUv)));
        const float3 clipped = ClipToBox(bmin, bmax, history);
        float alpha = 1.0 - feedback;
        alpha = min(alpha + length(motion * size) * speedScale, 0.5);
        if (weapon)
            alpha = max(alpha, 0.25);
        if (biasOn > 0.5)
            alpha = max(alpha, saturate(biasTex.Load(int3(p, 0))) * 0.9);
        result = lerp(clipped, centre, alpha);
        if (staticShare > 0.0 && !weapon && length(motion * size) < 0.1)
        {
            const float oldDev = historyTex.SampleLevel(linearClamp, prevUv, 0).a;
            const float3 d = abs(centre - history);
            const float diff = max(d.x, max(d.y, d.z));
            const float expected = devScale * oldDev + 0.01;
            // How far the change is the jitter's: 1 within the expected, 0 from twice that on.
            float same = saturate((2.0 * expected - diff) / expected);
            if (biasOn > 0.5)
                same *= saturate(1.0 - biasTex.Load(int3(p, 0)) * 4.0);
            result = lerp(result, lerp(history, centre, staticShare), same);
            dev = lerp(oldDev, diff, 0.1);
        }
        const float moved = length(clipped - history) / max(length(history), 1.0e-3);
        debugColour = float3(saturate(moved * 4.0), 1.0 - saturate(moved * 4.0), 0.0);
    }
    const float3 rgb = InvTonemap(YCoCgToRgb(result));
    if (writeOut > 0.5)
        outTex[p] = debug > 0.5 ? float4(lerp(Luma(source.rgb).xxx * 0.3, debugColour, 0.5), source.a) : float4(rgb, source.a);
    historyOut[p] = float4(rgb, dev);
}

// The output: this frame's TAA result (t1 here) sharpened, CAS's way: each pixel against its 4 neighbours with a
// negative weight that shrinks where the neighbourhood's contrast is high (no halos on hard edges). Weaker than CAS:
// at its least (1/8) the frame-to-frame change on the mine's rails rose from 2.50 to ~3.0 (2026-11-20).
[numthreads(8, 8, 1)]
void sharpen(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(size)))
        return;
    const int2 p = int2(id.xy);
    const int2 last = int2(size) - 1;
    const float3 c = Tonemap(historyTex.Load(int3(p, 0)).rgb);
    const float3 n = Tonemap(historyTex.Load(int3(clamp(p + int2(0, -1), int2(0, 0), last), 0)).rgb);
    const float3 s = Tonemap(historyTex.Load(int3(clamp(p + int2(0, 1), int2(0, 0), last), 0)).rgb);
    const float3 e = Tonemap(historyTex.Load(int3(clamp(p + int2(1, 0), int2(0, 0), last), 0)).rgb);
    const float3 w = Tonemap(historyTex.Load(int3(clamp(p + int2(-1, 0), int2(0, 0), last), 0)).rgb);
    const float3 mn = min(c, min(min(n, s), min(e, w)));
    const float3 mx = max(c, max(max(n, s), max(e, w)));
    const float3 amp = sqrt(saturate(min(mn, 2.0 - mx) * rcp(max(mx, 1.0e-5))));
    const float3 weight = -amp * (0.2 * sharpness); // CAS's own range is 1/8 .. 1/5: too much flicker under TAA
    const float3 r = saturate((c + weight * (n + s + e + w)) * rcp(1.0 + 4.0 * weight));
    outTex[p] = float4(InvTonemap(r), colorTex.Load(int3(p, 0)).a);
}
)CRYMT"
