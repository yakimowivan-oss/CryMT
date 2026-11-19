// CryMT's SMAA 1x (Device::RunSmaa, d3d12/smaa.inc): what SMAA.hlsl (shaders/smaa_lib.hlsl, after this) reads, for compute
// shaders - the quality preset, the target's size, the texture access (SMAA_CUSTOM_SL: every read with an explicit level,
// compute shaders have no derivatives) and the two samplers (static: s0 linear clamp, s1 point clamp). A C++ raw string
// literal: D3D12Backend.cpp joins it, shaders/smaa_lib.hlsl and shaders/smaa.hlsl as kSmaaShader.
R"CRYMT(
cbuffer Constants : register(b0)
{
    float4 rtMetrics; // 1 / width, 1 / height, width, height
    uint4 smaaView;   // x: 0 the result, 1 the edges over a darkened frame, 2 the result on the left half only;
                      // y: SMAA T2x's subsample index of this frame's jitter (0 for 1x)
};
#define SMAA_RT_METRICS rtMetrics
#define SMAA_PRESET_HIGH
#define SMAA_CUSTOM_SL 1
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
#define SMAATexture2D(tex) Texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)
#define SMAASample(tex, coord) tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASamplePoint(tex, coord) tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
#define SMAATexture2DMS2(tex) Texture2DMS<float4, 2> tex
#define SMAALoad(tex, pos, sample) tex.Load(pos, sample)
#define SMAAGather(tex, coord) tex.Gather(LinearSampler, coord, 0)
// SMAA T2x (SMAA_REPROJECTION 1, set by the compile for its passes): CryMT's motion vectors (d3d12/dlss.inc RunMotion)
// are UV units from the current to the previous position; SMAA wants the motion-blur direction, previous to current.
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg)
// A compute shader cannot discard: the edge detection's "no edge here" returns no edges instead (what a pixel shader's
// discard left in the cleared target).
#define discard return float2(0.0, 0.0)
)CRYMT"
