// CryMT's SMAA 1x passes as compute shaders (Device::RunSmaa, d3d12/smaa.inc), on the finished frame before the HUD (or
// before the present where nothing marks the HUD: the editor): edges from the colour's luma, the blending weights from
// the edges with SMAA's area and search textures, then the neighbourhood blending into a copy written back. A pixel shader
// in SMAA's own pipeline; here one thread per pixel at its centre, the vertex shaders' offsets computed in place.
// SMAA T2x (compiled again with SMAA_REPROJECTION 1: blendT2x, resolve): the camera jitters between two subsamples, the
// weights take this frame's subsample index, the blending packs the motion's length into alpha, and the resolve mixes the
// frame with the previous one fetched along the motion vector (less where the two motions differ: no ghosting).
// A C++ raw string literal: D3D12Backend.cpp joins shaders/smaa_pre.hlsl, shaders/smaa_lib.hlsl and this (kSmaaShader).
R"CRYMT(
Texture2D colorTex : register(t0);  // the frame (gamma-encoded, as SMAA's luma edges want)
Texture2D edgesTex : register(t1);
Texture2D areaTex : register(t2);
Texture2D searchTex : register(t3);
Texture2D blendTex : register(t4);
Texture2D velocityTex : register(t5); // T2x: CryMT's motion vectors (UV units, current -> previous)
Texture2D previousTex : register(t6); // T2x: the previous frame's blending result (alpha: its motion's length)
Texture2D frameTex : register(t7);    // T2x: the frame as it came (the resolve keeps its alpha)
RWTexture2D<float2> edgesOut : register(u0);
RWTexture2D<float4> blendOut : register(u1);
RWTexture2D<float4> colorOut : register(u2);

float2 SmaaCoord(uint2 id)
{
    return (float2(id) + 0.5) * SMAA_RT_METRICS.xy;
}

[numthreads(8, 8, 1)]
void edges(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(SMAA_RT_METRICS.zw)))
        return;
    const float2 tc = SmaaCoord(id.xy);
    float4 offset[3];
    SMAAEdgeDetectionVS(tc, offset);
    edgesOut[id.xy] = SMAALumaEdgeDetectionPS(tc, offset, colorTex);
}

[numthreads(8, 8, 1)]
void weights(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(SMAA_RT_METRICS.zw)))
        return;
    const float2 tc = SmaaCoord(id.xy);
    float2 pixcoord;
    float4 offset[3];
    SMAABlendingWeightCalculationVS(tc, pixcoord, offset);
    const float s = float(smaaView.y); // T2x: 1 or 2 by this frame's jitter (SMAA.hlsl @SUBSAMPLE_INDICES), 1x: 0
    blendOut[id.xy] = SMAABlendingWeightCalculationPS(tc, pixcoord, offset, edgesTex, areaTex, searchTex, float4(s, s, s, 0.0));
}

#if SMAA_REPROJECTION
[numthreads(8, 8, 1)]
void blendT2x(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(SMAA_RT_METRICS.zw)))
        return;
    const float2 tc = SmaaCoord(id.xy);
    float4 offset;
    SMAANeighborhoodBlendingVS(tc, offset);
    colorOut[id.xy] = SMAANeighborhoodBlendingPS(tc, offset, colorTex, blendTex, velocityTex);
}

[numthreads(8, 8, 1)]
void resolve(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(SMAA_RT_METRICS.zw)))
        return;
    const float4 c = SMAAResolvePS(SmaaCoord(id.xy), colorTex, previousTex, velocityTex);
    colorOut[id.xy] = float4(c.rgb, frameTex.Load(int3(id.xy, 0)).a);
}
#else

[numthreads(8, 8, 1)]
void blend(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(SMAA_RT_METRICS.zw)))
        return;
    const float2 tc = SmaaCoord(id.xy);
    float4 offset;
    SMAANeighborhoodBlendingVS(tc, offset);
    float4 c = SMAANeighborhoodBlendingPS(tc, offset, colorTex, blendTex);
    // The panel's debug views (Engine > Anti-aliasing): the edges found (red: left edge, green: top edge, yellow: both) over
    // the frame at a third of its brightness; or the left half anti-aliased, the right one as it was, a light line between.
    if (smaaView.x == 1)
    {
        const float2 e = edgesTex.Load(int3(id.xy, 0)).rg;
        const float3 frame = colorTex.Load(int3(id.xy, 0)).rgb * 0.33;
        c = float4(any(e > 0.0) ? float3(e, 0.0) : frame, 1.0);
    }
    else if (smaaView.x == 2)
    {
        const uint half = uint(SMAA_RT_METRICS.z) / 2;
        if (id.x >= half)
            c = colorTex.Load(int3(id.xy, 0));
        if (id.x + 1 >= half && id.x <= half)
            c = float4(0.9, 0.9, 0.9, 1.0);
    }
    colorOut[id.xy] = c;
}
#endif
)CRYMT"
