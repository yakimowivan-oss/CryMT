// CryMT: screen-space reflections on the materials (Device::RunMatSsr), a full-screen pass added onto the scene before the
// fog pass. The patched Illum / Metal pixel shaders write per pixel what their environment term added per unit of the
// cube's radiance (k, rgb; a: the cube level's roughness, lod / 6) and the reflection's direction (world; w 1), into two
// targets the back end binds for opaque scene draws. Here the ray is marched through the depth pyramid (the water's
// FFX_SSSR-style march, Settings.cpp kWaterEnvDecl) and where it meets the scene the previous frame's finished scene
// there replaces the cube: + k (scene - cube) x confidence. The cube is the materials' (HDR, GGX levels, D3D's layout).
// A C++ raw string literal: D3D12Backend.cpp includes it as kMatSsrShader (tools\prof\shader_check.py compiles it).
R"CRYMT(
Texture2D<float4> reflK : register(t0);
Texture2D<float4> reflDir : register(t1);
Texture2D<float> hiz : register(t2);          // near / w, 7 levels, the nearest of 2x2; 0 or near / far: the sky
Texture2D<float4> frameTex : register(t3);    // CryMT's frame texture (16 x 1)
Texture2D<float4> prevScene : register(t4);   // the previous frame's finished scene
TextureCube<float4> cube : register(t5);      // the materials' cube
Texture2D<float4> blurScene : register(t6);   // the previous frame's scene halved level by level (RunSsrBlur), 6 levels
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
};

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

float HiZLoad(float2 mipPos, float mip, float2 mipRes)
{
    return hiz.SampleLevel(pointClamp, (floor(mipPos) + 0.5) / mipRes, mip);
}

// FFX_SSSR_HierarchicalRaymarch (as the water's).
float3 HiZMarch(float3 origin, float3 direction, out bool valid)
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
    return pos;
}

// FFX_SSSR_ValidateHit (as the water's).
float HiZConfidence(float3 hit, float2 uv, float nearZ)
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
    float confidence = 1 - smoothstep(0, 0.3 + 0.02 * wSurface, abs(wHit - wSurface));
    confidence *= confidence;
    const float2 fov = 0.05 * float2(screenSize.y / screenSize.x, 1);
    const float2 border = smoothstep(0, fov, hit.xy) * (1 - smoothstep(1 - fov, 1, hit.xy));
    return confidence * border.x * border.y;
}

float4 ps(float4 position : SV_Position) : SV_Target
{
    const int3 p = int3(position.xy, 0);
    const float4 kr = reflK.Load(p);
    const float fade = saturate((maxRough - kr.a) / 0.15);
    if ((max(kr.r, max(kr.g, kr.b)) <= 0 || fade <= 0) && debug < 1.5)
        return 0;
    const float4 rd = reflDir.Load(p);
    if (debug > 1.5)
    {
        // Why the nearest objects' pixels take no reflection: red no reflection data (k 0), orange too rough, blue the
        // ray below the geometric surface, yellow it points back, green it would be taken.
        if (rd.w < 1.5)
            return 0;
        float3 c = float3(0, 1, 0);
        const float3 rr = normalize(rd.xyz);
        if (max(kr.r, max(kr.g, kr.b)) <= 0)
            c = float3(1, 0, 0);
        else if (fade <= 0)
            c = float3(1, 0.5, 0);
        else if (rd.w - 2 <= 0)
            c = float3(0, 0, 1);
        else if (dot(rr, F(5).xyz) <= 0.02)
            c = float3(1, 1, 0);
        return float4(c * 0.5, 0);
    }
    // w: how far the reflection leaves above the geometric surface (the material's CryMT_ReflAbove; 0 below it or not
    // written), + 2 for the nearest objects (the first-person weapon and hands, %_RT_NEAREST: their own depth range).
    const bool nearest = rd.w >= 1.5;
    const float above = nearest ? rd.w - 2 : rd.w;
    if (above <= 0 || (nearestOnly > 0.5 && !nearest))
        return 0;
    const float3 r = normalize(rd.xyz);
    const float nearZ = F(7).z;
    if (nearZ <= 0)
        return 0;
    const float2 uvP = position.xy / screenSize;
    const float4 f0 = F(0), c0 = F(2), c1 = F(3), c3 = F(5);
    // The ray's direction as a homogeneous screen point (u w, v w, w) with the jitter.
    const float xR = dot(r, c0.xyz), yR = dot(r, c1.xyz), wR = dot(r, c3.xyz);
    const float3 Rh = float3(0.5 * xR + (0.5 + f0.x) * wR, -0.5 * yR + (0.5 + f0.y) * wR, wR);
    float confidence;
    float2 uvPrev;
    float distPx; // the hit's distance on the screen (pixels): the rough reflection's footprint grows with it
    float extraLod = 0;
    if (nearest)
    {
        // A weapon at the camera sees what the camera sees in that direction (the parallax of a few decimetres is
        // nothing against the scene's distances): the screen point the direction lands on, unless the weapon is there.
        // Most of a weapon's directions leave the screen (its top reflects what is above the view): mode 2 takes the
        // nearest point of the screen for them, blurred and weaker the further off it they point - not exact, but the
        // weapon takes the surroundings' colours and lights, moving with the scene.
        if (weaponMode < 0.5 || wR <= 0.02)
            return 0;
        const float2 uvR = Rh.xy / Rh.z;
        const float2 off = max(max(-uvR, uvR - 1), 0);
        const float outside = length(off * float2(screenSize.x / screenSize.y, 1)); // in screen heights
        float2 uvS = uvR;
        if (outside > 0)
        {
            if (weaponMode < 1.5)
                return 0;
            uvS = clamp(uvR, 0.02, 0.98);
            confidence = exp(-2 * outside);
            extraLod = min(outside * 8, 5);
        }
        else
        {
            const float2 edge = smoothstep(0, 0.06, uvR) * (1 - smoothstep(0.94, 1, uvR));
            confidence = weaponMode > 1.5 ? 1 : edge.x * edge.y;
        }
        if (confidence <= 0.02)
            return 0;
        const float zR = hiz.SampleLevel(pointClamp, uvS, 0);
        if (zR > 0 && nearZ / zR < 2)
            return 0;
        if (!PrevUv(float4(uvS * Rh.z, Rh.z, 0), uvPrev))
            return 0;
        distPx = 0.25 * screenSize.y;
    }
    else
    {
        const float zP = hiz.Load(p);
        if (zP <= 0)
            return 0;
        const float wP = nearZ / zP;
        if (wP > maxDistance)
            return 0;
        // Its far end where it stays in front.
        const float t0 = wR < 0 ? 0.5 * wP / -wR : wP;
        const float3 Eh = float3(uvP * wP, wP) + t0 * Rh;
        const float3 origin = float3(uvP, nearZ / wP);
        const float3 endPoint = float3(Eh.xy / Eh.z, nearZ / Eh.z);
        bool valid;
        const float3 hit = HiZMarch(origin, endPoint - origin, valid);
        confidence = valid ? HiZConfidence(hit, uvP, nearZ) : 0;
        if (confidence <= 0)
            return 0;
        const float wHit = nearZ / max(hit.z, 1e-7);
        if (!PrevUv(float4(hit.xy * wHit, wHit, 1), uvPrev))
            return 0;
        distPx = length((hit.xy - uvP) * screenSize);
    }
    const float weight = confidence * fade * strength * above;
    if (debug > 0.5)
        return float4((nearest ? float3(0, 1, 1) : float3(1, 0, 1)) * weight, 0); // the weapon's cyan, the world's magenta
    // Rough surfaces: the scene blurred as wide as the lobe's footprint at the hit (alpha = roughness^2 times the
    // distance; the halved levels from 1 on), sharp ones the scene itself.
    const float footprint = max(kr.a * kr.a * distPx, 1);
    const float lod = log2(footprint) + extraLod;
    float3 seen = lod < 1 ? prevScene.SampleLevel(linearClamp, uvPrev, 0).rgb
                          : blurScene.SampleLevel(linearClamp, uvPrev, min(lod - 1, 5)).rgb;
    // No NaN, infinite or negative values (the copy is not cleaned; the engine's tone mapping makes them black, and they
    // would spread through the next frames' reflections); bright ones capped.
    if (any(!(seen >= 0 && seen < 65504)))
        return 0;
    seen = min(seen, 64);
    const float3 cubeSeen = max(cube.SampleLevel(linearClamp, r, kr.a * 6).rgb, 0);
    // Never more taken away than the cube's part added (k cube): the pixel cannot go below what it was without it.
    return float4(max(kr.rgb * (seen - cubeSeen) * weight, -kr.rgb * cubeSeen), 0);
}
)CRYMT"
