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
RWTexture2D<float4> outHit : register(u0);
RWTexture2D<float> outDist : register(u1);
RWTexture2D<float4> outMeta : register(u2);
SamplerState pointClamp : register(s0);
SamplerState linearClamp : register(s1);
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
    float4 ssrExtra2;  // x: bendScale (0 if no bendTex)
};
cbuffer EnvPoolCb : register(b1)
{
    float4 envHeader;    // x: pool active (1/0), y: contact hardening (1/0), z: activeFwdSlot, w: unused
    float4 slotProbe[6]; // xyz: probeRelCam, w: slot kind (0 invalid, 1 outdoor, 2 room)
    float4 slotBox[6];   // xyz: boxRelCam, w: yaw
    float4 slotExt[6];   // xyz: halfExt, w: volume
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
[numthreads(8, 8, 1)]
void resolve(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)screenSize))
        return;
    const int3 p = int3(id.xy, 0);
    const float4 h0 = hitTex.Load(p);
    bool physical, truePbr;
    const float4 kr = LoadK(p, physical, truePbr);
    const int2 last = int2(screenSize) - 1;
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
    if (smoothing < 0.5 || radius < 0.75 || max(kr.r, max(kr.g, kr.b)) <= 0)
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
[numthreads(8, 8, 1)]
void temporal(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)screenSize))
        return;
    const int3 p = int3(id.xy, 0);
    const float4 cur = hitTex.Load(p);
    const float4 kr = LoadK(p);
    const float4 rd = reflDir.Load(p);
    const float zP = hiz.Load(p);
    const float nearZ = F(7).z;
    const float wP = (zP > 0 && nearZ > 0) ? (nearZ / zP) : 0.0;
    const float3 r0 = normalize(rd.xyz + 1e-6);
    const float curDist = distTex.Load(p);
    const float4 curMeta = float4(wP, PackOct(r0), curDist);
    outMeta[id.xy] = curMeta;
    if (ssrExtra.z < 0.5 || rd.w >= 1.5 || wP <= 0 || max(kr.r, max(kr.g, kr.b)) <= 0)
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
    const int2 last = int2(screenSize) - 1;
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
        const float3 baseCol = slotProbe[0].w > 0.5 ? max(cubePool.SampleLevel(linearClamp, float4(rd.xyz, 0.0), rough * 6.0).rgb, 0) : cubeFwd;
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
        // Apply macro sky occlusion to BOTH outdoor hdrCube AND skyScreen (outDist = 2.0) before compositing room probe and near geom SSR.
        const float3 cubeFwdHDR = max(hdrCube.SampleLevel(linearClamp, cubeDir, rough * 6.0).rgb, 0);
        const float3 baseCubeHDR = (!first && envHeader.x > 0.5 && slotProbe[0].w > 0.5)
            ? max(hdrCubePool.SampleLevel(linearClamp, float4(rd.xyz, 0.0), rough * 6.0).rgb, 0) : cubeFwdHDR;
        const float3 ssrVal = h.a > 1e-4 ? SsrFromKaris(h.rgb / h.a) : 0.0;
        const float3 outdoorInfLin = lerp(pow(baseCubeHDR, 2.2), pow(max(ssrVal, 0.0), 2.2), wSky);
        const float3 outdoorOccLin = outdoorInfLin * skyVis + pow(max(giBounceG, 0.0), 2.2) * (1.0 - skyVis) * 0.45;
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
        const float3 targetCube = envHeader.x > 0.5 ? cubeTarget : cubeFwd;
        const float3 ssrVal0 = h.a > 1e-4 ? h.rgb / h.a : 0.0;
        const float3 outdoorInf0 = lerp(targetCube, ssrVal0, wSky) * specOcc;
        const float3 far0 = bestRoom > 0 ? lerp(outdoorInf0, targetCube, bestW) : outdoorInf0;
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
    const float3 outdoorInfB = lerp(cubeScene * dark, ssrValB, wSky) * specOcc;
    const float3 farB = bestRoom > 0 ? lerp(outdoorInfB, cubeScene * dark, bestW) : outdoorInfB;
    const float3 all = reflectance * lerp(farB, ssrValB, wGeom);
    return float4(max(all - kr.rgb * cubeFwd, -kr.rgb * cubeFwd), 0);
}
)CRYMT"
