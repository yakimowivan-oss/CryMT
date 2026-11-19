// FSR's depth input (Device::RunFsr, d3d12/fsr.inc): the scene's depth (D24S8 or D32, read through its depth format)
// copied into an R32_FLOAT texture, the "32-bit float depth" the FidelityFX API asks for.
// A C++ raw string literal: D3D12Backend.cpp includes it as kFsrDepthShader.
R"CRYMT(
Texture2D<float> depthIn : register(t0);
RWTexture2D<float> depthOut : register(u0);
cbuffer Constants : register(b0)
{
    uint2 size;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= size))
        return;
    depthOut[id.xy] = depthIn.Load(int3(id.xy, 0));
}
)CRYMT"
