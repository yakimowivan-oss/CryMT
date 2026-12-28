// CryMT: the GI: trace, filter, motion, upsample, GTAO, probes and the rest (RunGi).
// A C++ raw string literal: D3D12Backend.cpp / BendSss.h include it as kGiShader (tools\prof\shader_check.py compiles it with fxc).
R"CRYMT(
cbuffer GiConstants : register(b0)
{
    float2 fullSize; float2 giSize;
    float2 invProj;     // 1 / proj._11, 1 / proj._22
    float2 depthParams; // proj._33, proj._43 (right-handed): distance = _43 / (d + _33)
    float radius; float bounce; float occlusion; float temporal; // radius..occlusion: 0 in trace (its screen part's, removed
                                                                 // 2026-11-15); the motion, GTAO and exposure passes' own
    float maxDistance; uint frame; float debug; uint options; // options: 1 fixed sample pattern, 2 nearest depth of the 2x2 block, 4 far probes (CRYMT_GI_FARPROBES),
                                                                 // 8 narrow normals, 16 the first-person view takes the camera's GI (upsample t2),
                                                                 // 32 the game's POM (CRYMT_POM_OLD), 64 opacity per axis,
                                                                 // 128 the roof texture (CRYMT_GI_ROOFCELLS), 256 thin features
                                                                 // take their surroundings' GI (CRYMT_GI_THIN, on); upsample:
                                                                 // 512 the GI replaces the engine's SSAO (GTAO), 1024 GTAO's
                                                                 // own history, 2048-16384 the baked terms replaced, 32768
                                                                 // GTAO at full size, 65536 x half TerrainAO's GI distance
                                                                 // (5 bits), 2^21 the blended particles' GI,
                                                                 // 2^22 foliage occludes nothing in GTAO, 2^23 GTAO on
                                                                 // foliage in the sun's shadow at 0.2 (32-bit uints in root constants: no 24-bit float ceiling)
    row_major float4x4 reproj; // this frame's view space (x, y, -distance) to the previous frame's clip space
    float4 motionParams;       // motion: x far plane, y 1 with the engine's object velocities in t1; GI: z the ambient
                               // floor (Strengthen)
    float4 toWorldX; float4 toWorldY; float4 toWorldZ; // the engine's view (x, y, -distance, 1) dotted with these: world
    float4 voxGrid;   // xyz the grid's first cell, w cells per axis
    float4 voxParams; // x cell size (m), y 0 no grid (no GI) / 1 the cones, z cone reach (m), w strength
    float4 voxParams2; // x occlusion strength of the cones; near occlusion cones: y lift, z start (cells of level 0),
                       // w strength (0: none)
    float2 occRange;   // x: the cones' occlusion counts fully up to x / 2 metres, fading to none at x (light from all the
                       // reach); y: the occlusion strength where there is cover above (Strengthen)
};
// Frame index (0..1023) without the material flags in `frame`'s upper bits (multiplying the packed float when bits
// 21..23 were set quantized golden-ratio phases to 0.5 steps).
float FramePhase() { return (float)(frame & 1023u); }
// trace: t0 depth, t1 colour, u0 raw. filter: t0 depth, t1 raw, t2 previous GI, u0 new GI, u1 distance out, u2 previous.
Texture2D<float> depthTex : register(t0);
Texture2D<float4> srcTex : register(t1);
Texture2D<float4> historyTex : register(t2);
RWTexture2D<float4> outTex : register(u0);
RWTexture2D<float> distOut : register(u1);
RWTexture2D<float> distPrev : register(u2);
SamplerState pointClamp : register(s0);
SamplerState linearClamp : register(s1);
Texture3D<float4> voxelTex : register(t3);  // grid levels 0..3: cells of voxParams.x, twice, 4 and 8 times that
Texture3D<float4> voxelTex1 : register(t4);
Texture3D<float4> voxelTex2 : register(t5);
Texture3D<float4> voxelTex3 : register(t6);
Texture3D<float4> dirTex : register(t7);   // the levels' opacity per axis (xyz) at mips 1..4 of the grid (options & 64)
Texture3D<float4> dirTex1 : register(t8);
Texture3D<float4> dirTex2 : register(t9);
Texture3D<float4> dirTex3 : register(t10);
Buffer<float4> visAreas : register(t11); // [0].x count; per area 10: x, y box, (z min, z max, points, 0), 16 points (x, y pairs)
// After the 16 areas, [161]: GI v2's options, x 1 the precise rays (CRYMT_GI_PROBEPRECISE, the panel's "Probe rays").
static const int kProbeOptions = 161;
static const int kProbeOriginBase = 162;
static const int kGiJitter = 167;
Texture3D<float> roofTex : register(t12); // cover above per cell of level 0 at half its resolution (RoofAt)
Texture3D<float4> l1Tex : register(t13);  // the levels' light direction g (CRYMT_GI_DIRLIGHT 1, visAreas[0].z): out towards w
Texture3D<float4> l1Tex1 : register(t14); // the colour times 1 + g.w
Texture3D<float4> l1Tex2 : register(t15);
Texture3D<float4> l1Tex3 : register(t16);
// The levels' six directions (CRYMT_GI_DIRLIGHT 2, visAreas[0].z 2): t17 + level x 6 + face (+X, -X, +Y, -Y, +Z, -Z).
Texture3D<float3> sixTex[24] : register(t17);
// GI v2 (ProbeLight, pass "probes"): the probes' atlases written this frame: light and states (t41), distances (t42).
// The probes pass writes the distances through u1 (the trace's distOut there is another entry's) and reads last frame's
// through t1.
Texture2D<float4> probeTex : register(t41);
Texture2D<float4> probeDepthTex : register(t42);
Texture2D<float> giFoliageTex : register(t43); // the z-prepass's foliage mask (1 leaves, 0.6 grass; null: none): the crowns' filter
Texture2D<float2> giBendTex : register(t44);   // the bent vegetation's screen move (before minus now per 1/60 s; null: none), GTAO's history
Texture2D<float4> giPrevObjMvTex : register(t45); // previous frame's exact object motion buffer (also water/particle bias for skinBias1P)
RWTexture2D<float4> probeDepthOut : register(u1);
// The cones' light matched to the probes' past the probe grid (the user, 2026-11-14: near the probes lit, the cones
// beyond were darker, a band in the picture). In the second table after the textures (u3). [0..2] / [3..5]: the sums of
// the probes' and the cones' light (luminance x 4096) and a count over sampled pixels where both are traced (the probe
// grid's edge), by frame parity; [6] the smoothed ratio probes / cones (float bits), [7] 1 once it is set.
RWBuffer<uint> probeMatch : register(u3);

// The VisArea near the camera that holds P (the rooms the level marks as indoors; with a margin of 0.3 m, so walls on
// their border count), else -1.
int VisAreaAtPad(float3 P, float pad)
{
    int count = (int)visAreas[0].x;
    [loop] for (int k = 0; k < count; k++)
    {
        int b = 1 + k * 10;
        float4 box = visAreas[b], zr = visAreas[b + 1];
        if (any(P.xy < box.xy - pad) || any(P.xy > box.zw + pad) || P.z < zr.x - pad || P.z > zr.y + pad)
            continue;
        int n = (int)zr.z;
        bool odd = false;
        float edge = 1e9;
        [loop] for (int i = 0; i < n; i++)
        {
            int j = i + 1 == n ? 0 : i + 1;
            float4 pa = visAreas[b + 2 + i / 2], pc = visAreas[b + 2 + j / 2];
            float2 a = (i & 1) ? pa.zw : pa.xy, c = (j & 1) ? pc.zw : pc.xy;
            if ((a.y > P.y) != (c.y > P.y) && P.x < a.x + (P.y - a.y) * (c.x - a.x) / (c.y - a.y))
                odd = !odd;
            if (pad > 0)
            {
                float2 e = c - a, w = P.xy - a;
                edge = min(edge, length(w - e * saturate(dot(w, e) / max(dot(e, e), 1e-6))));
            }
        }
        if (odd || (pad > 0 && edge < pad))
            return k;
    }
    return -1;
}

int VisAreaAt(float3 P) { return VisAreaAtPad(P, 0.3); }

// 1 inside one of the VisAreas near the camera, else 0.
float VisInside(float3 P) { return VisAreaAt(P) >= 0 ? 1 : 0; }

bool InVisArea(int k, float3 P)
{
    int b = 1 + k * 10;
    float4 box = visAreas[b], zr = visAreas[b + 1];
    if (any(P.xy < box.xy) || any(P.xy > box.zw) || P.z < zr.x || P.z > zr.y)
        return false;
    int n = (int)zr.z;
    bool odd = false;
    [loop] for (int i = 0; i < n; i++)
    {
        int j = i + 1 == n ? 0 : i + 1;
        float4 pa = visAreas[b + 2 + i / 2], pc = visAreas[b + 2 + j / 2];
        float2 a = (i & 1) ? pa.zw : pa.xy, c = (j & 1) ? pc.zw : pc.xy;
        if ((a.y > P.y) != (c.y > P.y) && P.x < a.x + (P.y - a.y) * (c.x - a.x) / (c.y - a.y))
            odd = !odd;
    }
    return odd;
}

// The room the GI's cones start in (CRYMT_GI_ROOMLIGHT, visAreas[0].y): its VisArea's box (with the 0.3 m margin);
// samples outside it bring no light, they still block. Sunlit roofs and outer walls came in through the coarse mips of
// thin walls (the user, village 2026-11-13: "the sun outside lights the walls inside, they are overexposed"; the GI
// darkened the stair 52.8 -> 27.2 but its upper walls and ceiling stayed light). g_roomZ.x > g_roomZ.y: no room.
static float4 g_roomXY = 0;
static float2 g_roomZ = float2(1, 0);
void SetRoom(int k)
{
    int b = 1 + k * 10;
    g_roomXY = visAreas[b] + float4(-0.3, -0.3, 0.3, 0.3);
    g_roomZ = visAreas[b + 1].xy + float2(-0.3, 0.3);
}
// How much of a sample's footprint (radius r) lies inside the room's box: 1 wholly inside, 0.5 centred on its wall,
// 0 wholly outside; 1 without a room.
float RoomWeight(float3 X, float r)
{
    if (g_roomZ.x > g_roomZ.y)
        return 1;
    float3 inside = min(X - float3(g_roomXY.xy, g_roomZ.x), float3(g_roomXY.zw, g_roomZ.y) - X);
    return saturate(min(inside.x, min(inside.y, inside.z)) / max(2 * r, 0.25) + 0.5);
}
SamplerState linearWrap : register(s2);

static const float kBias = 0.15; // horizon elevation ignored: depth steps and normal noise (no false occlusion or light)
// The first-person weapon is drawn with its own camera into depth 0..0.1 (viewport); the world lies behind. No GI on
// it, and it is no occluder for the world.
static const float kWeaponDepth = 0.1;

float Distance(float2 uv) { return depthParams.y / (depthTex.SampleLevel(pointClamp, uv, 0) + depthParams.x); }

float3 ViewPosAt(float2 uv, float d)
{
    float z = depthParams.y / (d + depthParams.x);
    return float3(float2(uv.x * 2 - 1, 1 - uv.y * 2) * invProj * z, z);
}

float3 ViewPos(float2 uv) { return ViewPosAt(uv, depthTex.SampleLevel(pointClamp, uv, 0)); }
float2 GiCurShift() { return visAreas[kGiJitter].xy; }
float2 GiPrevShift() { return visAreas[kGiJitter].zw; }
float3 ViewPosAtUnjit(float2 uv, float d) { return ViewPosAt(uv - GiCurShift(), d); }
float3 ViewPosUnjit(float2 uv) { return ViewPosAtUnjit(uv, depthTex.SampleLevel(pointClamp, uv, 0)); }

float2 OctEncode(float3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    const float2 s = float2(n.x >= 0 ? 1.0 : -1.0, n.y >= 0 ? 1.0 : -1.0);
    return n.z >= 0 ? n.xy : (1 - abs(n.yx)) * s;
}

float3 OctDecode(float2 o)
{
    float3 n = float3(o, 1 - abs(o.x) - abs(o.y));
    if (n.z < 0)
        n.xy = (1 - abs(n.yx)) * float2(n.x >= 0 ? 1.0 : -1.0, n.y >= 0 ? 1.0 : -1.0);
    return normalize(n);
}

// The scene colour can hold NaN or infinity, and min/max turn those into the clamp value (white dots); once in the
// history they never leave (0 * NaN). Integer test: the compiler may fold float NaN tests away.
bool Finite(float4 v) { return all((asuint(v) & 0x7f800000) != 0x7f800000); }

// Depth texel centre: positions rebuilt between texels are off the surface by up to half a texel, which on slopes
// turns into moire bands of false occlusion.
float2 Snap(float2 uv) { return (floor(uv * fullSize) + 0.5) / fullSize; }

// A cone through the voxel grid from world position O along dir (half angle tangent halfTan), from distance start:
// front-to-back over the grid's mips (premultiplied colour), rgb light arriving, a share blocked. Stops at the grid's edge.
// Inside grid level l with a margin of three cells. Level 0's first cell is its last update's; the coarser levels are
// updated every 2nd, 4th, 8th frame and their first cells are taken from the camera (floor(eye / cell) - n / 2), which
// may run up to a couple of cells ahead of their contents: the margin keeps the cones off cells not yet reset.
bool InGrid(int level, float3 X, float radius)
{
    float vs = voxParams.x * (1 << level), n = voxGrid.w;
    float3 eye = float3(toWorldX.w, toWorldY.w, toWorldZ.w);
    float3 g = level == 0 ? voxGrid.xyz : floor(eye / vs) - n / 2;
    return all(X - radius > (g + 3) * vs) && all(X + radius < (g + n - 3) * vs);
}

// How many cells a footprint lies inside level l's usable region (InGrid's): over the last 8 the cones go over to the
// next level (dithered per sample, one sample as before; the temporal filter smooths it), so a level's edge shows no seam
// in the GI as the camera moves (a blend of both levels cost 0.5 ms a frame on the demo).
float EdgeCells(int level, float3 X, float radius)
{
    float vs = voxParams.x * (1 << level), n = voxGrid.w;
    float3 eye = float3(toWorldX.w, toWorldY.w, toWorldZ.w);
    float3 g = level == 0 ? voxGrid.xyz : floor(eye / vs) - n / 2;
    float3 lo = (X - radius) / vs - (g + 3), hi = (g + n - 3) - (X + radius) / vs;
    return min(min(lo.x, min(lo.y, lo.z)), min(hi.x, min(hi.y, hi.z)));
}

// The opacity per axis at grid mip (1..4): the per-axis texture's mip one lower.
float3 SampleDir(int level, float3 X, float mip)
{
    float3 uvw = X / (voxParams.x * (1 << level) * voxGrid.w);
    if (level == 0)
        return dirTex.SampleLevel(linearWrap, uvw, mip - 1).xyz;
    if (level == 1)
        return dirTex1.SampleLevel(linearWrap, uvw, mip - 1).xyz;
    if (level == 2)
        return dirTex2.SampleLevel(linearWrap, uvw, mip - 1).xyz;
    return dirTex3.SampleLevel(linearWrap, uvw, mip - 1).xyz;
}

float3 SampleSix(int level, int face, float3 X, float mip)
{
    float3 uvw = X / (voxParams.x * (1 << level) * voxGrid.w);
    [forcecase] switch (level * 6 + face)
    {
    case 0: return sixTex[0].SampleLevel(linearWrap, uvw, mip);
    case 1: return sixTex[1].SampleLevel(linearWrap, uvw, mip);
    case 2: return sixTex[2].SampleLevel(linearWrap, uvw, mip);
    case 3: return sixTex[3].SampleLevel(linearWrap, uvw, mip);
    case 4: return sixTex[4].SampleLevel(linearWrap, uvw, mip);
    case 5: return sixTex[5].SampleLevel(linearWrap, uvw, mip);
    case 6: return sixTex[6].SampleLevel(linearWrap, uvw, mip);
    case 7: return sixTex[7].SampleLevel(linearWrap, uvw, mip);
    case 8: return sixTex[8].SampleLevel(linearWrap, uvw, mip);
    case 9: return sixTex[9].SampleLevel(linearWrap, uvw, mip);
    case 10: return sixTex[10].SampleLevel(linearWrap, uvw, mip);
    case 11: return sixTex[11].SampleLevel(linearWrap, uvw, mip);
    case 12: return sixTex[12].SampleLevel(linearWrap, uvw, mip);
    case 13: return sixTex[13].SampleLevel(linearWrap, uvw, mip);
    case 14: return sixTex[14].SampleLevel(linearWrap, uvw, mip);
    case 15: return sixTex[15].SampleLevel(linearWrap, uvw, mip);
    case 16: return sixTex[16].SampleLevel(linearWrap, uvw, mip);
    case 17: return sixTex[17].SampleLevel(linearWrap, uvw, mip);
    case 18: return sixTex[18].SampleLevel(linearWrap, uvw, mip);
    case 19: return sixTex[19].SampleLevel(linearWrap, uvw, mip);
    case 20: return sixTex[20].SampleLevel(linearWrap, uvw, mip);
    case 21: return sixTex[21].SampleLevel(linearWrap, uvw, mip);
    case 22: return sixTex[22].SampleLevel(linearWrap, uvw, mip);
    default: return sixTex[23].SampleLevel(linearWrap, uvw, mip);
    }
}

// The light the cells send back along a cone going along dir (out towards -dir): the three faces turned to it, by dir^2.
float3 SixToward(int level, float3 X, float mip, float3 dir)
{
    float3 w2 = dir * dir;
    return w2.x * SampleSix(level, dir.x > 0 ? 1 : 0, X, mip) + w2.y * SampleSix(level, dir.y > 0 ? 3 : 2, X, mip) +
           w2.z * SampleSix(level, dir.z > 0 ? 5 : 4, X, mip);
}

float3 SampleL1(int level, float3 X, float mip)
{
    float3 uvw = X / (voxParams.x * (1 << level) * voxGrid.w);
    if (level == 0)
        return l1Tex.SampleLevel(linearWrap, uvw, mip).xyz;
    if (level == 1)
        return l1Tex1.SampleLevel(linearWrap, uvw, mip).xyz;
    if (level == 2)
        return l1Tex2.SampleLevel(linearWrap, uvw, mip).xyz;
    return l1Tex3.SampleLevel(linearWrap, uvw, mip).xyz;
}

float4 SampleGrid(int level, float3 X, float mip)
{
    float3 uvw = X / (voxParams.x * (1 << level) * voxGrid.w);
    if (level == 0)
        return voxelTex.SampleLevel(linearWrap, uvw, mip);
    if (level == 1)
        return voxelTex1.SampleLevel(linearWrap, uvw, mip);
    if (level == 2)
        return voxelTex2.SampleLevel(linearWrap, uvw, mip);
    return voxelTex3.SampleLevel(linearWrap, uvw, mip);
}

// The cell X lies in at mip 0, no filtering (the probes' thin rays): a trilinear sample took the neighbouring cells, so
// a probe a few centimetres over sunlit sand saw the sand in every direction, up too, and the ground lit itself through
// the probes (the user, 2026-11-14: "outside everything is overexposed"; the bounce on island's beach 3.3 x the cones').
int4 GridCell(int level, float3 X)
{
    const int n = (int)voxGrid.w;
    const int3 c = (int3)floor(X / (voxParams.x * (1 << level)));
    return int4(c & (n - 1), 0); // n = 128: a mask wraps negative cells too
}

float4 LoadGrid(int level, float3 X)
{
    const int4 c = GridCell(level, X);
    if (level == 0)
        return voxelTex.Load(c);
    if (level == 1)
        return voxelTex1.Load(c);
    if (level == 2)
        return voxelTex2.Load(c);
    return voxelTex3.Load(c);
}

float3 LoadL1(int level, float3 X)
{
    const int4 c = GridCell(level, X);
    if (level == 0)
        return l1Tex.Load(c).xyz;
    if (level == 1)
        return l1Tex1.Load(c).xyz;
    if (level == 2)
        return l1Tex2.Load(c).xyz;
    return l1Tex3.Load(c).xyz;
}

float3 LoadSixFace(int level, int face, int4 c)
{
    [forcecase] switch (level * 6 + face)
    {
    case 0: return sixTex[0].Load(c);
    case 1: return sixTex[1].Load(c);
    case 2: return sixTex[2].Load(c);
    case 3: return sixTex[3].Load(c);
    case 4: return sixTex[4].Load(c);
    case 5: return sixTex[5].Load(c);
    case 6: return sixTex[6].Load(c);
    case 7: return sixTex[7].Load(c);
    case 8: return sixTex[8].Load(c);
    case 9: return sixTex[9].Load(c);
    case 10: return sixTex[10].Load(c);
    case 11: return sixTex[11].Load(c);
    case 12: return sixTex[12].Load(c);
    case 13: return sixTex[13].Load(c);
    case 14: return sixTex[14].Load(c);
    case 15: return sixTex[15].Load(c);
    case 16: return sixTex[16].Load(c);
    case 17: return sixTex[17].Load(c);
    case 18: return sixTex[18].Load(c);
    case 19: return sixTex[19].Load(c);
    case 20: return sixTex[20].Load(c);
    case 21: return sixTex[21].Load(c);
    case 22: return sixTex[22].Load(c);
    default: return sixTex[23].Load(c);
    }
}

float3 LoadSixToward(int level, float3 X, float3 dir)
{
    const int4 c = GridCell(level, X);
    const float3 w2 = dir * dir;
    return w2.x * LoadSixFace(level, dir.x > 0 ? 1 : 0, c) + w2.y * LoadSixFace(level, dir.y > 0 ? 3 : 2, c) +
           w2.z * LoadSixFace(level, dir.z > 0 ? 5 : 4, c);
}

// Continuous L4 superellipse cascade weight (1 inside .. 0 across outer band), with axial EdgeCells safety clamp near buffer edges.
float VoxCascadeWeight(int level, float3 X, float radius)
{
    const float3 eye = float3(toWorldX.w, toWorldY.w, toWorldZ.w);
    const float scale = (float)(1 << level);
    const float3 ad = abs(X - eye);
    const float3 ad2 = ad * ad;
    const float dSuper = sqrt(sqrt(dot(ad2, ad2))); // L4 norm: 1.0*R on axes, +19% on diagonals, smooth corners, NaN-safe at 0
    const float rOuter = max(15.2 * scale - radius, 10.5 * scale);
    const float rInner = min(12.0 * scale, rOuter - 0.5 * scale);
    const float wRad = 1.0 - smoothstep(rInner, rOuter, dSuper);
    const float wBox = saturate(EdgeCells(level, X, radius) / 3.0);
    return min(wRad, wBox);
}

// Effective voxel cell size at Pw with continuous radial cascade blend 0->1->2->3.
float LocalVoxelSize(float3 Pw)
{
    float vs0 = voxParams.x;
    int lvl = 0;
    [unroll] for (int k = 0; k < 3; k++)
        if (lvl == k && (!InGrid(k, Pw, 0) || VoxCascadeWeight(k, Pw, 0) <= 1e-4))
            lvl++;
    float lvs = vs0 * exp2((float)lvl);
    if (lvl < 3)
        lvs = lerp(lvs * 2.0, lvs, VoxCascadeWeight(lvl, Pw, 0));
    return lvs;
}

// The cone samples the finest grid level that holds it and has a mip as coarse as its diameter (mip m of level l has
// cells of voxParams.x * 2^(l + m)); past the outer level's edge it stops. A sample whose footprint still reaches the
// plane of the surface the cone starts from (Ps, Ns) counts only for the part above it: near starts would otherwise take
// the surface's own cells as light and occlusion (open sand got brighter).
float4 ConeTrace(float3 O, float3 dir, float halfTan, float start, float reach, bool plane, bool surface, float3 Ps, float3 Ns, float seed, bool occOnly, float occFar)
{
    float vs = voxParams.x;
    const bool cascFix = ((uint)options & (1u << 28)) != 0;
    float3 light = 0;
    float blocked = 0, occ = 0;
    // Phase-jittered start (breaks coherent voxel-layer bands on slopes in L0..L3; smoothed by 5x5 + temporal filter).
    float d = start + (cascFix ? (frac(seed) - 0.5) * (0.35 * start) : 0.0);
    if (start > vs * 1.5 && InGrid(0, O, start))
    {
        const float gapWeight = cascFix ? VoxCascadeWeight(0, Ps, 0) : 1.0;
        if (gapWeight > 1e-3)
        {
            const float gapEnd = cascFix ? min(start, vs * 2.2) : start;
            const float tStep = cascFix ? vs * 0.65 : vs * 0.5;
            [loop] for (float t = cascFix ? vs * 0.75 : vs * 0.5; t < gapEnd && blocked < 0.95; t += tStep)
            {
                const float3 Xg = O + dir * t;
                float a = SampleGrid(0, Xg, 0).a;
                if (cascFix && surface)
                    a = min(a, SampleGrid(0, Xg + Ns * (vs * 0.9), 0).a);
                a *= gapWeight;
                occ += (1 - blocked) * a;
                blocked += (1 - blocked) * a;
            }
        }
    }
    [loop] for (int i = 0; i < 32 && blocked < 0.95 && d < reach; i++)
    {
        float diameter = max(2 * d * halfTan, 2 * vs);
        float3 X = O + dir * d;
        float lod = log2(diameter / vs);
        int level = 0;
        [loop] while (level < 3 && (lod - level > 4 || !InGrid(level, X, diameter * 0.5) ||
                                    (cascFix && VoxCascadeWeight(level, X, diameter * 0.5) <= 1e-4)))
            level++;
        if (!InGrid(level, X, diameter * 0.5))
            break;
        float edge = (level < 3 && InGrid(level + 1, X, diameter * 0.5))
            ? (cascFix ? VoxCascadeWeight(level, X, diameter * 0.5) : saturate(EdgeCells(level, X, diameter * 0.5) / 8.0))
            : 1.0;
        float mip = clamp(lod - level, 1, 4);
        float mip1 = clamp(lod - level - 1, 1, 4);
        float cellSize = vs * exp2(level + mip);
        if (cascFix && edge < 1.0)
            cellSize = lerp(vs * exp2(level + 1 + mip1), cellSize, edge);

        float mipOcc = cascFix ? clamp(lod - level, 0, 4) : mip;
        float mipOcc1 = cascFix ? clamp(lod - level - 1, 0, 4) : mip1;
        float cellSizeOcc = vs * exp2(level + mipOcc);
        if (cascFix && edge < 1.0)
            cellSizeOcc = lerp(vs * exp2(level + 1 + mipOcc1), cellSizeOcc, edge);

        const float mipLight = cascFix ? clamp(lod - level - 0.85, 1.0, 4.0) : mip;
        const float mipLight1 = cascFix ? clamp(lod - level - 1.85, 1.0, 4.0) : mip1;
        float cellSizeLight = vs * exp2(level + mipLight);
        if (cascFix && edge < 1.0)
            cellSizeLight = lerp(vs * exp2(level + 1 + mipLight1), cellSizeLight, edge);

        const float h = dot(X - Ps, Ns);
        float above = plane ? saturate((h - diameter * 0.5) / (diameter * 0.5)) : 1.0;
        const float coarseSelf = saturate((cellSizeOcc - 0.52) / 0.65);
        const float selfNorm = (cascFix && surface) ? (1.0 - saturate((h - 0.10 * cellSizeOcc) / (0.55 * cellSizeOcc))) * coarseSelf : 0.0;
        const float selfTan = (cascFix && surface) ? (1.0 - saturate((h - 0.10 * cellSizeOcc) / (0.75 * cellSizeOcc))) * coarseSelf : 0.0;
        const float lightClear = (cascFix && surface) ? saturate((h - 0.35 * cellSizeLight) / max(0.65 * cellSizeLight, 1e-4)) : 1.0;
        const float footprint = visAreas[kProbeOptions].z > 0.5 ? max(diameter, cellSize) : diameter;
        const float3 axes = (!cascFix && surface) ? lerp(1.0, saturate(2.0 * h / footprint - 1.0), Ns * Ns) : 1.0;

        float4 v = 0;
        if (!occOnly || ((uint)options & 64) == 0)
        {
            v = SampleGrid(level, X, mip);
            if (edge < 1.0)
                v = lerp(SampleGrid(level + 1, X, mip1), v, edge);
        }
        float va = 0;
        if (((uint)options & 64) != 0)
        {
            float3 dOp = SampleDir(level, X, mip);
            if (edge < 1.0)
                dOp = lerp(SampleDir(level + 1, X, mip1), dOp, edge);
            if (cascFix)
            {
                const float3 n2 = Ns * Ns;
                const float nOp = dot(dOp, n2);
                const float effMip = (edge < 1.0) ? lerp(mip1, mip, edge) : mip;
                const float tanLeak = 0.55 * exp2(1.0 - max(effMip, 1.0));
                const float slabFloor = tanLeak * nOp * selfTan;
                const float3 dTan = saturate((dOp - slabFloor) / max(1.0 - slabFloor, 0.25));
                const float vaDir = dot(dir * dir, lerp(dTan, dOp * (1.0 - selfNorm), n2));
                const float wMip0 = (level > 0) ? (1.0 - saturate(mipOcc)) : 0.0;
                const float wMip0Next = (edge < 1.0) ? (1.0 - saturate(mipOcc1)) : 0.0;
                if (wMip0 > 1e-4 || wMip0Next > 1e-4)
                {
                    const float a0Cur = (wMip0 > 1e-4) ? SampleGrid(level, X, 0).a * (1.0 - selfNorm) : vaDir;
                    const float a0Next = (wMip0Next > 1e-4) ? SampleGrid(level + 1, X, 0).a * (1.0 - selfNorm) : vaDir;
                    const float vaCur = lerp(vaDir, a0Cur, wMip0);
                    const float vaNext = lerp(vaDir, a0Next, wMip0Next);
                    va = (edge < 1.0) ? lerp(vaNext, vaCur, edge) : vaCur;
                }
                else
                {
                    va = vaDir;
                }
            }
            else
                va = dot(dir * dir * axes, dOp);
        }
        else
        {
            va = cascFix ? v.a * (1.0 - 0.70 * selfNorm) : v.a;
        }

        if (!occOnly)
        {
            if (visAreas[0].z > 1.5)
            {
                float3 c6 = SixToward(level, X, mipLight, dir);
                if (edge < 1.0)
                    c6 = lerp(SixToward(level + 1, X, mipLight1, dir), c6, edge);
                v.rgb = c6;
            }
            else if (visAreas[0].z > 0.5)
            {
                float3 gl = SampleL1(level, X, mipLight);
                if (edge < 1.0)
                    gl = lerp(SampleL1(level + 1, X, mipLight1), gl, edge);
                v.rgb = SampleGrid(level, X, mipLight).rgb;
                if (edge < 1.0)
                    v.rgb = lerp(SampleGrid(level + 1, X, mipLight1).rgb, v.rgb, edge);
                v.rgb *= max(1 - dot(gl, dir), 0);
            }
            else if (cascFix)
            {
                v.rgb = SampleGrid(level, X, mipLight).rgb;
                if (edge < 1.0)
                    v.rgb = lerp(SampleGrid(level + 1, X, mipLight1).rgb, v.rgb, edge);
            }
        }

        const float baseStep = diameter * 0.6;
        const float step = cascFix ? max(diameter, cellSizeOcc) * 0.6 : baseStep;
        if (cascFix && step > baseStep * 1.01 && va > 1e-4)
        {
            const float stepRatio = min(step / max(baseStep, 1e-4), 4.0);
            const float vaCorr = 1.0 - pow(max(1.0 - saturate(va), 1e-4), stepRatio);
            if (!occOnly)
                v.rgb *= vaCorr / max(va, 1e-4);
            va = vaCorr;
        }

        if (!occOnly)
            light += (1 - blocked) * v.rgb * (above * lightClear) * RoomWeight(X, diameter * 0.5);

        float vaOcc = va;
        if (cascFix && va > 1e-4)
        {
            const float effLevel = (float)level + (1.0 - edge);
            const float farBoost = 1.0 + 0.25 * max(effLevel - 1.0, 0.0) * (1.0 - selfTan);
            if (farBoost > 1.001)
                vaOcc = 1.0 - pow(max(1.0 - saturate(va), 1e-4), farBoost);
        }
        const float occDist = cascFix ? max(d - start, 0.0) : d;
        const float near = occFar > 0 ? saturate((occFar - occDist) / (occFar * 0.5)) : 1.0;
        occ += (1 - blocked) * vaOcc * above * near;
        blocked += (1 - blocked) * va * above;
        d += step;
    }
    return float4(light, saturate(occ));
}

// Cover above a point (0 open sky .. 1 a roof) from the roof texture (kVoxShader "roof": level 0 at half its
// resolution, the share of five rays up that real geometry stops within 8 m; foliage is no roof); 0 outside level 0.
float RoofAt(float3 X)
{
    return InGrid(0, X, 0) ? roofTex.SampleLevel(linearWrap, X / (voxParams.x * voxGrid.w), 0) : 0;
}

// The same along one ray from the texel (up to 8 m: occRange.x / 2, through the finest level that holds it, a cell a
// step from a jittered start, mip 0): finds the ceiling over a doorway, where the cells half a metre off a wall did
// not (village 2250: 59 -> 48% darkening with RoofAt alone).
float RoofCover(float3 O, float3 dir, float seed, float startStep, float maxReach)
{
    float covered = 0, d = startStep;
    [loop] for (int i = 0; i < 40 && covered < 0.95 && d < maxReach; i++)
    {
        float3 X = O + dir * d;
        int level = 0;
        [loop] while (level < 3 && !InGrid(level, X, 0))
            level++;
        if (!InGrid(level, X, 0))
            break;
        covered += (1 - covered) * SampleGrid(level, X, 0).a;
        d += voxParams.x * (1 << level);
    }
    return covered;
}

float RoofCover(float3 O, float3 dir, float seed)
{
    return RoofCover(O, dir, seed, voxParams.x * (1 + seed), occRange.x > 0 ? occRange.x * 0.5 : 8);
}

// The occlusion strength: indoors (a VisArea, else cover above: RoofAt) Num4 / Num7 (CRYMT_GI_OCCSTRENGTH,
// occRange.y), outdoors CRYMT_GI_OUTDOOR (motionParams.w), blended by the indoor share. A plain factor of 2 that suited rooms darkened everything
// outdoors; by a point's own occlusion (a curve) it could not part the two, a bush a metre away occludes as much as a
// wall (2.0 / 3.0: hut 31.7 / 26.0, path 57.7 / 56.4 vs the plain factor 23.9 / 56.0).
// Then the ambient floor (CRYMT_GI_FLOOR, motionParams.z): occ (1 - floor occ) keeps that share of the flat ambient where
// the occlusion is full and leaves light occlusion (open ground) almost as it is - with opaque coarse cells
// (CRYMT_GI_MIPOPACITY) rooms otherwise lose all of it (Crytek's TI has a diffuse bias for the same).
float Strengthen(float occ, float indoor)
{
    float o = saturate(saturate(occ) * lerp(motionParams.w, occRange.y, indoor));
    return o * (1 - motionParams.z * o);
}
// The depth texel a GI texel stands for: the top-left one of its 2x2 block, or (options & 2) the nearest one that is not
// the weapon. With DLAA jitter a fixed texel lands on thin geometry in one frame and on what lies behind in the next, so
// the GI texel flips and loses its history; the nearest of four keeps thin geometry its own texel, and the full-size
// pass gives what lies behind the GI of its neighbours.

// Full-size pixels per GI texel each way (2 or 4: Device::GiScale).
int GiScale() { return (int)round(fullSize.x / giSize.x); }

float2 GiDepthUv(int2 gi)
{
    int f = GiScale();
    int2 p = min(gi * f, int2(fullSize) - 1);
    if ((uint)options & 2)
    {
        float best = 2;
        int2 at = p;
        [unroll] for (int j = 0; j < 4; j++)
        {
            int2 q = min(gi * f + int2(j & 1, j >> 1) * (f / 2), int2(fullSize) - 1);
            float d = depthTex.Load(int3(q, 0));
            if (d >= kWeaponDepth && d < best)
            {
                best = d;
                at = q;
            }
        }
        p = at;
    }
    return (p + 0.5) / fullSize;
}

// Environment maps from the voxel grid (CRYMT_ENVMAP=voxels), for the materials' envMapSamplerCUBE / envMapSampler and
// fragLib's CryMT_EnvSampler. u0 an atlas of 26 squares of kEnvSize (13..25: what the materials get, below), t2 the
// previous run's atlas: 0..5 the cube's faces
// +X -X +Y -Y +Z -Z (D3D order, world axes: materials look it up by the world reflection vector), 6 the 2D map the
// weapons' Metal reads by reflection.xy (wrapped: a texel stands for xy and xy - 1, both upward), 7..12 the sky per
// direction, kept between runs: where the previous frame shows the far plane in a direction it moves toward that colour,
// elsewhere it stays (a = 1 seen, 0.5 only the screen's average so far). Per direction a cone from the camera through
// the grid; what it leaves unblocked sees that sky. The result is blended with the previous run's (no jumps when the
// grid or the view changes) and brought to 0..1 as the game's own environment maps are (the materials multiply it by
// the light at the surface).
static const uint kEnvSize = 64;
static const float kEnvExposure = 0.5;
groupshared float4 envSky[64];

float3 EnvFaceDir(uint face, float2 f)
{
    float u = f.x * 2 - 1, w = f.y * 2 - 1;
    return face == 0 ? float3(1, -w, -u) : face == 1 ? float3(-1, -w, u) : face == 2 ? float3(u, 1, w) :
           face == 3 ? float3(u, -1, -w) : face == 4 ? float3(u, -w, 1) : float3(-u, -w, -1);
}

// The texel of square `first` + face for a direction (the inverse of EnvFaceDir).
int2 EnvTexel(float3 d, uint first)
{
    float3 a = abs(d);
    uint face;
    float2 uv;
    if (a.x >= a.y && a.x >= a.z)
    {
        face = d.x > 0 ? 0 : 1;
        uv = float2(d.x > 0 ? -d.z : d.z, -d.y) / a.x;
    }
    else if (a.y >= a.z)
    {
        face = d.y > 0 ? 2 : 3;
        uv = float2(d.x, d.y > 0 ? d.z : -d.z) / a.y;
    }
    else
    {
        face = d.z > 0 ? 4 : 5;
        uv = float2(d.z > 0 ? d.x : -d.x, -d.y) / a.z;
    }
    int2 t = clamp((int2)((uv * 0.5 + 0.5) * kEnvSize), 0, kEnvSize - 1);
    return int2((first + face) * kEnvSize + t.x, t.y);
}

float4 EnvTrace(float3 O, float3 dir, float halfTan)
{
    float vs = voxParams.x;
    float3 light = 0;
    float blocked = 0, d = vs;
    [loop] for (int i = 0; i < 48 && blocked < 0.97; i++)
    {
        float diameter = max(2 * d * halfTan, vs);
        float3 X = O + dir * d;
        float lod = log2(diameter / vs);
        int level = 0;
        [loop] while (level < 3 && (lod - level > 4 || !InGrid(level, X, diameter * 0.5)))
            level++;
        if (!InGrid(level, X, diameter * 0.5))
            break;
        float4 v = SampleGrid(level, X, clamp(lod - level, 0, 4));
        light += (1 - blocked) * v.rgb;
        blocked += (1 - blocked) * v.a;
        d += diameter * 0.7;
    }
    return float4(light, blocked);
}

// The previous frame's colour where it shows the far plane in this world direction (a = 1), else a = 0.
float4 EnvSkySeen(float3 dir)
{
    float3 v = float3(dot(dir, float3(toWorldX.x, toWorldY.x, toWorldZ.x)), dot(dir, float3(toWorldX.y, toWorldY.y, toWorldZ.y)),
                      -dot(dir, float3(toWorldX.z, toWorldY.z, toWorldZ.z)));
    if (v.z > 0.05)
    {
        float2 ndc = v.xy / (v.z * invProj);
        float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
        float farPlane = depthParams.y / (1 + depthParams.x);
        if (all(uv > 0.002) && all(uv < 0.998) && Distance(uv) > farPlane * 0.9)
        {
            float4 c = srcTex.SampleLevel(linearClamp, uv, 0);
            if (Finite(c))
                return float4(c.rgb, 1);
        }
    }
    return 0;
}

float3 EnvColour(float3 dir, float3 avg, float halfTan)
{
    float3 O = float3(toWorldX.w, toWorldY.w, toWorldZ.w);
    dir = normalize(dir);
    float4 t = EnvTrace(O, dir, halfTan);
    float4 sky = historyTex.Load(int3(EnvTexel(dir, 7), 0));
    return t.rgb * voxParams.w + (1 - t.a) * (sky.a > 0 ? sky.rgb : avg);
}

[numthreads(8, 8, 1)]
void envmap(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    float2 suv = float2((gi % 8 + 0.5) / 8, (gi / 8 + 0.5) / 8 * 0.6);
    float farPlane = depthParams.y / (1 + depthParams.x);
    float4 sc = srcTex.SampleLevel(linearClamp, suv, 0);
    envSky[gi] = Distance(suv) > farPlane * 0.9 && Finite(sc) ? float4(sc.rgb, 1) : 0;
    GroupMemoryBarrierWithGroupSync();
    float4 sum = 0;
    for (uint k = 0; k < 64; k++)
        sum += envSky[k];
    uint square = id.x / kEnvSize;
    if (square > 12 || id.y >= kEnvSize)
        return;
    float4 prev = historyTex.Load(int3(id.xy, 0));
    if (!Finite(prev))
        prev = 0;
    float3 avg = sum.w > 0 ? sum.rgb / sum.w : prev.a > 0 && square >= 7 ? prev.rgb : float3(0.05, 0.05, 0.05);
    float2 f = (float2(id.x % kEnvSize, id.y) + 0.5) / kEnvSize;
    if (square >= 7)
    {
        float4 seen = EnvSkySeen(normalize(EnvFaceDir(square - 7, f)));
        outTex[id.xy] = seen.a > 0 ? float4(prev.a >= 1 ? lerp(prev.rgb, seen.rgb, 0.25) : seen.rgb, 1)
                        : prev.a >= 1 || sum.w == 0 ? prev : float4(avg, 0.5);
        return;
    }
    float3 c;
    if (square < 6)
        c = EnvColour(EnvFaceDir(square, f), avg, 0.08);
    else
    {
        c = 0;
        [unroll] for (int k = 0; k < 4; k++)
        {
            float2 xy = f - float2(k & 1, k >> 1);
            c += EnvColour(float3(xy, sqrt(saturate(1 - dot(xy, xy)))), avg, 0.25) * 0.25;
        }
    }
    c = 1 - exp(-max(c, 0) * kEnvExposure);
    float3 o = prev.a > 0 ? lerp(prev.rgb, c, 0.5) : c;
    outTex[id.xy] = float4(o, 1);
    // The textures the materials get, with the panel's strengths (reproj._11: the materials' own maps, ._12: every
    // material's): squares 13..19 (cube and 2D map), 20..25 (the cube for every material).
    outTex[uint2(id.x + 13 * kEnvSize, id.y)] = float4(o * reproj._11, 1);
    if (square < 6)
        outTex[uint2(id.x + 20 * kEnvSize, id.y)] = float4(o * reproj._12, 1);
}

// GI v2 (CRYMT_GI_PROBES=1, the GI page's "GI method", visAreas[0].w): irradiance probes in the manner of DDGI (Majercik
// et al. 2019) whose rays go through the voxel grid's cells. kProbeN probes per cascade (CascadeSpacing) around the camera,
// toroidal like the voxel levels. A probe's light (rgb, as the cones') and occlusion (a) over the sphere: an octahedral
// tile of 6 x 6 texels with a border of one (8 x 8) in an atlas of 128 x 128 tiles; the rows under them hold each probe's
// state: xyz its world probe coordinate mod 1024, w 1 + the share of its rays that hit within 0.35 m (a probe inside a
// wall), 0 never traced. Each frame a quarter of the probes, and every probe new to the grid, trace 64 rays (spherical
// Fibonacci, turned per frame) and blend them in; the others are copied (two atlases in turn: cs_5_0 cannot read a
// float4 UAV). Phase 1: no visibility test yet (light can still leak through a wall between a pixel and a probe).
static const int3 kProbeN = int3(32, 32, 16);
// Cascades (the user, 2026-11-14: blotches on ceilings with probes 1 m apart, 2-3 to a room's height): 0 the near one,
// 0.5 m apart (+-8 m, +-4 m up), 1 the outer one, 1 m (+-16 m, +-8 m up); the cones beyond. Each cascade has its own
// 1024 columns of the atlases (tiles, and its states and offsets in the rows under them).
// A far one, 2 m (+-32 m), was tried and dropped (2026-11-14): +0.4 ms, and under eaves its probes 2 m apart against
// roofs a third of that thick leaked light down at mid range; past 16 m the cones go on, their light matched to the
// probes' at the grid's edge (probeMatch).
static const int kProbeCascades = 5; // 0.5, 1, 2, 4 and 8 m apart: +-8, 16, 32, 64, 128 m. The light is the probes' to the
                                     // GI's end (2026-11-15: past 16 / 32 m the cones' light, matched to the probes by one
                                     // ratio per frame, was too dark or too bright by view - mine yard x0.76 .. x1.20)
float CascadeSpacing(int c) { return 0.5 * (1 << c); }
static const float2 kProbeAtlas = float2(1024 * kProbeCascades, 1152);
// Phase 2, visibility (DDGI's): per probe the mean distance to what its rays hit and its square over the sphere, a tile
// laid out as the light's (6 x 6 and a border, 1024 x 1024 RG16F); distances clamped at 1.5 x the probe cell's diagonal,
// the rays weighted by cos^8 around the texel's direction. A pixel takes a probe by Chebyshev's bound on the chance that
// nothing stands between them (a probe behind a wall gets almost no weight). DDGI's 14 x 14 at cos^50 cost ~1.5 ms here
// (256 texels x 64 rays x pow a probe) and was undersampled by 64 rays anyway.
static const float2 kProbeDepthAtlas = float2(4864, 2048);
static const float kProbeDepthSharpness = 8;
float ProbeMaxDistance(float sp) { return 1.5 * 1.7320508 * sp; }
groupshared float4 g_probeRay[64]; // a ray's light and occlusion
groupshared float4 g_probeDir[64]; // its direction; w its distance (clamped)
groupshared uint g_probeHot;       // a texel of the probe changed beyond its rays' noise this update

int3 ProbeOrigin(int c) { return (int3)round(visAreas[kProbeOriginBase + c].xyz); }
float3 ProbePos(int3 wc, int c) { return (wc + 0.5) * CascadeSpacing(c); }
int ProbeSlot(int3 wc)
{
    int3 s = wc & (kProbeN - 1); // powers of two
    return s.x + s.y * kProbeN.x + s.z * kProbeN.x * kProbeN.y;
}
int2 ProbeTile(int slot, int c) { return int2(slot & 127, slot >> 7) * 8 + int2(1024 * c, 0); }
int2 ProbeDepthTile8(int slot, int c)
{
    const int2 base = c == 0 ? int2(1792, 1024) : c < 4 ? int2(1792 + (c - 1) * 1024, 0) : int2(2816, 1024);
    return int2(slot & 127, slot >> 7) * 8 + base;
}
int2 ProbeDepthTile(int slot, int c, bool hiRes0)
{
    return (c == 0 && hiRes0) ? int2(slot & 127, slot >> 7) * 14 : ProbeDepthTile8(slot, c);
}

// A border texel's interior one in a tile of (n + 2)^2: across an edge the octahedral neighbour, flipped; corners the
// opposite corner (DDGI's border copy).
int2 OctInterior(int2 t, int n)
{
    int2 ip = t - 1;
    if (ip.x < 0 || ip.x > n - 1)
    {
        ip.x = clamp(ip.x, 0, n - 1);
        ip.y = n - 1 - ip.y;
    }
    if (ip.y < 0 || ip.y > n - 1)
    {
        ip.y = clamp(ip.y, 0, n - 1);
        ip.x = n - 1 - ip.x;
    }
    return ip;
}
int2 ProbeStateTexel(int slot, int c) { return int2(1024 * c + (slot & 127), 1024 + (slot >> 7)); }
// The probe's offset from its cell's centre (xyz, metres, within 0.45 of the spacing; DDGI's relocation): a probe under
// the ground steps up towards its surface, one by a surface steps away from it.
int2 ProbeOffsetTexel(int slot, int c) { return int2(1024 * c + 128 + (slot & 127), 1024 + (slot >> 7)); }
float3 ProbeKey(int3 wc) { return float3(wc & 1023); }

// Ray i of 64 (spherical Fibonacci), turned by a rotation picked from the frame.
float3 ProbeRayDir(uint i, float f)
{
    const float phi = 6.2831853 * frac(i * 0.618034);
    const float z = 1 - (2 * i + 1) / 64.0;
    const float r = sqrt(saturate(1 - z * z));
    const float3 d = float3(r * cos(phi), r * sin(phi), z);
    const float3 h = frac(sin(float3(12.9898, 78.233, 37.719) * (f + 1)) * 43758.5453);
    const float3 axis = normalize(h * 2 - 1 + 1e-3);
    const float a = h.z * 6.2831853, c = cos(a), sn = sin(a);
    return d * c + cross(axis, d) * sn + axis * dot(axis, d) * (1 - c);
}

// A thin ray through the grid from O along dir: front-to-back over the cells at mip 0 of the finest level that holds the
// point (level 0 up to 6 m in half cells, 1 to 12 m, 2 to 24 m, then 3, a cell a step), the cells' light as the cones
// take it (L1 / six directions); rgb light, a occlusion faded with distance as the cones' (occRange); hit where it was
// half blocked (reach if never).
float4 RayTrace(float3 O, float3 dir, float reach, float jitter, out float hit)
{
    const float vs = voxParams.x;
    float3 light = 0;
    float blocked = 0, occ = 0, t = vs * 0.5 * (0.5 + jitter);
    hit = reach;
    // Level by distance: 0 up to 3 m, 1 to 8 m, 2 to 20 m, then 3 (6 / 12 / 24 m until 2026-11-14 ~07:00: the probes the
    // relocation moved off walls skim floors and walls, a mip-3 block by a surface is never empty, and level 0's half
    // cells to 6 m made the probes pass 0.5 -> 1.9 ms). One loop a level (unrolled: the level is a constant in each, so
    // a wave's rays sample one texture, not every level's in turn as in one loop with the level chosen per step); a ray
    // that leaves a level's grid goes on in the next. (Precise rays, CRYMT_GI_PROBEPRECISE - levels to 6 / 12 / 24 m, half
    // cells to 6 m, no skip over mip 2: 2.2x the cost, no visible gain - removed 2026-11-15, tag experiments-2026-11-15.)
    const float halfTo = 1.5;
    const bool cascFix = ((uint)options & (1u << 28)) != 0;
    [unroll] for (int level = 0; level < 4; level++)
    {
        const float tEnd = min(level == 0 ? 3 : level == 1 ? 8 : level == 2 ? 20 : reach, reach);
        const float cell = vs * (1 << level);
        if (cascFix && level > 0)
            t = max(t, cell * (0.70 + 0.35 * jitter));
        [loop] for (int i = 0; i < 64 && blocked < 0.95 && t < tEnd; i++)
        {
            const float3 X = O + dir * t;
            if (!InGrid(level, X, 0))
                break;
            // Empty space skipped: nothing in mip 3 here steps three cells at once, nothing in mip 2 one cell. Mip 3's
            // texels are 8 cells, so a wall within 3.5 cells still weighs at least 1/16 of its share (>= 1/8) in the
            // trilinear sample; mip 2's (4 cells) keep a wall within 1.5 cells at >= 1/8 of its share. A skip of two
            // cells over mip 2 could pass a wall with no weight (the stair came out 3-5 darker at 10:00).
            if (SampleGrid(level, X, 3).a < 0.002)
            {
                t += cell * 3;
                continue;
            }
            if (SampleGrid(level, X, 2).a < 0.002)
            {
                t += cell;
                continue;
            }
            float4 v = LoadGrid(level, X); // the cell itself (GridCell)
            if (v.a > 0.004) // the cells' light direction only where there is a cell
            {
                if (visAreas[0].z > 1.5)
                    v.rgb = LoadSixToward(level, X, dir);
                else if (visAreas[0].z > 0.5)
                    v.rgb *= max(1 - dot(LoadL1(level, X), dir), 0);
            }
            // Mip 0 keeps the cells' colour as it is (mip 1 premultiplies it by the opacity; the cones start at mip 1):
            // a nearly empty cell by a surface carried its full colour, and the probes over island's beach took 4-7 of
            // light from above at an occlusion of 0.1.
            v.rgb *= v.a;
            light += (1 - blocked) * v.rgb;
            const float near = occRange.x > 0 ? saturate((occRange.x - t) / (occRange.x * 0.5)) : 1;
            occ += (1 - blocked) * v.a * near;
            blocked += (1 - blocked) * v.a;
            if (blocked > 0.5 && hit >= reach)
                hit = t;
            t += level == 0 && t < halfTo ? cell * 0.5 : cell; // half cells near the probe only
        }
        // Past this level's grid or its distance: on in the next level from here (its loop ends at once when blocked).
    }
    const float maxL = max(light.r, max(light.g, light.b));
    if (maxL > 1.5)
    {
        const float excess = maxL - 1.5;
        const float comp = 1.5 + (excess * 2.0) / (excess + 2.0);
        light *= comp / maxL;
    }
    return float4(light, occ);
}

// One group a probe slot (128 x 128 groups a cascade, z the cascade), a thread a ray and a texel of its tile. t2 the
// previous atlas, u0 this one.
[numthreads(8, 8, 1)]
void probes(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    const int c = gid.z;
    const float sp = CascadeSpacing(c);
    const int slot = gid.x + gid.y * 128;
    // probeMatch: last frame's sums (the trace ran after this pass) into the smoothed ratio, this frame's cleared.
    if (gid.x == 0 && gid.y == 0 && gid.z == 0 && gi == 0)
    {
        const uint last = (((uint)frame + 1) & 1) * 3, now = ((uint)frame & 1) * 3;
        const float sumProbes = probeMatch[last], sumCones = probeMatch[last + 1], count = probeMatch[last + 2];
        float ratio = probeMatch[7] != 0 ? asfloat(probeMatch[6]) : 1;
        if (count > 32 && sumCones > 64)
            ratio = lerp(ratio, clamp(sumProbes / sumCones, 0.5, 4), probeMatch[7] != 0 ? 0.05 : 1);
        probeMatch[6] = asuint(ratio);
        probeMatch[7] = 1;
        probeMatch[now] = 0;
        probeMatch[now + 1] = 0;
        probeMatch[now + 2] = 0;
    }
    const int3 s = int3(slot % kProbeN.x, (slot / kProbeN.x) % kProbeN.y, slot / (kProbeN.x * kProbeN.y));
    const int3 origin = ProbeOrigin(c);
    const int3 wc = origin + ((s - origin) & (kProbeN - 1)); // the probe in the grid now at this slot
    const int2 st = ProbeStateTexel(slot, c), texel = ProbeTile(slot, c) + int2(tid.xy);
    const float4 state = historyTex.Load(int3(st, 0));
    const bool valid = state.w >= 1 && all(state.xyz == ProbeKey(wc)) && temporal > 0;
    const int2 ot = ProbeOffsetTexel(slot, c);
    const float4 offsetHot = valid ? historyTex.Load(int3(ot, 0)) : 0;
    const float3 offset = offsetHot.xyz;
    // The outer cascades every 8th frame, the near one every 4th; a probe whose light changed beyond its rays' noise at
    // its last update every frame (hot), one that has not changed for 8 updates in a row half as often (calm: the rays go
    // where the light moves). The offset texel's w: > 0 the hot frames left, <= 0 minus the calm updates (to -8).
    // visAreas[kProbeOptions].x, CRYMT_GI_PROBEFAST.
    const uint probeOption = (uint)visAreas[kProbeOptions].x; // 1 the faster response, + 2 the probes frozen (diagnosis), + 4 (filter), + 8 (giOpt), + 16 (wake)
    const bool frozen = (probeOption & 2) != 0;
    const bool fast = (probeOption & 1) != 0;
    const bool wake = (probeOption & 16) != 0;
    const bool leakFix = (options & (1u << 24)) != 0;
    const bool initFix = (options & (1u << 26)) != 0;
    const bool reloc = leakFix && valid && offsetHot.w >= 99.5;
    const float rawHot = (valid && offsetHot.w >= 99.5) ? (offsetHot.w - 100.0) : offsetHot.w;
    const float hot = fast ? rawHot : 0;
    const bool calm = !wake && !reloc && hot < -7.5;
    const uint base = wake ? 3u : ((4u << c) - 1u); // every 4th, 8th, 16th, 32nd, 64th frame; calm probes half as often
    const uint period = calm ? base * 2 + 1 : base;
    const bool due = !valid || (!frozen && (reloc || hot > 0.5 || (((uint)slot + (uint)frame) & period) == 0));
    float4 ray = 0;
    float3 dir = 0;
    float hit = 0;
    if (due)
    {
        dir = ProbeRayDir(gi, FramePhase() + c * 0.5);
        ray = RayTrace(ProbePos(wc, c) + offset, dir, voxParams.z, frac(gi * 0.618034 + FramePhase() * 0.381966), hit);
    }
    // The distance kept up to 16 m (the classification below asks whether the ray met anything at all); the
    // visibility's moments clamp it at ProbeMaxDistance. Backface hits by the cells' L1 direction were tried and
    // dropped: a thin roof lit from outside has its L1 pointing out as the ground has (probes under a shed's roof counted
    // as inside and were moved through it into the sun: blotches on ceilings), and a test of thickness missed the
    // probes under the beach (the ground's fill is thinner than three cells).
    g_probeRay[gi] = ray;
    g_probeDir[gi] = float4(dir, min(hit, 16));
    if (gi == 0)
        g_probeHot = 0;
    GroupMemoryBarrierWithGroupSync();
    const float4 old = historyTex.Load(int3(texel, 0));
    const bool hiRes0 = (c == 0) && ((options & (1u << 27)) != 0);
    const int2 dt = ProbeDepthTile8(slot, c) + int2(tid.xy); // 8x8 moments (for !hiRes0 or c>0) + MSME (.zw) for all cascades
    const float4 oldMF = srcTex.Load(int3(dt, 0));
    const float2 oldM = oldMF.xy;
    const float oldFast = oldMF.z; // the texel's short-term luminance (MSME below)
    const float oldVar = oldMF.w;  // ... and the variance of one update's luminance over time
    if (!due)
    {
        outTex[texel] = old;
        probeDepthOut[dt] = float4(oldM, oldFast, oldVar);
        if (hiRes0)
        {
            const int2 tile14 = ProbeDepthTile(slot, 0, true);
            [loop] for (uint idx = gi; idx < 196; idx += 64)
            {
                const int2 p14 = tile14 + int2(idx % 14, idx / 14);
                probeDepthOut[p14] = srcTex.Load(int3(p14, 0));
            }
        }
        if (gi == 0)
        {
            outTex[st] = state;
            outTex[ot] = float4(offset, hot);
        }
        return;
    }
    // The texel's interior one (the border copies the octahedral neighbour across the edge) and its direction: light by
    // cosine weights, distances by cos^8.
    const float3 n = OctDecode((OctInterior(int2(tid.xy), 6) + 0.5) / 6 * 2 - 1);
    float4 sum = 0;
    float weights = 0;
    float2 m = 0;
    float mw = 0;
    float sL = 0, sL2 = 0, sW2 = 0; // the rays' luminance: weighted sum, of squares, the weights' squares
    // The occlusion as the sky taken away (visAreas[kProbeOptions].y, CRYMT_GI_SKYOCC): the rays above the horizon only
    // (soft over +-7 degrees); the ground below a wall is bounce, not lost sky. The probes give the occlusion past 32 m
    // (far probes), where their rays down to the ground made open walls x0.85 of no GI (mine yard, 2026-11-15).
    const bool skyOccP = visAreas[kProbeOptions].y > 0.5;
    float sA = 0, wA = 0;
    const float maxDistance = ProbeMaxDistance(sp);
    [loop] for (int r = 0; r < 64; r++)
    {
        const float w = max(dot(n, g_probeDir[r].xyz), 0);
        sum += g_probeRay[r] * w;
        weights += w;
        const float sky = skyOccP ? saturate(g_probeDir[r].z * 4 + 0.5) : 1;
        sA += g_probeRay[r].a * w * sky;
        wA += w * sky;
        const float lr = dot(g_probeRay[r].rgb, float3(0.2126, 0.7152, 0.0722));
        sL += lr * w;
        sL2 += lr * lr * w;
        sW2 += w * w;
        const float c2 = w * w, c4 = c2 * c2, wd = c4 * c4; // cos^8 (kProbeDepthSharpness)
        const float dist = min(g_probeDir[r].w, maxDistance);
        m += float2(dist, dist * dist) * wd;
        mw += wd;
    }
    float4 fresh = sum / max(weights, 1e-4);
    if (skyOccP)
        fresh.a = wA > 0.05 ? sA / wA : 0; // facing down: no sky to lose
    const float2 freshM = mw > 1e-4 ? m / mw : oldM;
    // Hysteresis 0.95 (64 rays a fourth frame: ~1300 rays' worth; at 0.8 the probes boiled and one frame's look at the
    // stair varied by 2.5 of 255 between runs). A faster blend on big changes (0.6 when the light doubled or halved) made
    // dim probes jump at their updates: the noise of 64 rays crossed that line (the user: voxels light up and go out).
    // Two means of the texel's light (as MSME): the long-term one (the texel, 0.95 of the old at each update) and a
    // short-term one of the luminance (0.4 of each update, the distances' z). Where they part by more than the short
    // one's noise (6 sigma: its noise is about half of one update's, the rays' weighted mean) and 5%, the light is
    // changing - a flashlight, a lamp switched on, a fire, a door opened: the long-term light is taken to the short-term
    // level (scaled) and the probe updates every frame for 12 frames (hot). A gradual change (the voxels' light builds
    // up over updates) parts them as well as a jump; the rays' noise alone does not (a fixed faster blend on big changes
    // made dim probes jump). The user, 2026-11-15: the shotgun's flashlight did not show with the probes.
    const float3 kLumP = float3(0.2126, 0.7152, 0.0722);
    const float meanL = sL / max(weights, 1e-4), oldL = dot(old.rgb, kLumP);
    const float noise = sqrt(max(sL2 / max(weights, 1e-4) - meanL * meanL, 0) * sW2) / max(weights, 1e-4);
    // The noise is measured over time (as MSME): the variance of the updates around the short-term mean, which holds the
    // voxels' own flicker too (their levels update in turns, the screen's colour comes in with the jitter), not only the
    // rays' (a test on the rays' noise alone kept many still probes hot: 2.7 x the probes' time on the village stair).
    // The test takes the variance as it was before this update, and the variance learns only from deviations within 3
    // sigma (a change is no noise: taken in, it raised the line faster than the means parted and nothing was found).
    // The line 2.5 sigma of one update: the two means' difference has about half that noise.
    const float varPrev = valid ? max(oldVar, 0.25 * noise * noise) : noise * noise;
    const float sigma = sqrt(varPrev);
    const float dev = clamp(meanL - oldFast, -3 * sigma, 3 * sigma);
    const float var = valid ? lerp(varPrev, dev * dev, 0.1) : noise * noise;
    const float fastL = valid ? lerp(oldFast, meanL, 0.3) : meanL;
    const bool drift = fast && valid && abs(fastL - oldL) > 4.0 * sigma + 0.12 * max(fastL, oldL) + 0.025;
    float4 inherited = 0;
    float inheritW = 0;
    if (!valid && initFix && c < kProbeCascades - 1 && temporal > 0)
    {
        const float3 P0 = ProbePos(wc, c);
        const bool hasVis = visAreas[0].x > 0.5;
        const int rP0 = hasVis ? VisAreaAtPad(P0, 0.0) : -1;
        const int cUp = c + 1;
        const float spUp = CascadeSpacing(cUp);
        const int3 origUp = ProbeOrigin(cUp);
        const float3 gUp = P0 / spUp - 0.5 - origUp;
        const int3 baseUp = (int3)floor(gUp);
        const float3 fUp = saturate(gUp - baseUp);
        [loop] for (int iu = 0; iu < 8; iu++)
        {
            const int3 offU = int3(iu & 1, (iu >> 1) & 1, iu >> 2);
            const int3 wcU = origUp + baseUp + offU;
            const int slotU = ProbeSlot(wcU);
            const float4 stU = historyTex.Load(int3(ProbeStateTexel(slotU, cUp), 0));
            if (stU.w < 1 || any(stU.xyz != ProbeKey(wcU)))
                continue;
            const float3 PU = ProbePos(wcU, cUp) + historyTex.Load(int3(ProbeOffsetTexel(slotU, cUp), 0)).xyz;
            if (leakFix && hasVis && (rP0 >= 0 ? !InVisArea(rP0, PU) : VisAreaAtPad(PU, 0.0) >= 0))
                continue;
            const float3 triU = lerp(1 - fUp, fUp, (float3)offU);
            const float wu = triU.x * triU.y * triU.z;
            inherited += historyTex.Load(int3(ProbeTile(slotU, cUp) + int2(tid.xy), 0)) * wu;
            inheritW += wu;
        }
    }
    const float hyst = wake ? 0.70 : reloc ? 0.86 : (drift || hot > 0.5) ? 0.80 : 0.95;
    float4 light = valid ? lerp(fresh, old, hyst) : (inheritW > 1e-3 ? lerp(fresh, inherited / inheritW, 0.80) : fresh);
    if (drift && tid.x >= 1 && tid.x <= 6 && tid.y >= 1 && tid.y <= 6)
        InterlockedAdd(g_probeHot, 1u);
    outTex[texel] = light;
    const float msmeFast = (!valid && inheritW > 1e-3) ? dot(light.rgb, kLumP) : fastL;
    const float2 updM8 = (valid && any(oldM > 1e-4)) ? lerp(freshM, oldM, reloc ? 0.86 : 0.95) : freshM;
    probeDepthOut[dt] = float4(updM8, msmeFast, var);
    if (hiRes0)
    {
        const int2 tile14 = ProbeDepthTile(slot, 0, true);
        [loop] for (uint idx = gi; idx < 196; idx += 64)
        {
            const int2 tp = int2(idx % 14, idx / 14);
            const int2 p14 = tile14 + tp;
            const float2 oldM14 = srcTex.Load(int3(p14, 0)).xy;
            const float3 nD = OctDecode((OctInterior(tp, 12) + 0.5) / 12.0 * 2.0 - 1.0);
            float2 m24 = 0, m6 = 0;
            float mw24 = 0, mw6 = 0;
            [loop] for (int r1 = 0; r1 < 64; r1++)
            {
                const float w1 = max(dot(nD, g_probeDir[r1].xyz), 0);
                const float c2 = w1 * w1, c4 = c2 * c2, c8 = c4 * c4;
                const float wd24 = c8 * c8 * c8; // cos^24
                const float wd6 = c4 * c2;       // cos^6 fallback
                const float d1 = min(g_probeDir[r1].w, maxDistance);
                m24 += float2(d1, d1 * d1) * wd24;
                mw24 += wd24;
                m6 += float2(d1, d1 * d1) * wd6;
                mw6 += wd6;
            }
            const float2 freshM14 = mw24 > 1e-4 ? m24 / mw24 : (mw6 > 1e-4 ? m6 / mw6 : oldM14);
            const bool valid14 = valid && any(oldM14 > 1e-4);
            probeDepthOut[p14] = float4(valid14 ? lerp(freshM14, oldM14, reloc ? 0.86 : 0.95) : freshM14, 0, 0);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0)
    {
        // Inside geometry: most rays end within 0.35 m (in a wall); or under the ground: the rays going up nearly all
        // meet the ground's underside within 16 m while those going down nearly all meet nothing (the grid is empty below
        // the ground's fill). Under a roof the floor stops the rays going down.
        float closeShare = 0, frontMin = 1e9, upRays = 0, upClosed = 0, upMin = 1e9, downRays = 0, downOpen = 0;
        float3 pushSum = 0;
        float pushWeight = 0;
        [loop] for (int k = 0; k < 64; k++)
        {
            const float d = g_probeDir[k].w, dz = g_probeDir[k].z;
            closeShare += d < 0.35 * sp ? 1 : 0;
            frontMin = min(frontMin, d);
            if (d < 0.35 * sp)
            {
                const float pw = 0.35 * sp - d;
                pushSum -= g_probeDir[k].xyz * pw;
                pushWeight += pw;
            }
            if (dz > 0.3)
            {
                upRays++;
                if (d < 15.9)
                {
                    upClosed++;
                    upMin = min(upMin, d);
                }
            }
            if (dz < -0.3)
            {
                downRays++;
                downOpen += d >= 15.9 ? 1 : 0;
            }
        }
        const bool underground = upClosed > 0.8 * upRays && downOpen > 0.8 * downRays && upRays > 0 && downRays > 0;
        // Kept slowly (0.9): a probe by a wall whose share of 64 rays wavered went on and off.
        const float inside = underground ? 1 : saturate(closeShare / 48);
        outTex[st] = float4(ProbeKey(wc), 1 + (valid ? lerp(inside, state.w - 1, 0.9) : inside));
        // Relocation (DDGI's, by our classification): weighted sum of close rays with damping + freeze once settled.
        const bool settled = valid && !underground && !reloc && hot < -6.5;
        float3 moved = offset;
        if (underground)
            moved.z += min(upMin + 0.25 * sp, 0.45 * sp);
        else if (!settled && pushWeight > 1e-4)
        {
            const float3 avgPush = pushSum / pushWeight;
            const float maxPen = 0.35 * sp - frontMin;
            const float3 stepVec = avgPush * min(maxPen, 0.25 * sp) * 0.50;
            if (!valid || length(stepVec) >= 0.015 * sp)
                moved += stepVec;
        }
        const float3 clampedMoved = clamp(moved, -0.45 * sp, 0.45 * sp);
        const bool bigShift = leakFix && valid && (underground || !settled) && length(clampedMoved - offset) > 0.08 * sp;
        float nextW = !fast ? 0 : g_probeHot >= 3u ? 12 : max(hot - 1, -8);
        if (!valid && initFix && fast)
            nextW = max(nextW, 6);
        if (bigShift)
            nextW = 102.0;
        else if (reloc && offsetHot.w > 101.5)
            nextW = 101.0;
        else if (reloc)
            nextW = 0.0;
        outTex[ot] = float4(clampedMoved, nextW);
    }
}

// GI v2: the light (rgb) and occlusion (a) at P for the normal N from the 8 probes around it, with DDGI's weights
// (trilinear, the side the normal faces, Chebyshev visibility from the probe's distances, probes inside walls nearly
// out). The point is moved off the surface towards the normal and the camera (DDGI's bias: a surface's own distance
// otherwise fails the visibility). inside: how far P lies in the probe grid (0 at its edge, 1 from two probes in), for
// the blend with the cones.
float4 ProbeLight(float3 P, float3 N, int c, int probeRoom, bool omniLeaf, out float inside)
{
    const float sp = CascadeSpacing(c);
    const int3 origin = ProbeOrigin(c);
    const float3 V = normalize(float3(toWorldX.w, toWorldY.w, toWorldZ.w) - P);
    const float3 biasRaw = omniLeaf ? (float3(0, 0, 0.5) + V * 0.5) : (N * 0.7 + V * 0.3);
    const float3 biasDir = dot(biasRaw, biasRaw) > 1e-6 ? normalize(biasRaw) : N;
    const float3 Pb = P + biasDir * (0.22 * sp);
    const float3 g = Pb / sp - 0.5 - origin;
    const float3 room = min(g, (kProbeN - 1) - g);
    const bool leakFix = (options & (1u << 24)) != 0;
    const bool initFix = (options & (1u << 26)) != 0;
    const bool cascFix = (options & (1u << 28)) != 0;
    if (cascFix)
    {
        const float3 eye = float3(toWorldX.w, toWorldY.w, toWorldZ.w);
        // Radii staggered away from voxel cascade transitions (voxel transitions sit at ~9.6..14.5 * 2^l m):
        // C0: 4.2..6.6 m, C1: 7.4..11.6 m, C2: 14.8..23.2 m, C3: 29.7..46.4 m, C4: 72..112 m.
        const float rXY = (c == 0) ? 6.6 : (c < kProbeCascades - 1 ? 11.6 * sp : 112.0);
        const float rZ = (c == 0) ? 3.1 : (c < kProbeCascades - 1 ? 5.8 * sp : 56.0);
        const float eDist = length(float3((Pb.xy - eye.xy) / rXY, (Pb.z - eye.z) / rZ));
        const float wRad = 1.0 - smoothstep(0.64, 1.0, eDist);
        const float margin = (initFix && c < kProbeCascades - 1) ? 1.0 : 0.0;
        const float wBox = saturate((min(room.x, min(room.y, room.z)) - margin) / (c == kProbeCascades - 1 ? 4.0 : 1.5));
        inside = min(wRad, wBox);
    }
    else if (initFix && c < kProbeCascades - 1)
        inside = saturate((min(room.x, min(room.y, room.z)) - 1.0) / 2.0);
    else
        inside = saturate(min(room.x, min(room.y, room.z)) / (c == kProbeCascades - 1 ? 6 : 2));
    if (inside <= 0)
        return 0;
    const int3 base = (int3)floor(g);
    const float3 f = g - base;
    const float2 oct = OctEncode(N) * 0.5 + 0.5;
    const float2 octUp = omniLeaf ? (OctEncode(normalize(float3(0, 0, 1) + V * 0.3)) * 0.5 + 0.5) : 0;
    const float2 octDn = omniLeaf ? (OctEncode(float3(0, 0, -1)) * 0.5 + 0.5) : 0;
    float4 sum = 0;
    float weights = 0;
    [loop] for (int i = 0; i < 8; i++)
    {
        const int3 off = int3(i & 1, (i >> 1) & 1, i >> 2);
        const int3 wc = origin + base + off;
        const int slot = ProbeSlot(wc);
        const float4 state = probeTex.Load(int3(ProbeStateTexel(slot, c), 0));
        if (state.w < 1 || any(state.xyz != ProbeKey(wc)))
            continue;
        const float3 tri = lerp(1 - f, f, (float3)off);
        const float3 probePos = ProbePos(wc, c) + probeTex.Load(int3(ProbeOffsetTexel(slot, c), 0)).xyz; // relocated
        const float facing = omniLeaf ? 0.7 : (dot(normalize(probePos - P), N) + 1) * 0.5;
        float w = (facing * facing + 0.2) * lerp(1, 0.02, saturate((state.w - 1.4) / 0.4));
        // Visibility: the biased point's distance from the probe against the probe's distances that way.
        const float3 fromProbe = Pb - probePos;
        const float dist = length(fromProbe);
        const float2 dOct = OctEncode(fromProbe / max(dist, 1e-4)) * 0.5 + 0.5;
        const bool hiRes0 = (options & (1u << 27)) != 0;
        const float depthInner = (c == 0 && hiRes0) ? 12.0 : 6.0;
        const float2 m = probeDepthTex.SampleLevel(linearClamp, (ProbeDepthTile(slot, c, hiRes0) + 1.0 + dOct * depthInner) / kProbeDepthAtlas, 0).xy;
        const float variance = abs(m.y - m.x * m.x);
        const float over = max(dist - m.x, 0);
        const float chebyshev = dist <= m.x ? 1 : variance / (variance + over * over);
        if (visAreas[0].w > 0) // negative: no visibility test (CRYMT_GI_PROBEVIS=0, to measure what it stops)
            w *= max(chebyshev * chebyshev * chebyshev, leakFix ? 0.001 : 0.05);
        if (leakFix && visAreas[0].x > 0.5 && (probeRoom >= 0 ? !InVisArea(probeRoom, probePos) : VisAreaAtPad(probePos, 0.0) >= 0))
            w *= 0.002;
        if (!omniLeaf && c <= 1 && leakFix && w > 1e-4 && dot(probePos - P, N) < 0.0)
        {
            const float3 segA = P + N * 0.10;
            const float3 seg = probePos - segA;
            const float segLen = length(seg);
            if (segLen > 0.05)
            {
                const int steps = clamp((int)ceil(segLen / 0.14), 3, 4);
                [loop] for (int si = 0; si < steps; si++)
                {
                    const float ts = lerp(0.10, 0.90, (float)si / (float)(steps - 1));
                    const float3 Q = segA + seg * ts;
                    if (InGrid(0, Q, 0) && LoadGrid(0, Q).a > 0.80)
                    {
                        w = 0.0;
                        break;
                    }
                }
            }
        }
        // Tiny weights crushed (DDGI): a sliver of a probe's weight no longer lifts a dark corner.
        if (w < 0.2)
            w *= w * w / 0.04;
        w *= tri.x * tri.y * tri.z;
        if (omniLeaf)
        {
            const float4 pUp = probeTex.SampleLevel(linearClamp, (ProbeTile(slot, c) + 1 + octUp * 6) / kProbeAtlas, 0);
            const float4 pDn = probeTex.SampleLevel(linearClamp, (ProbeTile(slot, c) + 1 + octDn * 6) / kProbeAtlas, 0);
            sum += (pUp * 0.65 + pDn * 0.35) * w;
        }
        else
            sum += probeTex.SampleLevel(linearClamp, (ProbeTile(slot, c) + 1 + oct * 6) / kProbeAtlas, 0) * w;
        weights += w;
    }
    if (weights <= 1e-7)
    {
        inside = 0;
        return 0;
    }
    return sum / weights;
}

[numthreads(8, 8, 1)]
void trace(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)giSize.x || id.y >= (uint)giSize.y)
        return;
    float2 uv = GiDepthUv(id.xy);
    float4 result = 0;
    bool thin = false;
    float d0 = depthTex.SampleLevel(pointClamp, uv, 0);
    if (d0 >= kWeaponDepth && d0 < 0.99999)
    {
        float3 P = ViewPosUnjit(uv);
        float2 px = GiScale() / fullSize; // one GI texel: smoother normals than neighbouring depth pixels
        float3 pr = ViewPosUnjit(uv + float2(px.x, 0)), pl = ViewPosUnjit(uv - float2(px.x, 0));
        float3 pd = ViewPosUnjit(uv + float2(0, px.y)), pu = ViewPosUnjit(uv - float2(0, px.y));
        // A thin feature in front (a grass blade, twig, leaf edge a texel or two wide): the neighbours on both sides along
        // x or y lie farther by a step. Its normal from depth is arbitrary (both differences cross to what is behind),
        // so its occlusion was chance: the cones lifted along it started inside the bush (black) or outside it (full
        // ambient), bright strokes on black shade under canopy that moved with the jitter and the wind.
        float jump = 0.05 * P.z + 0.05;
        thin = ((uint)options & 256) != 0 && ((pr.z - P.z > jump && pl.z - P.z > jump) || (pd.z - P.z > jump && pu.z - P.z > jump));
        float3 dx = abs(pr.z - P.z) < abs(P.z - pl.z) ? pr - P : P - pl;
        float3 dy = abs(pd.z - P.z) < abs(P.z - pu.z) ? pd - P : P - pu;
        float3 N = normalize(cross(dx, dy));
        // A wide estimate (central differences three GI texels each way) averages across the faces of low-poly round
        // meshes, where the narrow one is flat per face (faces showed in the GI). Used where each pair's midpoint lies on
        // the surface (within 15% of the pair's span: no crease or step in the window); options & 8: narrow only.
        if (((uint)options & 8) == 0)
        {
            float2 wide = px * 3;
            float3 wr = ViewPosUnjit(uv + float2(wide.x, 0)), wl = ViewPosUnjit(uv - float2(wide.x, 0));
            float3 wd = ViewPosUnjit(uv + float2(0, wide.y)), wu = ViewPosUnjit(uv - float2(0, wide.y));
            float3 sx = wr - wl, sy = wd - wu;
            float mx = length((wr + wl) * 0.5 - P) / max(length(sx), 1e-5);
            float my = length((wd + wu) * 0.5 - P) / max(length(sy), 1e-5);
            float wSmooth = 1.0 - smoothstep(0.08, 0.18, max(mx, my));
            float3 Nw = cross(sx, sy);
            if (wSmooth > 1e-4 && dot(Nw, Nw) > 1e-12)
                N = normalize(lerp(N, normalize(Nw), wSmooth));
        }
        if (dot(N, P) > 0)
            N = -N; // facing the camera
        float noise = frac(52.9829189 * frac(dot(float2(id.xy), float2(0.06711056, 0.00583715))) + ((options & 1u) ? 0 : FramePhase() * 0.618034));
        // (The screen part - bounce and occlusion traced on screen with a visibility bitmask, CRYMT_GI_SCREEN, off
        // since 2026-11-10 - was removed 2026-11-15: noisy, at odds with the rest of the GI; tag experiments-2026-11-15.)
        // Near the GI alone, then over 1.5 x that the engine's baked occlusion takes over (the shader patch's
        // CryMT_GIBakedMix, the same window): full up to options >> 16 (5 bits) x 2 metres, none from 2.5 x that on.
        float fadeStart = (float)(((uint)options >> 16) & 31u) * 2;
        float fade = fadeStart > 0 ? saturate((fadeStart * 2.5 - P.z) / (fadeStart * 1.5)) : saturate(1 - P.z / maxDistance);
        if (voxParams.y > 0)
        {
            // Five cones of 60 degrees (the normal and four around it, turned per texel) through the voxel grid, from a
            // point lifted off the surface by two cells, from two cells on: the lowest edge of a side cone's first
            // sample stays about a cell above the surface (no self-occlusion); near geometry off screen counts too.
            float3 Pe = float3(P.xy, -P.z), Ne = float3(N.xy, -N.z);
            float3 Pw = float3(dot(float4(Pe, 1), toWorldX), dot(float4(Pe, 1), toWorldY), dot(float4(Pe, 1), toWorldZ));
            float3 Nw = normalize(float3(dot(Ne, toWorldX.xyz), dot(Ne, toWorldY.xyz), dot(Ne, toWorldZ.xyz)));
            const int2 fpx = clamp(int2(uv * fullSize), 0, int2(fullSize) - 1);
            const bool leafTrace = ((options & (1u << 25)) != 0) && giFoliageTex.Load(int3(fpx, 0)) > 0.8;
            const float3 toEye = normalize(float3(toWorldX.w, toWorldY.w, toWorldZ.w) - Pw);
            if (leafTrace)
            {
                Nw = normalize(float3(0, 0, 0.8) + toEye * 0.2);
                thin = false;
            }
            float3 T = normalize(cross(abs(Nw.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0), Nw));
            float3 B = cross(Nw, T);
            const bool cascFix = ((uint)options & (1u << 28)) != 0;
            const float lvs = cascFix ? LocalVoxelSize(Pw) : voxParams.x;
            const float3 liftDir = leafTrace ? normalize(float3(0, 0, 0.5) + toEye * 0.5) : Nw;
            float liftDist = cascFix ? clamp(lvs * 0.75, voxParams.x * 2.0, 0.65) : (voxParams.x * 2.0);
            if (cascFix && !leafTrace)
            {
                const float3 Pmid = Pw + liftDir * (liftDist * 0.65);
                const float3 Pnear = Pw + liftDir * (voxParams.x * 0.65);
                if (InGrid(0, Pmid, 0))
                {
                    if (LoadGrid(0, Pmid).a > 0.5 && LoadGrid(0, Pnear).a < 0.5)
                        liftDist *= 0.45;
                }
                else if (InGrid(1, Pmid, 0))
                {
                    if (LoadGrid(1, Pmid).a > 0.5 && LoadGrid(1, Pnear).a < 0.5)
                        liftDist *= 0.45;
                }
            }
            float3 O = Pw + liftDir * liftDist;
            float start = cascFix ? max(voxParams.x * 2.0, lvs * 1.15) : (voxParams.x * 2.0);
            const int area = VisAreaAt(Pw);
            if (area >= 0 && visAreas[0].y > 0.5)
                SetRoom(area);
            const int probeRoom = ((options & (1u << 24)) != 0 && visAreas[0].y > 0.5) ? VisAreaAt(Pw + Nw * 0.35) : -1;
            // GI v2: the probes inside their grid, the cones beyond it and across its last two probes. |visAreas[0].w|:
            // the probes' strength, + 100 when the cones keep the occlusion everywhere and the probes give the light only
            // (the user, 2026-11-14: walking, surfaces the GI had darkened came out lighter where the probes took over:
            // a probe hangs up to a metre off the surface and misses the occlusion close to it).
            float probeIn = 0;
            const float probeW = abs(visAreas[0].w);
            const bool probeLightOnly = probeW >= 100;
            const float probeStrength = probeLightOnly ? probeW - 100 : probeW;
            // The finest cascade that holds the point, blended to the next over its last two probes (0.5 -> 1 -> 2 m).
            float4 probe = 0;
            if (visAreas[0].w != 0)
            {
                float rest = 1; // the share the finer cascades left
                [loop] for (int pc = 0; pc < kProbeCascades && rest > 0; pc++)
                {
                    float inC = 0;
                    const float4 pl = ProbeLight(Pw, Nw, pc, probeRoom, leafTrace, inC);
                    probe += pl * inC * rest;
                    probeIn += inC * rest;
                    rest *= 1 - inC;
                }
                probe = probeIn > 0 ? probe / probeIn : 0;
            }
            float3 farLight = 0;
            float farOcc = 0;
            // Far (options & 4, CRYMT_GI_FARPROBES): with the probes there, past 32 m their occlusion too (from 16 m on,
            // blended) and no cones traced; the cones keep the near occlusion the probes miss (a probe hangs up to a
            // spacing off the surface).
            const bool giOpt = ((uint)visAreas[kProbeOptions].x & 8u) != 0;
            const bool farProbes = ((uint)options & 4) != 0 && probeIn >= 1 && P.z > 32;
            if (!farProbes && (probeIn < 1 || probeLightOnly))
            {
                // Occlusion as the engine's ambient means it: the sky taken away (visAreas[kProbeOptions].y, CRYMT_GI_SKYOCC).
                // Each cone's occlusion counts by its share above the horizon (0.5 + its direction's z: a 30-degree cone is
                // wholly above at z 0.5); the ground a wall's lower cones meet is no lost sky, its light still comes as
                // bounce. Without it open walls came out x0.6 of no GI past the probes (mine walk test, 2026-11-15).
                const bool skyOcc = visAreas[kProbeOptions].y > 0.5;
                const bool occOnly = giOpt && probeIn >= 1 && probeLightOnly;
                const float effOccFar = (cascFix && occRange.x > 0)
                    ? occRange.x * (1.0 + 0.5 * saturate((lvs - 0.5) / 1.5))
                    : occRange.x;
                const float coneReach = (occOnly && effOccFar > 0)
                    ? min(voxParams.z, cascFix ? (start + effOccFar) : effOccFar)
                    : voxParams.z;
                float occWeight = 0;
                [loop] for (int c = 0; c < 5; c++)
                {
                    const float a = (c - 1 + noise) * 1.5707963;
                    const float3 dir = (c == 0) ? Nw : normalize(Nw * 0.5 + (T * cos(a) + B * sin(a)) * 0.866);
                    const float wCone = (c == 0) ? 1.0 : 0.5;
                    const float cSeed = (c == 0) ? noise : (noise + (c - 1) * 0.25);
                    const float4 cone = ConeTrace(O, dir, 0.577, start, coneReach, false, true, Pw, Nw, cSeed, occOnly, effOccFar);
                    const float sky = skyOcc ? (area >= 0 ? max(saturate(0.5 + dir.z), 0.35) : saturate(0.5 + dir.z))
                                             : ((cascFix && area < 0) ? lerp(1.0, 0.85, saturate(-dir.z)) : 1.0);
                    farLight += cone.rgb * wCone;
                    farOcc += cone.a * wCone * sky;
                    occWeight += wCone * sky;
                }
                farLight *= voxParams.w / 3;
                farOcc = occWeight > 0.05 ? farOcc / occWeight : 0; // facing straight down: no sky to lose
            }
            if (visAreas[0].w != 0 && probeIn < 1)
            {
                // The cones' light matched to the probes': at the grid's edge (both traced) every 8th pixel each way adds
                // the two lights' luminance to this frame's sums; the probes pass turns last frame's into the ratio.
                const float3 kLum = float3(0.2126, 0.7152, 0.0722);
                if (probeIn > 0.05 && (!cascFix || probeIn < 0.95) && ((id.x | id.y) & 7) == 0)
                {
                    const uint now = ((uint)frame & 1) * 3;
                    uint ignored;
                    InterlockedAdd(probeMatch[now], (uint)(dot(probe.rgb * probeStrength, kLum) * 4096), ignored);
                    InterlockedAdd(probeMatch[now + 1], (uint)(dot(farLight, kLum) * 4096), ignored);
                    InterlockedAdd(probeMatch[now + 2], 1, ignored);
                }
                if (probeMatch[7] != 0)
                    farLight *= asfloat(probeMatch[6]);
            }
            farLight = lerp(farLight, probe.rgb * probeStrength, probeIn); // the probes' own strength (CRYMT_GI_PROBESTRENGTH)
            if (!probeLightOnly)
                farOcc = lerp(farOcc, probe.a, probeIn);
            else if (((uint)options & 4) != 0)
                farOcc = lerp(farOcc, probe.a, probeIn * saturate((P.z - 16) / 16));
            // Indoors: a VisArea; else the cover above (houses without one): the roof texture half a metre off the
            // surface and, when the two strengths differ, a ray up leaned off the surface and turned per texel. The
            // VisArea is asked half a metre in front of the surface: its 0.3 m margin took a building's outer walls for
            // its room (mine's yard: an outer wall kept the indoor strength, x0.16 against no GI).
            float roof = VisAreaAt(Pw + Nw * 0.5) >= 0 ? 1 : 0;
            if (roof < 1 && ((uint)options & 128) != 0) // CRYMT_GI_ROOFCELLS=1
                roof = max(roof, RoofAt(Pw + Nw * (voxParams.x * 2)));
            if (roof < 1 && occRange.y != motionParams.w)
            {
                float ra = noise * 6.2831853;
                float3 up = normalize(float3(0, 0, 1) + Nw * 0.5 + (T * cos(ra) + B * sin(ra)) * 0.25);
                const float rcStart = cascFix ? max(voxParams.x, lvs * 0.75) * (1.0 + 0.5 * frac(noise + 0.5)) : voxParams.x * (1 + frac(noise + 0.5));
                const float upReach = cascFix ? max(occRange.x > 0 ? occRange.x * 0.7 : 11.0, 11.0) : (occRange.x > 0 ? occRange.x * 0.5 : 8.0);
                const float sideReach = occRange.x > 0 ? occRange.x * 0.5 : 8.0;
                const float cover = RoofCover(O, up, frac(noise + 0.5), rcStart, upReach);
                float closed = 0;
                [loop] for (int k = 0; k < 4; k++)
                {
                    const float a = ra + k * 1.5707963;
                    const float fk = frac(noise + 0.25 * k);
                    const float skStart = cascFix ? max(voxParams.x, lvs * 0.75) * (1.0 + 0.5 * fk) : voxParams.x * (1 + fk);
                    closed += RoofCover(O, float3(cos(a), sin(a), 0), fk, skStart, sideReach);
                }
                const float enclosed = saturate((closed / 4.0 - 0.25) / 0.5);
                const float overheadShare = cascFix ? max(enclosed, cover * 0.55) : enclosed;
                roof = max(roof, cover * overheadShare);
            }
            if (debug == 4) // the indoor share (VisArea, roof) as occlusion
            {
                outTex[id.xy] = float4(0, 0, 0, roof * 0.8);
                return;
            }
            // Near occlusion (Num3 / CRYMT_GI_NEAROCC with the voxelized geometry): five short cones (2 m) from close to
            // the surface (voxParams2.y/z cells), occlusion only, each sample counting only for its part above the
            // surface's own plane (else the surface shades itself). Adds darkening under and beside nearby objects;
            // the cones above keep the light and the look of foliage.
            if (voxParams2.w > 0)
            {
                float3 On = Pw + Nw * (voxParams.x * voxParams2.y);
                float nearStart = voxParams.x * voxParams2.z;
                float near = 0;
                [loop] for (int k = 0; k < 5; k++)
                {
                    const float a = (k - 1 + noise + 0.5) * 1.5707963;
                    const float3 dir = (k == 0) ? Nw : normalize(Nw * 0.5 + (T * cos(a) + B * sin(a)) * 0.866);
                    const float wCone = (k == 0) ? 1.0 : 0.5;
                    const float kSeed = (k == 0) ? noise : (noise + (k - 1) * 0.25);
                    near += ConeTrace(On, dir, 0.577, nearStart, 2.0, true, true, Pw, Nw, kSeed, giOpt, occRange.x).a * wCone;
                }
                farOcc = 1 - (1 - farOcc) * (1 - saturate(near / 3 * voxParams2.w));
            }
            // The grid's outer edge: the voxel part fades over the outer level's last 16 cells (32 m), else it ended in a
            // sharp line where the pixels left the grid (the user, village beach 2026-11-13: a hard edge that did not move
            // with the GI's distance).
            const float outer = saturate(EdgeCells(3, Pw, 0) / 16.0);
            farLight *= outer;
            farOcc *= outer;
            result = float4(farLight, Strengthen(saturate(farOcc * voxParams2.x), roof)) * fade;
        }
        // No grid (not ready yet, CRYMT_GI_VOXELS=0): no GI.
    }
    if (debug == 2) // CRYMT_GI_DEBUG=2: the occlusion only, 3: the bounce light only (measurements), 4: the VisArea mask
        result.rgb = 0;

    if (debug == 3)
        result.a = 0;
    // Thin: marked for the filter with the occlusion stored as -1 - a (a in 0..1); the filter gives it its surroundings'.
    outTex[id.xy] = thin ? float4(result.rgb, -1 - result.a) : result;
}

// Reproject 3P moving objects via previous frame's object-MV buffer instead of hard-resetting history to 0,
// while smoothly attenuating static-wall history only on true foreground disocclusions. `radius` carries prevOmbShutter.
float ReprojectDynamicHistory(float2 curUv, float curZ, inout float2 prevUv, inout float prevExpectedZ)
{
    if (radius <= 1e-4)
        return 1.0;
    const int2 lim = int2(fullSize) - 1;
    const float farZ = depthParams.y / max(1.0 + depthParams.x, 1e-7);
    const float2 curShift = GiCurShift();
    const float2 prevShift = GiPrevShift();
    const float2 camMvUnjit = (prevUv - prevShift) - (curUv - curShift);
    const float camMovePx = length(camMvUnjit * fullSize);
    const float prevCamZ = prevExpectedZ;

    const int2 curPx = clamp(int2(curUv * fullSize), 0, lim);
    const float4 omvC = giPrevObjMvTex.Load(int3(curPx, 0));
    if (omvC.w > 0.25 && omvC.w < 1.75)
    {
        const float2 objMvC = (omvC.w > 0.75) ? omvC.xy : (omvC.xy / max(radius, 0.05));
        const float objZC = omvC.z * farZ;
        const float objPxC = length(objMvC * fullSize);
        if (all(isfinite(objMvC)) && abs(objZC - curZ) < 0.08 * curZ + 0.15 &&
            ((camMovePx < 3.0 && objPxC < 24.0) || (camMovePx >= 3.0 && objPxC < 3.5)))
        {
            const float2 newUv = curUv + objMvC - curShift + prevShift;
            if (all(newUv >= 0.0) && all(newUv <= 1.0))
            {
                prevUv = newUv;
                prevExpectedZ = objZC;
                const float relPx = length((objMvC - camMvUnjit) * fullSize);
                return lerp(1.0, 0.60, saturate((relPx - 2.5) / 10.0));
            }
        }
    }

    const int2 prevPx = clamp(int2(prevUv * fullSize), 0, lim);
    const float4 omvP = giPrevObjMvTex.Load(int3(prevPx, 0));
    if (omvP.w > 0.25 && omvP.w < 1.75)
    {
        const float2 objMvP = (omvP.w > 0.75) ? omvP.xy : (omvP.xy / max(radius, 0.05));
        const float objZP = omvP.z * farZ;
        if (all(isfinite(objMvP)))
        {
            const float relPx = length((objMvP - camMvUnjit) * fullSize);
            if (abs(objZP - prevCamZ) < 0.08 * prevCamZ + 0.15)
            {
                const float2 newUv = curUv + objMvP - curShift + prevShift;
                if (all(newUv >= 0.0) && all(newUv <= 1.0))
                {
                    prevUv = newUv;
                    prevExpectedZ = objZP;
                    return lerp(1.0, 0.60, saturate((relPx - 2.5) / 10.0));
                }
            }
            if (objZP < prevCamZ - (0.04 * prevCamZ + 0.08) && relPx > 1.25)
                return saturate(1.0 - (relPx - 1.0) / 1.5);
        }
    }
    return 1.0;
}

// 5x5 depth+normal-aware blur of the raw result, then temporal blend with reprojected history.
groupshared float3 g_filtPos[14][14];
groupshared float4 g_filtNormZ[12][12];

[numthreads(8, 8, 1)]
void filter(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    const int2 gBase = int2(gid.xy) * 8 - 3;
    [loop] for (uint pIdx = gi; pIdx < 196; pIdx += 64)
    {
        const int ly = (int)(pIdx / 14);
        const int lx = (int)(pIdx % 14);
        const int2 gp = clamp(gBase + int2(lx, ly), 0, int2(giSize) - 1);
        const float2 duv = GiDepthUv(gp);
        const float dd = depthTex.SampleLevel(pointClamp, duv, 0);
        float3 vp = ViewPosAtUnjit(duv, dd);
        if (dd < kWeaponDepth || dd >= 0.99999)
            vp.xy = float2(1e9, 0.0); // invalid surface normal marker while preserving real Z distance in vp.z
        g_filtPos[ly][lx] = vp;
    }
    GroupMemoryBarrierWithGroupSync();
    [loop] for (uint nIdx = gi; nIdx < 144; nIdx += 64)
    {
        const int ny = (int)(nIdx / 12);
        const int nx = (int)(nIdx % 12);
        const int2 p = int2(nx + 1, ny + 1);
        const float3 pc = g_filtPos[p.y][p.x];
        float3 N = 0;
        if (pc.x < 1e8)
        {
            const float3 pr = g_filtPos[p.y][p.x + 1], pl = g_filtPos[p.y][p.x - 1];
            const float3 pd = g_filtPos[p.y + 1][p.x], pu = g_filtPos[p.y - 1][p.x];
            const bool okR = pr.x < 1e8, okL = pl.x < 1e8, okD = pd.x < 1e8, okU = pu.x < 1e8;
            if ((okR || okL) && (okD || okU))
            {
                const float3 dx = (okR && okL) ? (abs(pr.z - pc.z) < abs(pc.z - pl.z) ? pr - pc : pc - pl) : (okR ? pr - pc : pc - pl);
                const float3 dy = (okD && okU) ? (abs(pd.z - pc.z) < abs(pc.z - pu.z) ? pd - pc : pc - pu) : (okD ? pd - pc : pc - pu);
                const float3 cr = cross(dx, dy);
                const float len2 = dot(cr, cr);
                if (len2 > 1e-12)
                {
                    N = cr * rsqrt(len2);
                    if (dot(N, pc) > 0)
                        N = -N;
                }
            }
        }
        g_filtNormZ[ny][nx] = float4(N, pc.z);
    }
    GroupMemoryBarrierWithGroupSync();
    if (id.x >= (uint)giSize.x || id.y >= (uint)giSize.y)
        return;
    float2 uv = (id.xy + 0.5) / giSize;
    if (depthTex.SampleLevel(pointClamp, GiDepthUv(id.xy), 0) < kWeaponDepth)
    {
        outTex[id.xy] = 0;
        distOut[id.xy] = 0;
        return;
    }
    const int2 gtid = int2(id.xy) - int2(gid.xy) * 8;
    const float4 nzC = g_filtNormZ[gtid.y + 2][gtid.x + 2];
    const bool hasNc = dot(nzC.xyz, nzC.xyz) > 0.5;
    float zc = nzC.w;
    float4 sum = 0, sum2 = 0, around = 0, sumD = 0, sum2D = 0;
    float4 minD = 1e9, maxD = -1e9;
    bool hasD = false;
    float weights = 0, aroundWeights = 0, weightsD = 0;
    float zmin = zc, zmax = zc;
    float4 own = srcTex.SampleLevel(pointClamp, uv, 0);
    const uint leafLoose = ((uint)visAreas[kProbeOptions].x >> 15) & 15;
    const float maskValC = giFoliageTex.Load(int3(clamp(int2(GiDepthUv(id.xy) * fullSize), 0, int2(fullSize) - 1), 0));
    const bool leafC = leafLoose != 0 && maskValC > 0.8;
    const bool anyLeafC = maskValC > 0.5;
    const bool normBilat = ((uint)options & (1u << 29)) != 0;
    bool thinHere = own.a < -0.5;
    [unroll] for (int y = -2; y <= 2; y++)
        [unroll] for (int x = -2; x <= 2; x++)
        {
            float2 suv = uv + float2(x, y) / giSize;
            float spatial = 3 - 0.5 * (abs(x) + abs(y));
            const float4 nzS = g_filtNormZ[gtid.y + y + 2][gtid.x + x + 2];
            const float zs = nzS.w;
            if (abs(x) <= 1 && abs(y) <= 1)
            {
                zmin = min(zmin, zs);
                zmax = max(zmax, zs);
            }
            float tz = 0.03 * zc + 0.05;
            const float maskValS = giFoliageTex.Load(int3(clamp(int2(GiDepthUv(int2(id.xy) + int2(x, y)) * fullSize), 0, int2(fullSize) - 1), 0));
            if (leafC && maskValS > 0.8)
                tz *= leafLoose;
            float w = exp(-abs(zs - zc) / tz) * spatial;
            const float wd = w;
            if (normBilat && !thinHere && hasNc && !anyLeafC && maskValS <= 0.5 && dot(nzS.xyz, nzS.xyz) > 0.5)
            {
                const float nd = saturate(dot(nzC.xyz, nzS.xyz));
                const float nd2 = nd * nd;
                w *= lerp(0.02, 1.0, nd2 * nd2 * nd);
            }
            float4 s = srcTex.SampleLevel(pointClamp, suv, 0);
            if (s.a < -0.5)
            {
                // A thin feature's own value counts only for itself, when nothing around is a surface.
                if (x == 0 && y == 0)
                {
                    s.a = -1 - s.a;
                    sum += s * w * 0.01;
                    sum2 += s * s * w * 0.01;
                    weights += w * 0.01;
                }
                continue;
            }
            if (abs(x) <= 1 && abs(y) <= 1)
            {
                sumD += s * wd;
                sum2D += s * s * wd;
                weightsD += wd;
                if (abs(zs - zc) < tz && ((maskValS <= 0.5) == !anyLeafC))
                {
                    minD = min(minD, s);
                    maxD = max(maxD, s);
                    hasD = true;
                }
            }
            sum += s * w;
            sum2 += s * s * w;
            weights += w;
            around += s * spatial;
            aroundWeights += spatial;
        }
    if (thinHere && aroundWeights > 0)
    {
        // The surfaces around it, whatever their depth (it sits on or in front of them: their cover is its cover).
        float4 a = around / aroundWeights;
        sum = a;
        sum2 = a * a;
        weights = 1;
        weightsD = 0;
        hasD = false;
    }
    float3 V = ViewPosUnjit(GiDepthUv(id.xy));
    float4 prevClip = mul(float4(V.xy, -V.z, 1), reproj);
    float2 prevUv = float2(prevClip.x, -prevClip.y) / prevClip.w * 0.5 + 0.5 + GiPrevShift();
    if (occlusion > 0.5)
    {
        const int2 bpx = clamp(int2(GiDepthUv(id.xy) * fullSize), 0, int2(fullSize) - 1);
        const float2 bent = giBendTex.Load(int3(bpx, 0)).xy * bounce;
        if (all(abs(bent) < 0.1) && all(bent == bent))
            prevUv += bent;
    }
    float history = 0;
    // visAreas[kProbeOptions].x + 4 (CRYMT_GI_HISTRANGE=1, default off): the history's 2x2 texels taken by their distance - this
    // point's or within the 3x3 around (the DLAA / TAA jitter and the motion show a leaf's edge and the sky or the ground
    // behind in turn: the GI's occlusion there changed 10-12 / 255 a frame in a still view, 0.6 without the jitter) -, each
    // weighted bilinearly; else as before: any of the 2x2 at this distance, the history filtered bilinearly whatever theirs.
    const bool byRange = ((uint)visAreas[kProbeOptions].x & 4) != 0;
    const float2 curDepthUv = GiDepthUv(id.xy);
    float prevExpectedZ = prevClip.w;
    float histTrust = 1.0;
    if (!anyLeafC && prevClip.w > 0 && all(prevUv >= 0) && all(prevUv <= 1))
        histTrust = ReprojectDynamicHistory(curDepthUv, zc, prevUv, prevExpectedZ);
    float4 previous = 0;
    if (prevClip.w > 0 && histTrust > 0.01 && all(prevUv >= 0) && all(prevUv <= 1))
    {
        // Seen last frame if one of the 2x2 texels the history is filtered from was at this distance (one texel
        // alone misses on distant slopes, where the distance changes fast from row to row).
        const float2 tp = prevUv * giSize - 0.5;
        int2 p0 = int2(floor(tp));
        const float2 fr = tp - p0;
        float tolerance = (0.04 * prevExpectedZ + 0.05) * (leafC ? leafLoose : 1);
        float hw = 0;
        [unroll] for (int j = 0; j < 4; j++)
        {
            const int2 o = int2(j & 1, j >> 1);
            const int2 t = clamp(p0 + o, 0, int2(giSize) - 1);
            const float dp = distPrev[t];
            const bool here = abs(dp - prevExpectedZ) < tolerance;
            if (here)
                history = temporal * histTrust;
            if (byRange && (here || (dp > zmin - tolerance && dp < zmax + tolerance)))
            {
                const float bw = (o.x ? fr.x : 1 - fr.x) * (o.y ? fr.y : 1 - fr.y) + 1e-3;
                previous += historyTex.Load(int3(t, 0)) * bw;
                hw += bw;
            }
        }
        if (byRange)
        {
            history = hw > 0 ? temporal * histTrust : 0;
            previous /= max(hw, 1e-4);
        }
        else
            previous = historyTex.SampleLevel(linearClamp, prevUv, 0);
    }
    // History kept within the spread of this frame's neighbourhood: what it no longer has (moved shadows, revealed
    // surfaces) does not trail.
    float4 current = sum / max(weights, 1e-4);
    float4 sigmaBilat = sqrt(max(sum2 / max(weights, 1e-4) - current * current, 0));
    float4 sigma = sigmaBilat;
    if (weightsD > 1e-4)
    {
        float4 curD = sumD / weightsD;
        float4 sigmaDepth = sqrt(max(sum2D / weightsD - curD * curD, 0));
        sigma = max(sigmaBilat, sigmaDepth);
    }
    float4 result = current;
    // Leaves' own history weight (visAreas[kProbeOptions].x >> 5, percent; CRYMT_GI_LEAFTEMPORAL), the foliage mask at this texel.
    const uint leafTemporal = ((uint)visAreas[kProbeOptions].x >> 5) & 127;
    if (history > 0 && leafTemporal > 0 && giFoliageTex.Load(int3(GiDepthUv(id.xy) * fullSize, 0)) > 0.8)
        history = leafTemporal * 0.01;
    const float4 clampPad = float4(0.02, 0.02, 0.02, 0.01);
    float4 lo = current - 1.5 * sigma - clampPad;
    float4 hi = current + 1.5 * sigma + clampPad;
    if (hasD)
    {
        lo = min(lo, minD - clampPad);
        hi = max(hi, maxD + clampPad);
    }
    if (history > 0 && Finite(previous))
        result = lerp(current, clamp(previous, lo, hi), history);
    outTex[id.xy] = Finite(result) ? result : 0;
    if (debug == 1 && history == 0 && V.z < maxDistance) // CRYMT_GI_DEBUG=1: magenta where there was no history
        outTex[id.xy] = float4(4, 0, 4, 1);
    distOut[id.xy] = V.z;
}

// Full-size GI for the engine's pixel shaders: depth + normal-aware 3x3 bilateral upsample (normal term disabled on foliage).
groupshared float3 g_upPos[16][16];
groupshared float4 g_upGiNorm[36];

float3 UpNormalAt(int2 lp)
{
    if (any(lp < 1) || any(lp > 14))
        return 0;
    const float3 pc = g_upPos[lp.y][lp.x];
    if (pc.z <= 0)
        return 0;
    const float3 pr = g_upPos[lp.y][lp.x + 1], pl = g_upPos[lp.y][lp.x - 1];
    const float3 pd = g_upPos[lp.y + 1][lp.x], pu = g_upPos[lp.y - 1][lp.x];
    const bool okR = pr.z > 0, okL = pl.z > 0, okD = pd.z > 0, okU = pu.z > 0;
    if ((!okR && !okL) || (!okD && !okU))
        return 0;
    const float3 dx = (okR && okL) ? (abs(pr.z - pc.z) < abs(pc.z - pl.z) ? pr - pc : pc - pl) : (okR ? pr - pc : pc - pl);
    const float3 dy = (okD && okU) ? (abs(pd.z - pc.z) < abs(pc.z - pu.z) ? pd - pc : pc - pu) : (okD ? pd - pc : pc - pu);
    const float3 cr = cross(dx, dy);
    const float len2 = dot(cr, cr);
    if (len2 <= 1e-12)
        return 0;
    float3 N = cr * rsqrt(len2);
    return dot(N, pc) > 0 ? -N : N;
}

[numthreads(8, 8, 1)]
void upsample(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    const int2 uBase = int2(gid.xy) * 8 - 4;
    [loop] for (uint uIdx = gi; uIdx < 256; uIdx += 64)
    {
        const int ly = (int)(uIdx >> 4);
        const int lx = (int)(uIdx & 15);
        const int2 fp = clamp(uBase + int2(lx, ly), 0, int2(fullSize) - 1);
        const float dd = depthTex.Load(int3(fp, 0));
        g_upPos[ly][lx] = (dd < kWeaponDepth || dd >= 0.99999) ? float3(0, 0, -1) : ViewPosAtUnjit((fp + 0.5) / fullSize, dd);
    }
    GroupMemoryBarrierWithGroupSync();
    const int f = GiScale();
    const int2 gTile0 = (int2(gid.xy) * 8) / max(f, 1) - 1;
    const bool normBilat = ((uint)options & (1u << 29)) != 0;
    if (normBilat && f > 1)
    {
        if (gi < 36u)
        {
            const int2 gt = int2((int)(gi % 6u), (int)(gi / 6u));
            const int2 gCoord = clamp(gTile0 + gt, 0, int2(giSize) - 1);
            const int2 gPx = min(gCoord * f, int2(fullSize) - 1);
            const int2 gLp = gPx - uBase;
            float4 gn = 0;
            if (giFoliageTex.Load(int3(gPx, 0)) <= 0.5)
            {
                const float3 Ns = UpNormalAt(gLp);
                if (dot(Ns, Ns) > 0.5)
                    gn = float4(Ns, 1.0);
            }
            g_upGiNorm[gi] = gn;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (id.x >= (uint)fullSize.x || id.y >= (uint)fullSize.y)
        return;
    float d = depthTex.Load(int3(id.xy, 0));
    uint mask = (((uint)options & 512) ? 1u : 0u) | (((uint)options >> 10) & 30u);
    float flags = mask ? 2.0 : 0.0;
    if (d < kWeaponDepth)
    {
        if (((uint)options & 16) == 0 || d <= 0)
        {
            outTex[id.xy] = float4(0, 0, 0, flags);
            return;
        }
        int2 lim = int2(fullSize) - 1;
        int2 px = int2(id.xy);
        float2 uv = (px + 0.5) / fullSize;
        float3 P = ViewPosAt(uv, d * 10.0);
        int2 pxR = min(px + int2(1, 0), lim), pxL = max(px - int2(1, 0), 0);
        int2 pxD = min(px + int2(0, 1), lim), pxU = max(px - int2(0, 1), 0);
        float dr = depthTex.Load(int3(pxR, 0)), dl = depthTex.Load(int3(pxL, 0));
        float dd = depthTex.Load(int3(pxD, 0)), du = depthTex.Load(int3(pxU, 0));
        bool okR = dr > 0 && dr < kWeaponDepth, okL = dl > 0 && dl < kWeaponDepth;
        bool okD = dd > 0 && dd < kWeaponDepth, okU = du > 0 && du < kWeaponDepth;
        float4 camGi = historyTex.Load(int3(0, 0, 0));
        if ((okR || okL) && (okD || okU))
        {
            float3 pr = okR ? ViewPosAt((pxR + 0.5) / fullSize, dr * 10.0) : 0;
            float3 pl = okL ? ViewPosAt((pxL + 0.5) / fullSize, dl * 10.0) : 0;
            float3 pd = okD ? ViewPosAt((pxD + 0.5) / fullSize, dd * 10.0) : 0;
            float3 pu = okU ? ViewPosAt((pxU + 0.5) / fullSize, du * 10.0) : 0;
            float3 dx = (okR && okL) ? (abs(pr.z - P.z) < abs(P.z - pl.z) ? pr - P : P - pl) : (okR ? pr - P : P - pl);
            float3 dy = (okD && okU) ? (abs(pd.z - P.z) < abs(P.z - pu.z) ? pd - P : P - pu) : (okD ? pd - P : P - pu);
            float3 cr = cross(dx, dy);
            float len2 = dot(cr, cr);
            if (len2 > 1e-12)
            {
                float3 Nv = cr * rsqrt(len2);
                if (dot(Nv, P) > 0)
                    Nv = -Nv;
                float3 Ne = float3(Nv.xy, -Nv.z);
                float3 Nw = normalize(float3(dot(Ne, toWorldX.xyz), dot(Ne, toWorldY.xyz), dot(Ne, toWorldZ.xyz)));
                float3 n2 = Nw * Nw;
                camGi = n2.x * historyTex.Load(int3(Nw.x >= 0 ? 1 : 2, 0, 0)) +
                        n2.y * historyTex.Load(int3(Nw.y >= 0 ? 3 : 4, 0, 0)) +
                        n2.z * historyTex.Load(int3(Nw.z >= 0 ? 5 : 6, 0, 0));
            }
        }
        outTex[id.xy] = camGi + float4(0, 0, 0, flags);
        return;
    }
    if (d >= 0.99999)
    {
        outTex[id.xy] = 0;
        return;
    }
    float z = depthParams.y / (d + depthParams.x);
    float tolerance = 0.03 * z + 0.05;
    int2 g0 = int2(id.xy) / f;
    int2 r = int2(id.xy) - g0 * f;
    const bool anyLeafC = normBilat && giFoliageTex.Load(int3(id.xy, 0)) > 0.5;
    const float3 Nc = (normBilat && !anyLeafC) ? UpNormalAt(int2(id.xy) - uBase) : 0;
    const bool hasNc = normBilat && !anyLeafC && dot(Nc, Nc) > 0.5;
    float4 sum = 0;
    float weights = 0, nearest = 1e30;
    float4 nearestValue = 0;
    [unroll] for (int y = -1; y <= 1; y++)
        [unroll] for (int x = -1; x <= 1; x++)
        {
            int2 g = clamp(g0 + int2(x, y), 0, int2(giSize) - 1);
            float2 delta = float2(r - int2(x, y) * f);
            float spatial = max(0, 1 - abs(delta.x) / (1.25 * f)) * max(0, 1 - abs(delta.y) / (1.25 * f));
            if (spatial <= 0)
                continue;
            float gz = distOut[g];
            float4 v = srcTex.Load(int3(g, 0));
            float dz = abs(gz - z);
            float w = spatial * exp(-dz / tolerance);
            if (hasNc)
            {
                float4 gn = 0;
                if (f > 1)
                {
                    const int2 gt = g - gTile0;
                    if ((uint)gt.x < 6u && (uint)gt.y < 6u)
                        gn = g_upGiNorm[gt.y * 6 + gt.x];
                }
                else
                {
                    if (giFoliageTex.Load(int3(g, 0)) <= 0.5)
                    {
                        const float3 Ns = UpNormalAt(g - uBase);
                        if (dot(Ns, Ns) > 0.5)
                            gn = float4(Ns, 1.0);
                    }
                }
                if (gn.w > 0.5)
                {
                    const float nd = saturate(dot(Nc, gn.xyz));
                    const float nd2 = nd * nd;
                    w *= lerp(0.02, 1.0, nd2 * nd2 * nd);
                }
            }
            sum += v * w;
            weights += w;
            if (dz < nearest)
            {
                nearest = dz;
                nearestValue = v;
            }
        }
    outTex[id.xy] = (weights > 1e-3 ? sum / weights : nearestValue) + float4(0, 0, 0, flags);
}

// GI for the first-person view (weapon, hands, objects held: drawn with their own camera into depth under kWeaponDepth,
// where the screen part has nothing to go by): 32 cones from the eye with VisArea room lock, RoofCover fallback, sky
// hemisphere weights and DDGI probes, packed into 6 world-axis lobes (u0 texels 1..6) + average fallback (texel 0).
groupshared float4 cameraCones[32];
groupshared float3 cameraDirs[32];
[numthreads(32, 1, 1)]
void camera(uint3 id : SV_DispatchThreadID)
{
    float3 eye = float3(toWorldX.w, toWorldY.w, toWorldZ.w);
    const int area = VisAreaAt(eye);
    if (area >= 0 && visAreas[0].y > 0.5)
        SetRoom(area);
    float k = id.x + 0.5;
    float z = 1 - 2 * k / 32;
    float r = sqrt(saturate(1 - z * z));
    float phase = frac(FramePhase() * 0.618034);
    float phi = k * 2.39996323 + phase * 6.2831853;
    float3 dir = float3(r * cos(phi), r * sin(phi), z);
    cameraDirs[id.x] = dir;
    cameraCones[id.x] = ConeTrace(eye, dir, 0.577, voxParams.x * 2, voxParams.z, false, false, eye, dir, frac(phase + k * 0.1), false, occRange.x);
    GroupMemoryBarrierWithGroupSync();
    if (id.x != 0)
        return;
    float roof = max(area >= 0 ? 1.0 : 0.0, ((uint)options & 128) != 0 ? RoofAt(eye) : 0.0);
    const bool cascFix = ((uint)options & (1u << 28)) != 0;
    const float lvs = cascFix ? LocalVoxelSize(eye) : voxParams.x;
    if (roof < 1.0 && occRange.y != motionParams.w)
    {
        float ra = phase * 6.2831853;
        float3 up = normalize(float3(0, 0, 1) + float3(cos(ra), sin(ra), 0) * 0.25);
        const float rcStart = cascFix ? max(voxParams.x, lvs * 0.75) * (1.0 + 0.5 * frac(phase + 0.5)) : voxParams.x * (1.0 + frac(phase + 0.5));
        const float upReach = cascFix ? max(occRange.x > 0 ? occRange.x * 0.7 : 11.0, 11.0) : (occRange.x > 0 ? occRange.x * 0.5 : 8.0);
        const float sideReach = occRange.x > 0 ? occRange.x * 0.5 : 8.0;
        const float cover = RoofCover(eye, up, frac(phase + 0.5), rcStart, upReach);
        float closed = 0;
        [loop] for (int s = 0; s < 4; s++)
        {
            const float a = ra + s * 1.5707963;
            const float fk = frac(phase + 0.25 * s);
            const float skStart = cascFix ? max(voxParams.x, lvs * 0.75) * (1.0 + 0.5 * fk) : voxParams.x * (1.0 + fk);
            closed += RoofCover(eye, float3(cos(a), sin(a), 0), fk, skStart, sideReach);
        }
        const float enclosed = saturate((closed / 4.0 - 0.25) / 0.5);
        const float overheadShare = cascFix ? max(enclosed, cover * 0.55) : enclosed;
        roof = max(roof, cover * overheadShare);
    }
    const float3 kBasis[6] = {float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1)};
    const bool skyOcc = visAreas[kProbeOptions].y > 0.5;
    const float probeW = abs(visAreas[0].w);
    const bool probeLightOnly = probeW >= 100;
    const float probeStrength = probeLightOnly ? probeW - 100 : probeW;
    const int probeRoom = ((options & (1u << 24)) != 0 && visAreas[0].y > 0.5) ? area : -1;
    const float matchScale = (visAreas[0].w != 0 && probeMatch[7] != 0) ? asfloat(probeMatch[6]) : 1.0;
    float4 avg = 0;
    [unroll] for (int b = 0; b < 6; b++)
    {
        const float3 N = kBasis[b];
        float3 cRgb = 0;
        float wRgb = 0, cOcc = 0, wOcc = 0;
        for (int i = 0; i < 32; i++)
        {
            const float3 d = cameraDirs[i];
            const float w = saturate(dot(d, N));
            if (w <= 0)
                continue;
            const float4 cn = cameraCones[i];
            cRgb += cn.rgb * w;
            wRgb += w;
            const float sky = skyOcc ? (area >= 0 ? max(saturate(0.5 + d.z), 0.35) : saturate(0.5 + d.z)) : 1.0;
            cOcc += cn.a * w * sky;
            wOcc += w * sky;
        }
        float3 light = (wRgb > 1e-4 ? cRgb / wRgb : 0) * (voxParams.w / 3.0) * matchScale;
        float occ = wOcc > 0.05 ? cOcc / wOcc : 0;
        if (visAreas[0].w != 0)
        {
            float probeIn = 0, rest = 1;
            float4 probe = 0;
            [loop] for (int pc = 0; pc < kProbeCascades && rest > 0; pc++)
            {
                float inC = 0;
                const float4 pl = ProbeLight(eye, N, pc, probeRoom, false, inC);
                probe += pl * inC * rest;
                probeIn += inC * rest;
                rest *= 1 - inC;
            }
            probe = probeIn > 0 ? probe / probeIn : 0;
            light = lerp(light, probe.rgb * probeStrength, probeIn);
            if (!probeLightOnly)
                occ = lerp(occ, probe.a, probeIn);
        }
        const float effOcc = Strengthen(occ * voxParams2.x, roof);
        // Open-air 1P weapons keep full sky ambient (no screen GTAO/world GI darkening), so attenuate diffuse bounce outdoors
        // while preserving directional bounce & darkening under roofs / inside VisAreas.
        light *= lerp(0.45, 0.90, saturate(max(effOcc, roof)));
        float4 value = float4(light, effOcc);
        float4 previous = outTex[uint2(1 + b, 0)];
        float4 blended = temporal > 0 && Finite(previous) ? lerp(value, previous, 0.9) : value;
        outTex[uint2(1 + b, 0)] = blended;
        avg += blended;
    }
    outTex[uint2(0, 0)] = avg / 6.0;
    outTex[uint2(7, 0)] = float4(roof, area >= 0 ? 1.0 : 0.0, 0.0, 0.0);
}

// Motion vectors for DLSS (full size, screen units, previous minus current, camera motion included): t0 depth, t1 object
// motion, t2 bent vegetation, u0 out. Every point moves with the camera; objects the engine's motion blur pass drew
// (moving ones, and the first-person weapon and hands) by their own before, which has the camera's move in it (the
// pass's MotionBlurData is the previous view x the previous world matrix; the first-person view's are relative to the
// camera, so there it is the sway, bob and recoil). The weapon has no camera motion of its own (0 where not drawn).
// t1: motionParams.y 2 CryMT's target from the patched pass (xy before minus now, z distance / far, w 1 exact, 0.5 with
// the engine's shutter factor f still in, 0 not drawn); 1 a copy of the engine's own (rg (now - before) x f x (1 -
// distance / 200)^8, zeroed under 0.001; b distance / far; a its id, non-zero where drawn). radius: the frame's f.
[numthreads(8, 8, 1)]
void motion(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)fullSize.x || id.y >= (uint)fullSize.y)
        return;
    float2 uv = (id.xy + 0.5) / fullSize;
    float d = depthTex[id.xy];
    bool weapon = d < kWeaponDepth;
    float2 mv = 0;
    float3 V = 0;
    if (!weapon)
    {
        V = ViewPosAt(uv, d);
        float4 prevClip = mul(float4(V.xy, -V.z, 1), reproj);
        if (prevClip.w > 1e-4)
        {
            float2 cand = float2(prevClip.x, -prevClip.y) / prevClip.w * 0.5 + 0.5 - uv;
            if (all(isfinite(cand)))
                mv = clamp(cand, -2.0, 2.0);
        }
    }
    // Taken only where the object is this pixel's (its distance matches the scene's; the weapon's is in its own range)
    // and the move stays under a quarter of the screen a frame.
    bool object = false;
    if (motionParams.y > 1.5)
    {
        float4 o = srcTex[id.xy];
        bool obj1P = o.w > 1.75;
        float ow = obj1P ? (o.w - 2.0) : o.w;
        bool exact = ow > 0.75;
        float2 obj = exact ? o.xy : o.xy / max(radius, 1e-3);
        float dist = o.z * motionParams.x;
        if ((exact || (ow > 0.25 && radius > 0.05)) && (weapon ? obj1P : (!obj1P && abs(dist - V.z) < 0.04 * V.z + 0.08)) && all(abs(obj) < 0.45) && all(obj == obj))
        {
            mv = obj;
            object = true;
        }
    }
    else if (motionParams.y > 0.5 && radius > 1e-3)
    {
        // History: until 2026-11-13 this read the target after the engine had reused it for a copy of the scene
        // (KeepObjectMotion copies it now right after its pass), and subtracted it from the camera's move as if it were the
        // object's own at f = 1 (it has the camera's move in it, times f: 0.72 at 60 fps).
        float4 v = srcTex[id.xy];
        float dist = v.z * motionParams.x;
        float fade = pow(1 - saturate(dist / 200), 8);
        float2 obj = fade > 0.002 ? -v.xy / (fade * radius) : 0;
        if (v.a != 0 && any(v.xy != 0) && fade > 0.002 && (weapon || abs(dist - V.z) < 0.03 * V.z + 0.05) && all(abs(obj) < 0.25) && all(obj == obj))
        {
            mv = obj;
            object = true;
        }
    }
    // Wind-bent vegetation (t2, the patched z-prepass: before minus now per 1/60 s, motionParams.z the frame's scale).
    if (!weapon && !object && motionParams.w > 0)
    {
        float2 bent = historyTex[id.xy].xy * motionParams.z;
        if (all(abs(bent) < 0.1) && all(bent == bent))
            mv += bent;
    }
    if (!all(isfinite(mv)))
        mv = 0;
    outTex[id.xy] = float4(mv, 0, 0);
}

// The scene colour for DLSS without negative, NaN or infinite components (Device::RunSanitize, CRYMT_DLSS_CLAMP=1):
// t1 the colour, u0 the copy DLSS reads. The engine's tone mapping clips such values to black; DLSS may not.
[numthreads(8, 8, 1)]
void sanitize(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)fullSize.x || id.y >= (uint)fullSize.y)
        return;
    float4 c = srcTex[id.xy];
    c.rgb = (c.rgb >= 0 && c.rgb < 65504) ? c.rgb : 0; // NaN fails both
    outTex[id.xy] = c;
}

// The same in place on u0 (CRYMT_DLSS_CLAMP=out: DLSS's output, before the engine's tone mapping reads it).
[numthreads(8, 8, 1)]
void sanitizeOut(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)fullSize.x || id.y >= (uint)fullSize.y)
        return;
    float4 c = outTex[id.xy];
    c.rgb = (c.rgb >= 0 && c.rgb < 65504) ? c.rgb : 0;
    outTex[id.xy] = c;
}

// GTAO in its own passes (Device::RunGtao; CRYMT_GI_GTAO strength, CRYMT_GI_GTAORADIUS metres; with the engine's SSAO
// replaced). At 5120x1440 the GI runs at a quarter of the size: the occlusion computed there was coarse and shimmered
// in the upsampling. Like the engine's SSAO: half size, a fixed 4x4 pattern of slice turns (no change from frame to
// frame), a depth-aware 4x4 blur that averages the pattern away, then a factor on the full-size GI.
// gtao: t0 depth, t1 the foliage mask (options 2^22: its pixels occlude nothing), t2 the sun's shadow mask (red;
// options 2^23: foliage in the shadow gets 0.2 of the occlusion: there the ambient is all its light and the occlusion
// showed too strong), u1 the occlusion. Jimenez et al. 2016 / XeGTAO: per slice the normal projected, horizons
// with a radius falloff, quadratic steps from a pixel out, the cosine-weighted visible arcs.
static const float kBayer4[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};

float ZAt(int2 px)
{
    return depthParams.y / (depthTex.Load(int3(px, 0)) + depthParams.x);
}

// GTAO's size: full (options & 32768) or half. Its own history: options & 1024 (reprojected, 0.9).
int AoScale()
{
    return ((uint)options & 32768) ? 1 : 2;
}

bool AoHistory()
{
    return ((uint)options & 1024) != 0;
}

[numthreads(8, 8, 1)]
void gtao(uint3 id : SV_DispatchThreadID)
{
    int aoS = AoScale();
    int2 aoSize = int2((fullSize + aoS - 1) / aoS);
    if (any(int2(id.xy) >= aoSize))
        return;
    int2 px = min(int2(id.xy) * aoS, int2(fullSize) - 1);
    float2 uv = (px + 0.5) / fullSize;
    float d0 = depthTex.Load(int3(px, 0));
    if (d0 >= 0.99999 || d0 <= 0)
    {
        distOut[id.xy] = 0;
        return;
    }
    if (d0 < kWeaponDepth)
    {
        if (((uint)options & 16) == 0)
        {
            distOut[id.xy] = 0;
            return;
        }
        int2 lim = int2(fullSize) - 1;
        int2 pxR = min(px + int2(1, 0), lim), pxL = max(px - int2(1, 0), 0);
        int2 pxD = min(px + int2(0, 1), lim), pxU = max(px - int2(0, 1), 0);
        float dr = depthTex.Load(int3(pxR, 0)), dl = depthTex.Load(int3(pxL, 0));
        float dd = depthTex.Load(int3(pxD, 0)), du = depthTex.Load(int3(pxU, 0));
        bool okR = dr > 0 && dr < kWeaponDepth, okL = dl > 0 && dl < kWeaponDepth;
        bool okD = dd > 0 && dd < kWeaponDepth, okU = du > 0 && du < kWeaponDepth;
        if ((!okR && !okL) || (!okD && !okU))
        {
            distOut[id.xy] = 0;
            return;
        }
        float3 P = ViewPosAt(uv, d0 * 10.0);
        float3 pr = okR ? ViewPosAt((pxR + 0.5) / fullSize, dr * 10.0) : 0;
        float3 pl = okL ? ViewPosAt((pxL + 0.5) / fullSize, dl * 10.0) : 0;
        float3 pd = okD ? ViewPosAt((pxD + 0.5) / fullSize, dd * 10.0) : 0;
        float3 pu = okU ? ViewPosAt((pxU + 0.5) / fullSize, du * 10.0) : 0;
        float3 dx = (okR && okL) ? (abs(pr.z - P.z) < abs(P.z - pl.z) ? pr - P : P - pl) : (okR ? pr - P : P - pl);
        float3 dy = (okD && okU) ? (abs(pd.z - P.z) < abs(P.z - pu.z) ? pd - P : P - pu) : (okD ? pd - P : P - pu);
        float3 cr = cross(dx, dy);
        float len2 = dot(cr, cr);
        if (len2 <= 1e-12)
        {
            distOut[id.xy] = 0;
            return;
        }
        float3 N = cr * rsqrt(len2);
        if (dot(N, P) > 0)
            N = -N;
        float gR = radius > 0 ? radius : 0.032;
        float2 gRUv = min(gR / (P.z * invProj) * 0.5, 0.025);
        float radiusPx = length(gRUv * fullSize);
        if (radiusPx < 2)
        {
            distOut[id.xy] = 0;
            return;
        }
        float rot = (kBayer4[(id.x & 3) + (id.y & 3) * 4] + 0.5) / 16;
        float stepNoise = frac(rot * 7 + 0.37);
        float3 Vv = normalize(-P);
        float minS = 1.0 / radiusPx;
        float falloffMul = -1 / (gR * 0.615), falloffAdd = 0.385 / 0.615 + 1;
        float vis = 0;
        [unroll] for (int k = 0; k < 2; k++)
        {
            float a = (k + rot) * (3.14159265 / 2);
            float2 dir = float2(cos(a), sin(a));
            float3 dvec = ViewPosAt(uv + dir / fullSize, d0 * 10.0) - P;
            float3 ortho = dvec - dot(dvec, Vv) * Vv;
            float3 axis = normalize(cross(ortho, Vv));
            float3 pn = N - axis * dot(N, axis);
            float pnLen = length(pn);
            float cosN = saturate(dot(pn, Vv) / max(pnLen, 1e-5));
            float n = (dot(ortho, pn) < 0 ? -1.0 : 1.0) * acos(cosN);
            float low0 = cos(n + 1.5707963), low1 = cos(n - 1.5707963);
            float hc0 = low0, hc1 = low1;
            [unroll] for (int st = 0; st < 6; st++)
            {
                float sN = (st + stepNoise) / 6;
                sN = sN * sN + minS;
                float2 offset = dir * gRUv * sN;
                [unroll] for (int side = 0; side < 2; side++)
                {
                    float2 suv = uv + (side == 0 ? offset : -offset);
                    if (any(suv < 0) || any(suv > 1))
                        continue;
                    int2 spx = min(int2(suv * fullSize), lim);
                    float sd = depthTex.Load(int3(spx, 0));
                    if (sd <= 0 || sd >= kWeaponDepth)
                        continue;
                    float3 dv = ViewPosAt((spx + 0.5) / fullSize, sd * 10.0) - P;
                    float dist = length(dv);
                    float wgt = saturate(dist * falloffMul + falloffAdd);
                    float shc = lerp(side == 0 ? low0 : low1, dot(dv / max(dist, 1e-5), Vv), wgt);
                    if (side == 0)
                        hc0 = max(hc0, shc);
                    else
                        hc1 = max(hc1, shc);
                }
            }
            float h0 = -acos(clamp(hc1, -1, 1)), h1 = acos(clamp(hc0, -1, 1));
            h0 = n + clamp(h0 - n, -1.5707963, 1.5707963);
            h1 = n + clamp(h1 - n, -1.5707963, 1.5707963);
            float sinN = sin(n);
            vis += pnLen * ((cosN + 2 * h0 * sinN - cos(2 * h0 - n)) + (cosN + 2 * h1 * sinN - cos(2 * h1 - n))) * 0.25;
        }
        distOut[id.xy] = saturate(1 - vis / 2) * (bounce >= 0 ? bounce : 0.95);
        return;
    }
    const float foliage = srcTex.Load(int3(px, 0)).x; // 1 leaves, 0.6 grass, 0.3 skin
    const bool leafPx = foliage > 0.5;
    const float2 gtaoShift = leafPx ? float2(0.0, 0.0) : GiCurShift();
    float3 P = ViewPosAt(uv - gtaoShift, d0);
    int2 lim = int2(fullSize) - 1;
    float3 pr = ViewPosAt((min(px + int2(1, 0), lim) + 0.5) / fullSize - gtaoShift, depthTex.Load(int3(min(px + int2(1, 0), lim), 0)));
    float3 pl = ViewPosAt((max(px - int2(1, 0), 0) + 0.5) / fullSize - gtaoShift, depthTex.Load(int3(max(px - int2(1, 0), 0), 0)));
    float3 pd = ViewPosAt((min(px + int2(0, 1), lim) + 0.5) / fullSize - gtaoShift, depthTex.Load(int3(min(px + int2(0, 1), lim), 0)));
    float3 pu = ViewPosAt((max(px - int2(0, 1), 0) + 0.5) / fullSize - gtaoShift, depthTex.Load(int3(max(px - int2(0, 1), 0), 0)));
    float3 dx = abs(pr.z - P.z) < abs(P.z - pl.z) ? pr - P : P - pl;
    float3 dy = abs(pd.z - P.z) < abs(P.z - pu.z) ? pd - P : P - pu;
    float3 N = normalize(cross(dx, dy));
    if (dot(N, P) > 0)
        N = -N;
    // The radius grows with the distance as the engine's SSAO's does (1 + z / 8 m: from some metres on a constant part of the
    // screen; recesses of far mountains): motionParams.z per metre, 0 not.
    float gR = (motionParams.x > 0 ? motionParams.x : 0.5) * (1 + P.z * motionParams.z);
    float2 gRUv = min(gR / (P.z * invProj) * 0.5, 0.15);
    float radiusPx = length(gRUv * fullSize);
    if (radiusPx < 2)
    {
        distOut[id.xy] = 0;
        return;
    }
    // A fixed pattern (the 4x4 blur averages it away), the same every frame: turns that moved per frame for DLAA to
    // accumulate made a still view shimmer (DLAA saw the picture change while nothing moved).
    float rot = (kBayer4[(id.x & 3) + (id.y & 3) * 4] + 0.5) / 16;
    // With its own history (AoHistory) the turns move on each frame (16 phases, golden ratio): the history averages them, 8-16
    // times the directions; fixed, a history only averaged the same samples again (the user saw it change nothing).
    if (AoHistory())
        rot = frac(rot + ((uint)frame & 15) * 0.618034);
    float stepNoise = frac(rot * 7 + 0.37);
    float3 Vv = normalize(-P);
    float minS = 1.0 / radiusPx;
    float falloffMul = -1 / (gR * 0.615), falloffAdd = 0.385 / 0.615 + 1;
    // motionParams.y for this pass (below): >> 21, the grass blades as occluders in quarters (they let light through).
    const float grassOpacity = (float)((asuint(motionParams.y) >> 21) & 7u) * 0.25;
    const int slices = 2, gsteps = 6;
    float vis = 0;
    [unroll] for (int k = 0; k < slices; k++)
    {
        float a = (k + rot) * (3.14159265 / slices);
        float2 dir = float2(cos(a), sin(a));
        float3 dvec = ViewPosAt(uv + dir / fullSize - gtaoShift, d0) - P; // the slice's direction at this depth
        float3 ortho = dvec - dot(dvec, Vv) * Vv;
        float3 axis = normalize(cross(ortho, Vv));
        float3 pn = N - axis * dot(N, axis);
        float pnLen = length(pn);
        float cosN = saturate(dot(pn, Vv) / max(pnLen, 1e-5));
        float n = (dot(ortho, pn) < 0 ? -1.0 : 1.0) * acos(cosN);
        float low0 = cos(n + 1.5707963), low1 = cos(n - 1.5707963);
        float hc0 = low0, hc1 = low1; // side 0: along dir, side 1: against
        [loop] for (int st = 0; st < gsteps; st++)
        {
            float sN = (st + stepNoise) / gsteps;
            sN = sN * sN + minS;
            float2 offset = dir * gRUv * sN;
            [unroll] for (int side = 0; side < 2; side++)
            {
                float2 suv = uv + (side == 0 ? offset : -offset);
                if (any(suv < 0) || any(suv > 1))
                    continue;
                int2 spx = min(int2(suv * fullSize), lim);
                float sd = depthTex.Load(int3(spx, 0));
                if (sd < kWeaponDepth)
                    continue;
                // Foliage occludes nothing (options 2^22), or grass in part (grassOpacity: a dark band at its foot whole, none flat).
                float m = srcTex.Load(int3(spx, 0)).x;
                if (((uint)options & 4194304) ? m > 0.5 : (m > 0.5 && m < 0.8 && grassOpacity <= 0))
                    continue;
                float3 dv = ViewPosAt((spx + 0.5) / fullSize - gtaoShift, sd) - P;
                float dist = length(dv);
                float wgt = saturate(dist * falloffMul + falloffAdd) * (m > 0.5 && m < 0.8 ? grassOpacity : 1);
                float shc = lerp(side == 0 ? low0 : low1, dot(dv / max(dist, 1e-5), Vv), wgt);
                if (side == 0)
                    hc0 = max(hc0, shc);
                else
                    hc1 = max(hc1, shc);
            }
        }
        float h0 = -acos(clamp(hc1, -1, 1)), h1 = acos(clamp(hc0, -1, 1));
        h0 = n + clamp(h0 - n, -1.5707963, 1.5707963);
        h1 = n + clamp(h1 - n, -1.5707963, 1.5707963);
        float sinN = sin(n);
        vis += pnLen * ((cosN + 2 * h0 * sinN - cos(2 * h0 - n)) + (cosN + 2 * h1 * sinN - cos(2 * h1 - n))) * 0.25;
    }
    float occlusion = saturate(1 - vis / slices);
    // motionParams.w: 1 grass occludes, 2 x the far part's strength (percent), 512 x the leaves' mode (2: GTAO in full).
    const uint bits = asuint(motionParams.w);
    // motionParams.y for this pass: the leaves' factors, percent: in the sun's shadow + 128 x far away (GTAO in full: 100, 100)
    // + 16384 x the metres from which the far weakenings count on leaves (CRYMT_GI_GTAOFARFROM; from the camera on they took
    // the depth out of tree crowns at 20-30 m, the user 2026-11-26; grass and the rest as they were: grass darker else).
    const uint leafBits = asuint(motionParams.y);
    const float leafShade = (leafBits & 127) / 100.0, leafFar = ((leafBits >> 7) & 127) / 100.0;
    // (>> 14 & 127: the grass's quarters sit above at 2^21; read with them, 9929ff4 to 2026-11-26, the leaves' far weakenings
    // started at 286 m with the grass at 50 % - never -, and grass at 0 lightened the far crowns: the user saw it.)
    const float zf = foliage >= 0.8 ? max(P.z - (float)((leafBits >> 14) & 127), 0) : P.z;
    // Leaves: the crown's depth as the engine's SSAO gives it (motionParams.w >> 19: its radius, x 0.1 GTAO's; 0 GTAO's own):
    // the part of a disc around the pixel that something nearer the camera covers, no normals - dark toward the trunk, open
    // on the crown's outside. GTAO's horizons over leaf cards (their normals from depth) shaded crowns evenly and speckled
    // (the user, 2026-11-26). Only leaves cover: the road in front of a bush took it dark, a car would leave a halo.
    const uint crown = (bits >> 19) & 31;
    if (crown && foliage >= 0.8)
    {
        const float cR = gR * crown * 0.1;
        const float2 cRUv = min(cR / (P.z * invProj) * 0.5, 0.2);
        float covered = 0;
        [unroll] for (int ci = 0; ci < 12; ci++)
        {
            const float ca = ci * 2.3999632 + rot * 6.2831853;
            const int2 spx = clamp(int2((uv + float2(cos(ca), sin(ca)) * sqrt((ci + 0.5) / 12) * cRUv) * fullSize), 0, lim);
            const float sd = depthTex.Load(int3(spx, 0));
            if (sd < kWeaponDepth || srcTex.Load(int3(spx, 0)).x < 0.8)
                continue;
            const float dz = P.z - depthParams.y / (sd + depthParams.x); // > 0: leaves nearer there
            covered += saturate(dz / (0.15 * cR)) * saturate(2 - dz / (2 * cR));
        }
        occlusion = covered / 12;
    }
    // The part of the radius the distance gave (CRYMT_GI_GTAOFAR) at its own strength (CRYMT_GI_GTAOFARSTR; the user,
    // 2026-11-26: far away a little dark).
    const float farPart = zf * motionParams.z / (1 + zf * motionParams.z);
    occlusion *= lerp(1, ((bits >> 1) & 255) / 100.0, farPart);
    // Leaves and grass let light through: their cards taken as solid closed a far forest (0.81 of its light against the
    // SSAO's 0.95, village, 2026-11-25): the more of the radius is the distance's, the less.
    if (motionParams.z > 0 && leafPx)
        occlusion *= lerp(1, leafFar, saturate(zf * motionParams.z / 4));
    // The leaves' own strength (motionParams.w >> 11, percent; CRYMT_GI_LEAFBOOST): the depth inside crowns. Not grass.
    if (foliage >= 0.8)
        occlusion = saturate(occlusion * ((bits >> 11) & 255) / 100.0);
    if (((uint)options & 8388608) && leafPx)
        occlusion *= lerp(1, leafShade, saturate(historyTex.Load(int3(px, 0)).x));
    distOut[id.xy] = occlusion;
}

// The 4x4 blur (the pattern's size), depth-aware, then blended with the previous frame's (t2, reprojected with the
// camera; kept only where the distance it stored matches, and within the spread of this frame's samples), 0.9: about
// ten frames. t0 depth, t1 the raw occlusion, u0 the history out (x occlusion, y distance). temporal 0: a camera cut.
[numthreads(8, 8, 1)]
void gtaoBlur(uint3 id : SV_DispatchThreadID)
{
    int aoS = AoScale();
    int2 aoSize = int2((fullSize + aoS - 1) / aoS);
    if (any(int2(id.xy) >= aoSize))
        return;
    int2 lim = int2(fullSize) - 1;
    int2 pc = min(int2(id.xy) * aoS, lim);
    float dc = depthTex.Load(int3(pc, 0));
    if (dc >= 0.99999 || dc <= 0)
    {
        outTex[id.xy] = float4(0, 0, 0, 0);
        return;
    }
    if (dc < kWeaponDepth)
    {
        if (((uint)options & 16) == 0)
        {
            outTex[id.xy] = float4(0, 0, 0, 0);
            return;
        }
        float zc = depthParams.y / (dc * 10.0 + depthParams.x);
        float sum = 0, weights = 0;
        [unroll] for (int y = -2; y <= 1; y++)
            [unroll] for (int x = -2; x <= 1; x++)
            {
                int2 t = clamp(int2(id.xy) + int2(x, y), 0, aoSize - 1);
                int2 p = min(t * aoS, lim);
                float d = depthTex.Load(int3(p, 0));
                if (d <= 0 || d >= kWeaponDepth)
                    continue;
                float zp = depthParams.y / (d * 10.0 + depthParams.x);
                float w = exp(-abs(zp - zc) / (0.015 * zc + 0.015));
                sum += srcTex.Load(int3(t, 0)).x * w;
                weights += w;
            }
        outTex[id.xy] = float4(weights > 0 ? sum / weights : 0, zc, 0, 0);
        return;
    }
    float zc = ZAt(pc);
    float sum = 0, sum2 = 0, weights = 0;
    float zmin = zc, zmax = zc; // the 3x3 around: the distances a jittered frame shows here (a leaf's edge, its background)
    float zL = zc, zR = zc, zU = zc, zD = zc;
    // Tree crowns (the foliage mask, t43; visAreas[kProbeOptions].x >> 19: CRYMT_GI_GTAOLEAFLOOSE): among leaves the distances'
    // tolerance x aoLoose for the blur and the history, as the GI filter's (a texel's depth sample is a leaf in front or the
    // crown's inside behind it by turns under the jitter).
    const uint aoLoose = ((uint)visAreas[kProbeOptions].x >> 19) & 15;
    const float maskValC = giFoliageTex.Load(int3(pc, 0));
    const bool anyFoliageC = maskValC > 0.5;
    const bool leafC = aoLoose != 0 && maskValC > 0.8;
    if (anyFoliageC)
    {
        [unroll] for (int y = -2; y <= 1; y++)
            [unroll] for (int x = -2; x <= 1; x++)
            {
                int2 t = clamp(int2(id.xy) + int2(x, y), 0, aoSize - 1);
                int2 p = min(t * aoS, lim);
                float d = depthTex.Load(int3(p, 0));
                if (d < kWeaponDepth || d >= 0.99999)
                    continue;
                const float zp = ZAt(p);
                if (x == -1 && y == 0) zL = zp;
                if (x == 1 && y == 0) zR = zp;
                if (x == 0 && y == -1) zU = zp;
                if (x == 0 && y == 1) zD = zp;
                if (x >= -1 && y >= -1)
                {
                    zmin = min(zmin, zp);
                    zmax = max(zmax, zp);
                }
                float tz = 0.02 * zc + 0.05;
                if (leafC && giFoliageTex.Load(int3(p, 0)) > 0.8)
                    tz *= aoLoose;
                float w = exp(-abs(zp - zc) / tz);
                float v = srcTex.Load(int3(t, 0)).x;
                sum += v * w;
                sum2 += v * v * w;
                weights += w;
            }
        float current = weights > 0 ? sum / weights : 0;
        float sigma = weights > 0 ? sqrt(max(sum2 / weights - current * current, 0)) : 0;
        float result = current;
        if (temporal > 0 && AoHistory())
        {
            const float2 curUv = (pc + 0.5) / fullSize;
            float3 V = ViewPosAt(curUv, dc);
            float4 prevClip = mul(float4(V.xy, -V.z, 1), reproj);
            float2 prevUv = float2(prevClip.x, -prevClip.y) / prevClip.w * 0.5 + 0.5;
            // Wind-bent vegetation by its own move (t44, motionParams.w 1; z: per 1/60 s to this frame), as the DLSS vectors have it.
            if (motionParams.w > 0.5)
            {
                const float2 bent = giBendTex.Load(int3(pc, 0)).xy * motionParams.z;
                if (all(abs(bent) < 0.1) && all(bent == bent))
                    prevUv += bent;
            }
            if (prevClip.w > 0 && all(prevUv >= 0) && all(prevUv <= 1))
            {
                // Bilinear over the 2x2 texels around, each only where its stored distance matches (a point sample at half size
                // moved in texel steps: the history swam); none matching: a disocclusion, this frame's alone.
                const float2 tp = prevUv * aoSize - 0.5;
                const int2 t0 = int2(floor(tp));
                const float2 fr = tp - t0;
                const float folTol = (0.04 * prevClip.w + 0.05) * (leafC ? aoLoose : 1);
                float hsum = 0, hw = 0;
                [unroll] for (int j = 0; j < 4; j++)
                {
                    const int2 o = int2(j & 1, j >> 1);
                    const int2 t = clamp(t0 + o, 0, aoSize - 1);
                    const float2 h = historyTex.Load(int3(t, 0)).xy;
                    const bool same = abs(h.y - prevClip.w) < folTol ||
                                      (motionParams.x > 0.5 && h.y > zmin - folTol && h.y < zmax + folTol);
                    const float bw = (o.x ? fr.x : 1 - fr.x) * (o.y ? fr.y : 1 - fr.y) * (same ? 1.0 : 0.0);
                    hsum += h.x * bw;
                    hw += bw;
                }
                // the weight: visAreas[kProbeOptions].w (CRYMT_GI_GTAOHISTORY / the AO page's "Накопление GTAO"; was 0.9)
                const float baseW = visAreas[kProbeOptions].w > 0 ? visAreas[kProbeOptions].w : 0.9;
                const float spread = motionParams.y * sigma + 0.03;
                if (hw > 0.05)
                    result = lerp(current, clamp(hsum / hw, current - spread, current + spread), baseW * saturate(hw * 2));
            }
        }
        outTex[id.xy] = float4(result, zc, 0, 0);
        return;
    }

    // Solid surfaces & characters (!anyFoliageC): centered 5x5 de-Bayer (0.5 weight on outer ring),
    // narrow 3x3 clamp statistics, 12-tap cross Catmull-Rom bicubic history, and asymmetric dark-trail release.
    float sum3 = 0, sum3Sq = 0, w3 = 0;
    float min3 = 1e9, max3 = -1e9;
    bool hasBox3 = false;
    int folCount5 = 0;
    [unroll] for (int y = -2; y <= 2; y++)
        [unroll] for (int x = -2; x <= 2; x++)
        {
            const int2 t = clamp(int2(id.xy) + int2(x, y), 0, aoSize - 1);
            const int2 p = min(t * aoS, lim);
            const float d = depthTex.Load(int3(p, 0));
            if (d < kWeaponDepth || d >= 0.99999)
                continue;
            const float zp = ZAt(p);
            if (x == -1 && y == 0) zL = zp;
            if (x == 1 && y == 0) zR = zp;
            if (x == 0 && y == -1) zU = zp;
            if (x == 0 && y == 1) zD = zp;
            const float tz = 0.02 * zc + 0.05;
            const float dw = exp(-abs(zp - zc) / tz);
            const float maskS = giFoliageTex.Load(int3(p, 0));
            if (maskS > 0.5) folCount5++;
            const float sw = ((abs(x) == 2) ? 0.5 : 1.0) * ((abs(y) == 2) ? 0.5 : 1.0);
            const float w = dw * sw;
            const float v = srcTex.Load(int3(t, 0)).x;
            sum += v * w;
            weights += w;
            if (abs(x) <= 1 && abs(y) <= 1)
            {
                sum3 += v * dw;
                sum3Sq += v * v * dw;
                w3 += dw;
                if (abs(zp - zc) < tz)
                {
                    min3 = min(min3, v);
                    max3 = max(max3, v);
                    hasBox3 = true;
                }
            }
        }
    const bool nearFoliage = folCount5 >= 2;
    const float folNear = saturate((float)folCount5 / 3.0);
    float current = weights > 0 ? sum / weights : 0;
    float mean3 = w3 > 0 ? sum3 / w3 : current;
    float sigma3 = w3 > 0 ? sqrt(max(sum3Sq / w3 - mean3 * mean3, 0)) : 0;
    float result = current;
    if (temporal > 0 && AoHistory())
    {
        const float2 curUv = (pc + 0.5) / fullSize;
        float3 V = nearFoliage ? ViewPosAt(curUv, dc) : ViewPosAtUnjit(curUv, dc);
        float4 prevClip = mul(float4(V.xy, -V.z, 1), reproj);
        float2 prevUv = float2(prevClip.x, -prevClip.y) / prevClip.w * 0.5 + 0.5 + (nearFoliage ? float2(0.0, 0.0) : GiPrevShift());
        float prevExpectedZ = prevClip.w;
        float histTrust = 1.0;
        if (!nearFoliage && prevClip.w > 0 && all(prevUv >= 0) && all(prevUv <= 1))
            histTrust = ReprojectDynamicHistory(curUv, zc, prevUv, prevExpectedZ);
        if (histTrust > 0.01 && prevClip.w > 0 && all(prevUv >= 0) && all(prevUv <= 1))
        {
            const float2 tp = nearFoliage ? (prevUv * aoSize - 0.5) : ((prevUv * fullSize - 0.5) / (float)aoS);
            const int2 t0 = int2(floor(tp));
            const float2 fr = tp - t0;
            const float slopeZ = min(abs(zR - zc), abs(zc - zL)) + min(abs(zD - zc), abs(zc - zU));
            const float solidTol = 0.015 * prevExpectedZ + 0.015 + 1.5 * slopeZ;
            float hsum = 0, hw = 0;
            float h2x2[4];
            float min2x2 = 1e9, max2x2 = -1e9;
            bool all4Same = true;
            [unroll] for (int j = 0; j < 4; j++)
            {
                const int2 o = int2(j & 1, j >> 1);
                const int2 t = clamp(t0 + o, 0, aoSize - 1);
                const float2 h = historyTex.Load(int3(t, 0)).xy;
                const bool same = abs(h.y - prevExpectedZ) < solidTol;
                h2x2[j] = h.x;
                if (same)
                {
                    min2x2 = min(min2x2, h.x);
                    max2x2 = max(max2x2, h.x);
                }
                else
                    all4Same = false;
                const float bw = (o.x ? fr.x : 1 - fr.x) * (o.y ? fr.y : 1 - fr.y) * (same ? 1.0 : 0.0);
                hsum += h.x * bw;
                hw += bw;
            }
            if (hw > 0.05)
            {
                float hVal = hsum / hw;
                if (!nearFoliage && all4Same && ((fr.x > 0.01 && fr.x < 0.99) || (fr.y > 0.01 && fr.y < 0.99)))
                {
                    const float edgeTol = solidTol * 1.5;
                    const float2 h_m1_0 = historyTex.Load(int3(clamp(t0 + int2(-1, 0), 0, aoSize - 1), 0)).xy;
                    const float2 h_2_0  = historyTex.Load(int3(clamp(t0 + int2( 2, 0), 0, aoSize - 1), 0)).xy;
                    const float2 h_m1_1 = historyTex.Load(int3(clamp(t0 + int2(-1, 1), 0, aoSize - 1), 0)).xy;
                    const float2 h_2_1  = historyTex.Load(int3(clamp(t0 + int2( 2, 1), 0, aoSize - 1), 0)).xy;
                    const float2 h_0_m1 = historyTex.Load(int3(clamp(t0 + int2( 0,-1), 0, aoSize - 1), 0)).xy;
                    const float2 h_0_2  = historyTex.Load(int3(clamp(t0 + int2( 0, 2), 0, aoSize - 1), 0)).xy;
                    const float2 h_1_m1 = historyTex.Load(int3(clamp(t0 + int2( 1,-1), 0, aoSize - 1), 0)).xy;
                    const float2 h_1_2  = historyTex.Load(int3(clamp(t0 + int2( 1, 2), 0, aoSize - 1), 0)).xy;
                    const bool edgesOk =
                        abs(h_m1_0.y - prevExpectedZ) < edgeTol && abs(h_2_0.y - prevExpectedZ) < edgeTol &&
                        abs(h_m1_1.y - prevExpectedZ) < edgeTol && abs(h_2_1.y - prevExpectedZ) < edgeTol &&
                        abs(h_0_m1.y - prevExpectedZ) < edgeTol && abs(h_0_2.y - prevExpectedZ) < edgeTol &&
                        abs(h_1_m1.y - prevExpectedZ) < edgeTol && abs(h_1_2.y - prevExpectedZ) < edgeTol;
                    if (edgesOk)
                    {
                        const float2 f2 = fr * fr, f3 = f2 * fr;
                        const float2 cw0 = -0.5 * f3 + f2 - 0.5 * fr;
                        const float2 cw1 =  1.5 * f3 - 2.5 * f2 + 1.0;
                        const float2 cw2 = -1.5 * f3 + 2.0 * f2 + 0.5 * fr;
                        const float2 cw3 =  0.5 * f3 - 0.5 * f2;
                        const float w00 = cw1.x * cw1.y, w10 = cw2.x * cw1.y, w01 = cw1.x * cw2.y, w11 = cw2.x * cw2.y;
                        const float wm10 = cw0.x * cw1.y, w20 = cw3.x * cw1.y, wm11 = cw0.x * cw2.y, w21 = cw3.x * cw2.y;
                        const float w0m1 = cw1.x * cw0.y, w02 = cw1.x * cw3.y, w1m1 = cw2.x * cw0.y, w12 = cw2.x * cw3.y;
                        const float bicSum =
                            h2x2[0] * w00 + h2x2[1] * w10 + h2x2[2] * w01 + h2x2[3] * w11 +
                            h_m1_0.x * wm10 + h_2_0.x * w20 + h_m1_1.x * wm11 + h_2_1.x * w21 +
                            h_0_m1.x * w0m1 + h_0_2.x * w02 + h_1_m1.x * w1m1 + h_1_2.x * w12;
                        const float cwSum = w00 + w10 + w01 + w11 + wm10 + w20 + wm11 + w21 + w0m1 + w02 + w1m1 + w12;
                        hVal = clamp(bicSum / max(cwSum, 1e-4), min2x2, max2x2);
                    }
                }
                const float baseW = visAreas[kProbeOptions].w > 0 ? visAreas[kProbeOptions].w : 0.9;
                const float camMovePx = nearFoliage ? 0.0 : length(((prevUv - GiPrevShift()) - (curUv - GiCurShift())) * fullSize);
                const float moveT = saturate(camMovePx / 18.0);
                const float pad = lerp(lerp(0.004, 0.0025, moveT), lerp(0.03, 0.01, moveT), folNear);
                const float kCl = lerp(lerp(min(motionParams.y, 1.25), 0.65, moveT), lerp(motionParams.y, 0.75, moveT), folNear);
                const float spread = kCl * sigma3 + pad;
                float lo = current - spread;
                float hi = current + spread;
                if (hasBox3 && !nearFoliage)
                {
                    const float boxPad = 0.5 * sigma3 + pad;
                    lo = max(lo, min3 - boxPad);
                    hi = min(hi, max3 + boxPad);
                }
                const float refHi = max(current, mean3);
                const float trailThresh = (camMovePx > 0.05 ? 0.50 : 0.70) * sigma3 + 0.005;
                const float excessDark = hVal - (refHi + trailThresh);
                float wEff = lerp(baseW, min(baseW, 0.65), moveT) * histTrust * saturate(hw * 2.0);
                if (excessDark > 0.0 && folNear < 0.99)
                {
                    const float releaseT = saturate(excessDark / max(0.020 + 0.65 * sigma3, 1e-4)) * (1.0 - folNear);
                    hi = lerp(hi, min(hi, refHi + 0.30 * sigma3 + 0.003), releaseT);
                    wEff *= lerp(1.0, 0.08, releaseT);
                }
                const float clLo = max(lo, 0.0);
                const float clHi = clamp(hi, clLo, 1.0);
                result = lerp(current, clamp(hVal, clLo, clHi), wEff);
            }
        }
    }
    outTex[id.xy] = float4(result, zc, 0, 0);
}

// On the full-size GI (u0, read and written): the occlusion of the half-size texels around the pixel (bilinear times
// depth likeness), times the strength, as the engine's SSAO was: rgb (1 - ao), share 1 - (1 - share)(1 - ao), the
// flags (a = share + 2 * flags) kept. t0 depth, t1 the accumulated occlusion (x).
[numthreads(8, 8, 1)]
void gtaoApply(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)fullSize.x || id.y >= (uint)fullSize.y)
        return;
    float d = depthTex.Load(int3(id.xy, 0));
    if (d >= 0.99999 || d <= 0 || (id.y == 0 && id.x <= 1)) // texels (0,0) and (1,0) hold shader control & rain state
        return;
    if (d < kWeaponDepth)
    {
        if (((uint)options & 16) == 0)
            return;
        float z = depthParams.y / (d * 10.0 + depthParams.x);
        int aoS = AoScale();
        int2 aoSize = int2((fullSize + aoS - 1) / aoS);
        int2 lim = int2(fullSize) - 1;
        float aoVal = 0;
        if (aoS == 1)
        {
            aoVal = srcTex.Load(int3(id.xy, 0)).x;
        }
        else
        {
            float2 tc = float2(id.xy) / float(aoS);
            int2 t0 = int2(floor(tc));
            float2 f = tc - t0;
            float sum = 0, weights = 0;
            [unroll] for (int j = 0; j < 4; j++)
            {
                int2 o = int2(j & 1, j >> 1);
                int2 t = clamp(t0 + o, 0, aoSize - 1);
                float td = depthTex.Load(int3(min(t * aoS, lim), 0));
                if (td <= 0 || td >= kWeaponDepth)
                    continue;
                float tz = depthParams.y / (td * 10.0 + depthParams.x);
                float bil = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y);
                float w = bil * (exp(-abs(tz - z) / (0.015 * z + 0.015)) + 1e-3);
                sum += srcTex.Load(int3(t, 0)).x * w;
                weights += w;
            }
            aoVal = weights > 1e-5 ? sum / weights : 0;
        }
        float ao = saturate(aoVal * motionParams.y);
        float4 g = outTex[id.xy];
        float flags = floor(g.a * 0.5);
        float share = g.a - 2 * flags;
        outTex[id.xy] = float4(g.rgb * (1 - ao), 1 - (1 - share) * (1 - ao) + 2 * flags);
        return;
    }
    float z = depthParams.y / (d + depthParams.x);
    int aoS = AoScale();
    int2 aoSize = int2((fullSize + aoS - 1) / aoS);
    int2 lim = int2(fullSize) - 1;
    float2 tc = float2(id.xy) / float(aoS);
    int2 t0 = int2(floor(tc));
    float2 f = tc - t0;
    float sum = 0, weights = 0;
    [unroll] for (int j = 0; j < 4; j++)
    {
        int2 o = int2(j & 1, j >> 1);
        int2 t = clamp(t0 + o, 0, aoSize - 1);
        float bil = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y);
        float w = bil * (exp(-abs(ZAt(min(t * aoS, lim)) - z) / (0.02 * z + 0.05)) + 1e-3);
        sum += srcTex.Load(int3(t, 0)).x * w;
        weights += w;
    }
    float ao = saturate((aoS == 1 ? srcTex.Load(int3(id.xy, 0)).x : sum / max(weights, 1e-5)) * motionParams.y);
    float4 g = outTex[id.xy];
    float flags = floor(g.a * 0.5);
    float share = g.a - 2 * flags;
    // Leaves (t2, the foliage mask 1): the GI's occlusion and bounce times CRYMT_GI_FOLIAGEGI, the share kept under 0.9
    // (the ambient floor). Grass (the mask 0.6): times CRYMT_GI_GRASSGI and no GTAO - the engine's SSAO stays on it (its
    // blend with the terrain's colour takes only that; with GTAO in its place and the leaves' 1.5 it came out flat and too
    // bright, the user). motionParams.z for this pass: the leaves' factor + 4 x floor(the grass's x 100).
    // + 4096 x floor(the leaves' bounce factor x 100): the leaves' bounce light apart from their occlusion
    // (CRYMT_GI_FOLIAGEBOUNCE; the user, 2026-11-14: bounce +50% overall, -50% on the leaves).
    float mask = historyTex.Load(int3(id.xy, 0)).x;
    if (mask > 0.5)
    {
        float b100 = floor(motionParams.z / 4096);
        float rest = motionParams.z - b100 * 4096;
        float packed = floor(rest / 4);
        float k = mask < 0.8 ? packed / 100 : rest - packed * 4;
        // Grass keeps the engine's SSAO (fragLib), and leaves too in their SSAO mode (motionParams.w 1 for this pass); in mode 3
        // (GTAO alone, the engine's SSAO off) both take GTAO.
        if ((mask < 0.8 && abs(motionParams.w - 3) > 0.5) || abs(motionParams.w - 1) < 0.5)
            ao = 0;
        g.rgb *= mask < 0.8 ? k : b100 / 100;
        share = min(share * k, max(share, 0.9));
        // Leaves let the light through and scatter it among them (motionParams.x for this pass: how much of what they stop goes
        // on, CRYMT_GI_FOLIAGESCATTER): what is left of the sky, the part they take scattered on and on: v / (1 - w (1 - v)).
        // Grass not: it has to match the ground it takes its colour from.
        if (mask >= 0.8)
            share = 1 - (1 - share) / (1 - motionParams.x * share);
    }
    outTex[id.xy] = float4(g.rgb * (1 - ao), 1 - (1 - share) * (1 - ao) + 2 * flags);
}

// The sun's visibility from a point (the particles' volumes): a ray towards it through the finest level that holds each
// step, from half a metre off, steps of a cell of that level or 8% of the distance, up to 48 m; 1 open .. 0 covered.
float SunVisible(float3 O, float3 dir)
{
    float covered = 0, d = 0.5;
    [loop] for (int i = 0; i < 64 && covered < 0.95 && d < 48; i++)
    {
        float3 X = O + dir * d;
        int level = 0;
        [loop] while (level < 3 && !InGrid(level, X, 0))
            level++;
        if (!InGrid(level, X, 0))
            break;
        covered += (1 - covered) * SampleGrid(level, X, 0).a;
        d += max(voxParams.x * (1 << level), d * 0.08);
    }
    return 1 - covered;
}

// The particles' occlusion volumes (Device::RunGi, for the patched Particles.cfi): reproj[0] = the coarse cell size (m),
// cells x, y, z; reproj[1] = slices across, the fine cell size; reproj[2] = towards the sun, w 1 when there is one. Two
// volumes side by side in a 2D atlas (u0, R32G32F; fine left, coarse right), each the cells around the camera (the first
// floor(eye / cell) - dims / 2) as z-slices tiled across: per cell x the share of ambient a blended particle there loses
// - what a surface facing up would take from the voxels: five cones up (60 degrees), the indoor share, Strengthen - and
// y the sun's visibility (SunVisible; -1 without a sun), z the indoor share; below the shares' row (one.y) the tints
// (rows one.y + 1 on: the hue of the cones' light, part white); reproj[3] = the outdoor part of the share, its cap, the
// tint's part. Row one.y: texels 0-3 the fine volume's first cell
// relative to the camera (metres) and cell size, 4-7 the coarse one's. One volume a frame, by turns (each keeps its place
// with its cells, so particles read it right a frame later; 0.79 ms a frame for both, the sun's rays most of it).
[numthreads(8, 8, 1)]
void pvolume(uint3 id : SV_DispatchThreadID)
{
    int3 dims = int3(reproj[0].yzw);
    int tx = (int)reproj[1].x;
    int2 one = int2(dims.x * tx, dims.y * ((dims.z + tx - 1) / tx));
    if (id.x >= (uint)one.x || id.y >= (uint)one.y)
        return;
    int cascade = (int)reproj[1].z; // one volume a frame, by turns (reproj[1].z: 0 fine, 1 coarse)
    int2 lid = int2(id.xy);
    id.x += cascade * one.x;
    float cell = cascade == 0 ? reproj[1].y : reproj[0].x;
    float3 eye = float3(toWorldX.w, toWorldY.w, toWorldZ.w);
    float3 first = floor(eye / cell) - float3(dims / 2);
    if (lid.y == 0 && lid.x < 4)
    {
        float4 place = float4(first * cell - eye, cell);
        outTex[int2(cascade * 4 + lid.x, one.y)] = place[lid.x];
    }
    int2 tile = lid / dims.xy;
    int z = tile.x + tile.y * tx;
    if (z >= dims.z)
    {
        outTex[id.xy] = 0;
        outTex[int2(id.x, id.y + one.y + 1)] = 1;
        return;
    }
    float3 P = (first + float3(lid - tile * dims.xy, z) + 0.5) * cell;
    float3 up = float3(0, 0, 1), T = float3(1, 0, 0), B = float3(0, 1, 0);
    float start = voxParams.x * 2;
    float4 cone = ConeTrace(P, up, 0.577, start, voxParams.z, false, false, P, up, 0.5, false, occRange.x);
    float occ = cone.a;
    float3 light = cone.rgb;
    [unroll] for (int c = 0; c < 4; c++)
    {
        float a = (c + 0.5) * 1.5707963;
        float3 dir = normalize(up * 0.5 + (T * cos(a) + B * sin(a)) * 0.866);
        cone = ConeTrace(P, dir, 0.577, start, voxParams.z, false, false, P, up, 0.5 + c * 0.25, false, occRange.x);
        occ += cone.a * 0.5;
        light += cone.rgb * 0.5;
    }
    // The tint: the hue of the light the cones bring (luminance 1), reproj[3].z of it, the rest white; white where they
    // bring almost none (night, outside the grid).
    float lum = dot(light, float3(0.2126, 0.7152, 0.0722));
    float3 hue = lum > 1e-3 ? clamp(light / lum, 0, 3) : 1;
    outTex[int2(id.x, id.y + one.y + 1)] = float4(lerp(1, hue, reproj[3].z), 0);
    float roof = VisInside(P);
    if (roof < 1 && occRange.y != motionParams.w)
        roof = max(roof, RoofCover(P, up, 0.5));
    // Outdoors a part of the occlusion (reproj[3].x; light haze and dust vanished against the background), at most
    // reproj[3].y; z the indoor share (the particles take the voxels' sun indoors, the game's outdoors); w the share
    // before the outdoor part and the cap (the GI in the fog applies its own: RunVfog).
    float raw = Strengthen(saturate(occ / 3 * voxParams2.x), roof);
    float share = min(raw * lerp(reproj[3].x, 1, roof), reproj[3].y);
    float sun = reproj[2].w > 0.5 ? SunVisible(P, normalize(reproj[2].xyz)) : -1;
    outTex[id.xy] = float4(share, sun, roof, raw);
}

// Exposure for DLSS (Device::RunExposure, one group): the average log2 luminance of the scene's HDR colour (t1) over a
// 64x32 grid, exposure = radius (the key) / that, clamped to [occlusion, maxDistance] and eased toward per frame by
// bounce (temporal 1: at once); u1 the 1x1 R32F exposure, read and written. DLSS's own auto exposure left night shade
// almost black to it: its reconstruction then turned the noise there into white single-pixel sparkles.
groupshared float gsLum[256];
[numthreads(16, 16, 1)]
void exposure(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    float sum = 0;
    [unroll] for (int k = 0; k < 8; k++)
    {
        float2 uv = (float2(id.x + (k & 3) * 16, id.y + (k >> 2) * 16) + 0.5) / float2(64, 32);
        float lum = dot(srcTex.SampleLevel(pointClamp, uv, 0).rgb, float3(0.2126, 0.7152, 0.0722));
        lum = lum >= 0 ? min(lum, 1e4) : 0; // NaN, negative
        sum += log2(max(lum, 1e-5));
    }
    gsLum[gi] = sum;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint n = 128; n > 0; n >>= 1)
    {
        if (gi < n)
            gsLum[gi] += gsLum[gi + n];
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0)
    {
        float target = clamp(radius / exp2(gsLum[0] / 2048), occlusion, maxDistance);
        float previous = distOut[uint2(0, 0)];
        distOut[uint2(0, 0)] = previous > 0 && temporal < 1 ? exp2(lerp(log2(previous), log2(target), bounce)) : target;
    }
}

// Eroded DLSS BiasCurrentColorHint for 1P weapon hands (HumanSkin in weapon depth):
// preserves fine skin pores against recursive bilinear DLAA blur during gentle breathing sway
// while keeping finger silhouettes and depth boundaries strictly at 0.0 (no stair-stepping).
// t0 depth, t1 foliage/material mask (0.30 = skin), t2 existing water/particle bias (if motionParams.y > 0.5),
// u0 R16F bias out, radius = skinBiasStrength (default 0.16).
bool Is1PInteriorTexel(int2 p, float dRef, int2 lim)
{
    p = clamp(p, 0, lim);
    const float d = depthTex.Load(int3(p, 0));
    return d > 0.0 && d < kWeaponDepth && abs(d - dRef) < 0.0015;
}

bool Is3PSkinTexel(int2 p, float zRef, int2 lim)
{
    p = clamp(p, 0, lim);
    const float d = depthTex.Load(int3(p, 0));
    if (d < kWeaponDepth || d >= 0.9999)
        return false;
    const float z = depthParams.y / (d + depthParams.x);
    if (abs(z - zRef) >= max(0.025, 0.035 * zRef))
        return false;
    const float f = historyTex.Load(int3(p, 0)).x;
    return abs(f - 0.30) < 0.025;
}

// Speed-gated eroded reactive/bias mask shared by DLAA, FSR 3.1, and TAA:
// t0 depthTex, t1 m_dlssMvec (UV motion), t2 m_foliageSrv (0.30 = HumanSkin; valid if motionParams.x > 0.5),
// t45 giPrevObjMvTex (reused as water/particle bias, valid if motionParams.y > 0.5), radius = strength1P, bounce = strength3P.
[numthreads(8, 8, 1)]
void skinBias1P(uint3 id : SV_DispatchThreadID)
{
    const int2 sz = int2(fullSize);
    if (id.x >= (uint)sz.x || id.y >= (uint)sz.y)
        return;
    const int2 p = int2(id.xy);
    const int2 lim = sz - 1;
    const float baseBias = motionParams.y > 0.5 ? giPrevObjMvTex.Load(int3(p, 0)).x : 0.0;
    const float d0 = depthTex.Load(int3(p, 0));
    const float2 mv = srcTex.Load(int3(p, 0)).xy;
    const float speedPx = length(mv * fullSize);
    float charBias = 0.0;
    if (d0 > 0.0 && d0 < kWeaponDepth)
    {
        if (radius > 0.0 && speedPx > 0.025)
        {
            const bool cardOk = Is1PInteriorTexel(p + int2(-1, 0), d0, lim) &&
                                Is1PInteriorTexel(p + int2(1, 0), d0, lim) &&
                                Is1PInteriorTexel(p + int2(0, -1), d0, lim) &&
                                Is1PInteriorTexel(p + int2(0, 1), d0, lim);
            if (cardOk)
            {
                int diagOk = 0;
                diagOk += Is1PInteriorTexel(p + int2(-1, -1), d0, lim) ? 1 : 0;
                diagOk += Is1PInteriorTexel(p + int2(1, -1), d0, lim) ? 1 : 0;
                diagOk += Is1PInteriorTexel(p + int2(-1, 1), d0, lim) ? 1 : 0;
                diagOk += Is1PInteriorTexel(p + int2(1, 1), d0, lim) ? 1 : 0;
                const float erosion = 0.60 + 0.10 * (float)diagOk;
                const float move1P = smoothstep(0.025, 0.22, speedPx);
                charBias = radius * move1P * erosion;
            }
        }
    }
    else if (d0 >= kWeaponDepth && d0 < 0.9999 && motionParams.x > 0.5 && bounce > 0.0 && speedPx > 0.08)
    {
        const float f0 = historyTex.Load(int3(p, 0)).x;
        if (abs(f0 - 0.30) < 0.025)
        {
            const float z0 = depthParams.y / (d0 + depthParams.x);
            const bool cardOk = Is3PSkinTexel(p + int2(-1, 0), z0, lim) &&
                                Is3PSkinTexel(p + int2(1, 0), z0, lim) &&
                                Is3PSkinTexel(p + int2(0, -1), z0, lim) &&
                                Is3PSkinTexel(p + int2(0, 1), z0, lim);
            if (cardOk)
            {
                int diagOk = 0;
                diagOk += Is3PSkinTexel(p + int2(-1, -1), z0, lim) ? 1 : 0;
                diagOk += Is3PSkinTexel(p + int2(1, -1), z0, lim) ? 1 : 0;
                diagOk += Is3PSkinTexel(p + int2(-1, 1), z0, lim) ? 1 : 0;
                diagOk += Is3PSkinTexel(p + int2(1, 1), z0, lim) ? 1 : 0;
                const float erosion = 0.60 + 0.10 * (float)diagOk;
                const float move3P = smoothstep(0.08, 0.55, speedPx);
                charBias = bounce * move3P * erosion;
            }
        }
    }
    outTex[p] = float4(max(baseBias, charBias), 0, 0, 0);
}
)CRYMT"
