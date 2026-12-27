// CryMT: composites separated 1P viewmodel color over the world HDR target using 1P hardware depth (OpticScope mode).
R"CRYMT(
Texture2D<float4> tColor : register(t0);
Texture2D<float>  tDepth : register(t1);

float4 vsMain(uint id : SV_VertexID) : SV_Position
{
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 psMain(float4 pos : SV_Position) : SV_Target0
{
  int3 p = int3(pos.xy, 0);
  if (tDepth.Load(p) >= 0.999999)
    discard;
  return float4(tColor.Load(p).rgb, 1.0);
}
)CRYMT"
