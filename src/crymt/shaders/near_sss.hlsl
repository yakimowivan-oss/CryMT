// CryMT: Near-field compute contact shadows (NearCS) for 1P weapon/hands (in weapon projection, near=0.03),
// NPC faces (isSkin), near world geometry (< 6 m) for sun, and short contact shadows (0.2-1.5 m) for the
// player's flashlight + up to 2 brightest nearby local lamps, plus screen-space roof mask from m_voxRoof + VisAreas.
// Denoising uses AMD FidelityFX-style temporal reprojection, 3x3 variance clamping and fast 2-pass A-Trous filtering
// (without per-neighbor normal recomputation for QHD budget).
// A C++ raw string literal: BendSss.h includes it as kNearSssShader (tools\prof\shader_check.py compiles it with fxc).
R"CRYMT(
Texture2D<float> NearLinDepth : register(t0);      // z-prepass linear depth (viewDist / farMeters)
Texture2D<float> NearFoliage : register(t1);       // CryFoliage mask (1 leaves, 0.6 grass, 0.3 skin/eyes)
Texture2D<float> NearHwDepth : register(t2);       // hardware depth buffer (1P weapon/hands < 0.1)
Texture2D<float4> NearRawIn : register(t3);        // nearTrace: (sunOcc, localOcc, signedZ, 0) / ping: (sunOcc, localOcc, sunVar, localVar)
Texture2D<float4> NearHistIn : register(t4);       // (sunOcc, localOcc, signedZ, histLen)
Texture2D<float4> NearBendIn : register(t5);       // copied raw Bend SSS output (read-only on finalPass)
Texture3D<float> NearRoofTex : register(t6);       // m_voxRoof 3D cover texture (R8_UNORM, half level 0 resolution)
Texture2D<float2> NearAoTex : register(t7);        // clean screen-space GTAO (m_aoHist, without voxel roof effOcc)
Texture2D<float4> NearPrevObjMv : register(t8);    // previous frame's exact object motion buffer (AoParams.w = prevOmbShutter)

SamplerState NearLinearWrap : register(s0);
SamplerState NearLinearClamp : register(s1);

RWTexture2D<float4> NearOutRG : register(u0);      // nearRaw / ping output
RWTexture2D<float4> NearHistOut : register(u1);    // temporal history output
RWTexture2D<unorm float4> NearSssOut : register(u2); // shared SSS map (R8G8B8A8_UNORM: r=sun, g=local, b=roof, a=1)

cbuffer NearSssC : register(b0)
{
    int2 Size;
    float2 InvSize;
    float4 WorldProj;        // proj[0], proj[5], proj[10], proj[14]
    float4 WeaponProj;       // wp0, wp5, wp10, wp14
    float4 SunView;          // normalized direction TOWARDS sun in RH view space (-Z forward), w = farMeters
    float4 Params;           // x = strength, y = radScale, z = shiftU, w = shiftV
    float4 PrevParams;       // x = prevShiftU, y = prevShiftV, z = frameIdx, w = asfloat(flags | (stepSize << 8))
    row_major float4x4 Reproj; // current RH view pos (x, y, -zDist, 1) -> previous unjittered clip pos
    float4 VoxRoofParams;    // xyz = eyeWorldPos, w = invGridSize0 (1.0 / (cell0 * dim), 0 = no m_voxRoof)
    float4 VoxGridMin0;      // xyz = world min of voxel level 0, w = aoStrength
    float4 VoxGridMax0;      // xyz = world max of voxel level 0, w = aoReproj (1.0 = previous frame GTAO, 0.0 = current/reset)
    float4 ViewToWorldX;     // dot(float4(viewPos, 1), ViewToWorldX) -> world x
    float4 ViewToWorldY;     // ... world y
    float4 ViewToWorldZ;     // ... world z
    float4 LocalPosRad[3];   // xyz = view-space light position, w = radius
    float4 LocalDirCos[3];   // xyz = view-space spot direction, w = cosHalfAngle (-2 = omni)
    float4 LocalMeta;        // x = localCount (0..3), y = localCsOn, z = sunCsOn, w = visAreaCount (0..4)
    float4 VisBoxMin[4];     // xyz = VisArea AABB min, w = unused
    float4 VisBoxMax[4];     // xyz = VisArea AABB max, w = unused
    float4 AoParams;         // x = aoW, y = aoH, z = aoScale (1 or 2), w = prevOmbShutter (> 0 when NearPrevObjMv bound)
};

static const float kOldMark = 1.0 / 255.0;

float IgnNoise(float2 px, float frameIdx)
{
    float2 p = px + 5.588238 * frac(frameIdx * 0.61803399) * 17.0;
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float WeaponDist(float hw)
{
    float zNdc = hw * 10.0;
    float denom = zNdc + WeaponProj.z;
    if (abs(denom) < 1e-6)
        return 0.0;
    return WeaponProj.w / denom;
}

float WorldDist(int2 p)
{
    float lin = NearLinDepth.Load(int3(clamp(p, int2(0, 0), Size - 1), 0));
    return lin > 0.0 ? lin * SunView.w : 0.0;
}

float3 ViewPos(float2 uv, float zDist, float4 proj4, float shiftU, float shiftV)
{
    float2 ndc = float2((uv.x - shiftU) * 2.0 - 1.0, 1.0 - (uv.y - shiftV) * 2.0);
    return float3(ndc.x * zDist / proj4.x, ndc.y * zDist / proj4.y, -zDist);
}

float2 ProjectView(float3 P, float4 proj4, float shiftU, float shiftV, out float zDist)
{
    zDist = -P.z;
    float invZ = 1.0 / max(zDist, 1e-5);
    return float2(P.x * proj4.x * invZ * 0.5 + 0.5 + shiftU,
                  0.5 - P.y * proj4.y * invZ * 0.5 + shiftV);
}

float WeaponDistAt(int2 p)
{
    p = clamp(p, int2(0, 0), Size - 1);
    float hw = NearHwDepth.Load(int3(p, 0));
    if (hw <= 0.0 || hw >= 0.1)
        return 0.0;
    return WeaponDist(hw);
}

float3 WeaponNormalAndSlope(int2 p, float2 uv, float z0, float3 P0, out float slope)
{
    float zL = WeaponDistAt(p + int2(-1, 0));
    float zR = WeaponDistAt(p + int2(1, 0));
    float zU = WeaponDistAt(p + int2(0, -1));
    float zD = WeaponDistAt(p + int2(0, 1));
    bool hasL = zL > 0.005, hasR = zR > 0.005, hasU = zU > 0.005, hasD = zD > 0.005;
    float dzX = (hasL && hasR) ? min(abs(z0 - zL), abs(zR - z0)) : (hasL ? abs(z0 - zL) : (hasR ? abs(zR - z0) : 0.0));
    float dzY = (hasU && hasD) ? min(abs(z0 - zU), abs(zD - z0)) : (hasU ? abs(z0 - zU) : (hasD ? abs(zD - z0) : 0.0));
    slope = max(dzX, dzY);
    float3 dPx = float3(InvSize.x * 2.0 * z0 / WeaponProj.x, 0.0, 0.0);
    float3 dPy = float3(0.0, -InvSize.y * 2.0 * z0 / WeaponProj.y, 0.0);
    if (hasR && (!hasL || abs(zR - z0) <= abs(z0 - zL)))
        dPx = ViewPos(uv + float2(InvSize.x, 0.0), zR, WeaponProj, Params.z, Params.w) - P0;
    else if (hasL)
        dPx = P0 - ViewPos(uv - float2(InvSize.x, 0.0), zL, WeaponProj, Params.z, Params.w);
    if (hasD && (!hasU || abs(zD - z0) <= abs(z0 - zU)))
        dPy = ViewPos(uv + float2(0.0, InvSize.y), zD, WeaponProj, Params.z, Params.w) - P0;
    else if (hasU)
        dPy = P0 - ViewPos(uv - float2(0.0, InvSize.y), zU, WeaponProj, Params.z, Params.w);
    float3 n = cross(dPy, dPx);
    float l2 = dot(n, n);
    n = l2 > 1e-12 ? n * rsqrt(l2) : float3(0.0, 0.0, 1.0);
    if (dot(n, -P0) < 0.0)
        n = -n;
    return n;
}

float3 WorldNormalAndSlope(int2 p, float2 uv, float z0, float3 P0, out float slope)
{
    float zL = WorldDist(p + int2(-1, 0));
    float zR = WorldDist(p + int2(1, 0));
    float zU = WorldDist(p + int2(0, -1));
    float zD = WorldDist(p + int2(0, 1));
    bool hasL = zL > 0.02, hasR = zR > 0.02, hasU = zU > 0.02, hasD = zD > 0.02;
    float dzX = (hasL && hasR) ? min(abs(z0 - zL), abs(zR - z0)) : (hasL ? abs(z0 - zL) : (hasR ? abs(zR - z0) : 0.0));
    float dzY = (hasU && hasD) ? min(abs(z0 - zU), abs(zD - z0)) : (hasU ? abs(z0 - zU) : (hasD ? abs(zD - z0) : 0.0));
    slope = max(dzX, dzY);
    float3 dPx = float3(InvSize.x * 2.0 * z0 / WorldProj.x, 0.0, 0.0);
    float3 dPy = float3(0.0, -InvSize.y * 2.0 * z0 / WorldProj.y, 0.0);
    if (hasR && (!hasL || abs(zR - z0) <= abs(z0 - zL)))
        dPx = ViewPos(uv + float2(InvSize.x, 0.0), zR, WorldProj, Params.z, Params.w) - P0;
    else if (hasL)
        dPx = P0 - ViewPos(uv - float2(InvSize.x, 0.0), zL, WorldProj, Params.z, Params.w);
    if (hasD && (!hasU || abs(zD - z0) <= abs(z0 - zU)))
        dPy = ViewPos(uv + float2(0.0, InvSize.y), zD, WorldProj, Params.z, Params.w) - P0;
    else if (hasU)
        dPy = P0 - ViewPos(uv - float2(0.0, InvSize.y), zU, WorldProj, Params.z, Params.w);
    float3 n = cross(dPy, dPx);
    float l2 = dot(n, n);
    n = l2 > 1e-12 ? n * rsqrt(l2) : float3(0.0, 0.0, 1.0);
    if (dot(n, -P0) < 0.0)
        n = -n;
    return n;
}

float EvalRoofMask(float3 worldPos)
{
    float roof = 0.0;
    if (VoxRoofParams.w > 0.0 && all(worldPos >= VoxGridMin0.xyz) && all(worldPos <= VoxGridMax0.xyz))
        roof = NearRoofTex.SampleLevel(NearLinearWrap, worldPos * VoxRoofParams.w, 0);
    const int visCnt = (int)LocalMeta.w;
    [loop] for (int i = 0; i < visCnt; i++)
    {
        if (all(worldPos >= VisBoxMin[i].xyz) && all(worldPos <= VisBoxMax[i].xyz))
        {
            roof = 1.0;
            break;
        }
    }
    return saturate(roof);
}

// Reproject 3P moving objects via NearPrevObjMv instead of hard-resetting history to 0.
// Returns trust weight in [0, 1]; attenuates static-wall history only on true foreground disocclusions.
float NearReprojectDynamicHistory(float2 curUv, float curZ, inout float2 prevUv, inout float prevExpectedZ, out float relMovePx)
{
    relMovePx = 0.0;
    if (AoParams.w <= 1e-4)
        return 1.0;
    const int2 lim = Size - 1;
    const float2 fSize = (float2)Size;
    const float2 dJitter = Params.zw - PrevParams.xy;
    const float2 camMvUnjit = (prevUv - PrevParams.xy) - (curUv - Params.zw);
    const float camMovePx = length(camMvUnjit * fSize);
    const float prevCamZ = prevExpectedZ;

    const int2 curPx = clamp((int2)(curUv * fSize), int2(0, 0), lim);
    const float4 omvC = NearPrevObjMv.Load(int3(curPx, 0));
    if (omvC.w > 0.25 && omvC.w < 1.75)
    {
        const float2 objMvC = (omvC.w > 0.75) ? omvC.xy : (omvC.xy / max(AoParams.w, 0.05));
        const float objZC = omvC.z * SunView.w;
        const float objPxC = length(objMvC * fSize);
        if (all(isfinite(objMvC)) && abs(objZC - curZ) < 0.08 * curZ + 0.15 &&
            ((camMovePx < 3.0 && objPxC < 24.0) || (camMovePx >= 3.0 && objPxC < 3.5)))
        {
            const float2 newUv = curUv + objMvC - dJitter;
            if (all(newUv >= 0.0) && all(newUv <= 1.0))
            {
                prevUv = newUv;
                prevExpectedZ = objZC;
                relMovePx = length((objMvC - camMvUnjit) * fSize);
                return lerp(1.0, 0.65, saturate((relMovePx - 2.5) / 10.0));
            }
        }
    }

    const int2 prevPx = clamp((int2)(prevUv * fSize), int2(0, 0), lim);
    const float4 omvP = NearPrevObjMv.Load(int3(prevPx, 0));
    if (omvP.w > 0.25 && omvP.w < 1.75)
    {
        const float2 objMvP = (omvP.w > 0.75) ? omvP.xy : (omvP.xy / max(AoParams.w, 0.05));
        const float objZP = omvP.z * SunView.w;
        if (all(isfinite(objMvP)))
        {
            const float relPx = length((objMvP - camMvUnjit) * fSize);
            if (abs(objZP - prevCamZ) < 0.08 * prevCamZ + 0.15)
            {
                const float2 newUv = curUv + objMvP - dJitter;
                if (all(newUv >= 0.0) && all(newUv <= 1.0))
                {
                    prevUv = newUv;
                    prevExpectedZ = objZP;
                    relMovePx = relPx;
                    return lerp(1.0, 0.65, saturate((relPx - 2.5) / 10.0));
                }
            }
            if (objZP < prevCamZ - (0.04 * prevCamZ + 0.08) && relPx > 1.25)
                return saturate(1.0 - (relPx - 1.0) / 1.5);
        }
    }
    return 1.0;
}

float2 Sample1PObjMv(float2 uv)
{
    if (AoParams.w <= 1e-4)
        return 0.0;
    const int2 px = clamp((int2)(uv * (float2)Size), int2(0, 0), Size - 1);
    const float4 omv = NearPrevObjMv.Load(int3(px, 0));
    if (omv.w <= 1.75)
        return 0.0;
    const float ow = omv.w - 2.0;
    const float2 mv = (ow > 0.75) ? omv.xy : (omv.xy / max(AoParams.w, 0.05));
    return (all(isfinite(mv)) && all(abs(mv) < 0.45)) ? mv : 0.0;
}

float EvalLocalGtao(float2 uv, float zDist, bool is1P, float hw0)
{
    const float aoStr = VoxGridMin0.w;
    if (aoStr <= 1e-4)
        return 1.0;
    const int2 aoSize = int2((int)AoParams.x, (int)AoParams.y);
    const int aoScale = max((int)AoParams.z, 1);
    if (aoSize.x <= 0 || aoSize.y <= 0)
        return 1.0;
    float2 aoUv = uv;
    float prevRefZ = zDist;
    if (VoxGridMax0.w > 0.5)
    {
        if (is1P)
        {
            aoUv = uv + Sample1PObjMv(uv) - (Params.zw - PrevParams.xy);
        }
        else if (zDist > 0.02 && zDist < 500.0)
        {
            const float3 P0 = ViewPos(uv, zDist, WorldProj, Params.z, Params.w);
            const float4 pc = mul(float4(P0, 1.0), Reproj);
            if (pc.w > 1e-4)
            {
                prevRefZ = pc.w;
                const float2 puv = float2(pc.x / pc.w * 0.5 + 0.5 + PrevParams.x,
                                          0.5 - pc.y / pc.w * 0.5 + PrevParams.y);
                if (all(puv >= 0.0) && all(puv <= 1.0))
                    aoUv = puv;
            }
            if (AoParams.w > 1e-4)
            {
                float relPx = 0.0;
                const float trust = NearReprojectDynamicHistory(uv, zDist, aoUv, prevRefZ, relPx);
                if (trust <= 0.05)
                    return 1.0;
            }
        }
    }
    aoUv = saturate(aoUv);
    // gtaoBlur stores WorldProj depth of (hw * 10.0) for 1P and world Z for world pixels in NearAoTex.y
    const float zRef = is1P ? (WorldProj.w / max(hw0 * 10.0 + WorldProj.z, 1e-5)) : prevRefZ;
    const float2 tc = (aoUv * (float2)Size - 0.5) / (float)aoScale;
    const int2 t0 = (int2)floor(tc);
    const float2 f = tc - (float2)t0;
    const int2 lim = Size - 1;
    float sum = 0.0;
    float wSum = 0.0;
    [unroll] for (int j = 0; j < 4; j++)
    {
        const int2 o = int2(j & 1, j >> 1);
        const int2 t = clamp(t0 + o, int2(0, 0), aoSize - 1);
        const float2 sampleAo = NearAoTex.Load(int3(t, 0));
        if (sampleAo.y <= 1e-4)
            continue;
        if (is1P)
        {
            const float td = NearHwDepth.Load(int3(min(t * aoScale, lim), 0));
            if (td <= 0.0 || td >= 0.1)
                continue;
        }
        const float bil = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
        const float tol = is1P ? (0.04 * zRef + 0.06) : (0.02 * zRef + 0.05);
        const float w = bil * (exp(-abs(sampleAo.y - zRef) / tol) + (is1P ? 1e-3 : 1e-4));
        sum += sampleAo.x * w;
        wSum += w;
    }
    const float aoVal = wSum > 1e-5 ? (sum / wSum) : 0.0;
    const float aoOcc = saturate(aoVal * aoStr);
    return clamp(1.0 - aoOcc, 0.02, 1.0);
}

float EvalLocalLights(int2 p, float3 P0, float3 geoN, float z0, float slope, float radScale, float noise, bool is1P)
{
    const int cnt = (int)LocalMeta.x;
    if (cnt <= 0 || LocalMeta.y < 0.5)
        return 0.0;

    float totalW = 0.0;
    float occW = 0.0;
    const float4 proj4 = is1P ? WeaponProj : WorldProj;
    const float minDist = is1P ? 0.01 : 0.02;
    const int kSteps = 12;

    [loop] for (int i = 0; i < cnt; i++)
    {
        const float3 toL = LocalPosRad[i].xyz - P0;
        const float dL = length(toL);
        const float rad = max(LocalPosRad[i].w, 0.1);
        if (dL >= rad * 1.15 || dL < (is1P ? 0.35 : 0.05))
            continue;
        const float3 L = toL / dL;
        float atten = saturate(1.0 - dL / rad);
        atten *= atten;
        if (LocalDirCos[i].w > -1.0)
        {
            const float cosA = dot(-L, LocalDirCos[i].xyz);
            atten *= smoothstep(LocalDirCos[i].w, min(LocalDirCos[i].w + 0.15, 0.999), cosA);
        }
        if (atten < 0.02)
            continue;
        const float ndotl = smoothstep(-0.02, 0.18, dot(geoN, L));
        const float wL = atten * ndotl;
        if (wL < 0.04)
            continue;

        const float len = is1P
            ? clamp((0.06 + 0.15 * z0) * radScale, 0.08, 0.18)
            : clamp(min(0.22 + 0.055 * z0, dL * 0.85) * radScale, 0.18, 1.50);
        const float bias = is1P
            ? (clamp(0.0006 + 0.0018 * z0, 0.0006, 0.0020) + min(1.25 * slope, 0.012))
            : (0.0015 * z0 + min(1.30 * slope, 0.03 * z0));
        const float thick = is1P
            ? clamp((0.035 + 0.10 * z0) * radScale, 0.04, 0.12)
            : max(bias * 3.5, 0.030 * z0 * radScale);
        const float3 stepBase = L * len;
        float occL = 0.0;

        [loop] for (int s = 0; s < kSteps; s++)
        {
            const float t = (s + noise) / (float)kSteps;
            const float3 Q = P0 + stepBase * t;
            float qw;
            const float2 quv = ProjectView(Q, proj4, Params.z, Params.w, qw);
            if (qw <= minDist || any(quv <= 0.0) || any(quv >= 1.0))
                break;
            const int2 qp = clamp((int2)(quv * Size), int2(0, 0), Size - 1);
            const float shw = NearHwDepth.Load(int3(qp, 0));
            const bool q1P = (shw > 0.0 && shw < 0.1);
            if (q1P != is1P)
                continue;
            const float sz = is1P ? WeaponDist(shw) : WorldDist(qp);
            if (sz <= minDist)
                continue;
            const float dz = qw - sz;
            const float b = bias + 0.015 * t * len;
            if (dz > b && dz < thick)
            {
                const float folMul = (!is1P && NearFoliage.Load(int3(qp, 0)) > 0.5) ? 0.35 : 1.0;
                const float enter = smoothstep(b, b + (is1P ? 0.16 : 0.32) * thick, dz);
                const float exitF = 1.0 - smoothstep(0.66 * thick, thick, dz);
                const float distFade = 1.0 - smoothstep(0.50, 1.0, t);
                occL = max(occL, enter * exitF * distFade * folMul);
            }
        }
        totalW += wL;
        occW += wL * occL;
    }
    return totalW > 1e-4 ? saturate(occW / totalW) : 0.0;
}

[numthreads(8, 8, 1)]
void nearTrace(uint3 id : SV_DispatchThreadID)
{
    const int2 p = (int2)id.xy;
    if (p.x >= Size.x || p.y >= Size.y)
        return;

    const float2 uv = (p + 0.5) * InvSize;
    const float hw = NearHwDepth.Load(int3(p, 0));
    const bool is1P = (hw > 0.0 && hw < 0.1);
    const float str = Params.x;
    const float radScale = Params.y;
    const float noise = IgnNoise((float2)p, PrevParams.z);
    const bool sunOn = LocalMeta.z > 0.5;
    const bool localOn = LocalMeta.y > 0.5 && LocalMeta.x > 0.5;

    if (is1P)
    {
        const float z0 = WeaponDist(hw);
        if (z0 <= 0.01 || z0 > 4.0)
        {
            NearOutRG[p] = float4(0.0, 0.0, 0.0, 0.0);
            return;
        }
        const float3 P0 = ViewPos(uv, z0, WeaponProj, Params.z, Params.w);
        float slope;
        const float3 geoN = WeaponNormalAndSlope(p, uv, z0, P0, slope);
        float sunOcc = 0.0;
        if (sunOn)
        {
            const float len = clamp((0.22 + 0.45 * z0) * radScale, 0.30, 0.48);
            const float bias = clamp(0.0004 + 0.0012 * z0, 0.0004, 0.0016) + min(0.50 * slope, 0.0035);
            const float thick = clamp((0.06 + 0.18 * z0) * radScale, 0.08, 0.22);
            const float3 stepBase = SunView.xyz * len;
            float occ = 0.0;
            const int kSteps = 40;
            [loop] for (int i = 0; i < kSteps; i++)
            {
                const float t = pow((i + noise) / (float)kSteps, 1.55);
                const float3 Q = P0 + stepBase * t;
                float qw;
                const float2 quv = ProjectView(Q, WeaponProj, Params.z, Params.w, qw);
                if (qw <= 0.01 || any(quv <= 0.0) || any(quv >= 1.0))
                    break;
                const int2 qp = clamp((int2)(quv * Size), int2(0, 0), Size - 1);
                const float shw = NearHwDepth.Load(int3(qp, 0));
                if (shw <= 0.0 || shw >= 0.1)
                    continue;
                const float sz = WeaponDist(shw);
                const float dz = qw - sz;
                const float b = bias + 0.008 * t * len;
                if (dz > b && dz < thick)
                {
                    const float enter = smoothstep(b, b + 0.0025, dz);
                    const float exitF = 1.0 - smoothstep(0.82 * thick, thick, dz);
                    const float distFade = 1.0 - smoothstep(0.85, 1.0, t);
                    occ = max(occ, enter * exitF * distFade);
                }
            }
            sunOcc = saturate(occ * str);
        }
        const float localOcc = localOn ? saturate(EvalLocalLights(p, P0, geoN, z0, slope, radScale, noise, true) * str) : 0.0;
        NearOutRG[p] = float4(sunOcc, localOcc, -z0, 0.0);
        return;
    }

    if ((asuint(PrevParams.w) & 16u) != 0u)
    {
        NearOutRG[p] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    const float mark = NearFoliage.Load(int3(p, 0));
    const float z0 = WorldDist(p);
    const float maxZ = localOn ? 24.0 : 6.5;
    if (z0 <= 0.05 || z0 >= maxZ || (!sunOn && !localOn) || (mark > 0.5 && !localOn))
    {
        NearOutRG[p] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    const bool isSkin = (mark > 0.2 && mark < 0.4);
    const float3 P0 = ViewPos(uv, z0, WorldProj, Params.z, Params.w);
    float slope;
    const float3 geoN = WorldNormalAndSlope(p, uv, z0, P0, slope);

    float sunOcc = 0.0;
    if (sunOn && z0 < 6.5 && mark <= 0.5)
    {
        const float nDotL = dot(geoN, SunView.xyz);
        const float termFade = isSkin ? smoothstep(-0.05, 0.22, nDotL) : smoothstep(-0.02, 0.14, nDotL);
        if (termFade > 1e-4)
        {
            const float len = clamp((isSkin ? 0.048 : 0.055) * z0 * radScale, 0.02, 0.35);
            const float bias = 0.0012 * z0 + min(1.35 * slope, 0.03 * z0);
            const float thick = max(bias * 3.5, (isSkin ? 0.034 : 0.024) * z0 * radScale);
            const float3 stepBase = SunView.xyz * len;
            float occ = 0.0;
            const int kSteps = 16;
            [loop] for (int i = 0; i < kSteps; i++)
            {
                const float t = (i + noise) / (float)kSteps;
                const float3 Q = P0 + stepBase * t;
                float qw;
                const float2 quv = ProjectView(Q, WorldProj, Params.z, Params.w, qw);
                if (qw <= 0.02 || any(quv <= 0.0) || any(quv >= 1.0))
                    break;
                const int2 qp = clamp((int2)(quv * Size), int2(0, 0), Size - 1);
                const float shw = NearHwDepth.Load(int3(qp, 0));
                if (shw > 0.0 && shw < 0.1)
                    continue;
                const float sz = WorldDist(qp);
                if (sz <= 0.02)
                    continue;
                const float dz = qw - sz;
                const float b = bias + 0.015 * t * len;
                if (dz > b && dz < thick)
                {
                    const float smark = NearFoliage.Load(int3(qp, 0));
                    const float folMul = smark > 0.5 ? 0.35 : 1.0;
                    const float enter = isSkin ? smoothstep(b, b + 0.50 * thick, dz) : smoothstep(b, b + 0.30 * thick, dz);
                    const float exitF = isSkin ? (1.0 - smoothstep(0.60 * thick, thick, dz)) : (1.0 - smoothstep(0.68 * thick, thick, dz));
                    const float distFade = 1.0 - smoothstep(0.50, 1.0, t);
                    occ = max(occ, enter * exitF * distFade * folMul);
                }
            }
            const float cap = isSkin ? 0.82 : 1.0;
            sunOcc = saturate(min(occ, cap) * str * termFade);
        }
    }

    float localOcc = 0.0;
    if (localOn && z0 < 24.0)
    {
        const float lRaw = EvalLocalLights(p, P0, geoN, z0, slope, radScale, noise, false);
        const float lFade = 1.0 - smoothstep(18.0, 24.0, z0);
        const float lCap = mark > 0.5 ? 0.45 : 1.0;
        localOcc = saturate(min(lRaw, lCap) * str * lFade);
    }

    NearOutRG[p] = float4(sunOcc, localOcc, z0, 0.0);
}

[numthreads(8, 8, 1)]
void nearTemporal(uint3 id : SV_DispatchThreadID)
{
    const int2 p = (int2)id.xy;
    if (p.x >= Size.x || p.y >= Size.y)
        return;

    const float4 raw = NearRawIn.Load(int3(p, 0));
    if (raw.z == 0.0)
    {
        NearHistOut[p] = float4(0.0, 0.0, 0.0, 0.0);
        NearOutRG[p] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    const bool is1P = raw.z < 0.0;
    const float curZ = abs(raw.z);
    const float zTol = is1P ? (0.025 * curZ + 0.005) : (0.04 * curZ + 0.02);

    // 3x3 moments over compatible neighbors (AMD FidelityFX-style variance clamp)
    float2 m1 = 0.0, m2 = 0.0;
    float cnt = 0.0;
    [unroll] for (int dy = -1; dy <= 1; dy++)
        [unroll] for (int dx = -1; dx <= 1; dx++)
        {
            const int2 q = clamp(p + int2(dx, dy), int2(0, 0), Size - 1);
            const float4 rq = NearRawIn.Load(int3(q, 0));
            if (rq.z == 0.0 || (rq.z < 0.0) != is1P || abs(abs(rq.z) - curZ) > zTol)
                continue;
            m1 += rq.xy;
            m2 += rq.xy * rq.xy;
            cnt += 1.0;
        }
    m1 = cnt > 0.0 ? m1 / cnt : raw.xy;
    m2 = cnt > 0.0 ? m2 / cnt : raw.xy * raw.xy;
    const float2 localVar = max(m2 - m1 * m1, 0.0);
    const float2 sigma = sqrt(localVar);

    const uint packed = asuint(PrevParams.w);
    const bool havePrev = (packed & 1u) != 0u && (packed & 8u) == 0u;
    float2 curOcc = raw.xy;
    float histLen = 1.0;

    if (havePrev)
    {
        const float2 uv = (p + 0.5) * InvSize;
        float2 prevUv = uv;
        float prevExpectedZ = curZ;
        float histTrust = 1.0;
        float relMovePx = 0.0;
        bool onScreen = true;
        if (is1P)
        {
            prevUv = uv + Sample1PObjMv(uv) - (Params.zw - PrevParams.xy);
            onScreen = all(prevUv >= 0.0) && all(prevUv <= 1.0);
        }
        else
        {
            const float3 P0 = ViewPos(uv, curZ, WorldProj, Params.z, Params.w);
            const float4 prevClip = mul(float4(P0, 1.0), Reproj);
            if (prevClip.w > 1e-4)
            {
                prevExpectedZ = prevClip.w;
                prevUv = float2(prevClip.x / prevClip.w * 0.5 + 0.5 + PrevParams.x,
                                0.5 - prevClip.y / prevClip.w * 0.5 + PrevParams.y);
                onScreen = all(prevUv >= 0.0) && all(prevUv <= 1.0);
                if (onScreen)
                {
                    histTrust = NearReprojectDynamicHistory(uv, curZ, prevUv, prevExpectedZ, relMovePx);
                    onScreen = histTrust > 0.01 && all(prevUv >= 0.0) && all(prevUv <= 1.0);
                }
            }
            else
                onScreen = false;
        }
        if (onScreen)
        {
            const float2 fPos = prevUv * Size - 0.5;
            const int2 base = (int2)floor(fPos);
            const float2 fracUv = fPos - base;
            const float prevTol = is1P ? (0.015 * curZ + 0.004) : (0.04 * prevExpectedZ + 0.02);
            float4 hSum = 0.0;
            float wSum = 0.0;
            [unroll] for (int j = 0; j < 4; j++)
            {
                const int2 o = int2(j & 1, j >> 1);
                const int2 q = clamp(base + o, int2(0, 0), Size - 1);
                const float4 hq = NearHistIn.Load(int3(q, 0));
                if (hq.z == 0.0 || (hq.z < 0.0) != is1P || abs(abs(hq.z) - prevExpectedZ) > prevTol)
                    continue;
                const float bw = (o.x ? fracUv.x : 1.0 - fracUv.x) * (o.y ? fracUv.y : 1.0 - fracUv.y);
                hSum += hq * bw;
                wSum += bw;
            }
            if (wSum > 0.05)
            {
                const float4 prev = hSum / wSum;
                const float2 pad = (!is1P && prev.w >= 3.0) ? 0.012 : 0.0;
                const float2 cLo = max(0.0, m1 - (1.5 * sigma + pad));
                const float2 cHi = min(1.0, m1 + (1.5 * sigma + pad));
                const float2 prevClamped = clamp(prev.xy, cLo, cHi);
                const float fastAnimT = saturate((relMovePx - 2.5) / 10.0);
                const float maxLen = is1P ? 4.0 : lerp(12.0, 5.0, fastAnimT);
                histLen = min(prev.w + 1.0, maxLen);
                const float alpha = max(1.0 / histLen, is1P ? 0.30 : lerp(0.10, 0.25, fastAnimT));
                curOcc = lerp(prevClamped, raw.xy, lerp(1.0, alpha, histTrust));
            }
        }
    }

    const float2 outVar = max(localVar, histLen < 4.0 ? 0.04 : 0.0);
    NearHistOut[p] = float4(curOcc, raw.z, histLen);
    NearOutRG[p] = float4(curOcc, outVar);
}

[numthreads(8, 8, 1)]
void nearAtrous(uint3 id : SV_DispatchThreadID)
{
    const int2 p = (int2)id.xy;
    if (p.x >= Size.x || p.y >= Size.y)
        return;

    const uint packed = asuint(PrevParams.w);
    const bool finalPass = (packed & 2u) != 0u;
    const bool skipFilter = (packed & 4u) != 0u;
    const bool only1P = (packed & 16u) != 0u;
    const int stepSize = max((int)(packed >> 8), 1);

    const float signedZ = skipFilter ? NearRawIn.Load(int3(p, 0)).z : NearHistIn.Load(int3(p, 0)).z;
    if (signedZ == 0.0)
    {
        if (finalPass)
        {
            if (only1P)
            {
                NearSssOut[p] = NearBendIn.Load(int3(p, 0));
                return;
            }
            const float zW = WorldDist(p);
            float roof = 0.0;
            if (zW > 0.02 && zW < 120.0)
            {
                const float2 uv = (p + 0.5) * InvSize;
                const float3 P0 = ViewPos(uv, zW, WorldProj, Params.z, Params.w);
                const float4 P4 = float4(P0, 1.0);
                const float3 Pw = float3(dot(P4, ViewToWorldX), dot(P4, ViewToWorldY), dot(P4, ViewToWorldZ)) + float3(0.0, 0.0, 0.35);
                roof = EvalRoofMask(Pw);
            }
            const float bendSun = NearBendIn.Load(int3(p, 0)).r;
            const float localGtao = (zW > 0.02) ? EvalLocalGtao((p + 0.5) * InvSize, zW, false, 0.0) : 1.0;
            NearSssOut[p] = float4(bendSun, 0.0, roof, 0.5 + 0.5 * localGtao);
        }
        else
        {
            NearOutRG[p] = float4(0.0, 0.0, 0.0, 0.0);
        }
        return;
    }

    const bool is1P = signedZ < 0.0;
    const float curZ = abs(signedZ);
    const float4 center = NearRawIn.Load(int3(p, 0));
    float2 filteredOcc = center.xy;
    float2 filteredVar = skipFilter ? float2(0.0, 0.0) : center.zw;

    if (!skipFilter && !(is1P && stepSize > 1))
    {
        const float mark0 = is1P ? 0.0 : NearFoliage.Load(int3(p, 0));
        const bool isSkin0 = !is1P && (mark0 > 0.2 && mark0 < 0.4);
        const float2 varDenom = (is1P ? 1.0 : 1.5) * sqrt(max(center.zw, 1e-4)) + (is1P ? 0.035 : (isSkin0 ? 0.06 : 0.045));
        const float zScale = is1P ? (0.010 * curZ + 0.002) : (0.032 * curZ + 0.014);
        static const float kK[3] = {1.0 / 4.0, 1.0 / 2.0, 1.0 / 4.0};

        float2 occSum = center.xy * 0.25;
        float2 varSum = center.zw * (0.25 * 0.25);
        float2 wSum = 0.25;
        [unroll] for (int dy = -1; dy <= 1; dy++)
            [unroll] for (int dx = -1; dx <= 1; dx++)
            {
                if (dx == 0 && dy == 0)
                    continue;
                const int2 q = clamp(p + int2(dx, dy) * stepSize, int2(0, 0), Size - 1);
                const float zqSigned = NearHistIn.Load(int3(q, 0)).z;
                if (zqSigned == 0.0 || (zqSigned < 0.0) != is1P)
                    continue;
                const float mq = is1P ? 0.0 : NearFoliage.Load(int3(q, 0));
                const bool isSkinQ = !is1P && (mq > 0.2 && mq < 0.4);
                if (isSkinQ != isSkin0)
                    continue;
                const float zq = abs(zqSigned);
                const float wZ = exp(-abs(zq - curZ) / zScale);
                const float4 sq = NearRawIn.Load(int3(q, 0));
                const float kw = kK[dx + 1] * kK[dy + 1] * 4.0;
                const float2 wL = exp(-abs(sq.xy - center.xy) / varDenom);
                const float2 w = kw * wZ * wL;
                occSum += sq.xy * w;
                varSum += sq.zw * w * w;
                wSum += w;
            }
        filteredOcc = occSum / max(wSum, 1e-4);
        filteredVar = varSum / max(wSum * wSum, 1e-4);
    }

    if (finalPass)
    {
        const bool sunOn = LocalMeta.z > 0.5;
        const float4 baseSss = NearBendIn.Load(int3(p, 0));
        float outSun = baseSss.r;
        if (sunOn)
        {
            if (is1P)
            {
                outSun = filteredOcc.x;
            }
            else if (curZ < 6.5)
            {
                const float blend = smoothstep(4.0, 6.0, curZ);
                outSun = lerp(filteredOcc.x, outSun, blend);
            }
            outSun = saturate(outSun);
            if (outSun > 0.5 / 255.0 && outSun < 1.5 / 255.0)
                outSun = 0.0;
        }
        const float outLocal = LocalMeta.y > 0.5 ? saturate(filteredOcc.y) : 0.0;
        if (only1P)
        {
            NearSssOut[p] = float4(outSun, outLocal, baseSss.b, baseSss.a);
            return;
        }
        float roof = 0.0;
        if (is1P)
        {
            roof = EvalRoofMask(VoxRoofParams.xyz + float3(0.0, 0.0, 0.25));
        }
        else if (curZ < 120.0)
        {
            const float2 uv = (p + 0.5) * InvSize;
            const float3 P0 = ViewPos(uv, curZ, WorldProj, Params.z, Params.w);
            const float4 P4 = float4(P0, 1.0);
            const float3 Pw = float3(dot(P4, ViewToWorldX), dot(P4, ViewToWorldY), dot(P4, ViewToWorldZ)) + float3(0.0, 0.0, 0.35);
            roof = EvalRoofMask(Pw);
        }
        const float hw0 = is1P ? NearHwDepth.Load(int3(p, 0)) : 0.0;
        const float localGtao = EvalLocalGtao((p + 0.5) * InvSize, curZ, is1P, hw0);
        NearSssOut[p] = float4(outSun, outLocal, roof, 0.5 + 0.5 * localGtao);
    }
    else
    {
        NearOutRG[p] = float4(filteredOcc, filteredVar);
    }
}
)CRYMT"