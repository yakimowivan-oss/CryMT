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

static const float kOffsets[13] = {
    -1.00f, -0.75f, -0.54f, -0.37f, -0.23f, -0.11f, 0.00f, 0.11f, 0.23f, 0.37f, 0.54f, 0.75f, 1.00f
};

// Balanced 13-tap 2-component separable skin diffusion weights (exact unit sum per channel).
// Green softly follows red in the near zone to avoid olive halos on the lit side of shadows;
// red tail remains warmer in shadow at 7.5 mm (100%) / 15 mm (200%).
static const float3 kWeights[13] = {
    float3(0.0072187f, 0.0004308f, 0.0000579f), // -1.00
    float3(0.0137813f, 0.0020308f, 0.0005211f), // -0.75
    float3(0.0236250f, 0.0073846f, 0.0023158f), // -0.54
    float3(0.0367500f, 0.0209231f, 0.0086842f), // -0.37
    float3(0.0551250f, 0.0467692f, 0.0266316f), // -0.23
    float3(0.0735000f, 0.0824615f, 0.0717894f), // -0.11
    float3(0.5800000f, 0.6800000f, 0.7800000f), //  0.00
    float3(0.0735000f, 0.0824615f, 0.0717894f), // +0.11
    float3(0.0551250f, 0.0467692f, 0.0266316f), // +0.23
    float3(0.0367500f, 0.0209231f, 0.0086842f), // +0.37
    float3(0.0236250f, 0.0073846f, 0.0023158f), // +0.54
    float3(0.0137813f, 0.0020308f, 0.0005211f), // +0.75
    float3(0.0072187f, 0.0004308f, 0.0000579f)  // +1.00
};

// Hue-preserving symmetric sqrt(Albedo) factor (Jimenez et al. 2015):
// prevents dark pores, stubble, and eyebrows from hitting per-channel floors that skew R:G:B toward green.
float3 SafeHalfAlbedo(float3 albLin)
{
    const float3 a = pow(max(clamp(albLin, 0.0f, 4.0f), 1e-6f), 0.82f);
    const float peak = max(a.r, max(a.g, a.b));
    const float scale = (peak < 0.003f) ? (0.003f / max(peak, 1e-5f)) : 1.0f;
    return max(a * scale, float3(2e-4f, 2e-4f, 2e-4f));
}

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
    const float3 albHalf = SafeHalfAlbedo(albRgb);
    const float3 totalLin = pow(max(SceneTex.Load(int3(p, 0)).rgb, 0.0f), 2.2f);
    const float3 specLin = max(SpecTex.Load(int3(p, 0)).rgb, 0.0f);
    const float3 diffLin = max(totalLin - specLin, 0.0f);
    return min(diffLin / albHalf, 16384.0f);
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
    const float radScale1p = is1p0 ? 0.45f : 1.0f;
    const float radMeters = SsssParams.x * radScale1p * (0.45f + 0.55f * sssAmt0);
    const float maxRadPx = is1p0 ? (SsssParams.y * 0.55f) : SsssParams.y;
    const float radPx = min(radMeters * (abs(projX) * 0.5f) * (float)Size.x / max(z0, 0.12f), maxRadPx);
    const float lodFade = smoothstep(0.25f, 0.90f, radPx) * saturate(SsssParams.w);
    if (lodFade <= 0.001f || sssAmt0 <= 0.001f)
    {
        PingOut[p] = 0;
        return;
    }

    const int2 maxP = int2(Size) - 1;
    const float pxSizeM = z0 / max(abs(projX) * 0.5f * (float)Size.x, 1.0f);
    const float maxSlope = 4.0f * pxSizeM;
    float4 albM, albP;
    bool is1pM, is1pP;
    float sssM, sssP;
    const int2 pM = clamp(p + int2(-1, 0), int2(0, 0), maxP);
    const int2 pP = clamp(p + int2(1, 0), int2(0, 0), maxP);
    const bool okM = (pM.x != p.x) && IsSkinPixel(pM, albM, is1pM, sssM) && (is1pM == is1p0);
    const bool okP = (pP.x != p.x) && IsSkinPixel(pP, albP, is1pP, sssP) && (is1pP == is1p0);
    const float zM = okM ? ReadDepthMeters(pM, is1pM) : z0;
    const float zP = okP ? ReadDepthMeters(pP, is1pP) : z0;
    const bool validM = okM && (abs(zM - z0) < 0.025f);
    const bool validP = okP && (abs(zP - z0) < 0.025f);
    float slopeX = 0.0f;
    if (validM && validP)
        slopeX = clamp(0.5f * (zP - zM), -maxSlope, maxSlope);
    else if (validP)
        slopeX = clamp(zP - z0, -maxSlope, maxSlope);
    else if (validM)
        slopeX = clamp(z0 - zM, -maxSlope, maxSlope);

    const float3 irrad0 = ReadIrrad(p, alb0.rgb);
    float3 acc = kWeights[6] * irrad0;
    float3 wSum = kWeights[6];
    const float invFalloff = 1.0f / max(SsssParams.z, 1e-4f);

    [unroll] for (int k = 0; k < 13; k++)
    {
        if (k == 6)
            continue;
        const float coord = clamp((float)p.x + kOffsets[k] * radPx, 0.0f, (float)maxP.x);
        const int x0 = (int)floor(coord);
        const int x1 = min(x0 + 1, maxP.x);
        const float fx = coord - (float)x0;
        const float tw[2] = { 1.0f - fx, fx };
        const int xs[2] = { x0, x1 };

        [unroll] for (int j = 0; j < 2; j++)
        {
            if (tw[j] <= 1e-4f)
                continue;
            const int2 q = int2(xs[j], p.y);
            if (q.x == p.x)
            {
                const float3 w = kWeights[k] * tw[j];
                acc += w * irrad0;
                wSum += w;
                continue;
            }
            float4 albQ;
            bool is1pQ;
            float sssQ;
            if (!IsSkinPixel(q, albQ, is1pQ, sssQ) || is1pQ != is1p0)
                continue;
            const float zQ = ReadDepthMeters(q, is1pQ);
            const float expectedZ = z0 + slopeX * (float)(q.x - p.x);
            const float planeErr = max(abs(zQ - expectedZ) - 0.002f, 0.0f);
            const float absDiff = abs(zQ - z0);
            const float wb = exp(-planeErr * invFalloff) * (1.0f - smoothstep(0.030f, 0.055f, absDiff));
            const float3 w = kWeights[k] * (tw[j] * wb);
            acc += w * ReadIrrad(q, albQ.rgb);
            wSum += w;
        }
    }

    const float3 irradFilt = acc / max(wSum, float3(1e-4f, 1e-4f, 1e-4f));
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
    const float radScale1p = is1p0 ? 0.45f : 1.0f;
    const float radMeters = SsssParams.x * radScale1p * (0.45f + 0.55f * sssAmt0);
    const float maxRadPx = is1p0 ? (SsssParams.y * 0.55f) : SsssParams.y;
    const float radPx = min(radMeters * (abs(projY) * 0.5f) * (float)Size.y / max(z0, 0.12f), maxRadPx);
    const float lodFade = smoothstep(0.25f, 0.90f, radPx) * saturate(SsssParams.w);

    const int2 maxP = int2(Size) - 1;
    const float pxSizeM = z0 / max(abs(projY) * 0.5f * (float)Size.y, 1.0f);
    const float maxSlope = 4.0f * pxSizeM;
    const int2 pM = clamp(p + int2(0, -1), int2(0, 0), maxP);
    const int2 pP = clamp(p + int2(0, 1), int2(0, 0), maxP);
    const float4 pingM = (pM.y != p.y) ? PingTex.Load(int3(pM, 0)) : float4(0, 0, 0, 0);
    const float4 pingP = (pP.y != p.y) ? PingTex.Load(int3(pP, 0)) : float4(0, 0, 0, 0);
    const bool validM = (pingM.a != 0.0f) && ((pingM.a < 0.0f) == is1p0) && (abs(abs(pingM.a) - z0) < 0.025f);
    const bool validP = (pingP.a != 0.0f) && ((pingP.a < 0.0f) == is1p0) && (abs(abs(pingP.a) - z0) < 0.025f);
    float slopeY = 0.0f;
    if (validM && validP)
        slopeY = clamp(0.5f * (abs(pingP.a) - abs(pingM.a)), -maxSlope, maxSlope);
    else if (validP)
        slopeY = clamp(abs(pingP.a) - z0, -maxSlope, maxSlope);
    else if (validM)
        slopeY = clamp(z0 - abs(pingM.a), -maxSlope, maxSlope);

    float3 acc = kWeights[6] * irrad0;
    float3 wSum = kWeights[6];
    const float invFalloff = 1.0f / max(SsssParams.z, 1e-4f);

    [unroll] for (int k = 0; k < 13; k++)
    {
        if (k == 6)
            continue;
        const float coord = clamp((float)p.y + kOffsets[k] * radPx, 0.0f, (float)maxP.y);
        const int y0 = (int)floor(coord);
        const int y1 = min(y0 + 1, maxP.y);
        const float fy = coord - (float)y0;
        const float tw[2] = { 1.0f - fy, fy };
        const int ys[2] = { y0, y1 };

        [unroll] for (int j = 0; j < 2; j++)
        {
            if (tw[j] <= 1e-4f)
                continue;
            const int2 q = int2(p.x, ys[j]);
            if (q.y == p.y)
            {
                const float3 w = kWeights[k] * tw[j];
                acc += w * irrad0;
                wSum += w;
                continue;
            }
            const float4 pingQ = PingTex.Load(int3(q, 0));
            if (pingQ.a == 0.0f || (pingQ.a < 0.0f) != is1p0)
                continue;
            const float zQ = abs(pingQ.a);
            const float expectedZ = z0 + slopeY * (float)(q.y - p.y);
            const float planeErr = max(abs(zQ - expectedZ) - 0.002f, 0.0f);
            const float absDiff = abs(zQ - z0);
            const float wb = exp(-planeErr * invFalloff) * (1.0f - smoothstep(0.030f, 0.055f, absDiff));
            const float3 w = kWeights[k] * (tw[j] * wb);
            acc += w * pingQ.rgb;
            wSum += w;
        }
    }

    const float3 irradFilt = acc / max(wSum, float3(1e-4f, 1e-4f, 1e-4f));
    const float3 irradV = lerp(irrad0, irradFilt, lodFade);
    const float3 albHalf = SafeHalfAlbedo(alb0.rgb);
    const float3 outLin = min(irradV * albHalf + spec0, 32768.0f);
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
