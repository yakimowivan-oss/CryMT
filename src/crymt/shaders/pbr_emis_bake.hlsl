// CryMT: bakes a material's .pbr emissive map (_emis.dds) with (color * nits * scale) into RGBA16F per mip,
// so Illum's pixel shader reads a single pre-scaled SRV instead of three separate textures (stays within D3D10's 16 SRV slots).
// A C++ raw string literal: D3D12Backend.cpp includes it as kPbrEmisBakeShader (tools\prof\shader_check.py compiles it with fxc).
R"CRYMT(
Texture2D<float4> srcTex : register(t0);
RWTexture2D<float4> dstTex : register(u0);
cbuffer Cb : register(b0)
{
  float4 mul;
  uint2 dims;
  uint mip;
  uint pad;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x < dims.x && id.y < dims.y)
    dstTex[id.xy] = float4(srcTex.Load(int3(id.xy, mip)).rgb * mul.rgb, mul.w);
}
)CRYMT"
