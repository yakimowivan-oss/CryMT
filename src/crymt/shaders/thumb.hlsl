// CryMT: downscales the presented backbuffer into a 256x144 RGBA8 staging texture for async savegame thumbnails
// (avoids synchronous ReadFrameBuffer + WaitIdle + d3dx10 CPU resize on the main thread).
// A C++ raw string literal: D3D12Backend.cpp includes it as kThumbDownscaleShader (tools\prof\shader_check.py compiles it).
R"CRYMT(
Texture2D<float4> srcTex : register(t0);
RWTexture2D<unorm float4> dstTex : register(u0);
SamplerState linearClamp : register(s0);
cbuffer Cb : register(b0)
{
  uint2 dstDims;
  float2 invDstDims;
  uint4 pad;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= dstDims.x || id.y >= dstDims.y)
    return;
  float2 uv = (float2(id.xy) + 0.5) * invDstDims;
  float2 d = invDstDims * 0.25;
  float3 c = 0.25 * (
      srcTex.SampleLevel(linearClamp, uv + float2(-d.x, -d.y), 0).rgb +
      srcTex.SampleLevel(linearClamp, uv + float2( d.x, -d.y), 0).rgb +
      srcTex.SampleLevel(linearClamp, uv + float2(-d.x,  d.y), 0).rgb +
      srcTex.SampleLevel(linearClamp, uv + float2( d.x,  d.y), 0).rgb);
  dstTex[id.xy] = float4(c, 1.0);
}
)CRYMT"