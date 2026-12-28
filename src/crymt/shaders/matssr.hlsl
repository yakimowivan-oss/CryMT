// CryMT: screen-space reflections on the materials (Device::RunMatSsr), three passes before the scene's fog pass. The patched
// Illum / Metal pixel shaders write per pixel what their environment term added per unit of the cube's radiance (k, rgb; a:
// the cube level's roughness, lod / 6) and the reflection's direction (world, its length the light the engine shaded the
// environment by; w 1), into two targets the back end binds for opaque scene draws. trace: the ray is marched through the
// depth pyramid (the water's FFX_SSSR-style march, Settings.cpp kWaterEnvDecl); where it meets the scene, the previous
// frame's finished scene there times the hit's weight, and the weight (faded at the screen's borders, towards the march's
// end, where the surface is too rough, where the ray passes behind). resolve: both blurred together over a rough surface's
// lobe (no hard edge between hits and misses). ps: + k (scene - cube) x weight, added onto the scene. The cube is the
// materials' (GGX levels, D3D's layout), which holds 1 - exp(-0.5 x) of its radiance x as the game's LDR maps would: the
// scene is taken the same way (encScale; 0: as it is, as until 2026-11-25: 1.3 .. 3 times the cube's for the same light).
// A C++ raw string literal: D3D12Backend.cpp includes it as kMatSsrShader (tools\prof\shader_check.py compiles it).
R"CRYMT(
Texture2D<float4> reflK : register(t0);
Texture2D<float4> reflDir : register(t1);
Texture2D<float> hiz : register(t2);          // near / w, 7 levels, the nearest of 2x2; 0 or near / far: the sky
Texture2D<float4> frameTex : register(t3);    // CryMT's frame texture (16 x 1)
Texture2D<float4> prevScene : register(t4);   // the previous frame's finished scene
TextureCube<float4> cube : register(t5);      // the materials' cube
Texture2D<float4> blurScene : register(t6);   // the previous frame's scene halved level by level (RunSsrBlur), 6 levels
Texture2D<float4> hitTex : register(t7);      // resolve: trace's, ps: resolve's result (the scene x weight, weight)
Texture2D<float4> giTex : register(t8);       // full-size GI (a = giShare + 2 * flags) for cubemap specular occlusion
TextureCubeArray<float4> cubePool : register(t9); // 6-slot LRU Env Probe pool (slot 0 outdoor, 1..5 VisArea rooms)
Texture2D<float> distTex : register(t10);       // normalized hit distance from trace
Texture2D<float2> bendTex : register(t11);      // wind-bent vegetation screen motion
Texture2D<float4> histHitTex : register(t12);   // previous frame's SSR hit/weight
Texture2D<float4> histMetaTex : register(t13);  // previous frame's wP, oct(R), hitDist
TextureCube<float4> hdrCube : register(t14);    // linear HDR prefiltered cube for True PBR v2
TextureCubeArray<float4> hdrCubePool : register(t15); // linear HDR prefiltered pool for VisArea rooms
Texture2D<float4> camGiTex : register(t16);     // 8x1 camera/1P GI probe lobes (0 avg, 1..6 axes, 7 eyeRoof/visArea)
Texture2D<float4> voxSpecTex : register(t17);   // half-res voxel specular cone output (rgb radiance, a blocked; <0 invalid)
Texture3D<float4> voxGrid[4] : register(t18);   // voxel cascades L0..L3 (rgb premult at mips 1..4, a mean opacity)
Texture3D<float4> voxDir[4] : register(t22);    // per-axis opacity at grid mips 1..4 (mip-1)
Texture3D<float4> voxL1[4] : register(t26);     // L1 light direction (DIRLIGHT 1)
Texture3D<float3> voxSix[24] : register(t30);   // 6-directional radiance (level-major, DIRLIGHT 2)
RWTexture2D<float4> outHit : register(u0);
RWTexture2D<float> outDist : register(u1);
RWTexture2D<float4> outMeta : register(u2);
SamplerState pointClamp : register(s0);
SamplerState linearClamp : register(s1);
SamplerState linearWrap : register(s2);
cbuffer Constants : register(b0)
{
    float2 screenSize;
    float maxRough;    // no reflection from this roughness on (faded over 0.15 below it)
    float strength;    // times the replacement
    float debug;       // 1: where a hit was found, magenta (x confidence), the weapon's cyan
    float maxDistance; // metres: no rays from further pixels
    float nearestOnly; // 1: only the nearest objects (the weapon drawn after the main pass: the late pass)
    float weaponMode;  // the nearest objects: 0 none, 1 exact (on-screen directions only), 2 the screen as a probe
    float edgeFade;    // the hits fade over this share of the screen's height at its borders
    float encScale;    // the cube holds 1 - exp(-0.5 x encScale)
    float lightFree;   // B, 1: reflections of the scene's own brightness by the surface's reflectance (ps)
    float smoothing;   // 1: resolve blurs
    float encWorld;    // 1: the scene taken as the cube holds it (without B)
    float firstMode;   // the first-person view's stock materials: 0 the engine's way, the scene as on the screen; 1 the same, as
                       // the cube holds it; 2 as B; 3 as B, low reflectances lifted
    float skyScreen;   // 1: a ray that meets nothing takes the sky from the screen where its direction lands, if the screen shows
                       // the sky there (the skybox as drawn: clouds, sun, haze); else the cube
    float skyZ;        // the depth pyramid's value (near / w) at and below which a pixel is the sky (near / far, a little over)
    float4 boxH[4];    // ps, the box projection: a pixel's point from s = (u w, v w, w): its offset from the camera (world) is
                       // s.x boxH[0] + s.y boxH[1] + s.z boxH[2] + boxH[3] (xyz); w unused
    float4 ssrExtra;   // x: frameIdx, y: stochasticOn (trace/resolve), z: temporalHistValid, w: camSpeed (0..1)
    float4 ssrExtra2;  // x: bendScale (0 if no bendTex), y: gpuOpt tile early-outs (1/0)
};
cbuffer EnvPoolCb : register(b1)
{
    float4 envHeader;    // x: pool active (1/0), y: contact hardening (1/0), z: activeFwdSlot, w: unused
    float4 slotProbe[6]; // xyz: probeRelCam, w: slot kind (0 invalid, 1 outdoor, 2 room)
    float4 slotBox[6];   // xyz: boxRelCam, w: yaw
    float4 slotExt[6];   // xyz: halfExt, w: volume
    float4 voxGridMin[4]; // xyz: grid first cell for L0..L3, w: 1 valid
    float4 voxSpecCfg;    // x: L0 voxelSize, y: reach (0=off), z: dirMode (0/1/2), w: useDirOpacity
    float4 voxExtraCfg;   // x: envGround on, y: groundRelZ, z: voxW, w: voxH
};

// The box projection (Settings.cpp kEnvBoxDecl, CryMT_BoxProject; the cube's last level holds the camera room's box): the
// cube read in the direction fragLib read it, so the part the material took is the part taken away.
float3 BoxProjectHit(float3 R, float3 P, float3 B, float2 cs, float3 h, float3 C, float strength, float margin, out float wOut, out float tExitOut)
{
    const float3 r = normalize(R);
    float3 q = P - B;
    q.xy = float2(cs.x * q.x + cs.y * q.y, cs.x * q.y - cs.y * q.x);
    const float3 rb = float3(cs.x * r.x + cs.y * r.y, cs.x * r.y - cs.y * r.x, r.z);
    wOut = strength * saturate(1 - length(max(abs(q) - h, 0)) / max(margin, 0.01));
    const float3 sg = rb >= 0 ? float3(1, 1, 1) : float3(-1, -1, -1);
    const float3 tExit = (h - sg * q) / max(abs(rb), 1e-5);
    const float t = max(min(min(tExit.x, tExit.y), tExit.z), 0);
    tExitOut = t;
    const float3 d = normalize(P + r * t - C);
    return wOut > 0 ? normalize(lerp(r, d, wOut)) : R;
}

float3 BoxProject(float3 R, float3 P, float3 B, float2 cs, float3 h, float3 C, float strength, float margin)
{
    float wDummy, tDummy;
    return BoxProjectHit(R, P, B, cs, h, C, strength, margin, wDummy, tDummy);
}

void vs(uint id : SV_VertexID, out float4 pos : SV_Position)
{
    const float2 uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 F(int i)
{
    return frameTex.Load(int3(i, 0, 0));
}

// Where a point of this frame's screen (u w, v w, w, 1) was on the previous frame's; false off it.
bool PrevUv(float4 s, out float2 uv)
{
    const float w = dot(s, F(10));
    uv = float2(dot(s, F(8)), dot(s, F(9))) / max(w, 1e-7);
    return w > 0 && all(uv >= 0) && all(uv <= 1);
}

// A level's texture is the full size halved and rounded down, the march's cells are exactly 2^mip pixels: where a size is
// odd there is a part cell more than texels, and the last texel holds it (hizDown; the sampler clamps). Until 2026-11-25
// the cell was looked up by the fractional size: every cell of the levels from the odd one on read a neighbour, the march
// skipped or stopped early in bands (rings in the reflections at 2272x1228; 1920x1080 and 5120x1440 have odd levels too).
float HiZLoad(float2 mipPos, float mip, float2 mipRes)
{
    return hiz.SampleLevel(pointClamp, (floor(mipPos) + 0.5) / max(floor(mipRes), 1), mip);
}

// FFX_SSSR_HierarchicalRaymarch (as the water's).
float3 HiZMarch(float3 origin, float3 direction, out bool valid, out float stepFade)
{
    const float big = 3.402823466e+38;
    const float3 invDir = float3(direction.x != 0 ? 1 / direction.x : big, direction.y != 0 ? 1 / direction.y : big,
                                 direction.z != 0 ? 1 / direction.z : big);
    float mip = 0;
    float2 mipRes = screenSize;
    float2 mipResInv = 1 / mipRes;
    float2 uvOffset = 0.005 / screenSize;
    uvOffset.x = direction.x < 0 ? -uvOffset.x : uvOffset.x;
    uvOffset.y = direction.y < 0 ? -uvOffset.y : uvOffset.y;
    const float2 floorOffset = float2(direction.x < 0 ? 0 : 1, direction.y < 0 ? 0 : 1);
    float2 mipPos = mipRes * origin.xy;
    const float2 xyPlane = (floor(mipPos) + floorOffset) * mipResInv + uvOffset;
    const float2 t2 = xyPlane * invDir.xy - origin.xy * invDir.xy;
    float t = min(t2.x, t2.y);
    float3 pos = origin + t * direction;
    int i = 0;
    [loop] while (i < 96 && mip >= 0)
    {
        mipPos = mipRes * pos.xy;
        const float surfaceZ = HiZLoad(mipPos, mip, mipRes);
        const float3 planes = float3((floor(mipPos) + floorOffset) * mipResInv + uvOffset, surfaceZ);
        float3 tt = planes * invDir - origin * invDir;
        tt.z = direction.z < 0 ? tt.z : big;
        const float tMin = min(min(tt.x, tt.y), tt.z);
        const bool above = surfaceZ < pos.z;
        const bool skipped = asuint(tMin) != asuint(tt.z) && above;
        t = above ? tMin : t;
        pos = origin + t * direction;
        if (!(skipped && mip >= 6))
        {
            mip += skipped ? 1 : -1;
            mipRes *= skipped ? 0.5 : 2;
            mipResInv *= skipped ? 2 : 0.5;
        }
        i++;
    }
    valid = mip < 0;
    stepFade = 1 - smoothstep(72, 96, (float)i); // the march gave up at 96: faded before, no edge there
    return pos;
}

float2 IgnBlueNoise2(uint2 p, float frameIdx)
{
    const float2 off = frac(frameIdx * float2(0.754877666, 0.569840291));
    const float2 q = float2(p) + off * 64.0;
    const float a = frac(52.9829189 * frac(dot(q, float2(0.06711056, 0.00583715))));
    const float b = frac(52.9829189 * frac(dot(q + float2(17.0, 31.0), float2(0.06711056, 0.00583715))));
    return float2(a, b);
}

float2 PackOct(float3 n)
{
    n /= (abs(n.x) + abs(n.y) + abs(n.z) + 1e-6);
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return n.xy;
}

float3 UnpackOct(float2 e)
{
    float3 v = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0)
        v.xy = (1.0 - abs(v.yx)) * float2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
    return normalize(v);
}

float3 ReconstructPos(float2 uv, float w)
{
    const float3 s3 = float3(uv * w, w);
    return s3.x * boxH[0].xyz + s3.y * boxH[1].xyz + s3.z * boxH[2].xyz + boxH[3].xyz;
}

float3 GeoNormalFromHiZ(float2 uv, float nearZ)
{
    const float zC = hiz.SampleLevel(pointClamp, uv, 0);
    if (zC <= 0 || zC <= skyZ)
        return 0;
    const float wC = nearZ / zC;
    const float2 inv = 1.0 / screenSize;
    const float zL = hiz.SampleLevel(pointClamp, uv - float2(inv.x, 0), 0);
    const float zR = hiz.SampleLevel(pointClamp, uv + float2(inv.x, 0), 0);
    const float zU = hiz.SampleLevel(pointClamp, uv - float2(0, inv.y), 0);
    const float zD = hiz.SampleLevel(pointClamp, uv + float2(0, inv.y), 0);
    const float wL = zL > 0 ? nearZ / zL : 1e6;
    const float wR = zR > 0 ? nearZ / zR : 1e6;
    const float wU = zU > 0 ? nearZ / zU : 1e6;
    const float wD = zD > 0 ? nearZ / zD : 1e6;
    const bool pickR = abs(wR - wC) < abs(wL - wC);
    const bool pickD = abs(wD - wC) < abs(wU - wC);
    const float wX = pickR ? wR : wL;
    const float wY = pickD ? wD : wU;
    if (max(abs(wX - wC), abs(wY - wC)) > 0.25 * wC + 0.25)
        return 0;
    const float3 pC = ReconstructPos(uv, wC);
    const float3 pX = ReconstructPos(uv + float2(pickR ? inv.x : -inv.x, 0), wX);
    const float3 pY = ReconstructPos(uv + float2(0, pickD ? inv.y : -inv.y), wY);
    const float3 dx = pickR ? (pX - pC) : (pC - pX);
    const float3 dy = pickD ? (pY - pC) : (pC - pY);
    float3 n = cross(dx, dy);
    const float len2 = dot(n, n);
    if (len2 <= 1e-12)
        return 0;
    n *= rsqrt(len2);
    if (dot(n, -pC) < 0)
        n = -n;
    return n;
}

float SsrLuma(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float3 SsrToKaris(float3 c)
{
    return c / (1.0 + max(SsrLuma(c), 0.0));
}

float3 SsrFromKaris(float3 c)
{
    return c / max(1.0 - max(SsrLuma(c), 0.0), 0.02);
}

float3 SoftCompress(float3 c, float rough, bool truePbr)
{
    const float m = max(c.r, max(c.g, c.b));
    const float r2 = saturate(rough * 2.0);
    const float knee = truePbr ? lerp(6.0, 1.5, r2) : lerp(12.0, 2.5, r2);
    const float cap = truePbr ? lerp(16.0, 4.0, r2) : 64.0;
    if (m > knee)
    {
        const float ex = m - knee;
        c *= (knee + knee * ex / (ex + knee)) / m;
    }
    return min(c, cap);
}

// FFX_SSSR_ValidateHit (as the water's), with stricter thickness behind foreground objects & back-face rejection.
float HiZConfidence(float3 hit, float2 uv, float nearZ, float3 r)
{
    if (hit.x < 0 || hit.y < 0 || hit.x > 1 || hit.y > 1)
        return 0;
    const float2 m = abs(hit.xy - uv);
    if (m.x < 3 / screenSize.x && m.y < 3 / screenSize.y)
        return 0;
    const float surfaceZ = hiz.SampleLevel(pointClamp, hit.xy, 0);
    if (surfaceZ <= 0)
        return 0;
    const float wSurface = nearZ / surfaceZ, wHit = nearZ / max(hit.z, 1e-7);
    const float dz = wHit - wSurface;
    const float tol = dz < 0 ? (0.16 + 0.015 * wSurface) : (0.12 + 0.012 * wSurface);
    float confidence = 1 - smoothstep(0, tol, abs(dz));
    confidence *= confidence;
    const float3 hitN = GeoNormalFromHiZ(hit.xy, nearZ);
    if (dot(hitN, hitN) > 0.5)
        confidence *= smoothstep(0.40, 0.10, dot(r, hitN));
    const float2 fov = edgeFade * float2(screenSize.y / screenSize.x, 1);
    const float2 border = smoothstep(0, fov, hit.xy) * (1 - smoothstep(1 - fov, 1, hit.xy));
    return confidence * border.x * border.y;
}

// k and the roughness of a pixel; + 2 marks a physical .pbr material (legacy), + 4 marks True PBR v2 (linear HDR).
float4 LoadK(int3 p, out bool physical, out bool truePbr)
{
    if (reflDir.Load(p).w < -0.01)
    {
        physical = false;
        truePbr = false;
        return 0;
    }
    float4 kr = reflK.Load(p);
    truePbr = kr.a > 3.5;
    physical = kr.a > 1.5;
    kr.a -= truePbr ? 4.0 : (physical ? 2.0 : 0.0);
    return kr;
}

float4 LoadK(int3 p)
{
    bool physical, truePbr;
    return LoadK(p, physical, truePbr);
}

// The traced hit of this pixel: the scene there times its weight, the weight (0: the cube alone).
float4 Trace(int3 p, out float outDist)
{
    outDist = 1.0;
    bool physical, truePbr;
    const float4 kr = LoadK(p, physical, truePbr);
    if (max(kr.r, max(kr.g, kr.b)) <= 0)
        return 0;
    if (ssrExtra2.y > 0.5)
    {
        const float roughCap = truePbr ? min(maxRough, 0.50) : maxRough;
        if (kr.a >= roughCap)
            return 0;
    }
    const float4 rd = reflDir.Load(p);
    // w: how far the reflection leaves above the geometric surface (the material's CryMT_ReflAbove; 0 below it or not
    // written), + 2 for the nearest objects (the first-person weapon and hands, %_RT_NEAREST: their own depth range).
    const bool nearest = rd.w >= 1.5;
    const float above = nearest ? rd.w - 2 : rd.w;
    if (above <= 0 || (nearestOnly > 0.5 && !nearest))
        return 0;
    float fade;
    if (truePbr)
    {
        const float pbrMaxRough = min(maxRough, nearest ? 0.38 : 0.50);
        fade = pbrMaxRough > 1e-4 ? (1.0 - smoothstep(pbrMaxRough * 0.45, pbrMaxRough, kr.a)) : 0.0;
    }
    else
    {
        fade = saturate((maxRough - kr.a) / 0.15);
    }
    if (fade <= 0)
        return 0;
    float3 r = normalize(rd.xyz);
    const float nearZ = F(7).z;
    if (nearZ <= 0)
        return 0;
    const float2 uvP = (p.xy + 0.5) / screenSize;
    const float4 f0 = F(0), c0 = F(2), c1 = F(3), c3 = F(5);
    const float zP = nearest ? 0.0 : hiz.Load(p);
    const float wP = (!nearest && zP > 0) ? (nearZ / zP) : 0.0;
    // Moderate truncated GGX cone jitter when temporal accumulation is enabled (disabled for True PBR v2 to prevent 1-spp HDR boiling; uses blurScene mips + resolve).
    if (!truePbr && !nearest && zP > 0 && wP <= maxDistance && kr.a > 0.08 && ssrExtra.y > 0.5)
    {
        const float3 pCam = ReconstructPos(uvP, wP);
        const float3 V = normalize(-pCam);
        const float3 nSum = r + V;
        if (dot(nSum, nSum) > 1e-4)
        {
            const float3 N = normalize(nSum);
            const float3 up = abs(N.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
            const float3 tangent = normalize(cross(up, N));
            const float3 bitangent = cross(N, tangent);
            const float2 rnd = IgnBlueNoise2(uint2(p.xy), ssrExtra.x);
            const float u1 = rnd.x * 0.65;
            const float a2 = max(kr.a * kr.a, 1e-4);
            const float cosTheta = sqrt((1.0 - u1) / (1.0 + (a2 * a2 - 1.0) * u1));
            const float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
            float snPhi, csPhi;
            sincos(rnd.y * 6.2831853, snPhi, csPhi);
            const float3 Hggx = tangent * (sinTheta * csPhi) + bitangent * (sinTheta * snPhi) + N * cosTheta;
            const float3 rCand = reflect(-V, Hggx);
            const float3 nGeo = GeoNormalFromHiZ(uvP, nearZ);
            if (dot(rCand, N) > 0.05 && dot(rCand, c3.xyz) > -0.30 && (dot(nGeo, nGeo) < 0.5 || dot(rCand, nGeo) > 0.05))
                r = normalize(rCand);
        }
    }
    // The ray's direction as a homogeneous screen point (u w, v w, w) with the jitter.
    const float xR = dot(r, c0.xyz), yR = dot(r, c1.xyz), wR = dot(r, c3.xyz);
    const float3 Rh = float3(0.5 * xR + (0.5 + f0.x) * wR, -0.5 * yR + (0.5 + f0.y) * wR, wR);
    float confidence;
    float2 uvPrev;
    float distPx; // the hit's distance on the screen (pixels): the rough reflection's footprint grows with it
    float extraLod = 0;
    float camFade = 1.0;
    if (nearest)
    {
        // A weapon at the camera sees what the camera sees only for directions that actually land on screen.
        // Off-screen directions return 0 so they fall back to directional 1P macro occlusion / voxel cone / cube
        // instead of clamping bright open sky from the top screen border onto a shadowed gun barrel.
        if (weaponMode < 0.5 || wR <= 0.02)
            return 0;
        const float2 uvR = Rh.xy / Rh.z;
        if (any(uvR < 0) || any(uvR > 1))
            return 0;
        const float2 edge = smoothstep(0, 0.08, uvR) * (1 - smoothstep(0.92, 1, uvR));
        confidence = edge.x * edge.y;
        if (truePbr && weaponMode > 1.5)
            extraLod += kr.a * 4.0;
        if (confidence <= 0.02)
            return 0;
        const float zR = hiz.SampleLevel(pointClamp, uvR, 0);
        if (zR < 0)
            return 0;
        if (zR <= skyZ)
        {
            if (skyScreen < 0.5)
                return 0;
            outDist = 2.0; // sky hit at infinity: subject to macro / voxel occlusion in ps
        }
        else
        {
            if (nearZ / zR < 2.0)
                return 0;
            outDist = 0.35; // real on-screen geometry hit
        }
        if (!PrevUv(float4(uvR * Rh.z, Rh.z, 0), uvPrev))
            return 0;
        distPx = 0.25 * screenSize.y;
    }
    else
    {
        if (zP <= 0 || wP > maxDistance)
            return 0;
        camFade = smoothstep(-0.35, 0.15, wR);
        if (camFade <= 0.001)
            return 0;
        // Its far end where it stays in front.
        const float t0 = wR < 0 ? 0.5 * wP / -wR : wP;
        const float3 Eh = float3(uvP * wP, wP) + t0 * Rh;
        const float3 origin = float3(uvP, nearZ / wP);
        const float3 endPoint = float3(Eh.xy / Eh.z, nearZ / Eh.z);
        bool valid;
        float stepFade;
        const float3 hit = HiZMarch(origin, endPoint - origin, valid, stepFade);
        confidence = valid ? HiZConfidence(hit, uvP, nearZ, r) * stepFade : 0;
        if (confidence > 0)
        {
            const float wHit = nearZ / max(hit.z, 1e-7);
            if (!PrevUv(float4(hit.xy * wHit, wHit, 1), uvPrev))
                return 0;
            if (ssrExtra2.x > 0.0)
            {
                const float2 bend = bendTex.SampleLevel(pointClamp, hit.xy, 0).xy * ssrExtra2.x;
                if (all(abs(bend) < 0.1) && all(isfinite(bend)))
                    uvPrev = saturate(uvPrev + bend);
            }
            distPx = length((hit.xy - uvP) * screenSize);
            outDist = min(saturate(distPx / (0.15 * screenSize.y)), 0.95);
        }
        else
        {
            // Nothing met on the way (2026-11-28, the user's puddles: the sky in them was the cube's, 256 a face and blurred,
            // a flat colour): the direction's point at infinity on the screen; where the screen shows the sky there, the
            // sky as drawn (its clouds, the sun, the haze of the fog) from the previous frame, as a far hit (outDist = 2.0)
            // so macro/voxel occlusion in ps can still block it under canopies/DarkBox.
            if (skyScreen < 0.5 || wR <= 0.02)
                return 0;
            const float2 uvR = Rh.xy / Rh.z;
            if (any(uvR < 0) || any(uvR > 1))
                return 0;
            float2 uvSky = uvR;
            const float zSky0 = hiz.SampleLevel(pointClamp, uvR, 0);
            if (!(zSky0 >= 0 && zSky0 <= skyZ))
            {
                // Only step up across distant blockers; never pierce a close roof/canopy overhang right above the point.
                if (zSky0 < 0 || (zSky0 > 0 && nearZ / zSky0 <= max(wP * 1.25, 6.0)))
                    return 0;
                bool found = false;
                float up = 0.006;
                [loop] for (int s = 0; s < 10 && !found; s++)
                {
                    uvSky.y = uvR.y - up;
                    if (uvSky.y < 0)
                        break;
                    const float zSkyS = hiz.SampleLevel(pointClamp, uvSky, 0);
                    found = zSkyS >= 0 && zSkyS <= skyZ;
                    up *= 1.6;
                }
                if (!found)
                    return 0;
            }
            const float2 fov = edgeFade * float2(screenSize.y / screenSize.x, 1);
            const float2 border = smoothstep(0, fov, uvR) * (1 - smoothstep(1 - fov, 1, uvR));
            confidence = border.x * border.y;
            if (confidence <= 0.02 || !PrevUv(float4(uvSky * Rh.z, Rh.z, 0), uvPrev))
                return 0;
            distPx = length((uvR - uvP) * screenSize);
            outDist = 2.0;
        }
    }
    // Rough surfaces: the scene blurred as wide as the lobe's footprint at the hit (alpha = roughness^2 times the
    // distance; the halved levels from 1 on), sharp ones the scene itself.
    // Alpha of prevScene/blurScene carries the non-weapon mask (0 under previous frame's first-person view).
    const float footprint = max(kr.a * kr.a * distPx, 1);
    const float lod = log2(footprint) + extraLod;
    const float4 seen4 = lod < 1 ? prevScene.SampleLevel(linearClamp, uvPrev, 0)
                                 : blurScene.SampleLevel(linearClamp, uvPrev, min(lod - 1, 5));
    const float fpKeep = lod < 1 ? smoothstep(0.5, 0.98, seen4.a) : smoothstep(0.05, 0.5, seen4.a);
    if (fpKeep <= 0.01)
        return 0;
    float weight = confidence * fade * above * fpKeep * camFade;
    if (truePbr && lod > 5.0)
        weight *= saturate(1.0 - (lod - 5.0) * 0.45);
    if (weight <= 0)
        return 0;
    float3 seen = seen4.rgb;
    // No NaN, infinite or negative values; bright specular spikes softly compressed to prevent flickering.
    if (any(!(seen >= 0 && seen < 65504)))
        return 0;
    seen = SoftCompress(seen, kr.a, truePbr);
    // True PBR v2 resolves and accumulates in Karis-compressed space so bright neon/lamp spikes cannot blow up 3x3 variance clamp.
    if (truePbr)
        seen = SsrToKaris(seen);
    // The first-person view by its own setting (ps: its materials' low reflectance; the user, 2026-11-25).
    if (!truePbr && (nearest ? abs(firstMode - 1) < 0.5 && !(physical && lightFree > 0.5) : encWorld > 0.5 && lightFree < 0.5))
        seen = 1 - exp(-0.5 * encScale * seen);
    return float4(seen * weight, weight);
}

[numthreads(8, 8, 1)]
void trace(uint3 id : SV_DispatchThreadID)
{
    if (all(id.xy < (uint2)screenSize))
    {
        float hitDist = 1.0;
        outHit[id.xy] = Trace(int3(id.xy, 0), hitDist);
        outDist[id.xy] = hitDist;
    }
}

// The traced scene and weight of a rough surface blurred together over its lobe's footprint scaled by hit distance
// (contact hardening: sharp at base/contacts, wider in the distance), over pixels of the same surface.
groupshared uint g_resTileActive;
[numthreads(8, 8, 1)]
void resolve(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    const bool inBounds = all(id.xy < (uint2)screenSize);
    const int2 last = int2(screenSize) - 1;
    const int3 p = int3(min(int2(id.xy), last), 0);
    bool physical = false, truePbr = false;
    const float4 kr = inBounds ? LoadK(p, physical, truePbr) : 0;
    const float kMax = max(kr.r, max(kr.g, kr.b));

    if (ssrExtra2.y > 0.5)
    {
        if (smoothing < 0.5)
        {
            if (inBounds)
                outHit[id.xy] = hitTex.Load(p);
            return;
        }
        const float resolveRoughCap = maxRough + 0.1667;
        const bool activePx = inBounds && kMax > 0.0 && kr.a < resolveRoughCap;
        if (gi == 0u)
            g_resTileActive = 0u;
        GroupMemoryBarrierWithGroupSync();
        if (activePx)
            InterlockedOr(g_resTileActive, 1u);
        GroupMemoryBarrierWithGroupSync();
        if (g_resTileActive == 0u)
        {
            if (inBounds)
                outHit[id.xy] = 0;
            return;
        }
        if (!inBounds)
            return;
        if (!activePx)
        {
            outHit[id.xy] = 0;
            return;
        }
        const float traceRoughCap = truePbr ? min(maxRough, 0.50) : maxRough;
        const bool selfTraced = kr.a < traceRoughCap;
        const float4 h0 = selfTraced ? hitTex.Load(p) : 0;
        if (min(kr.a * kr.a * 0.12 * screenSize.y, 12.0) < 0.75)
        {
            outHit[id.xy] = h0;
            return;
        }
        float hitDist = selfTraced ? distTex.Load(p) : 1.0;
        if (h0.a <= 0)
        {
            hitDist = min(min(distTex.Load(int3(clamp(p.xy + int2(2, 0), 0, last), 0)),
                              distTex.Load(int3(clamp(p.xy - int2(2, 0), 0, last), 0))),
                          min(distTex.Load(int3(clamp(p.xy + int2(0, 2), 0, last), 0)),
                              distTex.Load(int3(clamp(p.xy - int2(0, 2), 0, last), 0))));
        }
        const float contactScale = lerp(0.15, 1.0, sqrt(saturate(hitDist)));
        const float radius = min(kr.a * kr.a * 0.12 * screenSize.y * contactScale, 12);
        if (radius < 0.75)
        {
            outHit[id.xy] = h0;
            return;
        }
        const int e = (int)ceil(radius);
        const float a0 = hitTex.Load(int3(clamp(p.xy + int2(e, 0), 0, last), 0)).a, a1 = hitTex.Load(int3(clamp(p.xy - int2(e, 0), 0, last), 0)).a;
        const float a2 = hitTex.Load(int3(clamp(p.xy + int2(0, e), 0, last), 0)).a, a3 = hitTex.Load(int3(clamp(p.xy - int2(0, e), 0, last), 0)).a;
        if (h0.a + a0 + a1 + a2 + a3 <= 0)
        {
            outHit[id.xy] = 0;
            return;
        }
        const float4 rd0 = reflDir.Load(p);
        const float3 r0 = normalize(rd0.xyz + 1e-6);
        const float nearZ = F(7).z;
        const bool nearest0 = rd0.w >= 1.5;
        const float w0 = nearZ / max(hiz.Load(p), 1e-7);
        const float rot = (!truePbr && ssrExtra.y > 0.5) ? IgnBlueNoise2(id.xy, ssrExtra.x).x * 6.2831853 : 0.0;
        float4 sum = h0;
        float weights = 1;
        [unroll] for (int i = 0; i < 10; i++)
        {
            const float d = sqrt((i + 0.5) / 10);
            float sn, cs;
            sincos(i * 2.39996323 + rot, sn, cs);
            const int3 q = int3(clamp(p.xy + int2(round(float2(cs, sn) * d * radius)), 0, last), 0);
            const float4 kq = LoadK(q);
            const float4 rq = reflDir.Load(q);
            if (max(kq.r, max(kq.g, kq.b)) <= 0 || (rq.w >= 1.5) != nearest0)
                continue;
            const float wq = nearZ / max(hiz.Load(q), 1e-7);
            float w = exp(-2 * d * d);
            w *= nearest0 ? 1 : exp(-abs(wq - w0) / (0.02 * w0 + 0.03));
            const float c = saturate(dot(r0, normalize(rq.xyz + 1e-6)));
            w *= c * c * c * c * c * c * c * c;
            w *= saturate(1 - abs(kq.a - kr.a) * 6);
            sum += hitTex.Load(q) * w;
            weights += w;
        }
        outHit[id.xy] = sum / weights;
        return;
    }

    if (!inBounds)
        return;
    const float4 h0 = hitTex.Load(p);
    float hitDist = distTex.Load(p);
    if (h0.a <= 0)
    {
        hitDist = min(min(distTex.Load(int3(clamp(p.xy + int2(2, 0), 0, last), 0)),
                          distTex.Load(int3(clamp(p.xy - int2(2, 0), 0, last), 0))),
                      min(distTex.Load(int3(clamp(p.xy + int2(0, 2), 0, last), 0)),
                          distTex.Load(int3(clamp(p.xy - int2(0, 2), 0, last), 0))));
    }
    const float contactScale = lerp(0.15, 1.0, sqrt(saturate(hitDist)));
    const float radius = min(kr.a * kr.a * 0.12 * screenSize.y * contactScale, 12);
    if (smoothing < 0.5 || radius < 0.75 || kMax <= 0)
    {
        outHit[id.xy] = h0;
        return;
    }
    const int e = (int)ceil(radius);
    // Nothing around, or all hits with full weight alike: nothing to smooth.
    const float a0 = hitTex.Load(int3(clamp(p.xy + int2(e, 0), 0, last), 0)).a, a1 = hitTex.Load(int3(clamp(p.xy - int2(e, 0), 0, last), 0)).a;
    const float a2 = hitTex.Load(int3(clamp(p.xy + int2(0, e), 0, last), 0)).a, a3 = hitTex.Load(int3(clamp(p.xy - int2(0, e), 0, last), 0)).a;
    if (h0.a + a0 + a1 + a2 + a3 <= 0)
    {
        outHit[id.xy] = 0;
        return;
    }
    const float4 rd0 = reflDir.Load(p);
    const float3 r0 = normalize(rd0.xyz + 1e-6);
    const float nearZ = F(7).z;
    const bool nearest0 = rd0.w >= 1.5;
    const float w0 = nearZ / max(hiz.Load(p), 1e-7);
    const float rot = (!truePbr && ssrExtra.y > 0.5) ? IgnBlueNoise2(id.xy, ssrExtra.x).x * 6.2831853 : 0.0;
    float4 sum = h0;
    float weights = 1;
    [unroll] for (int i = 0; i < 10; i++)
    {
        const float d = sqrt((i + 0.5) / 10);
        float sn, cs;
        sincos(i * 2.39996323 + rot, sn, cs);
        const int3 q = int3(clamp(p.xy + int2(round(float2(cs, sn) * d * radius)), 0, last), 0);
        const float4 kq = LoadK(q);
        const float4 rq = reflDir.Load(q);
        if (max(kq.r, max(kq.g, kq.b)) <= 0 || (rq.w >= 1.5) != nearest0)
            continue;
        const float wq = nearZ / max(hiz.Load(q), 1e-7);
        float w = exp(-2 * d * d);
        w *= nearest0 ? 1 : exp(-abs(wq - w0) / (0.02 * w0 + 0.03));
        const float c = saturate(dot(r0, normalize(rq.xyz + 1e-6)));
        w *= c * c * c * c * c * c * c * c;
        w *= saturate(1 - abs(kq.a - kr.a) * 6);
        sum += hitTex.Load(q) * w;
        weights += w;
    }
    outHit[id.xy] = sum / weights;
}

// Temporal accumulation of world SSR hits/weights with 3x3 depth-weighted variance clamp and camera-cut reset.
groupshared float4 g_tempHit[10][10];
groupshared uint g_tempTileFlags;
[numthreads(8, 8, 1)]
void temporal(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    const bool inBounds = all(id.xy < (uint2)screenSize);
    const int2 last = int2(screenSize) - 1;
    const int3 p = int3(min(int2(id.xy), last), 0);
    const float4 kr = inBounds ? LoadK(p) : 0;
    const float kMax = max(kr.r, max(kr.g, kr.b));

    if (ssrExtra2.y > 0.5)
    {
        if (gi == 0u)
            g_tempTileFlags = 0u;
        GroupMemoryBarrierWithGroupSync();
        if (inBounds && kMax > 0.0)
            InterlockedOr(g_tempTileFlags, 1u);
        GroupMemoryBarrierWithGroupSync();
        // Cooperative 10x10 hitTex load + non-zero hit detection (skipped on empty tiles; sync stays at top-level uniform control flow).
        const bool hasReflTile = (g_tempTileFlags & 1u) != 0u;
        if (hasReflTile)
        {
            const int2 tBase = int2(gid.xy) * 8 - 1;
            uint hitBit = 0u;
            {
                const int ly0 = (int)(gi / 10u);
                const int lx0 = (int)(gi % 10u);
                const float4 hv0 = hitTex.Load(int3(clamp(tBase + int2(lx0, ly0), 0, last), 0));
                g_tempHit[ly0][lx0] = hv0;
                if (any(hv0 != 0.0))
                    hitBit = 4u;
            }
            if (gi < 36u)
            {
                const uint hIdx = gi + 64u;
                const int ly1 = (int)(hIdx / 10u);
                const int lx1 = (int)(hIdx % 10u);
                const float4 hv1 = hitTex.Load(int3(clamp(tBase + int2(lx1, ly1), 0, last), 0));
                g_tempHit[ly1][lx1] = hv1;
                if (any(hv1 != 0.0))
                    hitBit = 4u;
            }
            if (hitBit != 0u)
                InterlockedOr(g_tempTileFlags, 4u);
        }
        GroupMemoryBarrierWithGroupSync();
        if (!inBounds)
            return;
        // Early-out #1: empty tile (no reflective pixels in the 8x8 block).
        if (!hasReflTile)
        {
            outMeta[id.xy] = 0;
            outHit[id.xy] = 0;
            return;
        }
        const int tx = (int)(gi & 7u);
        const int ty = (int)(gi >> 3u);
        const float4 cur = g_tempHit[ty + 1][tx + 1];
        if (kMax <= 0.0)
        {
            outMeta[id.xy] = 0;
            outHit[id.xy] = cur;
            return;
        }
        const float4 rd = reflDir.Load(p);
        const float zP = hiz.Load(p);
        const float nearZ = F(7).z;
        const float wP = (zP > 0 && nearZ > 0) ? (nearZ / zP) : 0.0;
        const float3 r0 = normalize(rd.xyz + 1e-6);
        const float curDist = distTex.Load(p);
        const float4 curMeta = float4(wP, PackOct(r0), curDist);
        outMeta[id.xy] = curMeta;
        if (ssrExtra.z < 0.5 || rd.w >= 1.5 || wP <= 0)
        {
            outHit[id.xy] = cur;
            return;
        }
        // Early-out #2: zero hits across the entire 10x10 neighborhood (clamped history is identically 0).
        if ((g_tempTileFlags & 4u) == 0u)
        {
            if (kr.a < maxRough + 0.1667)
            {
                const float2 uvP0 = (float2(id.xy) + 0.5) / screenSize;
                const float4 s0 = float4(uvP0 * wP, wP, 1.0);
                float2 prevUv0;
                if (PrevUv(s0, prevUv0))
                {
                    const float4 histHit0 = histHitTex.SampleLevel(linearClamp, prevUv0, 0);
                    if (histHit0.a > 1e-4 && all(isfinite(histHit0)))
                    {
                        const float prevW0 = dot(s0, F(10));
                        const float4 histMeta0 = histMetaTex.SampleLevel(pointClamp, prevUv0, 0);
                        if (histMeta0.x > 0 && abs(prevW0 - histMeta0.x) < 0.03 * prevW0 + 0.05 &&
                            dot(r0, UnpackOct(histMeta0.yz)) > 0.90)
                            outMeta[id.xy] = float4(wP, PackOct(r0), histMeta0.w);
                    }
                }
            }
            outHit[id.xy] = 0;
            return;
        }
        const float2 uvP = (float2(id.xy) + 0.5) / screenSize;
        const float4 s = float4(uvP * wP, wP, 1.0);
        float2 prevUv;
        if (!PrevUv(s, prevUv))
        {
            outHit[id.xy] = cur;
            return;
        }
        const float prevW = dot(s, F(10));
        const float4 histHit = histHitTex.SampleLevel(linearClamp, prevUv, 0);
        const float4 histMeta = histMetaTex.SampleLevel(pointClamp, prevUv, 0);
        const bool sameKind = (cur.a <= 1e-4) || (histHit.a <= 1e-4) || ((curDist > 1.5) == (histMeta.w > 1.5));
        const bool validHist = histMeta.x > 0 && sameKind && abs(prevW - histMeta.x) < 0.03 * prevW + 0.05 &&
                               dot(r0, UnpackOct(histMeta.yz)) > 0.90 && all(isfinite(histHit));
        if (!validHist)
        {
            outHit[id.xy] = cur;
            return;
        }
        if (cur.a <= 1e-4 && histHit.a > 1e-4)
            outMeta[id.xy] = float4(wP, PackOct(r0), histMeta.w);
        float4 m1 = 0, m2 = 0, bmin = 1e9, bmax = -1e9;
        float wSum = 0;
        [unroll] for (int y = -1; y <= 1; y++)
            [unroll] for (int x = -1; x <= 1; x++)
            {
                float dw = 1.0;
                if (x != 0 || y != 0)
                {
                    const int3 q = int3(clamp(p.xy + int2(x, y), 0, last), 0);
                    const float zq = hiz.Load(q);
                    const float wq = (zq > 0 && nearZ > 0) ? (nearZ / zq) : 0.0;
                    dw = wq > 0 ? exp(-abs(wq - wP) / (0.04 * wP + 0.05)) : 0.0;
                }
                const float4 v = g_tempHit[ty + 1 + y][tx + 1 + x];
                m1 += v * dw;
                m2 += v * v * dw;
                if (dw > 0.2)
                {
                    bmin = min(bmin, v);
                    bmax = max(bmax, v);
                }
                wSum += dw;
            }
        const float4 mean = m1 / max(wSum, 1e-4);
        const float4 sigma = sqrt(max(m2 / max(wSum, 1e-4) - mean * mean, 0.0));
        const float gamma = lerp(1.15, 1.65, saturate(kr.a * 2.0));
        const float4 lo = max(bmin, mean - gamma * sigma);
        const float4 hi = min(bmax, mean + gamma * sigma);
        const float4 clampedHist = clamp(histHit, lo, hi);
        float hyst = lerp(0.88, 0.55, saturate(ssrExtra.w));
        hyst *= lerp(0.70, 1.0, saturate(kr.a * 10.0));
        outHit[id.xy] = lerp(cur, clampedHist, hyst);
        return;
    }

    if (!inBounds)
        return;
    const float4 cur = hitTex.Load(p);
    const float4 rd = reflDir.Load(p);
    const float zP = hiz.Load(p);
    const float nearZ = F(7).z;
    const float wP = (zP > 0 && nearZ > 0) ? (nearZ / zP) : 0.0;
    const float3 r0 = normalize(rd.xyz + 1e-6);
    const float curDist = distTex.Load(p);
    const float4 curMeta = float4(wP, PackOct(r0), curDist);
    outMeta[id.xy] = curMeta;
    if (ssrExtra.z < 0.5 || rd.w >= 1.5 || wP <= 0 || kMax <= 0)
    {
        outHit[id.xy] = cur;
        return;
    }
    const float2 uvP = (float2(id.xy) + 0.5) / screenSize;
    const float4 s = float4(uvP * wP, wP, 1.0);
    float2 prevUv;
    if (!PrevUv(s, prevUv))
    {
        outHit[id.xy] = cur;
        return;
    }
    const float prevW = dot(s, F(10));
    const float4 histHit = histHitTex.SampleLevel(linearClamp, prevUv, 0);
    const float4 histMeta = histMetaTex.SampleLevel(pointClamp, prevUv, 0);
    const bool sameKind = (cur.a <= 1e-4) || (histHit.a <= 1e-4) || ((curDist > 1.5) == (histMeta.w > 1.5));
    const bool validHist = histMeta.x > 0 && sameKind && abs(prevW - histMeta.x) < 0.03 * prevW + 0.05 &&
                           dot(r0, UnpackOct(histMeta.yz)) > 0.90 && all(isfinite(histHit));
    if (!validHist)
    {
        outHit[id.xy] = cur;
        return;
    }
    if (cur.a <= 1e-4 && histHit.a > 1e-4)
        outMeta[id.xy] = float4(wP, PackOct(r0), histMeta.w);
    float4 m1 = 0, m2 = 0, bmin = 1e9, bmax = -1e9;
    float wSum = 0;
    [unroll] for (int y = -1; y <= 1; y++)
        [unroll] for (int x = -1; x <= 1; x++)
        {
            const int3 q = int3(clamp(p.xy + int2(x, y), 0, last), 0);
            const float zq = hiz.Load(q);
            const float wq = (zq > 0 && nearZ > 0) ? (nearZ / zq) : 0.0;
            const float dw = (x == 0 && y == 0) ? 1.0 : (wq > 0 ? exp(-abs(wq - wP) / (0.04 * wP + 0.05)) : 0.0);
            const float4 v = hitTex.Load(q);
            m1 += v * dw;
            m2 += v * v * dw;
            if (dw > 0.2)
            {
                bmin = min(bmin, v);
                bmax = max(bmax, v);
            }
            wSum += dw;
        }
    const float4 mean = m1 / max(wSum, 1e-4);
    const float4 sigma = sqrt(max(m2 / max(wSum, 1e-4) - mean * mean, 0.0));
    const float gamma = lerp(1.15, 1.65, saturate(kr.a * 2.0));
    const float4 lo = max(bmin, mean - gamma * sigma);
    const float4 hi = min(bmax, mean + gamma * sigma);
    const float4 clampedHist = clamp(histHit, lo, hi);
    float hyst = lerp(0.88, 0.55, saturate(ssrExtra.w));
    hyst *= lerp(0.70, 1.0, saturate(kr.a * 10.0));
    outHit[id.xy] = lerp(cur, clampedHist, hyst);
}

// Deterministic half-res Voxel Specular Cone Tracing (Crassin 2011) across toroidal cascades L0..L3.
// Uses minimum cone aperture & minimum mip filtering (minMipCol >= 1.65 on mirrors) so missed SSR rays on
// smooth chrome/plastic never reveal blocky 25 cm voxel facets.
bool SpecInGrid(int level, float3 X, float radius, float3 eye)
{
    if (voxGridMin[level].w < 0.5)
        return false;
    const float vs = voxSpecCfg.x * (float)(1 << level);
    const float n = 128.0;
    const float3 g = level == 0 ? voxGridMin[0].xyz : floor(eye / vs) - n * 0.5;
    return all(X - radius > (g + 3.0) * vs) && all(X + radius < (g + n - 3.0) * vs);
}

float SpecEdgeCells(int level, float3 X, float radius, float3 eye)
{
    const float vs = voxSpecCfg.x * (float)(1 << level);
    const float n = 128.0;
    const float3 g = level == 0 ? voxGridMin[0].xyz : floor(eye / vs) - n * 0.5;
    const float3 lo = (X - radius) / vs - (g + 3.0);
    const float3 hi = (g + n - 3.0) - (X + radius) / vs;
    return min(min(lo.x, min(lo.y, lo.z)), min(hi.x, min(hi.y, hi.z)));
}

float SpecCascadeWeight(int level, float3 X, float radius, float3 eye)
{
    const float scale = (float)(1 << level);
    const float3 ad = abs(X - eye);
    const float3 ad2 = ad * ad;
    const float dSuper = sqrt(sqrt(dot(ad2, ad2)));
    const float rOuter = max(15.2 * scale - radius, 10.5 * scale);
    const float rInner = min(12.0 * scale, rOuter - 0.5 * scale);
    const float wRad = 1.0 - smoothstep(rInner, rOuter, dSuper);
    const float wBox = saturate(SpecEdgeCells(level, X, radius, eye) / 3.0);
    return min(wRad, wBox);
}

float SpecLocalVoxelSize(float3 Pw, float3 eye)
{
    const float vs0 = voxSpecCfg.x;
    int lvl = 0;
    [unroll] for (int k = 0; k < 3; k++)
        if (lvl == k && (!SpecInGrid(k, Pw, 0.0, eye) || SpecCascadeWeight(k, Pw, 0.0, eye) <= 1e-4))
            lvl++;
    float lvs = vs0 * exp2((float)lvl);
    if (lvl < 3)
        lvs = lerp(lvs * 2.0, lvs, SpecCascadeWeight(lvl, Pw, 0.0, eye));
    return lvs;
}

float4 SpecSampleGrid(int level, float3 X, float mip)
{
    const float3 uvw = X / (voxSpecCfg.x * (float)(1 << level) * 128.0);
    [forcecase] switch (level)
    {
    case 0: return voxGrid[0].SampleLevel(linearWrap, uvw, mip);
    case 1: return voxGrid[1].SampleLevel(linearWrap, uvw, mip);
    case 2: return voxGrid[2].SampleLevel(linearWrap, uvw, mip);
    default: return voxGrid[3].SampleLevel(linearWrap, uvw, mip);
    }
}

float3 SpecSampleDir(int level, float3 X, float mip)
{
    const float3 uvw = X / (voxSpecCfg.x * (float)(1 << level) * 128.0);
    const float dm = max(mip - 1.0, 0.0);
    [forcecase] switch (level)
    {
    case 0: return voxDir[0].SampleLevel(linearWrap, uvw, dm).xyz;
    case 1: return voxDir[1].SampleLevel(linearWrap, uvw, dm).xyz;
    case 2: return voxDir[2].SampleLevel(linearWrap, uvw, dm).xyz;
    default: return voxDir[3].SampleLevel(linearWrap, uvw, dm).xyz;
    }
}

float3 SpecSampleL1(int level, float3 X, float mip)
{
    const float3 uvw = X / (voxSpecCfg.x * (float)(1 << level) * 128.0);
    [forcecase] switch (level)
    {
    case 0: return voxL1[0].SampleLevel(linearWrap, uvw, mip).xyz;
    case 1: return voxL1[1].SampleLevel(linearWrap, uvw, mip).xyz;
    case 2: return voxL1[2].SampleLevel(linearWrap, uvw, mip).xyz;
    default: return voxL1[3].SampleLevel(linearWrap, uvw, mip).xyz;
    }
}

float3 SpecSampleSix(int level, int face, float3 X, float mip)
{
    const float3 uvw = X / (voxSpecCfg.x * (float)(1 << level) * 128.0);
    [forcecase] switch (level * 6 + face)
    {
    case 0: return voxSix[0].SampleLevel(linearWrap, uvw, mip);
    case 1: return voxSix[1].SampleLevel(linearWrap, uvw, mip);
    case 2: return voxSix[2].SampleLevel(linearWrap, uvw, mip);
    case 3: return voxSix[3].SampleLevel(linearWrap, uvw, mip);
    case 4: return voxSix[4].SampleLevel(linearWrap, uvw, mip);
    case 5: return voxSix[5].SampleLevel(linearWrap, uvw, mip);
    case 6: return voxSix[6].SampleLevel(linearWrap, uvw, mip);
    case 7: return voxSix[7].SampleLevel(linearWrap, uvw, mip);
    case 8: return voxSix[8].SampleLevel(linearWrap, uvw, mip);
    case 9: return voxSix[9].SampleLevel(linearWrap, uvw, mip);
    case 10: return voxSix[10].SampleLevel(linearWrap, uvw, mip);
    case 11: return voxSix[11].SampleLevel(linearWrap, uvw, mip);
    case 12: return voxSix[12].SampleLevel(linearWrap, uvw, mip);
    case 13: return voxSix[13].SampleLevel(linearWrap, uvw, mip);
    case 14: return voxSix[14].SampleLevel(linearWrap, uvw, mip);
    case 15: return voxSix[15].SampleLevel(linearWrap, uvw, mip);
    case 16: return voxSix[16].SampleLevel(linearWrap, uvw, mip);
    case 17: return voxSix[17].SampleLevel(linearWrap, uvw, mip);
    case 18: return voxSix[18].SampleLevel(linearWrap, uvw, mip);
    case 19: return voxSix[19].SampleLevel(linearWrap, uvw, mip);
    case 20: return voxSix[20].SampleLevel(linearWrap, uvw, mip);
    case 21: return voxSix[21].SampleLevel(linearWrap, uvw, mip);
    case 22: return voxSix[22].SampleLevel(linearWrap, uvw, mip);
    default: return voxSix[23].SampleLevel(linearWrap, uvw, mip);
    }
}

float3 SpecSixToward(int level, float3 X, float mip, float3 dir)
{
    const float3 w2 = dir * dir;
    return w2.x * SpecSampleSix(level, dir.x > 0 ? 1 : 0, X, mip) +
           w2.y * SpecSampleSix(level, dir.y > 0 ? 3 : 2, X, mip) +
           w2.z * SpecSampleSix(level, dir.z > 0 ? 5 : 4, X, mip);
}

float4 SpecConeTrace(float3 O, float3 dir, float rough, float start, float reach, bool surface, float3 Ps, float3 Ns, float3 eye)
{
    const float vs = voxSpecCfg.x;
    const float halfTan = max(rough * 0.75, 0.13);
    const float minMip = 1.25;
    const float dirMode = voxSpecCfg.z;
    const bool useDir = voxSpecCfg.w > 0.5;
    const float3 d2 = dir * dir;
    float3 light = 0.0;
    float blocked = 0.0;
    float d = start;
    [loop] for (int i = 0; i < 32 && blocked < 0.97 && d < reach; i++)
    {
        const float diam = max(2.0 * d * halfTan, 2.2 * vs);
        const float3 X = O + dir * d;
        const float lod = log2(diam / vs);
        int level = 0;
        [loop] while (level < 3 && (lod - level > 4.0 || !SpecInGrid(level, X, diam * 0.5, eye) ||
                                    SpecCascadeWeight(level, X, diam * 0.5, eye) <= 1e-4))
            level++;
        if (!SpecInGrid(level, X, diam * 0.5, eye))
            break;
        const float edge = (level < 3 && SpecInGrid(level + 1, X, diam * 0.5, eye))
            ? SpecCascadeWeight(level, X, diam * 0.5, eye) : 1.0;
        const float mip = clamp(lod - level, minMip, 4.0);
        const float mip1 = clamp(lod - level - 1.0, minMip, 4.0);
        float cellSize = vs * exp2((float)level + mip);
        if (edge < 1.0)
            cellSize = lerp(vs * exp2((float)(level + 1) + mip1), cellSize, edge);

        float4 gCur = SpecSampleGrid(level, X, mip);
        if (edge < 1.0)
            gCur = lerp(SpecSampleGrid(level + 1, X, mip1), gCur, edge);
        float va = gCur.a;
        if (useDir)
        {
            float3 dOp = SpecSampleDir(level, X, mip);
            if (edge < 1.0)
                dOp = lerp(SpecSampleDir(level + 1, X, mip1), dOp, edge);
            if (surface)
            {
                const float h = dot(X - Ps, Ns);
                const float selfNorm = (1.0 - saturate((h - 0.15 * cellSize) / (0.60 * cellSize))) * saturate((cellSize - 0.50) / 0.65);
                const float3 n2 = Ns * Ns;
                dOp *= (1.0 - selfNorm * lerp(0.55, 1.0, n2));
            }
            va = dot(d2, dOp);
        }

        float3 cRad = gCur.rgb;
        if (dirMode > 1.5)
        {
            cRad = SpecSixToward(level, X, mip, dir);
            if (edge < 1.0)
                cRad = lerp(SpecSixToward(level + 1, X, mip1, dir), cRad, edge);
        }
        else if (dirMode > 0.5)
        {
            float3 gl = SpecSampleL1(level, X, mip);
            if (edge < 1.0)
                gl = lerp(SpecSampleL1(level + 1, X, mip1), gl, edge);
            cRad *= max(1.0 - dot(gl, dir), 0.0);
        }

        const float baseStep = diam * 0.50;
        const float step = max(diam, cellSize) * 0.36;
        float alphaRaw = saturate(va);
        if (alphaRaw > 1e-4)
        {
            const float ext = -log(max(1.0 - min(alphaRaw, 0.995), 1e-3)) / max(baseStep, 1e-4);
            alphaRaw = 1.0 - exp(-ext * step);
        }
        const float planeClear = surface
            ? saturate((dot(X - Ps, Ns) - 0.35 * cellSize) / max(0.65 * cellSize, 0.15))
            : 1.0;
        const float meanA = max(gCur.a, 0.0);
        const float edgeFade = smoothstep(0.005, 0.05, meanA);
        const float alphaStep = saturate(alphaRaw * planeClear * edgeFade);
        const float3 surfRad = cRad * (edgeFade / max(meanA, 0.05));
        light += (1.0 - blocked) * alphaStep * min(surfRad, 16.0);
        blocked += (1.0 - blocked) * alphaStep;
        d += step;
    }
    return float4(light, saturate(blocked));
}

[numthreads(8, 8, 1)]
void voxSpec(uint3 id : SV_DispatchThreadID)
{
    const uint vw = (uint)voxExtraCfg.z;
    const uint vh = (uint)voxExtraCfg.w;
    if (id.x >= vw || id.y >= vh)
        return;
    const int2 fullLim = int2(screenSize) - 1;
    const int2 baseP = int2(id.xy) * 2;
    int3 pick = int3(-1, -1, 0);
    int pickSub = 0;
    float bestScore = -1.0;
    [unroll] for (int oy = 0; oy < 2; oy++)
        [unroll] for (int ox = 0; ox < 2; ox++)
        {
            const int3 q = int3(min(baseP + int2(ox, oy), fullLim), 0);
            bool physQ, tpQ;
            const float4 kq = LoadK(q, physQ, tpQ);
            const float km = max(kq.r, max(kq.g, kq.b));
            if (km <= 0.0)
                continue;
            const float4 rq = reflDir.Load(q);
            const bool isF = rq.w >= 1.5;
            const float above = isF ? (rq.w - 2.0) : rq.w;
            if (above <= 0.0 || (nearestOnly > 0.5 && !isF))
                continue;
            const float score = km + (isF ? 0.5 : 0.0);
            if (score > bestScore)
            {
                bestScore = score;
                pick = q;
                pickSub = oy * 2 + ox;
            }
        }
    if (pick.x < 0 || voxSpecCfg.y <= 0.5)
    {
        outHit[id.xy] = float4(0, 0, 0, -1);
        return;
    }
    bool physP, tpP;
    const float4 kr = LoadK(pick, physP, tpP);
    const float4 rd = reflDir.Load(pick);
    const bool first = rd.w >= 1.5;
    const float rough = saturate(kr.a);
    const float4 h = hitTex.Load(pick);
    const float metaDist = ssrExtra.z > 0.5 ? histMetaTex.Load(pick).w : distTex.Load(pick);
    const bool isGeomHit = metaDist <= 1.5;
    if (isGeomHit && h.a * min(strength, 1.0) >= 0.97)
    {
        outHit[id.xy] = float4(0, 0, 0, -1);
        return;
    }
    const float nearZ = F(7).z;
    const float zP = first ? 0.0 : hiz.Load(pick);
    if (!first && (zP <= 0.0 || nearZ <= 0.0))
    {
        outHit[id.xy] = float4(0, 0, 0, -1);
        return;
    }
    const float3 eye = float3(boxH[0].w, boxH[1].w, boxH[2].w);
    const float3 R = normalize(rd.xyz + 1e-6);
    float3 H = 0.0;
    if (!first)
    {
        const float wP = nearZ / zP;
        const float3 s3 = float3((pick.xy + 0.5) / screenSize * wP, wP);
        H = s3.x * boxH[0].xyz + s3.y * boxH[1].xyz + s3.z * boxH[2].xyz + boxH[3].xyz;
        if (envHeader.x > 0.5)
        {
            [unroll] for (int s = 1; s < 6; s++)
            {
                if (slotProbe[s].w < 1.5)
                    continue;
                float rw = 0.0, rt = 0.0;
                const float2 cs = float2(cos(slotBox[s].w), sin(slotBox[s].w));
                BoxProjectHit(rd.xyz, H, slotBox[s].xyz, cs, slotExt[s].xyz, slotProbe[s].xyz, 1.0, 1.0, rw, rt);
                if (rw >= 0.98)
                {
                    outHit[id.xy] = float4(0, 0, 0, -1);
                    return;
                }
            }
        }
    }
    else if (envHeader.x > 0.5)
    {
        [unroll] for (int s = 1; s < 6; s++)
        {
            if (slotProbe[s].w < 1.5)
                continue;
            float rw = 0.0, rt = 0.0;
            const float2 cs = float2(cos(slotBox[s].w), sin(slotBox[s].w));
            BoxProjectHit(rd.xyz, 0.0, slotBox[s].xyz, cs, slotExt[s].xyz, slotProbe[s].xyz, 1.0, 1.0, rw, rt);
            if (rw >= 0.98)
            {
                outHit[id.xy] = float4(0, 0, 0, -1);
                return;
            }
        }
    }
    float3 Ps, O, Ns;
    float start;
    bool surface;
    if (first)
    {
        const float2 uvp = (pick.xy + 0.5) / screenSize;
        const float3 sDir = normalize(uvp.x * boxH[0].xyz + uvp.y * boxH[1].xyz + boxH[2].xyz + 1e-6);
        Ps = eye + sDir * 0.35;
        O = Ps;
        Ns = R;
        start = max(1.8 * voxSpecCfg.x, 0.45);
        surface = false;
    }
    else
    {
        Ps = eye + H;
        const float3 V = dot(H, H) > 1e-8 ? normalize(-H) : -R;
        Ns = dot(R + V, R + V) > 1e-5 ? normalize(R + V) : R;
        const float lvs = SpecLocalVoxelSize(Ps, eye);
        O = Ps + Ns * (1.20 * lvs);
        start = 1.45 * lvs;
        surface = true;
    }
    const float4 vc = SpecConeTrace(O, R, rough, start, voxSpecCfg.y, surface, Ps, Ns, eye);
    outHit[id.xy] = float4(vc.rgb, (float)pickSub * 2.0 + saturate(vc.a));
}

// 4-tap depth/direction-aware bilateral upsample from half-res voxSpecTex.
bool SampleVoxSpec(int3 p, float3 rNorm, float wP, bool first, float rough, out float3 outRadG, out float outBlocked)
{
    outRadG = 0.0;
    outBlocked = 0.0;
    if (voxSpecCfg.y <= 0.5)
        return false;
    const int2 vMax = int2((int)voxExtraCfg.z - 1, (int)voxExtraCfg.w - 1);
    const float2 vc = (float2(p.xy) + 0.5) * 0.5 - 0.5;
    const int2 v0 = clamp((int2)floor(vc), 0, vMax);
    const float2 vf = saturate(vc - float2(v0));
    const float nearZ = F(7).z;
    const int2 fullLim = int2(screenSize) - 1;
    const float dirPow = lerp(24.0, 4.0, saturate(rough * 2.5));
    float3 sumRgb = 0.0;
    float sumA = 0.0;
    float sumW = 0.0;
    float3 bestRgb = 0.0;
    float bestA = 0.0;
    float bestSim = -1.0;
    [unroll] for (int oy = 0; oy < 2; oy++)
        [unroll] for (int ox = 0; ox < 2; ox++)
        {
            const int2 vq = min(v0 + int2(ox, oy), vMax);
            const float4 vs = voxSpecTex.Load(int3(vq, 0));
            if (vs.a < 0.0)
                continue;
            const int subIdx = clamp((int)floor(vs.a * 0.5 + 0.25), 0, 3);
            const float tapBlocked = saturate(vs.a - (float)subIdx * 2.0);
            const int2 fq = min(vq * 2 + int2(subIdx & 1, subIdx >> 1), fullLim);
            const float3 rq = normalize(reflDir.Load(int3(fq, 0)).xyz + 1e-6);
            const float dSim = saturate(dot(rNorm, rq));
            const float wBil = (ox ? vf.x : (1.0 - vf.x)) * (oy ? vf.y : (1.0 - vf.y));
            float w = wBil * pow(dSim, dirPow);
            if (!first && wP > 0.0 && nearZ > 0.0)
            {
                const float zq = hiz.Load(int3(fq, 0));
                if (zq > 0.0)
                    w *= exp(-abs(nearZ / zq - wP) / (0.04 * wP + 0.08));
                else
                    w *= 0.05;
            }
            if (dSim > bestSim)
            {
                bestSim = dSim;
                bestRgb = vs.rgb;
                bestA = tapBlocked;
            }
            sumRgb += vs.rgb * w;
            sumA += tapBlocked * w;
            sumW += w;
        }
    if (sumW > 1e-4)
    {
        outRadG = max(sumRgb / sumW, 0.0);
        outBlocked = saturate(sumA / sumW);
        return true;
    }
    if (bestSim >= 0.0)
    {
        outRadG = max(bestRgb, 0.0);
        outBlocked = saturate(bestA);
        return true;
    }
    return false;
}

float3 OutdoorGroundDir(float3 rDir, float3 H, float3 cProbe)
{
    if (voxExtraCfg.x < 0.5)
        return rDir;
    const float3 r = normalize(rDir);
    if (r.z >= -1e-3)
        return rDir;
    const float hP = H.z - voxExtraCfg.y;
    if (hP <= 0.05 || hP >= 40.0)
        return rDir;
    const float wG = smoothstep(0.0, -0.06, r.z);
    const float tG = min(hP / (-r.z), 250.0);
    return normalize(lerp(r, normalize(H + r * tG - cProbe), wG));
}

// Macro sky visibility (separate from forward-pass micro Lagarde AO):
// - World (!first): local GI occlusion share & bounce from giTex.
// - 1P weapon (first): directional 6-axis camera GI probe (camGiTex texels 1..6) + eye roof cover (texel 7.x).
void EvalMacroSky(int3 p, float3 rDir, float rough, bool first, float specOccMode, out float outSkyVis, out float3 outGiBounceG)
{
    outSkyVis = 1.0;
    outGiBounceG = 0.0;
    if (specOccMode < 0.5)
        return;
    float rawOcc = 0.0;
    float3 giRgb = 0.0;
    bool haveGi = false;
    if (first)
    {
        uint cw = 0, ch = 0;
        camGiTex.GetDimensions(cw, ch);
        if (cw >= 8)
        {
            const float3 r = normalize(rDir);
            const float3 w2 = r * r;
            const float4 camAxis = w2.x * camGiTex.Load(int3(r.x >= 0 ? 1 : 2, 0, 0)) +
                                   w2.y * camGiTex.Load(int3(r.y >= 0 ? 3 : 4, 0, 0)) +
                                   w2.z * camGiTex.Load(int3(r.z >= 0 ? 5 : 6, 0, 0));
            const float4 camAvg = camGiTex.Load(int3(0, 0, 0));
            const float4 camMix = lerp(camAvg, camAxis, 0.75);
            const float eyeRoof = saturate(camGiTex.Load(int3(7, 0, 0)).x);
            rawOcc = max(saturate(camMix.a), eyeRoof * saturate(0.35 + 0.65 * r.z));
            giRgb = max(camMix.rgb, 0.0);
            haveGi = true;
        }
    }
    if (!haveGi)
    {
        const int3 gp = (p.x == 0 && p.y == 0) ? int3(1, 0, 0) : p;
        const float4 gi4 = giTex.Load(gp);
        const float giFlags = floor(gi4.w * 0.5);
        if (giFlags > 0.5)
        {
            rawOcc = saturate(gi4.w - 2.0 * giFlags);
            giRgb = max(gi4.rgb, 0.0);
            haveGi = true;
        }
    }
    if (!haveGi)
        return;
    const float effOcc = smoothstep(0.14, 0.92, rawOcc);
    const float expPow = lerp(1.35, 1.0, rough) * (specOccMode > 1.5 ? 1.5 : 1.0);
    outSkyVis = pow(max(1.0 - effOcc, 0.0), expPow);
    outGiBounceG = giRgb;
}

float4 ps(float4 position : SV_Position) : SV_Target
{
    const int3 p = int3(position.xy, 0);
    bool physical, truePbr;
    const float4 kr = LoadK(p, physical, truePbr);
    const float kMax = max(kr.r, max(kr.g, kr.b));
    if (debug > 1.5)
    {
        // Why the nearest objects' pixels take no reflection: red no reflection data (k 0), orange too rough, blue the
        // ray below the geometric surface, yellow it points back, green it would be taken.
        const float4 rd = reflDir.Load(p);
        if (rd.w < 1.5)
            return 0;
        float3 c = float3(0, 1, 0);
        const float3 rr = normalize(rd.xyz);
        if (kMax <= 0)
            c = float3(1, 0, 0);
        else if (kr.a >= maxRough)
            c = float3(1, 0.5, 0);
        else if (rd.w - 2 <= 0)
            c = float3(0, 0, 1);
        else if (dot(rr, F(5).xyz) <= 0.02)
            c = float3(1, 1, 0);
        return float4(c * 0.5, 0);
    }
    if (kMax <= 0)
        return 0;
    const float4 h = hitTex.Load(p);
    if (h.a <= 0 && !truePbr && lightFree < 0.5 && firstMode < 1.5 && envHeader.x < 0.5)
        return 0;
    const float4 rd = reflDir.Load(p);
    if (debug > 0.5) // the weapon's hits cyan, the world's magenta
        return float4((rd.w >= 1.5 ? float3(0, 1, 1) : float3(1, 0, 1)) * h.a * strength, 0);
    float3 cubeDir = rd.xyz;
    // The box projection's data in the alpha of the cube's last two levels (Settings.cpp kEnvBoxDecl): read where fragLib read.
    const float m = cube.SampleLevel(linearClamp, float3(1, 0, 0), 16).a;
    const float L = floor(-m);
    const float boxStrength = (-m - L) / 0.99;
    const float zP = hiz.Load(p);
    float3 H = 0; // world offset from camera
    if (rd.w < 1.5 && zP > 0)
    {
        const float wP = F(7).z / zP;
        const float3 s3 = float3((p.xy + 0.5) / screenSize * wP, wP);
        H = s3.x * boxH[0].xyz + s3.y * boxH[1].xyz + s3.z * boxH[2].xyz + boxH[3].xyz;
    }
    if (m < -7.5 && boxStrength >= 0.002)
    {
        const float yaw = cube.SampleLevel(linearClamp, float3(-1, 0, 0), 16).a;
        const float3 bHalf = float3(cube.SampleLevel(linearClamp, float3(0, 1, 0), 16).a, cube.SampleLevel(linearClamp, float3(0, -1, 0), 16).a,
                                    cube.SampleLevel(linearClamp, float3(0, 0, 1), 16).a);
        const float3 B = float3(cube.SampleLevel(linearClamp, float3(1, 0.5, 0.5), L - 1).a, cube.SampleLevel(linearClamp, float3(1, 0.5, -0.5), L - 1).a,
                                cube.SampleLevel(linearClamp, float3(1, -0.5, 0.5), L - 1).a);
        const float cMark = cube.SampleLevel(linearClamp, float3(-1, -0.5, -0.5), L - 1).a;
        const float3 C = cMark < -7.5 ? float3(cube.SampleLevel(linearClamp, float3(-1, 0.5, 0.5), L - 1).a,
                                               cube.SampleLevel(linearClamp, float3(-1, 0.5, -0.5), L - 1).a,
                                               cube.SampleLevel(linearClamp, float3(-1, -0.5, 0.5), L - 1).a) : 0;
        cubeDir = BoxProject(rd.xyz, H, B, float2(cos(yaw), sin(yaw)), bHalf, C, saturate(boxStrength), 1);
    }
    const float3 cubeFwd = max(cube.SampleLevel(linearClamp, cubeDir, kr.a * 6).rgb, 0);
    // Lagarde & de Rousiers 2014 specular occlusion for cubemap fallback only (does not dim direct sun/lamp highlights).
    const float specOccMode = boxH[3].w;
    const bool first = rd.w >= 1.5;
    float specOcc = 1.0;
    const float rough = saturate(kr.a);
    const float metaDist = ssrExtra.z > 0.5 ? histMetaTex.Load(p).w : distTex.Load(p);
    const bool isSkyHit = metaDist > 1.5;
    const float sClamp = min(strength, 1.0);
    const float wGeom = isSkyHit ? 0.0 : saturate(h.a * sClamp);
    const float wSky = isSkyHit ? saturate(h.a * sClamp) : 0.0;
    float skyVis = 1.0;
    float3 giBounceG = 0.0;
    EvalMacroSky(p, rd.xyz, rough, first, specOccMode, skyVis, giBounceG);
    const float3 rNorm = normalize(rd.xyz + 1e-6);
    const float wPNow = (!first && zP > 0 && F(7).z > 0) ? (F(7).z / zP) : 0.0;
    float3 voxRadG = 0.0;
    float voxBlocked = 0.0;
    const bool hasVox = SampleVoxSpec(p, rNorm, wPNow, first, rough, voxRadG, voxBlocked);
    // On smooth mirrors/gloss (rough < 0.14..0.34), voxel mips (~0.6..0.9 m) lack angular resolution to form a mirror image:
    // 1) If 1-px screen-space Hi-Z ray confirmed unoccluded open sky (wSky), suppress lateral voxel mip dilation halo around on-screen silhouettes.
    // 2) Above horizon (skyHemi, R.z > 0), use the voxel cone strictly as smooth directional sky occlusion (roofs/walls/DarkBox/canopies off-screen)
    //    filled by smooth GI bounce; below horizon (R.z <= 0), keep crisp hdrCube ground attenuated only by smooth macro skyVis (0 raymarch rings).
    // 3) Ramp full 3D voxel color radiance (voxRadG) in smoothly with roughness (wVoxCol = smoothstep(0.14, 0.34, rough)).
    const float skyClear = wSky * (1.0 - smoothstep(0.06, 0.28, rough));
    const float wVoxCol = smoothstep(0.14, 0.34, rough);
    const float skyHemi = smoothstep(0.0, 0.10, rNorm.z);
    const float effOcc = (hasVox ? lerp(smoothstep(0.08, 0.78, voxBlocked), voxBlocked, wVoxCol) : 0.0) * (1.0 - skyClear);
    const float3 effVoxRadG = voxRadG * (1.0 - skyClear);
    const float hemiVis = hasVox ? lerp(1.0, skyVis, smoothstep(0.20, 0.68, rough)) : skyVis;
    const float T_vox = 1.0 - effOcc;
    const float3 outDir = (!first && envHeader.x > 0.5 && slotProbe[0].w > 0.5)
        ? OutdoorGroundDir(rd.xyz, H, slotProbe[0].xyz)
        : OutdoorGroundDir(rd.xyz, H, 0.0);
    const float3 fallbackDir = (envHeader.x < 0.5 && m < -7.5 && boxStrength >= 0.002) ? cubeDir : outDir;
    float3 cubeTarget = cubeFwd;
    float roomWeight = 0.0;
    int bestRoom = -1;
    float bestW = 0.0;
    float3 bestDir = rd.xyz;
    float roomTargetLod = rough * 6.0;
    if (envHeader.x > 0.5 && (first || zP > 0))
    {
        float bestVol = 1e30;
        float bestT = 10.0;
        [unroll] for (int s = 1; s < 6; s++)
        {
            if (slotProbe[s].w < 1.5)
                continue;
            float w = 0.0, tExit = 0.0;
            const float2 cs = float2(cos(slotBox[s].w), sin(slotBox[s].w));
            const float3 d = BoxProjectHit(rd.xyz, H, slotBox[s].xyz, cs, slotExt[s].xyz, slotProbe[s].xyz, 1.0, 1.0, w, tExit);
            if (w > 0.01 && slotExt[s].w < bestVol)
            {
                bestVol = slotExt[s].w;
                bestRoom = s;
                bestW = w;
                bestT = tExit;
                bestDir = d;
            }
        }
        const float3 baseCol = slotProbe[0].w > 0.5 ? max(cubePool.SampleLevel(linearClamp, float4(outDir, 0.0), rough * 6.0).rgb, 0) : cubeFwd;
        if (bestRoom > 0)
        {
            if (envHeader.y > 0.5)
            {
                const float3 he = slotExt[bestRoom].xyz;
                const float roomScale = max(min(he.x, min(he.y, he.z)) * 2.0, 1.0);
                const float contactRough = rough * clamp(sqrt(max(bestT, 0.02) / roomScale), 0.35, 1.25);
                roomTargetLod = lerp(roomTargetLod, contactRough * 6.0, bestW);
            }
            const float3 roomCol = max(cubePool.SampleLevel(linearClamp, float4(bestDir, (float)bestRoom), roomTargetLod).rgb, 0);
            cubeTarget = lerp(baseCol, roomCol, bestW);
            roomWeight = bestW;
        }
        else
            cubeTarget = baseCol;
    }
    if (truePbr)
    {
        // True PBR v2: forward pass already multiplied env cube by BRDF * microSpecOcc * horiz (stored in kr.rgb) and used linear HDR hdrCube.
        // Hybrid outdoor chain: near geom SSR -> voxel specular cone (parallax + directional sky occlusion) -> skyScreen / hdrCube.
        const float3 cubeFwdHDR = max(hdrCube.SampleLevel(linearClamp, cubeDir, rough * 6.0).rgb, 0);
        const float3 baseCubeHDR = (!first && envHeader.x > 0.5 && slotProbe[0].w > 0.5)
            ? max(hdrCubePool.SampleLevel(linearClamp, float4(outDir, 0.0), rough * 6.0).rgb, 0)
            : max(hdrCube.SampleLevel(linearClamp, fallbackDir, rough * 6.0).rgb, 0);
        const float3 ssrVal = h.a > 1e-4 ? SsrFromKaris(h.rgb / h.a) : 0.0;
        const float3 outdoorInfLin = lerp(pow(baseCubeHDR, 2.2), pow(max(ssrVal, 0.0), 2.2), wSky);
        const float3 giBounceLin = pow(max(giBounceG, 0.0), 2.2);
        const float3 fullVoxLin = pow(effVoxRadG, 2.2) + T_vox * (outdoorInfLin * hemiVis + giBounceLin * (1.0 - hemiVis) * 0.45);
        const float3 mirrorSkyLin = T_vox * outdoorInfLin + effOcc * (giBounceLin * 0.45);
        const float3 mirrorGndLin = outdoorInfLin * skyVis + giBounceLin * (1.0 - skyVis) * 0.35;
        const float3 mirrorLin = lerp(mirrorGndLin, mirrorSkyLin, skyHemi);
        const float3 outdoorOccLin = hasVox
            ? lerp(mirrorLin, fullVoxLin, wVoxCol)
            : (outdoorInfLin * skyVis + giBounceLin * (1.0 - skyVis) * 0.45);
        float3 farLin = outdoorOccLin;
        if (envHeader.x > 0.5 && bestRoom > 0)
        {
            const float3 roomHDR = max(hdrCubePool.SampleLevel(linearClamp, float4(bestDir, (float)bestRoom), roomTargetLod).rgb, 0);
            farLin = lerp(outdoorOccLin, pow(roomHDR, 2.2), bestW);
        }
        const float3 finalLin = lerp(farLin, pow(max(ssrVal, 0.0), 2.2), wGeom);
        const float3 desired = kr.rgb * pow(max(finalLin, 0.0), 1.0 / 2.2);
        return float4(max(desired - kr.rgb * cubeFwdHDR, -kr.rgb * cubeFwdHDR), 0);
    }
    if (specOccMode > 0.5)
        specOcc = lerp(skyVis, 1.0, roomWeight);
    // Never more taken away than the cube's part added (k cube): the pixel cannot go below what it was without it.
    // So without B, and for the first-person view's stock materials unless its setting (firstMode) says B: their reflectance
    // (SCAR 1.1 %, the suit 1.6 % at x4; a dielectric has 4 %) shows only by the engine's light factor (6 in the sun).
    // Physical ones (a .pbr companion: imported weapons) take B with it.
    const bool asB = first && !physical ? firstMode > 1.5 : lightFree > 0.5;
    if (!asB)
    {
        const float3 targetCube = envHeader.x > 0.5 ? cubeTarget : max(cube.SampleLevel(linearClamp, fallbackDir, rough * 6.0).rgb, 0);
        const float3 ssrVal0 = h.a > 1e-4 ? h.rgb / h.a : 0.0;
        const float3 outdoorInf0 = lerp(targetCube, ssrVal0, wSky);
        const float3 voxCube0 = 1.0 - exp(-0.5 * max(encScale, 0.01) * effVoxRadG);
        const float3 giCube0 = 1.0 - exp(-0.5 * max(encScale, 0.01) * giBounceG * 0.45);
        const float3 fullVox0 = voxCube0 + T_vox * outdoorInf0 * hemiVis;
        const float3 mirrorSky0 = T_vox * outdoorInf0 + effOcc * giCube0;
        const float3 mirrorGnd0 = outdoorInf0 * specOcc;
        const float3 outdoorOcc0 = hasVox ? lerp(lerp(mirrorGnd0, mirrorSky0, skyHemi), fullVox0, wVoxCol) : (outdoorInf0 * specOcc);
        const float3 far0 = bestRoom > 0 ? lerp(outdoorOcc0, targetCube, bestW) : outdoorOcc0;
        const float3 final0 = lerp(far0, ssrVal0, wGeom);
        return float4(max((final0 - cubeFwd) * kr.rgb, -kr.rgb * cubeFwd), 0);
    }
    // B: the engine's reflection is its LDR cube x the light on the surface x the reflectance: up to 4 x the reflectance in
    // the sun, next to nothing in the dark. In its place the scene's own brightness (the hits, the cube brought back to it)
    // x the reflectance (k / the light, which the direction's length carries; at most 1). The cube is brighter than the
    // scene indoors (no shadows, no GI in it): there, where the light is under 1, it stays dimmed by it.
    const float light = length(rd.xyz);
    float3 reflectance = min(kr.rgb / max(light, 0.0156), 1);
    float dark = min(light, 1);
    if (first && !physical && firstMode > 2.5)
    {
        // Lifted along a curve that leaves the high ones alone (0.011 -> 0.057, 0.03 -> 0.12, 0.1 -> 0.19, 0.3 -> 0.31).
        const float m = max(reflectance.r, max(reflectance.g, reflectance.b));
        reflectance = min(reflectance * (1 + 5 * exp(-m / 0.06)), 1);
        dark *= dark;
    }
    const float3 cubeScene = -2 * log(max(1 - cubeTarget, 0.004)) / max(encScale, 0.01);
    const float3 ssrValB = h.a > 1e-4 ? h.rgb / h.a : 0.0;
    const float3 outdoorInfB = lerp(cubeScene * dark, ssrValB, wSky);
    const float3 fullVoxB = effVoxRadG + T_vox * outdoorInfB * hemiVis;
    const float3 mirrorSkyB = T_vox * outdoorInfB + effOcc * (giBounceG * 0.45);
    const float3 mirrorGndB = outdoorInfB * specOcc;
    const float3 outdoorOccB = hasVox ? lerp(lerp(mirrorGndB, mirrorSkyB, skyHemi), fullVoxB, wVoxCol) : (outdoorInfB * specOcc);
    const float3 farB = bestRoom > 0 ? lerp(outdoorOccB, cubeScene * dark, bestW) : outdoorOccB;
    const float3 all = reflectance * lerp(farB, ssrValB, wGeom);
    return float4(max(all - kr.rgb * cubeFwd, -kr.rgb * cubeFwd), 0);
}
)CRYMT"
