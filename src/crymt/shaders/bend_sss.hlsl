// CryMT: Bend Studio's screen-space shadows ported (Apache 2.0: BendSss.h, BendSss.LICENSE.txt).
// A C++ raw string literal: D3D12Backend.cpp / BendSss.h include it as kBendSssShader (tools\prof\shader_check.py compiles it with fxc).
R"CRYMT(
#ifndef SAMPLE_COUNT
#define SAMPLE_COUNT 60
#endif
#ifndef HARD_SHADOW_SAMPLES
#define HARD_SHADOW_SAMPLES 4
#endif
#ifndef FADE_OUT_SAMPLES
#define FADE_OUT_SAMPLES 8
#endif
#ifndef IGNORE_EDGE_PIXELS
#define IGNORE_EDGE_PIXELS 0
#endif
#ifndef BILINEAR_OFFSET_MODE
#define BILINEAR_OFFSET_MODE 0
#endif
#ifndef FIRST_PERSON
#define FIRST_PERSON 0 // 1: the second pass (CryMT): the first-person view's pixels alone, with rays several times as long
#endif
#ifndef SAMPLE_STEP
#define SAMPLE_STEP 1 // the samples' distance in pixels past the first ones (CryMT: 2 in the first-person pass)
#endif
#define WAVE_SIZE 64
#define READ_COUNT (SAMPLE_COUNT * SAMPLE_STEP / WAVE_SIZE + 2)
#define SAMPLE_AT(i) ((i) < HARD_SHADOW_SAMPLES ? (i) : HARD_SHADOW_SAMPLES + ((i) - HARD_SHADOW_SAMPLES) * SAMPLE_STEP)

Texture2D<float> CryDepth : register(t0);   // the z-prepass's linear depth
Texture2D<float> CryFoliage : register(t1); // the foliage mask (1 leaves, 0.6 grass)
Texture2D<float> CryHwDepth : register(t2); // the scene's depth buffer: the first-person view lies under 0.1
Texture2D<float> CrySkinHwDepth : register(t3); // CryMT: hardware depth in skinBlur (skip 1P skin < 0.1)
RWTexture2D<unorm float4> CryOut : register(u0);

cbuffer CrySss : register(b0)
{
  float4 LightCoordinate;  // BuildDispatchList's: x, y pixels; z the light's depth (0); w +1 / -1
  int2 WaveOffset;         // the dispatch's
  int2 DepthSize;
  float SurfaceThickness;  // a pixel's assumed thickness, a share of its depth (Bend: 0.005)
  float BilinearThreshold; // a depth step taken as an edge, a share of the depth (0.02); negative: planes not told from edges (A/B)
  float ShadowContrast;    // (4)
  float FarMeters;         // metres per unit of the linear depth
  float ReachMeters;       // pixels farther get no shadow (faded over the last quarter)
  float FoliageCasts;      // 1: the foliage mask is not read
  float NearMeters;        // pixels nearer get no shadow
  float WeaponThickness;   // SurfaceThickness for the first-person view (SurfaceThickness without the depth buffer); + 16 in
                           // the first pass: the second writes that view's pixels, not this one
  float2 TanHalf;          // the view's half angles' tangents (x, y): view x = ndc x tan w
  float FacetFade;         // the shadow fades out on surfaces the sun grazes, cosine up to this (0: not)
  float FacetFadeFirst;    // the first-person view: the shadow only on surfaces facing the sun by more than this cosine (0: not)
  uint OldNear;            // CryMT: the old contact shadows (the shadow mask pass's 12 steps) in place of these: 1 the first-person
                           // view, 2 skin and eyes (HumanSkin's and Eye's z-prepass mark 0.3); their pixels get the mark kOldMark
};

// The value that tells the shadow mask pass to run its old 12-step contact shadows at the pixel (Settings.cpp
// CryMT_ContactShadow); Bend's own results never write it (rounded off below).
static const float kOldMark = 1.0 / 255;

groupshared float DepthData[READ_COUNT * WAVE_SIZE];
groupshared uint FoliageMask[READ_COUNT * WAVE_SIZE];
groupshared uint AnyFirst; // FIRST_PERSON: a pixel of the group is the first-person view's

// 1 / the linear depth (0: far, outside the texture).
float InvDepth(int2 p)
{
  float z = CryDepth.Load(int3(p, 0));
  return z > 0 ? 1 / z : 0;
}

// One axis' slope of the inverse depth at p (i0 its own), from the side that goes on straight (not across an edge).
float SlopeAt(int2 p, int2 axis, float i0)
{
  const float a1 = InvDepth(p - axis), a2 = InvDepth(p - axis * 2), b1 = InvDepth(p + axis), b2 = InvDepth(p + axis * 2);
  return abs(a2 - 2 * a1 + i0) < abs(b2 - 2 * b1 + i0) ? i0 - a1 : b1 - i0;
}

// CryMT: the cosine between the surface (its geometry, from the depth) and the sun. 1 / depth is affine on the screen over a
// plane n.P = d: n.r / d for the pixel's view ray r = (x tan, y tan, 1); so its value at the sun's screen point (where the ray
// towards the sun comes to 0) tells which side of the plane the sun is on, over |n / d| and that ray's length the cosine.
float SunCosine(int2 p)
{
  const float i0 = InvDepth(p);
  const float2 slope = float2(SlopeAt(p, int2(1, 0), i0), SlopeAt(p, int2(0, 1), i0)); // per pixel
  const float2 toLight = LightCoordinate.xy - (p + 0.5);
  const float atLight = i0 + dot(slope, toLight);
  const float2 perNdc = slope * float2(0.5, -0.5) * DepthSize;        // per unit of ndc x, y
  const float2 ndc = (p + 0.5) / DepthSize * float2(2, -2) - float2(1, -1);
  const float3 n = float3(perNdc / TanHalf, i0 - dot(perNdc, ndc));   // n / d
  const float2 ndcL = LightCoordinate.xy / DepthSize * float2(2, -2) - float2(1, -1);
  const float3 rL = float3(ndcL * TanHalf, 1);
  return -atLight * LightCoordinate.w / max(length(n) * length(rL), 1e-12);
}

// Gets the start pixel coordinates for the pixels in the wavefront. Also returns the delta to get to the next pixel after
// WAVE_COUNT pixels along the ray.
void ComputeWavefrontExtents(int3 inGroupID, uint inGroupThreadID, out float2 outDeltaXY, out float2 outPixelXY, out float outPixelDistance, out bool outMajorAxisX)
{
  int2 xy = inGroupID.yz * WAVE_SIZE + WaveOffset.xy;

  // integer light position / fractional component
  float2 light_xy = floor(LightCoordinate.xy) + 0.5;
  float2 light_xy_fraction = LightCoordinate.xy - light_xy;
  bool reverse_direction = LightCoordinate.w > 0.0f;

  int2 sign_xy = sign(xy);
  bool horizontal = abs(xy.x + sign_xy.y) < abs(xy.y - sign_xy.x);

  int2 axis;
  axis.x = horizontal ? (+sign_xy.y) : (0);
  axis.y = horizontal ? (0) : (-sign_xy.x);

  // Apply wave offset
  xy = axis * (int)inGroupID.x + xy;
  float2 xy_f = (float2)xy;

  // For interpolation to the light center, we only really care about the larger of the two axis
  bool x_axis_major = abs(xy_f.x) > abs(xy_f.y);
  float major_axis = x_axis_major ? xy_f.x : xy_f.y;

  float major_axis_start = abs(major_axis);
  float major_axis_end = abs(major_axis) - (float)WAVE_SIZE;

  float ma_light_frac = x_axis_major ? light_xy_fraction.x : light_xy_fraction.y;
  ma_light_frac = major_axis > 0 ? -ma_light_frac : ma_light_frac;

  // back in to screen direction
  float2 start_xy = xy_f + light_xy;

  // For the very inner most ring, we need to interpolate to a pixel centered UV, so the UV->pixel rounding doesn't skip
  // output pixels
  float2 end_xy = lerp(LightCoordinate.xy, start_xy, (major_axis_end + ma_light_frac) / (major_axis_start + ma_light_frac));

  // The major axis should be a round number
  float2 xy_delta = (start_xy - end_xy);

  // Inverse the read order when reverse direction is true
  float thread_step = (float)(inGroupThreadID ^ (reverse_direction ? 0 : (WAVE_SIZE - 1)));

  float2 pixel_xy = lerp(start_xy, end_xy, thread_step / (float)WAVE_SIZE);
  float pixel_distance = major_axis_start - thread_step + ma_light_frac;

  outPixelXY = pixel_xy;
  outPixelDistance = pixel_distance;
  outDeltaXY = xy_delta;
  outMajorAxisX = x_axis_major;
}

// The shadow test against the group's shared samples for one thickness window (Bend's main loop, unchanged): 1 lit,
// 0 shadowed. depth_scale: the window's inverse size for the pixel (see main).
float Visibility(float start_depth, float depth_scale, int sample_index, bool isSkin, bool skipFoliage)
{
  int i;
  float4 shadow_value = 1;
  float hard_shadow = 1;
  start_depth = start_depth * depth_scale + 1; // - z_sign (-1: near over far)

  // The first number of hard shadow samples, a single pixel can produce a full shadow
  [unroll] for (i = 0; i < HARD_SHADOW_SAMPLES; i++)
  {
    const int idx = sample_index + SAMPLE_AT(i);
    float dVal = skipFoliage && FoliageMask[idx] != 0 ? 1e20 : DepthData[idx];
    float depth_delta = abs(start_depth - dVal * depth_scale);

    // On skin avoid hard 1-pixel binary steps: accumulate into the 4-way average like main samples
    if (isSkin)
      shadow_value[i & 3] = min(shadow_value[i & 3], depth_delta);
    else
      hard_shadow = min(hard_shadow, depth_delta);
  }

  // Brute force go! The main shadow samples, averaged in to a set of 4 shadow values
  [unroll] for (i = HARD_SHADOW_SAMPLES; i < SAMPLE_COUNT - FADE_OUT_SAMPLES; i++)
  {
    const int idx = sample_index + SAMPLE_AT(i);
    float dVal = skipFoliage && FoliageMask[idx] != 0 ? 1e20 : DepthData[idx];
    float depth_delta = abs(start_depth - dVal * depth_scale);

    // Do the same as the hard_shadow code above, but this will accumulate to 4 separate values. By using 4 values, the
    // average shadow can be taken, which can help soften single-pixel shadows.
    shadow_value[i & 3] = min(shadow_value[i & 3], depth_delta);
  }

  // Final fade out samples
  [unroll] for (i = SAMPLE_COUNT - FADE_OUT_SAMPLES; i < SAMPLE_COUNT; i++)
  {
    const int idx = sample_index + SAMPLE_AT(i);
    float dVal = skipFoliage && FoliageMask[idx] != 0 ? 1e20 : DepthData[idx];
    float depth_delta = abs(start_depth - dVal * depth_scale);

    // Add the fade value to these samples
    const float fade_out = (float)(i + 1 - (SAMPLE_COUNT - FADE_OUT_SAMPLES)) / (float)(FADE_OUT_SAMPLES + 1) * 0.75;

    shadow_value[i & 3] = min(shadow_value[i & 3], depth_delta + fade_out);
  }

  // Apply the contrast value. A value of 0 indicates a sample was exactly matched to the reference depth (and the result
  // is fully shadowed). We want some boost to this range, so samples don't have to exactly match to produce a full shadow.
  const float contrast = isSkin ? min(ShadowContrast, 2.2) : ShadowContrast;
  shadow_value = saturate(shadow_value * contrast + (1 - contrast));
  if (isSkin)
    return dot(shadow_value, 0.25);
  hard_shadow = saturate(hard_shadow * contrast + (1 - contrast));

  // Take the average of 4 samples, this is useful to reduces aliasing noise in the source depth, especially with long
  // shadows. If the first samples are always producing a hard shadow, then compute this value separately.
  return min(hard_shadow, dot(shadow_value, 0.25));
}

// CryMT: soft foliage/grass profile (~1/3 ray length, no hard samples, smooth distance fade, capped at 0.50).
float VisibilityFoliage(float start_depth, float depth_scale, int sample_index, bool onlyFoliageOccluders)
{
  const int folSteps = max(SAMPLE_COUNT / 3, 8);
  float s0 = 1, s1 = 1, s2 = 1, s3 = 1;
  start_depth = start_depth * depth_scale + 1;
  [loop] for (int i = 0; i < folSteps; i++)
  {
    const int idx = sample_index + SAMPLE_AT(i);
    if (onlyFoliageOccluders && FoliageMask[idx] == 0)
      continue;
    float depth_delta = abs(start_depth - DepthData[idx] * depth_scale);
    float fade = smoothstep(0.25, 1.0, (float)(i + 1) / (float)folSteps) * 0.80;
    float v = depth_delta + fade;
    const uint lane = (uint)i & 3u;
    if (lane == 0u) s0 = min(s0, v);
    else if (lane == 1u) s1 = min(s1, v);
    else if (lane == 2u) s2 = min(s2, v);
    else s3 = min(s3, v);
  }
  const float contrast = min(ShadowContrast, 2.0);
  float4 shadow_value = saturate(float4(s0, s1, s2, s3) * contrast + (1 - contrast));
  return max(dot(shadow_value, 0.25), 0.50);
}

[numthreads(WAVE_SIZE, 1, 1)]
void main(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID)
{
  const int3 inGroupID = (int3)groupId;
  const uint inGroupThreadID = groupThreadId.x;

  float2 xy_delta;
  float2 pixel_xy;
  float pixel_distance;
  bool x_axis_major; // major axis is x axis? abs(xy_delta.x) > abs(xy_delta.y).

  ComputeWavefrontExtents(inGroupID, inGroupThreadID, xy_delta, pixel_xy, pixel_distance, x_axis_major);

  // Read in the depth values
  float sampling_depth[READ_COUNT];
  float shadowing_depth[READ_COUNT];
  uint sample_fol[READ_COUNT];
  float depth_thickness_scale[READ_COUNT];
  float sample_distance[READ_COUNT];

  const float direction = -LightCoordinate.w;
  const float z_sign = -1; // near (large 1 / depth) over far (0)
  const bool foliageProfile = (OldNear & 4u) != 0u;
  const bool nearCsHandles1P = (OldNear & 8u) != 0u;

  int i;
  const float2 write_xy = floor(pixel_xy);
  const float hwDepth = CryHwDepth.Load(int3((int2)write_xy, 0));
  const bool first = hwDepth > 0.0 && hwDepth < 0.1 && all((int2)write_xy >= 0) && all((int2)write_xy < DepthSize);
  bool work = true;
#if FIRST_PERSON
  if (inGroupThreadID == 0)
    AnyFirst = 0;
  GroupMemoryBarrierWithGroupSync();
  uint before;
  InterlockedOr(AnyFirst, first ? 1u : 0u, before);
  GroupMemoryBarrierWithGroupSync();
  work = AnyFirst != 0;
#endif

  [branch] if (work)
  [unroll] for (i = 0; i < READ_COUNT; i++)
  {
    // We sample depth twice per pixel per sample, and interpolate with an edge detect filter. Interpolation should only
    // occur on the minor axis of the ray - major axis coordinates should be at pixel centers.
    int2 read_xy = (int2)floor(pixel_xy);
    float minor_axis = x_axis_major ? pixel_xy.y : pixel_xy.x;

    // If a pixel has been detected as an edge, then optionally don't include it in the shadow
    const float edge_skip = 1e20; // an extreme value pushes edge samples out of range

    float2 depths;
    float bilinear = frac(minor_axis) - 0.5;
    int bias = bilinear > 0 ? 1 : -1;
    int2 offset_xy = int2(x_axis_major ? 0 : bias, x_axis_major ? bias : 0);
    depths.x = InvDepth(read_xy);
    depths.y = InvDepth(read_xy + offset_xy);

    // Depth thresholds (bilinear/shadow thickness) are based on a fractional ratio of the difference between sampled
    // depth and the far clip depth (0)
    depth_thickness_scale[i] = abs(depths.x);

    // If depth variance is more than a specific threshold, then just use point filtering
    bool use_point_filter = abs(depths.x - depths.y) > depth_thickness_scale[i] * abs(BilinearThreshold);
    // CryMT: ground seen at a grazing angle steps by more than the threshold from row to row (2 %: within 50 rows of the
    // horizon) without any edge, and its point-filtered steps shadowed each other, a moire at the horizon (the user, level
    // 123, 2026-11-25). 1 / depth is linear on screen on a plane: no edge where the other neighbour continues the slope.
    [branch] if (use_point_filter && BilinearThreshold > 0)
    {
      const float before = InvDepth(read_xy - offset_xy);
      use_point_filter = abs(depths.x + depths.x - depths.y - before) > 0.5 * abs(depths.x - depths.y);
    }

#if BILINEAR_OFFSET_MODE
    bilinear = use_point_filter ? 0 : bilinear;
    // both shadow depth and starting depth are the same in this mode, unless shadow skipping edges
    sampling_depth[i] = lerp(depths.x, depths.y, abs(bilinear));
    shadowing_depth[i] = (IGNORE_EDGE_PIXELS && use_point_filter) ? edge_skip : sampling_depth[i];
#else
    // The pixel starts sampling at this depth
    sampling_depth[i] = depths.x;

    float edge_depth = IGNORE_EDGE_PIXELS ? edge_skip : depths.x;
    // Any sample in this wavefront is possibly interpolated towards the bilinear sample, so use a shadowing depth that is
    // further away, based on the difference between the two samples
    float shadow_depth = depths.x + abs(depths.x - depths.y) * z_sign;

    // Shadows cast from this depth
    shadowing_depth[i] = use_point_filter ? edge_depth : shadow_depth;
#endif

    // CryMT: grass and leaves cast nothing unless asked (or soft profile is enabled)
    const bool isFolSamp = CryFoliage.Load(int3(read_xy, 0)) > 0.5;
    sample_fol[i] = isFolSamp ? 1u : 0u;
    [branch] if (!foliageProfile && FoliageCasts < 0.5 && isFolSamp)
      shadowing_depth[i] = edge_skip;

    // Store for later
    sample_distance[i] = pixel_distance + (WAVE_SIZE * i) * direction;

    // Iterate to the next pixel along the ray. This will be WAVE_SIZE pixels along the ray...
    pixel_xy += xy_delta * direction;
  }

  // CryMT: the pixel's own distance; no shadow outside [near, reach] (the sky, far away).
  const float start_meters = work && sampling_depth[0] > 0 ? FarMeters / sampling_depth[0] : 1e30;
  const bool skip_pixel = !(start_meters <= ReachMeters) || start_meters < NearMeters;

  // Write the shadow depths to LDS
  [branch] if (work)
  [unroll] for (i = 0; i < READ_COUNT; i++)
  {
    // Perspective correct the shadowing depth, in this space, all light rays are parallel
    float stored_depth = (shadowing_depth[i] - LightCoordinate.z) / sample_distance[i];

    if (i != 0)
    {
      // For pixels within sampling distance of the light, it is possible that sampling will overshoot the light
      // coordinate for extended reads. We want to ignore these samples
      stored_depth = sample_distance[i] > 0 ? stored_depth : 1e10;
    }

    // Store the depth values in groupshared
    DepthData[(i * WAVE_SIZE) + inGroupThreadID] = stored_depth;
    FoliageMask[(i * WAVE_SIZE) + inGroupThreadID] = sample_fol[i];
  }

  // Sync wavefronts now groupshared DepthData is written
  GroupMemoryBarrierWithGroupSync();

  const float cryMark = CryFoliage.Load(int3((int2)write_xy, 0));
  const bool isSkin = cryMark > 0.2 && cryMark < 0.4;
  const bool isFoliage = cryMark > 0.5;
#if FIRST_PERSON
  if (!first)
    return; // the world's: the first pass wrote it
#else
  if (nearCsHandles1P && first)
  {
    CryOut[(int2)write_xy] = float4(0, 0, 0, 0);
    return; // NearCS shades 1P weapon/hands directly
  }
  // CryMT: the old contact shadows on the first-person view (OldNear 1) and on skin and eyes (2): the user, 2026-11-26 - the
  // weapon's shadow on the hands looked right with them, wrong with these in Sandbox X; faces got none. The mark only.
  if (((OldNear & 1u) && first) || ((OldNear & 2u) && isSkin))
  {
    CryOut[(int2)write_xy] = float4(kOldMark, 0, 0, 0);
    return;
  }
  if (first && WeaponThickness > 8)
    return; // the second pass writes it
#endif
  // If the starting depth isn't in depth bounds, then we don't need a shadow
  if (skip_pixel)
  {
    CryOut[(int2)write_xy] = float4(0, 0, 0, 0);
    return;
  }

  // perspective correct the depth
  float start_depth = (sampling_depth[0] - LightCoordinate.z) / sample_distance[0];

  // Start by reading the next value
  int sample_index = inGroupThreadID + 1;

  // This is the inverse of how large the shadowing window is for the projected sample data. All values in the LDS sample
  // list are scaled by 1.0 / sample_distance, such that all light directions become parallel. The multiply by
  // sample_distance[0] here is to compensate for the projection divide in the data. The 1.0 / SurfaceThickness is to
  // adjust user selected thickness. 1.0 / depth_thickness_scale[0] is because SurfaceThickness is percentage of remaining
  // depth between the sample and the far clip - not a percentage of the full depth range. The min() function is to make
  // sure the window is a minimum width when very close to the light. The +direction term will bias the result so the
  // pixel at the very center of the light is either fully lit or shadowed
  const bool softSkin = isSkin && !first;
  const bool skipFolMain = foliageProfile && FoliageCasts < 0.5;
  const float scale_base = sample_distance[0] / depth_thickness_scale[0];
  float result = 1.0;
  [branch] if (foliageProfile && isFoliage && !first)
  {
    const float folThick = max(SurfaceThickness * 2.5, 0.018);
    result = VisibilityFoliage(start_depth, min(sample_distance[0] + direction, 1.0 / folThick) * scale_base, sample_index, false);
  }
  else
  {
    result = Visibility(start_depth, min(sample_distance[0] + direction, 1.0 / SurfaceThickness) * scale_base, sample_index, softSkin, skipFolMain);
    [branch] if (foliageProfile && !first && !isSkin && !isFoliage)
    {
      const float folThick = max(SurfaceThickness * 2.5, 0.018);
      const float folVis = VisibilityFoliage(start_depth, min(sample_distance[0] + direction, 1.0 / folThick) * scale_base, sample_index, true);
      result = min(result, lerp(1.0, folVis, 0.40));
    }
  }

  // CryMT: near thickness window (< 6 m) strictly for NPC skin (caps, helmets, straps casting onto faces), never world geometry.
  const float nearThick = lerp(max(SurfaceThickness * 7.0, 0.035), SurfaceThickness, saturate((start_meters - 2.0) / 4.0));
  [branch] if (softSkin && start_meters < 6.0 && nearThick > SurfaceThickness * 1.15)
    result = min(result, Visibility(start_depth, min(sample_distance[0] + direction, 1.0 / nearThick) * scale_base, sample_index, softSkin, skipFolMain));

  // CryMT: the first-person view (the hardware depth under 0.1) also with its own thickness window, the darker result.
  [branch] if (first && WeaponThickness != SurfaceThickness)
    result = min(result, Visibility(start_depth, min(sample_distance[0] + direction, 1.0 / WeaponThickness) * scale_base, sample_index, softSkin, skipFolMain));

  // CryMT: a surface the sun grazes or that faces a little away from it by its geometry shadows itself: whole facets of
  // low-poly rocks and walls, their smooth normals lit, and stripes where the facet lies along the rays (the user, Outpost,
  // 2026-11-25: "the shadow's angle"). The light and the shadow maps decide there; a surface well turned away (over 12 .. 24
  // degrees) keeps its shadow. Not in the first-person view (no shadow maps there) and not on leaves and grass.
  [branch] if (FacetFade > 0 && !first && !isSkin && result < 1 && !(cryMark > 0.5))
  {
    const float cosine = SunCosine((int2)write_xy);
    result = lerp(1, result, max(smoothstep(0, FacetFade, cosine), smoothstep(0.2, 0.4, -cosine)));
  }
  // CryMT: the first-person view has no shadow maps, its light alone darkens the sides turned away: there the window's own
  // curves (a glove's fingers, its palm) cast hard false shadows (the user, 2026-11-26: the old contact shadows looked right,
  // a dark band with a sharp edge on the glove). The shadow only where the surface faces the sun: a weapon over a hand.
  [branch] if (FacetFadeFirst > 0 && first && result < 1)
    result = lerp(1, result, smoothstep(0, FacetFadeFirst, SunCosine((int2)write_xy)));

  // CryMT: soft skin screen-space shadows (fade near terminator + cap occlusion at 0.85 because SSS softens creases)
  [branch] if (softSkin && result < 1)
  {
    const float cosine = SunCosine((int2)write_xy);
    result = lerp(1.0, result, smoothstep(-0.05, 0.20, cosine));
    result = max(result, 0.15);
  }

  // CryMT: written as the occlusion, faded out over the reach's last quarter (never as kOldMark: 1 / 255 -> 0)
  float occlusion = (1 - result) * saturate((ReachMeters - start_meters) / (0.25 * ReachMeters));
  if (occlusion > 0.5 / 255 && occlusion < 1.5 / 255)
    occlusion = 0;
  CryOut[(int2)write_xy] = float4(occlusion, 0, 0, 0);
}

// CryMT: 2-px cross-bilateral filter strictly on skin pixels (0.2 < CryFoliage < 0.4) when Bend SSS shades skin directly.
// CryHwDepth (t2) carries the copied raw SSS map in this pass.
[numthreads(8, 8, 1)]
void skinBlur(uint3 id : SV_DispatchThreadID)
{
  const int2 p = (int2)id.xy;
  if (p.x >= DepthSize.x || p.y >= DepthSize.y)
    return;
  const float hw0 = CrySkinHwDepth.Load(int3(p, 0));
  if (hw0 > 0.0 && hw0 < 0.1)
    return;
  const float mark0 = CryFoliage.Load(int3(p, 0));
  if (mark0 <= 0.2 || mark0 >= 0.4)
    return;
  const float z0 = CryDepth.Load(int3(p, 0));
  if (z0 <= 0)
    return;
  float sum = 0;
  float wSum = 0;
  [unroll] for (int dy = -2; dy <= 2; dy++)
    [unroll] for (int dx = -2; dx <= 2; dx++)
    {
      const int2 q = clamp(p + int2(dx, dy), int2(0, 0), DepthSize - 1);
      const float mq = CryFoliage.Load(int3(q, 0));
      if (mq <= 0.2 || mq >= 0.4)
        continue;
      const float zq = CryDepth.Load(int3(q, 0));
      const float occ = CryHwDepth.Load(int3(q, 0));
      if (abs(occ - kOldMark) < 0.5 / 255)
        continue;
      const float w = exp(-0.35 * (dx * dx + dy * dy)) * exp(-abs(zq - z0) / (0.015 * z0 + 0.002));
      sum += occ * w;
      wSum += w;
    }
  if (wSum <= 1e-4)
    return;
  float outOcc = min(sum / wSum, 0.85);
  if (outOcc > 0.5 / 255 && outOcc < 1.5 / 255)
    outOcc = 0;
  CryOut[p] = float4(outOcc, 0, 0, 0);
}
)CRYMT"
