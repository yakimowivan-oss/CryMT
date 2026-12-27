// CryMT: packs up to 4 sun shadow cascades and their camera-relative matrices into a single 2048x2049 R32_FLOAT atlas
// (Device::RunWaterShadow). Keeps water shaders within the D3D10 16-sampler limit via one CryMT_WaterShadowSampler slot.
R"CRYMT(
Texture2D<float> sunMaps[4] : register(t0);
RWTexture2D<float> outAtlas : register(u0);
SamplerState pointClamp : register(s0);

cbuffer C : register(b0)
{
  float4 meta[20]; // 0..15: 4 row-major cascade matrices, 16: (count, strength, ambientFloor, magic), 17: texelM[0..3], 18: lightFar[0..3], 19: biasM[0..3]
};

[numthreads(8, 8, 1)]
void waterShadow(uint3 id : SV_DispatchThreadID)
{
  if (id.y == 0 && id.x < 80)
    outAtlas[int2(id.x, 2048)] = meta[id.x >> 2][id.x & 3];
  if (id.x >= 2048 || id.y >= 2048)
    return;
  uint tx = id.x >= 1024 ? 1 : 0;
  uint ty = id.y >= 1024 ? 1 : 0;
  uint c = ty * 2 + tx;
  float d = 1.0;
  uint count = (uint)meta[16].x;
  if (c < count)
  {
    float2 uv = (float2(id.x & 1023, id.y & 1023) + 0.5) / 1024.0;
    if (c == 0)
      d = sunMaps[0].SampleLevel(pointClamp, uv, 0);
    else if (c == 1)
      d = sunMaps[1].SampleLevel(pointClamp, uv, 0);
    else if (c == 2)
      d = sunMaps[2].SampleLevel(pointClamp, uv, 0);
    else
      d = sunMaps[3].SampleLevel(pointClamp, uv, 0);
  }
  outAtlas[id.xy] = d;
}
)CRYMT"
