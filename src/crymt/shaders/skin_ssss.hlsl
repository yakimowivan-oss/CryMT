// CryMT: 2-pass Separable Screen-Space Subsurface Scattering (SSSS, Jimenez et al. 2012/2015) for HumanSkin.
// Demodulates diffuse irradiance from COLOR0 using linear specular (COLOR3) and linear albedo (COLOR4),
// blurs ONLY irradiance with strict millimeter depth-rejection + skin-mark gating (0.30 skin, excludes 0.38 eyes),
// then re-multiplies by sharp albedo and adds sharp specular back into COLOR0 (zero G-buffer VRAM overhead).
// A C++ raw string literal: D3D12Backend.cpp includes it as kSkinSsssShader (tools\prof\shader_check.py compiles it with fxc).
R"CRYMT(
Texture2D<float4> SceneTex : register(t0);    // HDRSceneTarget / targetRtv (gamma-encoded diffuse + specular)
Texture2D<float4> SpecTex : register(t1);     // COLOR3: linear specular + peach-fuzz sheen
Texture2D<float4> AlbTex : register(t2);      // COLOR4: rgb = linear albedo, a = -(0.05 + 0.95*sssAmt) (world) or -2.0x (1P)
Texture2D<float> LinDepthTex : register(t3);  // z-prepass linear depth (viewDist / farMeters)
Texture2D<float> HwDepthTex : register(t4);   // hardware depth buffer (for 1P weapon/hands)
Texture2D<float> FoliageTex : register(t5);   // CryFoliage mask (0.30 skin, 0.38 eyes)
Texture2D<float4> PingTex : register(t6);     // horizontal-blurred irradiance + signed depth meters
RWTexture2D<float4> PingOut : register(u0);   // output of ssssHoriz

cbuffer SkinSsssC : register(b0)
{
    uint2 Size;
    float2 InvSize;
    float4 WorldProj;   // x = proj[0], y = proj[5], z = farMeters, w = flags (bit0: lin, bit1: fol, bit2: hw, bit3: nearestOnly)
    float4 WeaponProj;  // x = wp0, y = wp5, z = wp10, w = wp14
    float4 SsssParams;  // x = radiusMeters, y = maxRadiusPx, z = depthFalloffMeters, w = strength (0..2)
};

static const float kOffsets[11] = {
    -1.00f, -0.72f, -0.48f, -0.28f, -0.12f, 0.00f, 0.12f, 0.28f, 0.48f, 0.72f, 1.00f
};

// Normalized epidermal-spike + dermal-tail 11-tap separable skin diffusion weights (exact unit sum per channel).
// 1D center = (0.425, 0.646, 0.779) -> 2D center = (0.180, 0.417, 0.607) preserves crisp pores while scattering 5.5 mm terminators.
static const float3 kWeights[11] = {
    float3(0.0051300f, 0.0000036f, 0.0000000f), // -1.00
    float3(0.0373087f, 0.0009786f, 0.0000004f), // -0.72
    float3(0.0714143f, 0.0162245f, 0.0005590f), // -0.48
    float3(0.0898972f, 0.0638221f, 0.0220926f), // -0.28
    float3(0.0838272f, 0.0961531f, 0.0879335f), // -0.12
    float3(0.4248452f, 0.6456362f, 0.7788290f), // +0.00
    float3(0.0838272f, 0.0961531f, 0.0879335f), // +0.12
    float3(0.0898972f, 0.0638221f, 0.0220926f), // +0.28
    float3(0.0714143f, 0.0162245f, 0.0005590f), // +0.48
    float3(0.0373087f, 0.0009786f, 0.0000004f), // +0.72
    float3(0.0051300f, 0.0000036f, 0.0000000f)  // +1.00
};

static const float3 kAlbFloor = float3(0.035f, 0.030f, 0.025f);

bool HasFlag(uint bit)
{
    return (asuint(WorldProj.w) & bit) != 0u;
}

bool IsSkinPixel(int2 p, out float4 alb, out bool is1p, out float sssAmt)
{
    alb = AlbTex.Load(int3(p, 0));
    is1p = false;
    sssAmt = 0.0f;
    if (alb.w > -0.01f)
        return false;
    is1p = (alb.w < -1.5f);
    const bool nearestOnly = HasFlag(8u);
    if (nearestOnly != is1p)
        return false;
    if (!is1p && HasFlag(2u))
    {
        const float fm = FoliageTex.Load(int3(p, 0));
        if (fm <= 0.22f || fm >= 0.34f)
            return false; // excludes eyes (0.38) and non-skin geometry
    }
    const float enc = is1p ? (-alb.w - 2.0f) : (-alb.w);
    sssAmt = saturate((enc - 0.05f) / 0.95f);
    return true;
}

float ReadDepthMeters(int2 p, bool is1p)
{
    if (is1p)
    {
        if (HasFlag(4u))
        {
            const float hw = HwDepthTex.Load(int3(p, 0));
            if (hw > 0.0f && hw < 0.15f)
            {
                const float zNdc = hw * 10.0f;
                const float denom = zNdc + WeaponProj.z;
                if (abs(denom) > 1e-6f)
                {
                    const float d = WeaponProj.w / denom;
                    if (d > 0.02f && d < 20.0f)
                        return d;
                }
            }
        }
        return 0.38f;
    }
    if (HasFlag(1u))
    {
        const float lin = LinDepthTex.Load(int3(p, 0));
        if (lin > 0.0f)
            return max(lin * WorldProj.z, 0.05f);
    }
    return 1.5f;
}

float3 ReadIrrad(int2 p, float3 albRgb)
{
    const float3 albDemod = max(clamp(albRgb, 0.0f, 1.0f), kAlbFloor);
    const float3 totalLin = pow(max(SceneTex.Load(int3(p, 0)).rgb, 0.0f), 2.2f);
    const float3 specLin = max(SpecTex.Load(int3(p, 0)).rgb, 0.0f);
    const float3 diffLin = max(totalLin - specLin, 0.0f);
    return min(diffLin / albDemod, 64.0f);
}

groupshared uint g_tileHasSkin;

[numthreads(8, 8, 1)]
void ssssHoriz(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0u)
        g_tileHasSkin = 0u;
    GroupMemoryBarrierWithGroupSync();

    const int2 p = int2(dtid.xy);
    const bool inBounds = (dtid.x < Size.x && dtid.y < Size.y);

    float4 alb0 = 0;
    bool is1p0 = false;
    float sssAmt0 = 0.0f;
    const bool isSkin = inBounds && IsSkinPixel(p, alb0, is1p0, sssAmt0);
    if (isSkin)
        InterlockedOr(g_tileHasSkin, 1u);
    GroupMemoryBarrierWithGroupSync();

    if (g_tileHasSkin == 0u)
    {
        if (inBounds)
            PingOut[p] = 0;
        return;
    }
    if (!inBounds)
        return;
    if (!isSkin)
    {
        PingOut[p] = 0;
        return;
    }

    const float z0 = ReadDepthMeters(p, is1p0);
    const float projX = is1p0 ? WeaponProj.x : WorldProj.x;
    const float radMeters = SsssParams.x * (0.35f + 0.65f * sssAmt0);
    const float radPx = min(radMeters * (abs(projX) * 0.5f) * (float)Size.x / max(z0, 0.12f), SsssParams.y);
    const float lodFade = smoothstep(0.35f, 1.10f, radPx);
    if (lodFade <= 0.001f || sssAmt0 <= 0.001f)
    {
        PingOut[p] = 0;
        return;
    }

    const float3 irrad0 = ReadIrrad(p, alb0.rgb);
    float3 acc = kWeights[5] * irrad0;
    float3 wSum = kWeights[5];
    const float invFalloff = 1.0f / max(SsssParams.z, 1e-4f);
    const int2 maxP = int2(Size) - 1;

    [unroll] for (int k = 0; k < 11; k++)
    {
        if (k == 5)
            continue;
        const int2 q = clamp(int2(round((float2)p + float2(kOffsets[k] * radPx, 0.0f))), int2(0, 0), maxP);
        float4 albQ;
        bool is1pQ;
        float sssQ;
        if (!IsSkinPixel(q, albQ, is1pQ, sssQ) || is1pQ != is1p0)
            continue;
        const float zQ = ReadDepthMeters(q, is1pQ);
        const float wb = exp(-abs(zQ - z0) * invFalloff);
        const float3 w = kWeights[k] * wb;
        acc += w * ReadIrrad(q, albQ.rgb);
        wSum += w;
    }

    const float3 irradFilt = acc + max(1.0f - wSum, 0.0f) * irrad0;
    const float3 irradH = lerp(irrad0, irradFilt, lodFade);
    PingOut[p] = float4(irradH, is1p0 ? -z0 : z0);
}

struct VsOut
{
    float4 pos : SV_Position;
};

VsOut ssssVs(uint vid : SV_VertexID)
{
    VsOut o;
    const float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return o;
}

float4 ssssVertPS(VsOut IN) : SV_Target0
{
    const int2 p = int2(IN.pos.xy);
    const float4 ping0 = PingTex.Load(int3(p, 0));
    if (ping0.a == 0.0f)
        discard;

    const bool is1p0 = (ping0.a < 0.0f);
    const float z0 = abs(ping0.a);
    const float3 irrad0 = ping0.rgb;
    const float4 alb0 = AlbTex.Load(int3(p, 0));
    const float3 spec0 = max(SpecTex.Load(int3(p, 0)).rgb, 0.0f);
    const float enc = is1p0 ? (-alb0.w - 2.0f) : (-alb0.w);
    const float sssAmt0 = saturate((enc - 0.05f) / 0.95f);

    const float projY = is1p0 ? WeaponProj.y : WorldProj.y;
    const float radMeters = SsssParams.x * (0.35f + 0.65f * sssAmt0);
    const float radPx = min(radMeters * (abs(projY) * 0.5f) * (float)Size.y / max(z0, 0.12f), SsssParams.y);
    const float lodFade = smoothstep(0.35f, 1.10f, radPx);

    float3 acc = kWeights[5] * irrad0;
    float3 wSum = kWeights[5];
    const float invFalloff = 1.0f / max(SsssParams.z, 1e-4f);
    const int2 maxP = int2(Size) - 1;

    [unroll] for (int k = 0; k < 11; k++)
    {
        if (k == 5)
            continue;
        const int2 q = clamp(int2(round((float2)p + float2(0.0f, kOffsets[k] * radPx))), int2(0, 0), maxP);
        const float4 pingQ = PingTex.Load(int3(q, 0));
        if (pingQ.a == 0.0f || (pingQ.a < 0.0f) != is1p0)
            continue;
        const float wb = exp(-abs(abs(pingQ.a) - z0) * invFalloff);
        const float3 w = kWeights[k] * wb;
        acc += w * pingQ.rgb;
        wSum += w;
    }

    const float3 irradFilt = acc + max(1.0f - wSum, 0.0f) * irrad0;
    const float3 irradV = lerp(irrad0, irradFilt, lodFade);
    const float3 albDemod = max(clamp(alb0.rgb, 0.0f, 1.0f), kAlbFloor);
    const float3 outLin = irradV * albDemod + spec0;
    return float4(pow(max(outLin, 0.0f), 1.0f / 2.2f), 1.0f);
}

struct ClearOut
{
    float4 c0 : SV_Target0;
    float4 c1 : SV_Target1;
};

ClearOut ssssClearPS(VsOut IN)
{
    const int2 p = int2(IN.pos.xy);
    const float4 ping0 = PingTex.Load(int3(p, 0));
    if (ping0.a == 0.0f)
        discard;
    ClearOut o;
    o.c0 = 0;
    o.c1 = 0;
    return o;
}
)CRYMT"
