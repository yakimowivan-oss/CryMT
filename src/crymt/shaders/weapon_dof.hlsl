// CryMT: Optional subtle 1P Weapon DOF (default OFF).
// Blurs only the nearest part of the 1P weapon/hands (hwDepth < 0.1, closer than FocusDist)
// with a hard center reticle protection mask and strict 1P depth acceptance so world background never bleeds in.
// A C++ raw string literal: BendSss.h includes it as kWeaponDofShader (tools\prof\shader_check.py compiles it with fxc).
R"CRYMT(
Texture2D<float4> SrcColor : register(t0);
Texture2D<float> HwDepth : register(t1);
RWTexture2D<float4> DstColor : register(u0);

cbuffer WeaponDofC : register(b0)
{
    int2 Size;
    float2 InvSize;
    float4 WeaponProj; // wp0, wp5, wp10, wp14
    float Strength;
    float FocusDist;   // 0.28 m
    float NearDist;    // 0.09 m
    float MaxRadiusPx; // 3.5 px
};

float WeaponDist(float hw)
{
    float zNdc = hw * 10.0;
    float denom = zNdc + WeaponProj.z;
    if (abs(denom) < 1e-6)
        return 0.0;
    return WeaponProj.w / denom;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const int2 p = (int2)id.xy;
    if (p.x >= Size.x || p.y >= Size.y)
        return;

    const float4 c0 = SrcColor.Load(int3(p, 0));
    const float hw = HwDepth.Load(int3(p, 0));
    if (hw <= 0.0 || hw >= 0.1)
    {
        DstColor[p] = c0;
        return;
    }

    const float z0 = WeaponDist(hw);
    if (z0 <= 0.01 || z0 >= FocusDist)
    {
        DstColor[p] = c0;
        return;
    }

    const float2 uv = (p + 0.5) * InvSize;
    const float aspect = (float)Size.x / max((float)Size.y, 1.0);
    const float centerDist = length((uv - 0.5) * float2(aspect, 1.0));
    const float reticleMask = smoothstep(0.08, 0.18, centerDist);
    const float coc = smoothstep(FocusDist, NearDist, z0) * reticleMask;
    const float radPx = coc * MaxRadiusPx * Strength;
    if (radPx < 0.25)
    {
        DstColor[p] = c0;
        return;
    }

    float4 sum = c0;
    float wSum = 1.0;
    static const float2 kVogel[8] = {
        float2(0.3536, 0.0000),
        float2(-0.4519, 0.4131),
        float2(0.0616, -0.7880),
        float2(0.6844, 0.5582),
        float2(-0.9612, 0.1072),
        float2(0.4525, -0.8918),
        float2(0.3321, 0.9432),
        float2(-0.7939, -0.6081)
    };
    [unroll] for (int i = 0; i < 8; i++)
    {
        const int2 q = clamp(p + (int2)round(kVogel[i] * radPx), int2(0, 0), Size - 1);
        const float shw = HwDepth.Load(int3(q, 0));
        if (shw <= 0.0 || shw >= 0.1)
            continue;
        const float sz = WeaponDist(shw);
        if (abs(sz - z0) > 0.08)
            continue;
        sum += SrcColor.Load(int3(q, 0));
        wSum += 1.0;
    }
    DstColor[p] = sum / wSum;
}
)CRYMT"