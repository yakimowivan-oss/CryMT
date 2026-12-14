// CryMT: optional GPU interactive ocean water simulation v6.0 (Stage 2.5: 2D SWE Staggered MAC + GPU JFA SDF
// + 2D Navier-Stokes Vorticity/Pressure/BFECC foam transport, packed 512x2053 RGBA16F).
R"CRYMT(
Texture2D<float4> prevState    : register(t0); // fluid[cur/nxt]: (H, foamTrail, foamCore, objObs)
Texture2D<float>  zTarget      : register(t1); // scene Z or null
Texture2D<float4> prevVel      : register(t2); // vel[cur/nxt]:   (qX, qY, curl, B_eff)
Texture2D<float4> prevExtra    : register(t3); // extra[cur/nxt]: (obsStatic, wetMask, comp, terrDepthRaw)
Texture2D<float>  terrDepthTex : register(t4); // 128x128 R32F: oceanLevel - terrainZ (>0 water, <0 land)
Texture2D<float4> sdfTex       : register(t5); // 256x256 RGBA16F: (shoreSDF, obsSDF, shoreN.x, shoreN.y)
Texture2D<float>  hwDepthTex   : register(t6);
Texture2D<float4> prevFlow     : register(t7); // 512x512 RGBA16F: (uNS, vNS, curlNS, divVis)
Texture2D<float4> foamTmpTex   : register(t8); // 512x512 RGBA16F: MacCormack forward pass (foamTrailHat, foamCoreHat) / build: pressure
Texture3D<uint>   voxOcc0      : register(t9);  // 128^3 R32_UINT voxel geometry level 0 (0.25m, 32m)
Texture3D<uint>   voxOcc1      : register(t10); // 128^3 R32_UINT voxel geometry level 1 (0.50m, 64m)
Texture3D<uint>   voxOcc2      : register(t11); // 128^3 R32_UINT voxel geometry level 2 (1.00m, 128m)
RWTexture2D<float4> nextOut    : register(u0); // fluid / vel / jfa / sdf / flow / waterFluidOut
RWTexture2D<float4> nextVelOut : register(u1); // vel / extra
RWTexture2D<float4> nextExtOut : register(u2); // extra
SamplerState pointClamp  : register(s0);
SamplerState linearClamp : register(s1);

cbuffer C : register(b0)
{
  row_major float4x4 vp; // camera-relative world offset -> clip
  float4 grid;           // xy: originRelEye.xy, z: cellMeters (window/512), w: oceanLevel - eye.z
  float4 shift;          // xy: integer texel shift on tick 0, z: farZ, w: resetFlag
  float4 sim;            // x: dtSub (1/240), y: c2, z: damp, w: simTime
  float4 player;         // xy: playerVelXY, z: playerInWater (0..1), w: hasHwDepth (1/0)
  float4 style;          // x: normalGain, y: foamGain, z: mode (1=on, 2=strong, 3..5=debug), w: 4244.0
  float4 jitter;         // xy: shiftU, shiftV, zw: eye.xy (world meters)
  float4 extra;          // x: dtTick (1/60), y: warmupActive (1/0), z: surfGain, w: vortScale
  float4 weather;        // xy: windDir, z: windSpeed (0..12), w: rainGain (0..1)
  float4 oceanAnim;      // x: wavesSpeed, y: wavesAmount, z: waveSize, w: splashCount (0..8)
  float4 splashes[8];    // xy: splashRelEye.xy, z: strength, w: radius
  float4 terrMap;        // xy: terrOrigin - eye.xy, z: 1.0/128.0, w: valid (1/0)
  float4 envMeta;        // x: waterCubeScale, y: waterCubeKind (-1 none, 0 vox, 1 rgbk, 2 hdr), z: jfaStep, w: oceanLevelWorld
  float4 voxGrid0;       // xyz: prevGridMin[0], w: cellSize[0] (0 if invalid)
  float4 voxGrid1;       // xyz: prevGridMin[1], w: cellSize[1] (0 if invalid)
  float4 voxGrid2;       // xyz: prevGridMin[2], w: cellSize[2] (0 if invalid)
  float4 riverMeta;      // x: nearWaterZ - eye.z (-1e5 if invalid), y: riverStyle (0/1/2), zw: 0
  float4 actorPosRel;    // xy: actorPos - eye.xy, z: hasActorPos (1/0), w: 0
};

float UnpackObsStatic(float packed) { float a = abs(packed); return saturate(a - floor(a * 0.25) * 4.0); }
float UnpackViewAge(float packed)   { return floor(abs(packed) * 0.25); }
float PackObsAndAge(float obsS, float age, bool isMoving)
{
  float v = floor(clamp(age, 0.0, 6.0)) * 4.0 + saturate(obsS);
  return isMoving ? -max(v, 0.01) : v;
}

bool TestVoxOcc(Texture3D<uint> tex, float4 vg, float3 wp)
{
  if (vg.w <= 1e-4)
    return false;
  int3 cell = (int3)floor(wp / vg.w);
  int3 gMin = (int3)round(vg.xyz);
  if (any(cell < gMin + 2) || any(cell >= gMin + 126))
    return false;
  uint val = tex.Load(int4(((cell % 128) + 128) % 128, 0));
  return (val != 0u) && ((val & 255u) >= 200u);
}

// 3D voxel waterline slice around oceanLevel (-0.10m .. +0.40m); returns -1 when voxel grids are inactive
float SampleVoxWaterline(float2 worldXY, float terrDepthRaw)
{
  if (voxGrid0.w <= 1e-4 && voxGrid1.w <= 1e-4 && voxGrid2.w <= 1e-4)
    return -1.0;
  float oceanZ = envMeta.w;
  float terrainZ = oceanZ - terrDepthRaw;
  if (voxGrid0.w > 1e-4)
  {
    int3 c0 = (int3)floor(float3(worldXY, oceanZ + 0.05) / voxGrid0.w);
    int3 g0 = (int3)round(voxGrid0.xyz);
    if (all(c0 >= g0 + 2) && all(c0 < g0 + 126))
    {
      bool hit = false;
      if (oceanZ + 0.05 > terrainZ + 0.30)
        hit = hit || TestVoxOcc(voxOcc0, voxGrid0, float3(worldXY, oceanZ + 0.05));
      if (oceanZ + 0.30 > terrainZ + 0.30)
        hit = hit || TestVoxOcc(voxOcc0, voxGrid0, float3(worldXY, oceanZ + 0.30));
      return hit ? 1.0 : 0.0;
    }
  }
  if (voxGrid1.w > 1e-4)
  {
    int3 c1 = (int3)floor(float3(worldXY, oceanZ + 0.12) / voxGrid1.w);
    int3 g1 = (int3)round(voxGrid1.xyz);
    if (all(c1 >= g1 + 2) && all(c1 < g1 + 126))
      return (terrDepthRaw > 0.40 && TestVoxOcc(voxOcc1, voxGrid1, float3(worldXY, oceanZ + 0.12))) ? 1.0 : 0.0;
  }
  if (voxGrid2.w > 1e-4)
  {
    int3 c2 = (int3)floor(float3(worldXY, oceanZ - 0.05) / voxGrid2.w);
    int3 g2 = (int3)round(voxGrid2.xyz);
    if (all(c2 >= g2 + 2) && all(c2 < g2 + 126))
      return (terrDepthRaw > 0.85 && TestVoxOcc(voxOcc2, voxGrid2, float3(worldXY, oceanZ - 0.05))) ? 1.0 : 0.0;
  }
  return 0.0;
}

float4 LoadClampedState(int2 p)
{
  return prevState.Load(int3(clamp(p, int2(0, 0), int2(511, 511)), 0));
}

float4 LoadClampedVel(int2 p)
{
  return prevVel.Load(int3(clamp(p, int2(0, 0), int2(511, 511)), 0));
}

float4 LoadClampedExtra(int2 p)
{
  return prevExtra.Load(int3(clamp(p, int2(0, 0), int2(511, 511)), 0));
}

float SampleTerrDepth(float2 pRelXY, float fallbackDepth)
{
  if (terrMap.w > 0.5)
  {
    float2 uv = (pRelXY - terrMap.xy) * terrMap.z;
    if (all(uv > 0.008) && all(uv < 0.992))
      return terrDepthTex.SampleLevel(linearClamp, uv, 0);
  }
  return fallbackDepth;
}

float2 SampleTerrGrad(float2 pRelXY, float fallbackDepth)
{
  if (terrMap.w > 0.5)
  {
    float dL = SampleTerrDepth(pRelXY - float2(1.5, 0.0), fallbackDepth);
    float dR = SampleTerrDepth(pRelXY + float2(1.5, 0.0), fallbackDepth);
    float dD = SampleTerrDepth(pRelXY - float2(0.0, 1.5), fallbackDepth);
    float dU = SampleTerrDepth(pRelXY + float2(0.0, 1.5), fallbackDepth);
    return float2(dR - dL, dU - dD) / 3.0;
  }
  return float2(0, 0);
}

float Hash21(float2 p)
{
  p = frac(p * float2(123.34, 456.21));
  p += dot(p, p + 45.32);
  return frac(p.x * p.y);
}

float Noise2D(float2 p)
{
  float2 i = floor(p);
  float2 f = frac(p);
  f = f * f * (3.0 - 2.0 * f);
  float a = Hash21(i);
  float b = Hash21(i + float2(1.0, 0.0));
  float c = Hash21(i + float2(0.0, 1.0));
  float d = Hash21(i + float2(1.0, 1.0));
  return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

void ComputeSurfDirs(float2 gradD, out float2 dir1, out float2 perp1)
{
  float gLen = length(gradD);
  float shoreConf = saturate(gLen * 4.5);
  float2 baseDir = length(weather.xy) > 0.05 ? normalize(weather.xy) : float2(0.78, 0.62);
  float2 shoreDir = gLen > 1e-4 ? (-gradD / gLen) : baseDir;
  dir1 = normalize(lerp(baseDir, shoreDir, shoreConf));
  perp1 = float2(-dir1.y, dir1.x);
}

float ComputeWaterlineObs(uint2 id, float prevObjObs, float curEta, float terrDepthRaw, out bool inView)
{
  float obsNew = prevObjObs;
  inView = false;
  float hSurf = clamp(curEta, -0.35, 0.75);
  float3 pRel = float3(grid.x + ((float)id.x + 0.5) * grid.z,
                       grid.y + ((float)id.y + 0.5) * grid.z,
                       grid.w + hSurf);
  float4 clip = mul(float4(pRel, 1.0), vp);
  if (clip.w > 0.35)
  {
    float2 uv = float2(0.5 * clip.x / clip.w + 0.5 + jitter.x,
                       -0.5 * clip.y / clip.w + 0.5 + jitter.y);
    if (all(uv > 0.005) && all(uv < 0.995))
    {
      float sceneW = zTarget.SampleLevel(pointClamp, uv, 0) * shift.z;
      if (sceneW < 1.05 || (player.w > 0.5 && hwDepthTex.SampleLevel(pointClamp, uv, 0) < 0.1))
        return prevObjObs;
      float opaqueZ = pRel.z * (sceneW / clip.w) - grid.w;
      float terrMargin = lerp(0.45, 0.28, smoothstep(0.0, 1.5, terrDepthRaw));
      bool aboveTerrain = (terrMap.w < 0.5) || (opaqueZ > -terrDepthRaw + terrMargin);
      bool hitWaterline = aboveTerrain && opaqueZ > hSurf - 0.20 && opaqueZ < hSurf + 0.48 &&
                          sceneW >= clip.w - 1.80 && sceneW <= clip.w + 0.45 && (terrMap.w < 0.5 || terrDepthRaw > -0.35);
      if (sceneW > clip.w + 0.18 || opaqueZ < hSurf - 0.28)
      {
        inView = true;
        obsNew = lerp(prevObjObs, 0.0, 0.42);
      }
      else if (hitWaterline)
      {
        inView = true;
        obsNew = lerp(prevObjObs, 1.0, 0.58);
      }
    }
  }
  return obsNew;
}

// Step 1 (once per 60 Hz tick): shift window, refresh CTerrain bathymetry B_eff, update object obstacles,
// generate smooth wave sets in deep water only (H_eq > 0.75m), and inject player/splashes/rain where water exists.
[numthreads(8, 8, 1)]
void initStep(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 512 || id.y >= 512)
    return;

  float2 pRelXY = float2(grid.x + ((float)id.x + 0.5) * grid.z,
                         grid.y + ((float)id.y + 0.5) * grid.z);
  float terrDepthRaw = SampleTerrDepth(pRelXY, 4.0);
  float bEff = (terrMap.w > 0.5) ? max(-terrDepthRaw, -2.8) : -2.8;
  float hEq = max(-bEff, 0.0);

  int2 sh = int2(round(shift.x), round(shift.y));
  int2 c = int2(id.xy) + sh;
  bool outOfBounds = (shift.w > 0.5) || (c.x < 0 || c.y < 0 || c.x >= 512 || c.y >= 512);

  float voxRaw = SampleVoxWaterline(pRelXY + jitter.zw, terrDepthRaw);
  bool hasVox = (voxRaw >= -0.5);

  if (outOfBounds)
  {
    float swInitScale = (oceanAnim.z > 0.001) ? min(pow(max(oceanAnim.z, 0.0), 0.35) * 1.48, 1.32) : 0.0;
    float wetInitNoise = (Noise2D((pRelXY + jitter.zw) * 0.45) - 0.5) * 0.08;
    float wetReachH = 0.06 + 0.34 * swInitScale;
    float wetInit = (terrDepthRaw > 0.0) ? 0.62 : (smoothstep(-wetReachH + wetInitNoise, 0.02, terrDepthRaw) * 0.50);
    float vInit = hasVox ? voxRaw : 0.0;
    nextOut[id.xy]    = float4(hEq, 0.0, 0.0, vInit);
    nextVelOut[id.xy] = float4(0.0, 0.0, 0.0, bEff);
    nextExtOut[id.xy] = float4(PackObsAndAge(vInit, 0.0, false), wetInit, 0.0, terrDepthRaw);
    return;
  }

  float4 fC = prevState.Load(int3(c, 0));
  float4 vC = prevVel.Load(int3(c, 0));
  float4 eC = prevExtra.Load(int3(c, 0));

  float H = max(fC.r, 0.0);
  float foamTrail = fC.g;
  float foamCore = fC.b;
  float objObsPrev = fC.a;
  float qX = vC.r;
  float qY = vC.g;
  float curl = vC.b;
  float obsStaticPrev = UnpackObsStatic(eC.r);
  float viewAgePrev = UnpackViewAge(eC.r);
  float wetMask = eC.g;
  float comp = eC.b;

  float edgeDist = min(min((float)id.x, 511.0 - (float)id.x), min((float)id.y, 511.0 - (float)id.y));
  float sponge = saturate(edgeDist / 26.0);
  float distNorm = length((float2(id.xy) - 255.5) / 255.5);
  float radialSurf = smoothstep(0.96, 0.78, distNorm);

  float dt = extra.x;
  // Open-boundary relaxation near window edges + gentle deep-water mean-level hold (zero effect on beach/shallows hEq <= 1.0)
  if (sponge < 0.25 && hEq > 0.05)
  {
    float edgeA = saturate(sponge / 0.25);
    H = lerp(hEq, H, edgeA);
    qX *= edgeA;
    qY *= edgeA;
  }
  else if (hEq > 0.05)
  {
    float holdW = smoothstep(0.05, 0.60, hEq);
    H = lerp(H, hEq, dt * 0.14 * holdW);
  }

  float etaCur = bEff + H;
  bool obsInView = false;
  float zObs = ComputeWaterlineObs(id.xy, objObsPrev, etaCur, terrDepthRaw, obsInView);
  float obsStaticNew = obsStaticPrev;
  float objObs = objObsPrev;
  float zDiff = abs(zObs - objObsPrev);
  if (hasVox)
  {
    if (extra.y > 0.5 || shift.w > 0.5)
      obsStaticNew = (voxRaw > 0.5) ? 1.0 : (obsInView ? min(zObs, 0.30) : 0.0);
    else if (voxRaw > 0.5)
      obsStaticNew = lerp(obsStaticPrev, 1.0, min(dt * 0.45, 0.05));
    else if (obsInView && zDiff > 0.06)
      obsStaticNew = lerp(obsStaticPrev, 0.0, min(dt * 12.0, 0.45));
    else if (obsInView && zObs > 0.35 && zDiff < 0.08)
      obsStaticNew = min(lerp(obsStaticPrev, zObs, min(dt * 2.8, 0.18)), 0.30);
    else
      obsStaticNew = lerp(obsStaticPrev, 0.0, min(dt * 2.2, 0.16));
    objObs = max(voxRaw, obsInView ? zObs : (objObsPrev * exp(-dt * 0.45)));
  }
  else
  {
    if (obsInView && zObs > 0.35 && zDiff < 0.08)
      obsStaticNew = lerp(obsStaticPrev, zObs, min(dt * 2.8, 0.18));
    else if (obsInView)
      obsStaticNew = (zObs > obsStaticPrev) ? lerp(obsStaticPrev, zObs, min(dt * 1.4, 0.25))
                                            : lerp(obsStaticPrev, zObs, min(dt * 0.65, 0.12));
    objObs = obsInView ? zObs : max(objObsPrev * exp(-dt * 0.25), obsStaticPrev);
  }
  float viewAgeNew = obsInView ? min(viewAgePrev + 1.0, 6.0) : 0.0;

  float dynMask = saturate(1.0 - obsStaticPrev * 1.6);
  bool allowDyn = (extra.y < 0.5) && (shift.w < 0.5) && obsInView && (viewAgePrev >= 2.5) && (obsStaticPrev < 0.45);
  float dObs = allowDyn ? (zObs - objObsPrev) : 0.0;
  bool cellMoving = allowDyn && (abs(dObs) > 0.045) && (dynMask > 0.25);

  if (extra.y < 0.5)
  {
    float2 cWp = pRelXY + jitter.zw;
    float cN1 = Noise2D(cWp * 0.85 + float2(sim.w * 0.14, -sim.w * 0.11));
    float cN2 = Noise2D(cWp * 1.95 + float2(-sim.w * 0.21, sim.w * 0.16));
    float clumpy = lerp(0.08, 1.35, smoothstep(0.24, 0.78, cN1 * 0.62 + cN2 * 0.38));

    // Dynamic obstacle push (boats, hovercraft, tanks, LTV, APC, debris):
    // dObs is ALREADY per-tick (no * dt); inject momentum & foam into wet halo cells (objObs <= 0.55) around moving hulls
    // only after viewAge >= 2.5 ticks, actual frame-to-frame motion (eN.r < -0.5), and not marked static in m_voxOcc.
    if (H > 0.02)
    {
      if (objObs <= 0.55)
      {
        int2 haloOff[12] = {
          int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
          int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1),
          int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2)
        };
        float2 pushSum = float2(0.0, 0.0);
        float dynMax = 0.0;
        [unroll] for (int hk = 0; hk < 12; hk++)
        {
          int2 nc = c + haloOff[hk];
          float obsN = LoadClampedState(nc).a;
          float4 eN = LoadClampedExtra(nc);
          float statN = UnpackObsStatic(eN.r);
          float ageN = UnpackViewAge(eN.r);
          float dynN = (eN.r < -0.5 && ageN >= 2.5 && statN < 0.45) ? saturate(obsN - statN * 1.4) : 0.0;
          if (dynN > 0.12)
          {
            float wDist = (hk < 4) ? 1.0 : ((hk < 8) ? 0.85 : 0.55);
            float2 dirOut = -normalize(float2(haloOff[hk]));
            pushSum += dirOut * (dynN * wDist);
            dynMax = max(dynMax, dynN * wDist);
          }
        }
        float selfDyn = abs(dObs) * dynMask;
        float wakeAmt = max(dynMax * 0.85, selfDyn);
        if (wakeAmt > 0.05)
        {
          float hHull = min(H, 1.35);
          float pLen = length(pushSum);
          float2 pushDir = (pLen > 0.01) ? (pushSum / pLen) : float2(0.0, 0.0);
          int stepCell = max((int)round(0.42 / grid.z), 1);
          int2 occCenter = (pLen > 0.01) ? (c - int2(round(pushDir * 2.0))) : c;
          float occCount = 0.0;
          [unroll] for (int oy = -2; oy <= 2; oy++)
          {
            [unroll] for (int ox = -2; ox <= 2; ox++)
            {
              if (LoadClampedState(occCenter + int2(ox, oy) * stepCell).a > 0.45)
                occCount += 1.0;
            }
          }
          float hullScale = lerp(0.14, 1.0, smoothstep(0.18, 0.48, occCount / 25.0));
          if (pLen > 0.01)
          {
            float pushImp = min(wakeAmt * 2.4, 3.2) * hHull * hullScale;
            float2 tang = float2(-pushDir.y, pushDir.x);
            float swirlSide = (dObs >= 0.0) ? 1.0 : -1.0;
            qX += pushDir.x * pushImp + tang.x * (pushImp * 0.35 * swirlSide);
            qY += pushDir.y * pushImp + tang.y * (pushImp * 0.35 * swirlSide);
          }
          H = clamp(H + clamp(dObs * 0.04 * dynMask * hullScale, -0.04, 0.05), 0.0, 5.5);
          float obsClump = lerp(0.35, 1.20, saturate(clumpy * 0.80));
          foamCore = saturate(foamCore + min(wakeAmt * 0.45, 0.55) * hullScale * obsClump);
          foamTrail = saturate(foamTrail + min(wakeAmt * 0.30, 0.40) * hullScale * obsClump);
        }
      }
      else if (abs(dObs) > 0.05 && dynMask > 0.1)
      {
        int stepCell = max((int)round(0.42 / grid.z), 1);
        float occCount = 0.0;
        [unroll] for (int oy = -2; oy <= 2; oy++)
        {
          [unroll] for (int ox = -2; ox <= 2; ox++)
          {
            if (LoadClampedState(c + int2(ox, oy) * stepCell).a > 0.45)
              occCount += 1.0;
          }
        }
        float hullScale = lerp(0.14, 1.0, smoothstep(0.18, 0.48, occCount / 25.0));
        // Leave residual foam trail under the hull footprint as it moves away
        float obsClump = lerp(0.35, 1.20, saturate(clumpy * 0.80));
        foamCore = saturate(foamCore + abs(dObs) * 0.35 * dynMask * hullScale * obsClump);
        foamTrail = saturate(foamTrail + abs(dObs) * 0.25 * dynMask * hullScale * obsClump);
      }
    }

    // v5.4: coastal breaker & swash run-up moved to analytic shoreDist layer (CryMT_EvalSwash); SWE is pure interactive wakes/splashes/obstacles

    // Player & vehicle wakes where actual water exists (H > 0.02m); centered on real actorPos in 3rd-person
    if (player.z > 0.01 && objObs < 0.55 && H > 0.02)
    {
      float speed = length(player.xy);
      float vehFactor = smoothstep(5.5, 11.0, speed);
      float wakeRad = lerp(1.30, 4.80, vehFactor);
      bool hasActorPos = (actorPosRel.z > 0.5);
      float2 pFromPlayer = hasActorPos ? (pRelXY - actorPosRel.xy) : pRelXY;
      float distP = length(pFromPlayer);
      if (distP < wakeRad)
      {
        float tpSuppress = 1.0;
        if (!hasActorPos)
        {
          bool found3p = false;
          int r1 = max((int)round(2.2 / grid.z), 1);
          int r2 = max((int)round(3.4 / grid.z), 2);
          int d1 = max((int)round(2.2 * 0.7071 / grid.z), 1);
          int d2 = max((int)round(3.4 * 0.7071 / grid.z), 1);
          int2 tpOff[8] = {
            int2(r1, 0), int2(-r1, 0), int2(0, r1), int2(0, -r1),
            int2(d2, d2), int2(-d2, d2), int2(d2, -d2), int2(-d2, -d2)
          };
          int2 tpOff2[4] = { int2(r2, 0), int2(-r2, 0), int2(0, r2), int2(0, -r2) };
          int2 tpOff1[4] = { int2(d1, d1), int2(-d1, d1), int2(d1, -d1), int2(-d1, -d1) };
          [unroll] for (int ti = 0; ti < 8; ti++)
          {
            int2 qtp = int2(256, 256) + tpOff[ti];
            if (LoadClampedState(qtp).a - UnpackObsStatic(LoadClampedExtra(qtp).r) > 0.15)
              found3p = true;
          }
          [unroll] for (int tj = 0; tj < 4; tj++)
          {
            int2 q2 = int2(256, 256) + tpOff2[tj];
            int2 q1 = int2(256, 256) + tpOff1[tj];
            if (LoadClampedState(q2).a - UnpackObsStatic(LoadClampedExtra(q2).r) > 0.15 ||
                LoadClampedState(q1).a - UnpackObsStatic(LoadClampedExtra(q1).r) > 0.15)
              found3p = true;
          }
          tpSuppress = found3p ? 0.15 : 1.0;
        }

        float pw = player.z * smoothstep(0.015, 0.08, H);
        float sig2 = lerp(0.22, 1.45, vehFactor);
        float g = exp(-(distP * distP) / sig2);
        float2 away = distP > 1e-3 ? (pFromPlayer / distP) : float2(0, 0);
        float hFoot = min(H, lerp(0.20, 0.75, vehFactor));
        float spdCap = min(speed, lerp(6.0, 16.0, vehFactor));
        float2 pImpulse = (player.xy * lerp(0.22, 0.16, vehFactor) + away * spdCap * lerp(0.16, 0.30, vehFactor)) * (g * pw * dt * lerp(3.5, 6.0, vehFactor) * tpSuppress);
        qX += pImpulse.x * hFoot;
        qY += pImpulse.y * hFoot;
        if (speed > 0.15)
        {
          if (speed > 0.25)
          {
            float2 moveDir = player.xy / speed;
            float2 tang = float2(-moveDir.y, moveDir.x);
            float along = dot(pFromPlayer, moveDir);
            float side = dot(pFromPlayer, tang);
            float sideSign = (side >= 0.0) ? 1.0 : -1.0;
            float2 rV = pFromPlayer - tang * (sideSign * lerp(0.38, 0.55, vehFactor) * wakeRad);
            float rVLen = length(rV);
            float gV = exp(-dot(rV, rV) / max(0.18 * wakeRad * wakeRad, 0.16));
            float2 swirlDir = float2(-rV.y, rV.x) * (sideSign / max(rVLen, 0.25 * wakeRad));
            float swirlImp = spdCap * gV * pw * dt * lerp(2.0, 3.6, vehFactor) * tpSuppress * hFoot;
            qX += swirlDir.x * swirlImp;
            qY += swirlDir.y * swirlImp;
            if (vehFactor > 0.05)
            {
              // Bow Kelvin V-wedge (along in [+0.4..+3.2m], |side| < 1.8m)
              if (along > 0.3 && along < 3.3 && abs(side) < 1.8)
              {
                float bowEnv = smoothstep(0.3, 1.1, along) * smoothstep(3.3, 1.9, along) * exp(-(side * side) / 0.85) * vehFactor;
                float2 bowDir = tang * (sideSign * 0.85) + moveDir * 0.35;
                float bowImp = spdCap * bowEnv * pw * dt * 4.8 * tpSuppress * hFoot;
                qX += bowDir.x * bowImp;
                qY += bowDir.y * bowImp;
                H = clamp(H + bowEnv * clamp(speed * 0.014, 0.0, 0.14) * pw * dt * 16.0 * tpSuppress, 0.0, 5.5);
                float bowFoamW = bowEnv * exp(-(side * side) / 0.25) * clumpy * pw * dt * 4.0 * tpSuppress;
                foamCore = saturate(foamCore + bowFoamW * 1.15);
                foamTrail = saturate(foamTrail + bowFoamW * 0.85);
              }
              // Stern propeller jet (along in [-4.2..-0.6m], |side| < 0.65m)
              if (along < -0.5 && along > -4.3 && abs(side) < 0.65)
              {
                float sternEnv = smoothstep(-0.5, -1.2, along) * smoothstep(-4.3, -2.5, along) * exp(-(side * side) / 0.18) * vehFactor;
                float sternImp = spdCap * sternEnv * pw * dt * 5.2 * tpSuppress * hFoot;
                qX -= moveDir.x * sternImp;
                qY -= moveDir.y * sternImp;
                float sternFoam = sternEnv * clumpy * pw * dt * tpSuppress;
                foamCore = saturate(foamCore + sternFoam * 2.8);
                foamTrail = saturate(foamTrail + sternFoam * 2.4);
              }
              // Stern corner counter-vortices (along ~ -1.8m, side ~ +-1.0m)
              float2 rSternV = pFromPlayer - (-moveDir * 1.8 + tang * (sideSign * 1.0));
              float rSVLen = length(rSternV);
              float gSV = exp(-dot(rSternV, rSternV) / 0.55) * vehFactor;
              float2 swirlStern = float2(-rSternV.y, rSternV.x) * (sideSign / max(rSVLen, 0.35));
              float sternVImp = spdCap * gSV * pw * dt * 4.2 * tpSuppress * hFoot;
              qX += swirlStern.x * sternVImp;
              qY += swirlStern.y * sternVImp;
            }
          }
          float foamMul = lerp(1.0, 1.65, vehFactor);
          float sig2Foam = lerp(0.055, 1.15, vehFactor);
          float gFoam = exp(-(distP * distP) / sig2Foam) * clumpy * (1.0 - vehFactor * 0.85);
          foamCore = saturate(foamCore + gFoam * clamp(speed * 0.25, 0.0, 1.2) * pw * dt * lerp(1.15, 2.2, vehFactor) * foamMul * tpSuppress);
          foamTrail = saturate(foamTrail + gFoam * clamp(speed * 0.18, 0.0, 0.95) * pw * dt * lerp(0.95, 1.8, vehFactor) * foamMul * tpSuppress);
        }
        else
        {
          float idleRip = sin(sim.w * 3.2) * 0.06 * g * pw * dt * tpSuppress;
          qX += away.x * idleRip * hFoot;
          qY += away.y * idleRip * hFoot;
        }
      }
    }

    // Engine AddWaterSplash hook (bullets, steps, hovercraft, VTOL/helicopter downwash)
    int sc = (int)oceanAnim.w;
    for (int k = 0; k < sc; k++)
    {
      if (objObs < 0.55 && H > 0.02)
      {
        float2 sd = pRelXY - splashes[k].xy;
        float sr = max(splashes[k].w, 0.25);
        float r2 = dot(sd, sd);
        if (r2 < sr * sr * 2.50)
        {
          float smallScale = lerp(0.35, 1.0, smoothstep(0.30, 0.70, sr));
          float bigSplash = smoothstep(0.9, 2.2, sr);
          float sg = exp(-r2 / (sr * sr * 0.42));
          float dist = sqrt(r2) + 1e-4;
          float normR = dist / sr;
          float ringWave = -cos(min(normR, 1.55) * 3.8);
          float2 spDir = sd / dist;
          float spImp = splashes[k].z * sg * lerp(2.4, 5.2, bigSplash) * min(H, 1.4);
          qX += spDir.x * spImp;
          qY += spDir.y * spImp;
          float spAng = frac(sin(dot(splashes[k].xy, float2(12.9898, 78.233)) + (float)k * 17.3) * 43758.5453) * 6.283185;
          float2 spTang = float2(cos(spAng), sin(spAng));
          float spSide = (dot(sd, spTang) >= 0.0) ? 1.0 : -1.0;
          float2 rVS = sd - spTang * (spSide * 0.55 * sr);
          float rVSLen = length(rVS);
          float gVS = exp(-dot(rVS, rVS) / max(0.22 * sr * sr, 0.10));
          float2 swirlS = float2(-rVS.y, rVS.x) * (spSide / max(rVSLen, 0.25 * sr));
          qX += swirlS.x * (spImp * 0.45 * gVS);
          qY += swirlS.y * (spImp * 0.45 * gVS);
          float hKick = sg * lerp(0.24 + 0.16 * (0.5 + 0.5 * ringWave), 0.32 * ringWave, bigSplash) * splashes[k].z * smallScale;
          H = clamp(H + hKick, 0.0, 5.5);
          float ringFoam = lerp(sg, smoothstep(0.15, 0.55, normR) * smoothstep(1.45, 0.70, normR), bigSplash * 0.75) * lerp(0.25, 1.25, saturate(clumpy * 0.80));
          foamCore = saturate(foamCore + ringFoam * splashes[k].z * 0.68 * smallScale);
          foamTrail = saturate(foamTrail + ringFoam * splashes[k].z * 0.45 * smallScale);
        }
      }
    }

    // Rain ripples
    if (weather.w > 0.1 && objObs < 0.55 && H > 0.03)
    {
      float2 cellW = floor((pRelXY + jitter.zw) / grid.z);
      float tBucket = floor(sim.w * 12.0);
      float rHash = frac(sin(dot(cellW, float2(12.9898, 78.233)) + tBucket * 37.719) * 43758.5453);
      if (rHash > 1.0 - 0.0018 * weather.w)
        H = max(H - 0.065 * sponge, 0.0);
    }
  }

  if (objObs > 0.55)
  {
    qX = 0.0;
    qY = 0.0;
  }

  nextOut[id.xy]    = float4(H, foamTrail, foamCore, objObs);
  nextVelOut[id.xy] = float4(qX, qY, curl, bEff);
  nextExtOut[id.xy] = float4(PackObsAndAge(obsStaticNew, viewAgeNew, cellMoving), wetMask, comp, terrDepthRaw);
}

// Step 2 (4 substeps per 60 Hz tick, dtSub = 1/240s): Staggered MAC flux update with Pipe-Model wetting & drying
[numthreads(8, 8, 1)]
void fluxStep(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 512 || id.y >= 512)
    return;
  int2 p = int2(id.xy);
  float4 fC = prevState.Load(int3(p, 0));
  float4 fR = LoadClampedState(p + int2(1, 0));
  float4 fU = LoadClampedState(p + int2(0, 1));
  float4 vC = prevVel.Load(int3(p, 0));
  float4 vR = LoadClampedVel(p + int2(1, 0));
  float4 vU = LoadClampedVel(p + int2(0, 1));
  float4 vL = LoadClampedVel(p + int2(-1, 0));
  float4 vD = LoadClampedVel(p + int2(0, -1));

  float HC = fC.r, HR = fR.r, HU = fU.r;
  float BC = vC.a, BR = vR.a, BU = vU.a;
  float etaC = BC + HC, etaR = BR + HR, etaU = BU + HU;
  float objC = fC.a, objR = fR.a, objU = fU.a;

  float dtSub = sim.x;
  float dx = grid.z;
  float gEff = 6.8;
  float edgeDist = min(min((float)id.x, 511.0 - (float)id.x), min((float)id.y, 511.0 - (float)id.y));
  float sponge = saturate(edgeDist / 26.0);
  float maxSpeed = min(6.0, 0.22 * dx / max(dtSub, 1e-5));

  // Right face flux qX (between C and R)
  float qX = vC.r;
  if (objC > 0.55 || objR > 0.55 || id.x >= 511)
  {
    qX = 0.0;
  }
  else if ((HC < 1e-4 && etaR <= BC + 1e-4) || (HR < 1e-4 && etaC <= BR + 1e-4))
  {
    qX = 0.0;
  }
  else
  {
    float hUpw = (etaC > etaR) ? HC : HR;
    float hAvg = 0.5 * (HC + HR);
    float hEdge = lerp(hUpw, hAvg, smoothstep(0.005, 0.06, min(HC, HR)));
    if (hEdge > 0.25)
    {
      float uEst = qX / max(hEdge, 0.25);
      float vEst = 0.25 * (vC.g + vR.g + vD.g + LoadClampedVel(p + int2(1, -1)).g) / max(hEdge, 0.25);
      float2 backUv = (float2(p) - float2(uEst, vEst) * (dtSub / dx) + 0.5) / 512.0;
      if (all(backUv > 0.002) && all(backUv < 0.998))
        qX = lerp(qX, prevVel.SampleLevel(linearClamp, backUv, 0).r, 0.18);
    }
    float dEtaX = etaR - etaC;
    float steepX = (HC > 0.03 && HR > 0.03) ? saturate((abs(dEtaX) / dx - 0.28) * 1.8) : 0.0;
    qX -= dtSub * (gEff + steepX * 2.4) * hEdge * dEtaX / dx;
    float qXAvg = 0.25 * (vL.r + vR.r + vU.r + vD.r);
    qX = lerp(qX, qXAvg, lerp(0.015, 0.005, smoothstep(0.05, 0.20, hEdge)));
    float fric = lerp(0.65, 0.055, smoothstep(0.01, 0.20, hEdge));
    qX *= exp(-dtSub * fric) * lerp(0.88, 1.0, sponge);
    float maxQ = maxSpeed * hEdge;
    qX = clamp(qX, -maxQ, maxQ);
  }

  // Top face flux qY (between C and U)
  float qY = vC.g;
  if (objC > 0.55 || objU > 0.55 || id.y >= 511)
  {
    qY = 0.0;
  }
  else if ((HC < 1e-4 && etaU <= BC + 1e-4) || (HU < 1e-4 && etaC <= BU + 1e-4))
  {
    qY = 0.0;
  }
  else
  {
    float hUpw = (etaC > etaU) ? HC : HU;
    float hAvg = 0.5 * (HC + HU);
    float hEdge = lerp(hUpw, hAvg, smoothstep(0.005, 0.06, min(HC, HU)));
    if (hEdge > 0.25)
    {
      float uEst = 0.25 * (vC.r + vU.r + vL.r + LoadClampedVel(p + int2(-1, 1)).r) / max(hEdge, 0.25);
      float vEst = qY / max(hEdge, 0.25);
      float2 backUv = (float2(p) - float2(uEst, vEst) * (dtSub / dx) + 0.5) / 512.0;
      if (all(backUv > 0.002) && all(backUv < 0.998))
        qY = lerp(qY, prevVel.SampleLevel(linearClamp, backUv, 0).g, 0.18);
    }
    float dEtaY = etaU - etaC;
    float steepY = (HC > 0.03 && HU > 0.03) ? saturate((abs(dEtaY) / dx - 0.28) * 1.8) : 0.0;
    qY -= dtSub * (gEff + steepY * 2.4) * hEdge * dEtaY / dx;
    float qYAvg = 0.25 * (vL.g + vR.g + vU.g + vD.g);
    qY = lerp(qY, qYAvg, lerp(0.015, 0.005, smoothstep(0.05, 0.20, hEdge)));
    float fric = lerp(0.65, 0.055, smoothstep(0.01, 0.20, hEdge));
    qY *= exp(-dtSub * fric) * lerp(0.88, 1.0, sponge);
    float maxQ = maxSpeed * hEdge;
    qY = clamp(qY, -maxQ, maxQ);
  }

  float uR = (fR.a > 0.55 || HC < 0.02) ? 0.0 : (vR.r / max(HR, 0.08));
  float uL = (LoadClampedState(p + int2(-1, 0)).a > 0.55 || HC < 0.02) ? 0.0 : (vL.r / max(HC, 0.08));
  float vUp = (fU.a > 0.55 || HC < 0.02) ? 0.0 : (vU.g / max(HU, 0.08));
  float vDn = (LoadClampedState(p + int2(0, -1)).a > 0.55 || HC < 0.02) ? 0.0 : (vD.g / max(HC, 0.08));
  float curl = ((vUp - vDn) - (uR - uL)) * (0.5 / dx);

  nextOut[id.xy] = float4(qX, qY, curl, BC);
}

float CellOutScale(int2 q, float dtSub, float dx)
{
  float4 fQ = LoadClampedState(q);
  if (fQ.a > 0.55)
    return 0.0;
  float4 vQ  = LoadClampedVel(q);
  float4 vQL = LoadClampedVel(q + int2(-1, 0));
  float4 vQD = LoadClampedVel(q + int2(0, -1));
  float outQ = max(vQ.r, 0.0) + max(-vQL.r, 0.0) + max(vQ.g, 0.0) + max(-vQD.g, 0.0);
  float maxOut = max(fQ.r, 0.0) * dx;
  return (outQ * dtSub > maxOut && outQ > 1e-6) ? (maxOut / (outQ * dtSub)) : 1.0;
}

// Step 3 (4 substeps per 60 Hz tick): mass-conserving water height update + hydraulic jump compression
[numthreads(8, 8, 1)]
void heightStep(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 512 || id.y >= 512)
    return;
  int2 p = int2(id.xy);
  float4 fC = prevState.Load(int3(p, 0));
  float4 vC = prevVel.Load(int3(p, 0));
  float4 vL = LoadClampedVel(p + int2(-1, 0));
  float4 vD = LoadClampedVel(p + int2(0, -1));
  float4 eC = prevExtra.Load(int3(p, 0));

  float H = fC.r;
  float objObs = fC.a;
  float bEff = vC.a;
  float hEq = max(-bEff, 0.0);
  float dtSub = sim.x;
  float dx = grid.z;

  float kC = CellOutScale(p, dtSub, dx);
  float kR = (vC.r < 0.0) ? CellOutScale(p + int2(1, 0), dtSub, dx) : 1.0;
  float kL = (vL.r > 0.0) ? CellOutScale(p + int2(-1, 0), dtSub, dx) : 1.0;
  float kU = (vC.g < 0.0) ? CellOutScale(p + int2(0, 1), dtSub, dx) : 1.0;
  float kD = (vD.g > 0.0) ? CellOutScale(p + int2(0, -1), dtSub, dx) : 1.0;

  float fRight = (vC.r >= 0.0) ? (vC.r * kC) : (vC.r * kR);
  float fLeft  = (vL.r >= 0.0) ? (vL.r * kL) : (vL.r * kC);
  float fUp    = (vC.g >= 0.0) ? (vC.g * kC) : (vC.g * kU);
  float fDown  = (vD.g >= 0.0) ? (vD.g * kD) : (vD.g * kC);

  float divQ = ((fRight - fLeft) + (fUp - fDown)) / dx;
  float H_new = H;
  if (objObs <= 0.55)
  {
    H_new = max(H - dtSub * divQ, 0.0);
    float edgeDist = min(min((float)id.x, 511.0 - (float)id.x), min((float)id.y, 511.0 - (float)id.y));
    float sponge = saturate(edgeDist / 26.0);
    if (hEq > 0.05 && sponge < 1.0)
      H_new = lerp(hEq, H_new, lerp(0.92, 1.0, sponge));
    H_new = clamp(H_new, 0.0, 5.5);
  }

  float divU = divQ / max(H, 0.12);
  float comp = lerp(eC.b, saturate((-divU - 0.30) * 0.65), 0.35);

  nextOut[id.xy]    = float4(H_new, fC.g, fC.b, objObs);
  nextVelOut[id.xy] = float4(eC.r, eC.g, comp, eC.a);
}

float SwashEnvCS(float u)
{
  float rise = smoothstep(0.0, 0.30, u);
  float fall = 1.0 - smoothstep(0.30, 0.88, u);
  return (u < 0.30) ? (1.0 - (1.0 - rise) * (1.0 - rise)) : (fall * fall * (3.0 - 2.0 * fall));
}

float2 CurlNoise2D(float2 wp, float t)
{
  float eps = 0.25;
  float2 p1 = wp * 0.35 + float2(t * 0.11, -t * 0.08);
  float2 p2 = wp * 0.85 + float2(-t * 0.17, t * 0.14);
  float psiDx1 = (Noise2D(p1 + float2(eps * 0.35, 0.0)) - Noise2D(p1 - float2(eps * 0.35, 0.0))) / (2.0 * eps);
  float psiDy1 = (Noise2D(p1 + float2(0.0, eps * 0.35)) - Noise2D(p1 - float2(0.0, eps * 0.35))) / (2.0 * eps);
  float psiDx2 = (Noise2D(p2 + float2(eps * 0.85, 0.0)) - Noise2D(p2 - float2(eps * 0.85, 0.0))) / (2.0 * eps);
  float psiDy2 = (Noise2D(p2 + float2(0.0, eps * 0.85)) - Noise2D(p2 - float2(0.0, eps * 0.85))) / (2.0 * eps);
  return float2(psiDy1 + 0.45 * psiDy2, -(psiDx1 + 0.45 * psiDx2));
}

// Unified 3-echelon surf & rock-interaction state for both 2D NS velocity forcing, BFECC foam spawning and dynamic wetMask.
// Returns float4(swashVel, breakerFoam, swashCollide, obsSplashFoam); zero when WavesSize=0 or Surf=0.
float4 EvalSurfStateCS(float2 worldXY, float shoreDist, float obsSdf, float obsWindward, out float outBreakerZ)
{
  outBreakerZ = 0.0;
  float effWs = max(oceanAnim.z, 0.0);
  if (effWs <= 0.001 || extra.z <= 1e-4)
    return float4(0.0, 0.0, 0.0, 0.0);
  float swScale = min(pow(effWs, 0.35) * 1.48, 1.32) * ((style.z > 1.5 && style.z < 2.5) ? 1.15 : 1.0) * saturate(extra.z);
  float spdS = clamp(oceanAnim.x, 0.35, 2.0);
  float t = sim.w;

  float sC = clamp(shoreDist, -6.5, 28.0);
  float sPhase = 0.48 * sC + (0.36 * 4.5) * atan((sC - 2.0) / 4.5);

  float wWarp1 = sin(worldXY.x * 0.14 + worldXY.y * 0.11) * 0.72 + cos(worldXY.x * 0.09 - worldXY.y * 0.16) * 0.52;
  float wWarp2 = sin(worldXY.x * 0.31 - worldXY.y * 0.27 + 1.4) * 0.22;
  float obsShadow = saturate(-obsWindward) * smoothstep(3.2, 0.35, obsSdf);
  float obsAtten = 1.0 - 0.55 * obsShadow;
  float obsPhaseDelay = 0.65 * obsShadow;
  float obsImpact = saturate(obsWindward) * smoothstep(2.4, 0.25, obsSdf);
  float alongBreak = smoothstep(0.18, 0.82, 0.5 + 0.5 * sin(worldXY.x * 0.23 - worldXY.y * 0.19 + t * 0.35) * cos(worldXY.x * 0.11 + worldXY.y * 0.29 - t * 0.14));

  float pktSpace1 = sin(worldXY.x * 0.083 + worldXY.y * 0.067 - t * (0.11 * spdS));
  float pktSpace2 = cos(worldXY.x * 0.059 - worldXY.y * 0.091 + t * (0.073 * spdS) + 1.1);
  float pktLocal  = 0.5 + 0.5 * (pktSpace1 * 0.58 + pktSpace2 * 0.42);
  float phaseDriftA = sin(t * (0.16 * spdS) + worldXY.x * 0.055 - worldXY.y * 0.048) * 0.48
                    + cos(t * (0.097 * spdS) - worldXY.x * 0.037 - worldXY.y * 0.062) * 0.32;
  float phaseDriftB = cos(t * (0.123 * spdS) - worldXY.x * 0.049 + worldXY.y * 0.058 + 1.4) * 0.44
                    + sin(t * (0.083 * spdS) + worldXY.x * 0.061 + worldXY.y * 0.033) * 0.28;
  float alongA = wWarp1 * 0.55 + wWarp2 * 0.30 + phaseDriftA - obsPhaseDelay;
  float alongB = (sin(worldXY.x * 0.12 - worldXY.y * 0.17 + 2.1) * 0.62 + cos(worldXY.x * 0.19 + worldXY.y * 0.11) * 0.44) * 0.55 + phaseDriftB - obsPhaseDelay * 0.8;
  float alongC = sin(worldXY.x * 0.27 + worldXY.y * 0.23 - 0.7) * 0.32 - obsPhaseDelay * 0.5;
  float pktTimeA = 0.5 + 0.5 * (sin(t * (0.29 * spdS) - alongA * 0.45) * 0.55 + sin(t * (0.173 * spdS) + 2.3 + pktSpace2 * 0.8) * 0.45);
  float pktTimeB = 0.5 + 0.5 * (sin(t * (0.213 * spdS) + 1.9 - alongB * 0.40) * 0.55 + cos(t * (0.131 * spdS) - 0.7 + pktSpace1 * 0.9) * 0.45);
  float surgeRaw = saturate(0.5 + 0.5 * sin(t * (0.314 * spdS) + pktSpace1 * 1.1)) *
                   saturate(0.5 + 0.5 * sin(t * (0.197 * spdS) + 2.4 - pktSpace2 * 1.3));
  float ninthWave = pow(surgeRaw, 2.2);

  float ampShoal = lerp(0.36, 0.56, smoothstep(16.0, 3.0, shoreDist)) * lerp(0.65, 1.0, smoothstep(-1.2, 2.5, shoreDist));
  float ampRunup = smoothstep(-6.5, 0.6, shoreDist);
  float echelonEnv = ampShoal * ampRunup * smoothstep(20.5, 11.5, shoreDist);
  float skew = lerp(0.18, 0.44, smoothstep(14.0, 2.0, shoreDist)) * smoothstep(-4.5, 0.2, shoreDist);
  float crestPow = lerp(1.85, 2.35, smoothstep(9.0, 1.8, shoreDist));
  float troughDepth = lerp(0.30, 0.10, smoothstep(6.5, 0.4, shoreDist));

  // Train A (~8.0s asymmetric shoaling/breaking roller + uprush)
  float omegaA = 0.785 * spdS;
  float setAmpA = clamp(lerp(0.42, 1.18, pktTimeA * 0.62 + pktLocal * 0.38) + ninthWave * 0.26, 0.40, 1.40);
  float phA = sPhase * 1.00 + t * omegaA + alongA;
  float wA, cA;
  sincos(phA + skew * sin(phA), wA, cA);
  float dwDphA = cA * (1.0 + skew * cos(phA));
  float crestA = pow(saturate(wA * 0.5 + 0.5), crestPow);
  float profA = lerp(-troughDepth, 1.0, crestA);
  float frontSteepA = saturate((dwDphA - 0.18) * 1.15) * smoothstep(0.46, 0.90, crestA);
  float rollerCrestA = smoothstep(0.68, 0.96, crestA) * smoothstep(4.2, 0.6, shoreDist) * smoothstep(-2.0, 0.0, shoreDist);
  float velA = lerp(-1.55 * smoothstep(5.0, -0.5, shoreDist), 2.85, crestA) * smoothstep(-3.6, 0.2, shoreDist);

  // Train B (~11.8s)
  float omegaB = 0.532 * spdS;
  float setAmpB = clamp(lerp(0.40, 1.12, pktTimeB * 0.60 + pktLocal * 0.40) + ninthWave * 0.24, 0.38, 1.36);
  float phB = sPhase * 0.74 + t * omegaB + alongB + 1.37;
  float wB, cB;
  sincos(phB + skew * 0.85 * sin(phB), wB, cB);
  float dwDphB = cB * (1.0 + skew * 0.85 * cos(phB));
  float crestB = pow(saturate(wB * 0.5 + 0.5), crestPow);
  float profB = lerp(-troughDepth, 1.0, crestB);
  float frontSteepB = saturate((dwDphB - 0.18) * 1.15) * smoothstep(0.46, 0.90, crestB);
  float rollerCrestB = smoothstep(0.68, 0.96, crestB) * smoothstep(4.2, 0.6, shoreDist) * smoothstep(-2.0, 0.0, shoreDist);
  float velB = lerp(-1.55 * smoothstep(5.0, -0.5, shoreDist), 2.85, crestB) * smoothstep(-3.6, 0.2, shoreDist);

  // Train C (~4.1s short secondary chop, faded near beach)
  float trainCFade = smoothstep(1.5, 5.5, shoreDist);
  float phC = sPhase * 1.30 + t * (1.53 * spdS) + alongC + 2.71;
  float wC, cC;
  sincos(phC + skew * 0.65 * sin(phC), wC, cC);
  float dwDphC = cC * (1.0 + skew * 0.65 * cos(phC));
  float crestC = pow(saturate(wC * 0.5 + 0.5), crestPow);
  float profC = lerp(-troughDepth, 1.0, crestC);

  float colAB = saturate(dwDphA * 1.2) * saturate(-dwDphB * 1.2) * smoothstep(0.25, 0.75, crestA) * smoothstep(5.0, -2.5, shoreDist);
  float colBA = saturate(dwDphB * 1.2) * saturate(-dwDphA * 1.2) * smoothstep(0.25, 0.75, crestB) * smoothstep(5.0, -2.5, shoreDist);
  float swashCollide = saturate((colAB + colBA) * 1.45) * smoothstep(5.0, 0.5, shoreDist) * smoothstep(-3.2, -0.3, shoreDist) * saturate(swScale);

  float obsLift = obsImpact * (0.16 * swScale * (0.45 + 0.55 * max(frontSteepA, frontSteepB))) * smoothstep(8.0, 0.0, shoreDist);
  float collideLift = 0.06 * swashCollide;
  outBreakerZ = clamp(echelonEnv * swScale * (profA * 0.68 * setAmpA + profB * 0.38 * setAmpB + profC * 0.14 * trainCFade) * obsAtten + obsLift + collideLift, -0.28, 0.78);

  float swashVel = clamp((velA * 0.65 * setAmpA + velB * 0.40 * setAmpB) * obsAtten * saturate(swScale), -2.6, 3.4);
  float rollerZone = smoothstep(8.0, 2.5, shoreDist) * smoothstep(-2.8, 0.2, shoreDist);
  float breakerFront = saturate(((frontSteepA * 1.15 + rollerCrestA * 0.72) * 0.85 + (frontSteepB * 1.15 + rollerCrestB * 0.72) * 0.50 + saturate(dwDphC - 0.25) * crestC * 0.22 * trainCFade) * rollerZone * obsAtten * lerp(0.45, 1.15, alongBreak) * saturate(swScale) + obsImpact * 0.48);
  float breakerFoam = saturate(breakerFront * smoothstep(5.5, 1.0, shoreDist) * smoothstep(-0.75, 0.35, shoreDist) + swashCollide * 0.70);
  float obsSplashFoam = obsImpact * saturate(0.35 + 0.65 * max(breakerFront, saturate(abs(swashVel) * 0.45))) * smoothstep(7.5, 0.0, shoreDist) * saturate(swScale * 1.15);
  return float4(swashVel, breakerFoam, swashCollide, obsSplashFoam);
}

float4 LoadClampedFlow(int2 p)
{
  return prevFlow.Load(int3(clamp(p, int2(0, 0), int2(511, 511)), 0));
}

// 2D NS Pass 1 (once per 60 Hz tick): semi-Lagrangian advection + Vorticity Confinement + SWE/surf forcing + obsSDF free-slip
[numthreads(8, 8, 1)]
void nsStep(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 512 || id.y >= 512)
    return;
  int2 sh = int2(round(shift.x), round(shift.y));
  int2 c = int2(id.xy) + sh;
  bool outOfBounds = (shift.w > 0.5) || (c.x < 0 || c.y < 0 || c.x >= 512 || c.y >= 512);
  if (outOfBounds)
  {
    nextOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
    return;
  }

  float dt = extra.x;
  float dx = grid.z;
  float4 flC = prevFlow.Load(int3(c, 0));
  float2 uPrev = flC.xy;
  float2 u = uPrev;
  if (extra.y < 0.5)
  {
    float2 backUv = (float2(c) - uPrev * (dt / dx) + 0.5) / 512.0;
    if (all(backUv > 0.002) && all(backUv < 0.998))
      u = prevFlow.SampleLevel(linearClamp, backUv, 0).xy;
  }

  int2 p = int2(id.xy);
  float4 fC = prevState.Load(int3(p, 0));
  float H = fC.r;
  float objObs = fC.a;
  float4 vC = prevVel.Load(int3(p, 0));
  float4 vL = LoadClampedVel(p + int2(-1, 0));
  float4 vD = LoadClampedVel(p + int2(0, -1));

  float2 pRelXY = float2(grid.x + ((float)id.x + 0.5) * dx, grid.y + ((float)id.y + 0.5) * dx);
  float shoreSDF = 48.0;
  float obsSDF = 24.0;
  float2 shoreN = float2(0.0, 0.0);
  float2 obsGrad = float2(0.0, 0.0);
  if (terrMap.w > 0.5)
  {
    float2 sdfUv = (pRelXY - terrMap.xy) * terrMap.z;
    if (all(sdfUv > 0.004) && all(sdfUv < 0.996))
    {
      float4 sdf = sdfTex.SampleLevel(linearClamp, sdfUv, 0);
      shoreSDF = sdf.r;
      obsSDF = sdf.g;
      shoreN = sdf.ba;
      float obsL = sdfTex.SampleLevel(linearClamp, sdfUv - float2(0.5 * terrMap.z, 0.0), 0).g;
      float obsR = sdfTex.SampleLevel(linearClamp, sdfUv + float2(0.5 * terrMap.z, 0.0), 0).g;
      float obsD = sdfTex.SampleLevel(linearClamp, sdfUv - float2(0.0, 0.5 * terrMap.z), 0).g;
      float obsU = sdfTex.SampleLevel(linearClamp, sdfUv + float2(0.0, 0.5 * terrMap.z), 0).g;
      obsGrad = float2(obsR - obsL, obsU - obsD);
    }
  }

  // Vorticity confinement (uses curl from 2D NS + SWE curl; strong enough so spirals visibly spin & persist)
  float wC = flC.z + 0.35 * vC.b;
  if (extra.y < 0.5 && extra.w > 1e-4 && (H > 0.015 || abs(shoreSDF) < 4.0) && objObs <= 0.55)
  {
    float absL = abs(LoadClampedFlow(c + int2(-1,  0)).z + 0.35 * vL.b);
    float absR = abs(LoadClampedFlow(c + int2( 1,  0)).z + 0.35 * LoadClampedVel(p + int2( 1,  0)).b);
    float absD = abs(LoadClampedFlow(c + int2( 0, -1)).z + 0.35 * vD.b);
    float absU = abs(LoadClampedFlow(c + int2( 0,  1)).z + 0.35 * LoadClampedVel(p + int2( 0,  1)).b);
    float2 eta = float2(absR - absL, absU - absD) * (0.5 / dx);
    float etaLen = length(eta);
    if (etaLen > 1e-4)
    {
      eta /= etaLen;
      float2 vortF = float2(eta.y * wC, -eta.x * wC) * (extra.w * 13.8 * dx * dt);
      u += clamp(vortF, -3.2, 3.2);
    }
  }

  // Coupling from SWE interactive wakes/splashes
  float2 uSwe = (H > 0.01 && objObs <= 0.55) ? (0.5 * float2(vC.r + vL.r, vC.g + vD.g) / max(H, 0.06)) : float2(0.0, 0.0);
  float uSweLen = length(uSwe);
  if (extra.y < 0.5 && uSweLen > 0.03)
    u = lerp(u, uSwe, clamp(dt * 4.5 * smoothstep(0.05, 0.40, uSweLen), 0.0, 0.45));

  // Direct vortex dipole injection into 2D NS velocity so BFECC foam visibly curls behind steps/boats/splashes
  if (extra.y < 0.5 && objObs <= 0.55 && H > 0.02)
  {
    float speedP = length(player.xy);
    if (player.z > 0.01 && speedP > 0.25)
    {
      float vehFactorNS = smoothstep(5.5, 11.0, speedP);
      float wakeRadNS = lerp(1.30, 3.20, vehFactorNS);
      float2 pFromPlayerNS = (actorPosRel.z > 0.5) ? (pRelXY - actorPosRel.xy) : pRelXY;
      if (length(pFromPlayerNS) < wakeRadNS * 1.25)
      {
        float2 moveDir = player.xy / speedP;
        float2 tang = float2(-moveDir.y, moveDir.x);
        float sideSign = (dot(pFromPlayerNS, tang) >= 0.0) ? 1.0 : -1.0;
        float2 rV = pFromPlayerNS - tang * (sideSign * 0.55 * wakeRadNS);
        float rVLen = length(rV);
        float gV = exp(-dot(rV, rV) / max(0.18 * wakeRadNS * wakeRadNS, 0.16));
        float2 swirlDir = float2(-rV.y, rV.x) * (sideSign / max(rVLen, 0.25 * wakeRadNS));
        u += swirlDir * (min(speedP, 14.0) * gV * player.z * dt * lerp(2.4, 4.0, vehFactorNS));
      }
    }
    int scNS = (int)oceanAnim.w;
    for (int ks = 0; ks < scNS; ks++)
    {
      float2 sdNS = pRelXY - splashes[ks].xy;
      float srNS = max(splashes[ks].w, 0.25);
      if (dot(sdNS, sdNS) < srNS * srNS * 2.50)
      {
        float bigSplashNS = smoothstep(0.9, 2.2, srNS);
        float spAng = frac(sin(dot(splashes[ks].xy, float2(12.9898, 78.233)) + (float)ks * 17.3) * 43758.5453) * 6.283185;
        float2 spTang = float2(cos(spAng), sin(spAng));
        float spSide = (dot(sdNS, spTang) >= 0.0) ? 1.0 : -1.0;
        float2 rVS = sdNS - spTang * (spSide * 0.55 * srNS);
        float rVSLen = length(rVS);
        float gVS = exp(-dot(rVS, rVS) / max(0.22 * srNS * srNS, 0.10));
        float2 swirlS = float2(-rVS.y, rVS.x) * (spSide / max(rVSLen, 0.25 * srNS));
        u += swirlS * (splashes[ks].z * gVS * lerp(1.6, 3.2, bigSplashNS) * dt * 18.0);
      }
    }
  }

  // Surf-zone wave momentum injection + gravitational backwash + curl-noise turbulence (0 when WavesSize=0 or Surf=0)
  float4 surf = float4(0.0, 0.0, 0.0, 0.0);
  float2 sDir = float2(0.0, 0.0);
  float obsWind = 0.0;
  if (extra.y < 0.5 && extra.z > 1e-4 && shoreSDF > -3.8 && shoreSDF < 12.0 && dot(shoreN, shoreN) > 1e-4)
  {
    sDir = normalize(shoreN);
    if (obsSDF < 3.2)
    {
      float2 aheadUv = (pRelXY + sDir * 0.6 - terrMap.xy) * terrMap.z;
      if (all(aheadUv > 0.004) && all(aheadUv < 0.996))
      {
        float obsAhead = sdfTex.SampleLevel(linearClamp, aheadUv, 0).g;
        obsWind = clamp((obsSDF - obsAhead) / 0.6, -1.0, 1.0);
      }
    }
    float unusedBrZ = 0.0;
    surf = EvalSurfStateCS(pRelXY + jitter.zw, shoreSDF, obsSDF, obsWind, unusedBrZ);
    u += sDir * (surf.x * dt * 3.4);
    if (shoreSDF < 2.5)
    {
      float2 tGrad = SampleTerrGrad(pRelXY, 0.0);
      float slopeMag = clamp(length(tGrad), 0.06, 0.35);
      float backwashW = smoothstep(2.5, -0.3, shoreSDF) * smoothstep(0.9, -0.2, surf.x);
      u += (-sDir) * (slopeMag * 9.5 * backwashW * dt);
    }
    float rockTurb = smoothstep(2.4, 0.3, obsSDF) * (0.45 + abs(surf.x) * 0.55 + surf.w * 1.4);
    float turbAmp = (abs(surf.x) * 0.75 + surf.y * 2.15 + surf.z * 2.35 + rockTurb) * saturate(extra.z);
    if (turbAmp > 1e-3)
      u += CurlNoise2D(pRelXY + jitter.zw, sim.w) * (turbAmp * dt * 1.95);
  }

  // Free-slip flow deflection + leeward vortex shedding around rocks/piers using obsSDF gradient
  if (objObs > 0.55 || obsSDF < 0.30)
  {
    u = float2(0.0, 0.0);
  }
  else if (obsSDF < 2.80)
  {
    float gLen = length(obsGrad);
    if (gLen > 1e-4)
    {
      float2 obsN = obsGrad / gLen;
      float vn = dot(u, obsN);
      float2 tang = float2(-obsN.y, obsN.x);
      float slipW = smoothstep(0.30, 2.80, obsSDF);
      if (vn < 0.0)
      {
        float signT = (dot(u, tang) >= 0.0) ? 1.0 : -1.0;
        u -= obsN * vn;
        u += tang * (signT * (-vn * 0.85 + 0.35 * abs(surf.x)) * (1.0 - slipW * 0.35));
      }
      if (obsWind < -0.1 && obsSDF < 2.40 && abs(surf.x) > 0.05)
      {
        float shed = sin(sim.w * 1.8 + dot(pRelXY, sDir) * 1.5) * 1.15 * abs(surf.x) * dt * smoothstep(2.4, 0.4, obsSDF);
        u += tang * shed;
      }
    }
  }

  float edgeDist = min(min((float)id.x, 511.0 - (float)id.x), min((float)id.y, 511.0 - (float)id.y));
  float sponge = saturate(edgeDist / 26.0);
  u *= exp(-dt * lerp(0.15, 0.075, smoothstep(0.02, 0.35, H))) * lerp(0.85, 1.0, sponge);
  u = clamp(u, -4.5, 4.5);
  nextOut[id.xy] = float4(u, flC.z, flC.w);
}

bool IsNsSolid(int2 p, float dx)
{
  int2 cp = clamp(p, int2(0, 0), int2(511, 511));
  if (prevState.Load(int3(cp, 0)).a > 0.55)
    return true;
  if (terrMap.w > 0.5)
  {
    float2 pRelXY = float2(grid.x + ((float)cp.x + 0.5) * dx, grid.y + ((float)cp.y + 0.5) * dx);
    float2 sdfUv = (pRelXY - terrMap.xy) * terrMap.z;
    if (all(sdfUv > 0.004) && all(sdfUv < 0.996))
    {
      if (sdfTex.SampleLevel(linearClamp, sdfUv, 0).g < 0.30)
        return true;
    }
  }
  return false;
}

// 2D NS Pass 2: compute pre-projection divergence + warm-start pressure
[numthreads(8, 8, 1)]
void nsDiv(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 512 || id.y >= 512)
    return;
  int2 p = int2(id.xy);
  float dx = grid.z;
  float2 uL = IsNsSolid(p + int2(-1,  0), dx) ? float2(0.0, 0.0) : LoadClampedFlow(p + int2(-1,  0)).xy;
  float2 uR = IsNsSolid(p + int2( 1,  0), dx) ? float2(0.0, 0.0) : LoadClampedFlow(p + int2( 1,  0)).xy;
  float2 uD = IsNsSolid(p + int2( 0, -1), dx) ? float2(0.0, 0.0) : LoadClampedFlow(p + int2( 0, -1)).xy;
  float2 uU = IsNsSolid(p + int2( 0,  1), dx) ? float2(0.0, 0.0) : LoadClampedFlow(p + int2( 0,  1)).xy;
  float divPre = ((uR.x - uL.x) + (uU.y - uD.y)) * (0.5 / dx);

  int2 sh = int2(round(shift.x), round(shift.y));
  int2 c = p + sh;
  float pInit = 0.0;
  if (shift.w < 0.5 && c.x >= 0 && c.y >= 0 && c.x < 512 && c.y < 512)
    pInit = prevVel.Load(int3(c, 0)).r * 0.70;
  nextOut[id.xy] = float4(clamp(pInit, -25.0, 25.0), clamp(divPre, -25.0, 25.0), 0.0, 0.0);
}

// 2D NS Pass 3 (8 Jacobi iterations): Poisson pressure solve with Neumann boundary conditions
[numthreads(8, 8, 1)]
void nsJacobi(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 512 || id.y >= 512)
    return;
  int2 p = int2(id.xy);
  float dx = grid.z;
  float4 prC = prevVel.Load(int3(p, 0));
  if (IsNsSolid(p, dx))
  {
    nextOut[id.xy] = float4(0.0, prC.g, 0.0, 0.0);
    return;
  }
  float pC = prC.r;
  float pL = IsNsSolid(p + int2(-1,  0), dx) ? pC : LoadClampedVel(p + int2(-1,  0)).r;
  float pR = IsNsSolid(p + int2( 1,  0), dx) ? pC : LoadClampedVel(p + int2( 1,  0)).r;
  float pD = IsNsSolid(p + int2( 0, -1), dx) ? pC : LoadClampedVel(p + int2( 0, -1)).r;
  float pU = IsNsSolid(p + int2( 0,  1), dx) ? pC : LoadClampedVel(p + int2( 0,  1)).r;
  float pNew = 0.25 * (pL + pR + pD + pU - dx * dx * prC.g);
  nextOut[id.xy] = float4(clamp(pNew, -25.0, 25.0), prC.g, 0.0, 0.0);
}

// 2D NS Pass 4: pressure gradient subtraction, free-slip clamp, fresh curlNS and divVis
[numthreads(8, 8, 1)]
void nsProject(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 512 || id.y >= 512)
    return;
  int2 p = int2(id.xy);
  float dx = grid.z;
  float4 flC = prevFlow.Load(int3(p, 0));
  float4 prC = prevVel.Load(int3(p, 0));
  float sweComp = prevExtra.Load(int3(p, 0)).b;

  if (IsNsSolid(p, dx))
  {
    nextOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
    return;
  }

  float pC = prC.r;
  float pL = IsNsSolid(p + int2(-1,  0), dx) ? pC : LoadClampedVel(p + int2(-1,  0)).r;
  float pR = IsNsSolid(p + int2( 1,  0), dx) ? pC : LoadClampedVel(p + int2( 1,  0)).r;
  float pD = IsNsSolid(p + int2( 0, -1), dx) ? pC : LoadClampedVel(p + int2( 0, -1)).r;
  float pU = IsNsSolid(p + int2( 0,  1), dx) ? pC : LoadClampedVel(p + int2( 0,  1)).r;
  float2 u = flC.xy - 0.5 * float2(pR - pL, pU - pD) / dx;

  if (terrMap.w > 0.5)
  {
    float2 pRelXY = float2(grid.x + ((float)id.x + 0.5) * dx, grid.y + ((float)id.y + 0.5) * dx);
    float2 sdfUv = (pRelXY - terrMap.xy) * terrMap.z;
    if (all(sdfUv > 0.004) && all(sdfUv < 0.996))
    {
      float obsSDF = sdfTex.SampleLevel(linearClamp, sdfUv, 0).g;
      if (obsSDF < 1.50)
      {
        float obsL = sdfTex.SampleLevel(linearClamp, sdfUv - float2(0.5 * terrMap.z, 0.0), 0).g;
        float obsR = sdfTex.SampleLevel(linearClamp, sdfUv + float2(0.5 * terrMap.z, 0.0), 0).g;
        float obsD = sdfTex.SampleLevel(linearClamp, sdfUv - float2(0.0, 0.5 * terrMap.z), 0).g;
        float obsU = sdfTex.SampleLevel(linearClamp, sdfUv + float2(0.0, 0.5 * terrMap.z), 0).g;
        float2 obsGrad = float2(obsR - obsL, obsU - obsD);
        float gLen = length(obsGrad);
        if (gLen > 1e-4)
        {
          float2 obsN = obsGrad / gLen;
          float vn = dot(u, obsN);
          if (vn < 0.0)
            u -= obsN * vn;
        }
      }
    }
  }

  float2 uL = LoadClampedFlow(p + int2(-1,  0)).xy;
  float2 uR = LoadClampedFlow(p + int2( 1,  0)).xy;
  float2 uD = LoadClampedFlow(p + int2( 0, -1)).xy;
  float2 uU = LoadClampedFlow(p + int2( 0,  1)).xy;
  float2 uNbrSum = float2(0.0, 0.0);
  float uNbrW = 0.0;
  if (!IsNsSolid(p + int2(-1,  0), dx)) { uNbrSum += uL; uNbrW += 1.0; }
  if (!IsNsSolid(p + int2( 1,  0), dx)) { uNbrSum += uR; uNbrW += 1.0; }
  if (!IsNsSolid(p + int2( 0, -1), dx)) { uNbrSum += uD; uNbrW += 1.0; }
  if (!IsNsSolid(p + int2( 0,  1), dx)) { uNbrSum += uU; uNbrW += 1.0; }
  if (uNbrW > 0.5)
    u = lerp(u, uNbrSum / uNbrW, 0.018);
  float curlNS = ((uR.y - uL.y) - (uU.x - uD.x)) * (0.5 / dx);
  float divVis = clamp(lerp(flC.w, prC.g * 0.55 - sweComp * 1.4, 0.35), -4.0, 4.0);
  nextOut[id.xy] = float4(clamp(u, -5.0, 5.0), clamp(curlNS, -20.0, 20.0), divVis);
}

// MacCormack / BFECC Pass 1: forward semi-Lagrangian estimate phiHat
[numthreads(8, 8, 1)]
void foamAdvectFwd(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 512 || id.y >= 512)
    return;
  int2 p = int2(id.xy);
  float4 fC = prevState.Load(int3(p, 0));
  float H = fC.r;
  float objObs = fC.a;
  float dt = extra.x;
  float dx = grid.z;

  float4 vC = prevVel.Load(int3(p, 0));
  float4 vL = LoadClampedVel(p + int2(-1, 0));
  float4 vD = LoadClampedVel(p + int2(0, -1));
  float2 uSwe = (H > 0.01 && objObs <= 0.55) ? (0.5 * float2(vC.r + vL.r, vC.g + vD.g) / max(H, 0.06)) : float2(0.0, 0.0);
  float2 uNS = prevFlow.Load(int3(p, 0)).xy;

  float shoreSDF = 48.0;
  if (terrMap.w > 0.5)
  {
    float2 pRelXY = float2(grid.x + ((float)id.x + 0.5) * dx, grid.y + ((float)id.y + 0.5) * dx);
    float2 sdfUv = (pRelXY - terrMap.xy) * terrMap.z;
    if (all(sdfUv > 0.004) && all(sdfUv < 0.996))
      shoreSDF = sdfTex.SampleLevel(linearClamp, sdfUv, 0).r;
  }

  float2 uAdv = ((H > 0.01 || abs(shoreSDF) < 3.5) && objObs <= 0.55) ? (uNS * 0.72 + uSwe * 0.28) : float2(0.0, 0.0);
  float2 phiHat = fC.gb;
  if (extra.y < 0.5 && length(uAdv) > 0.015)
  {
    float2 backUv = (float2(p) - uAdv * (dt / dx) + 0.5) / 512.0;
    if (all(backUv > 0.004) && all(backUv < 0.996))
    {
      float4 adv = prevState.SampleLevel(linearClamp, backUv, 0);
      if (adv.a < 0.55)
        phiHat = adv.gb;
    }
  }
  nextOut[id.xy] = float4(phiHat.x, phiHat.y, 0.0, 0.0);
}

// Step 4 (once per 60 Hz tick): BFECC/MacCormack foam advection along 2D NS + SWE velocity, rock/vortex foam spawn, update wetMask
[numthreads(8, 8, 1)]
void foamStep(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 512 || id.y >= 512)
    return;
  int2 p = int2(id.xy);
  float4 fC = prevState.Load(int3(p, 0));
  float4 fL = LoadClampedState(p + int2(-1, 0));
  float4 fR = LoadClampedState(p + int2( 1, 0));
  float4 fD = LoadClampedState(p + int2( 0,-1));
  float4 fU = LoadClampedState(p + int2( 0, 1));

  float4 vC = prevVel.Load(int3(p, 0));
  float4 vL = LoadClampedVel(p + int2(-1, 0));
  float4 vR = LoadClampedVel(p + int2( 1, 0));
  float4 vD = LoadClampedVel(p + int2( 0,-1));
  float4 vU = LoadClampedVel(p + int2( 0, 1));
  float4 eC = prevExtra.Load(int3(p, 0));
  float4 flowC = prevFlow.Load(int3(p, 0));

  float H = fC.r;
  float foamTrail = fC.g;
  float foamCore = fC.b;
  float objObs = fC.a;
  float bEff = vC.a;
  float wetMask = eC.g;
  float comp = eC.b;
  float terrDepthRaw = eC.a;

  float dt = extra.x;
  float dx = grid.z;

  float2 pRelXY = float2(grid.x + ((float)id.x + 0.5) * dx, grid.y + ((float)id.y + 0.5) * dx);
  float shoreSDF = 48.0;
  float obsSDF = 24.0;
  float2 shoreN = float2(0.0, 0.0);
  if (terrMap.w > 0.5)
  {
    float2 sdfUv = (pRelXY - terrMap.xy) * terrMap.z;
    if (all(sdfUv > 0.004) && all(sdfUv < 0.996))
    {
      float4 sdf = sdfTex.SampleLevel(linearClamp, sdfUv, 0);
      shoreSDF = sdf.r;
      obsSDF = sdf.g;
      shoreN = sdf.ba;
    }
  }

  float2 uSwe = (H > 0.01 && objObs <= 0.55) ? (0.5 * float2(vC.r + vL.r, vC.g + vD.g) / max(H, 0.06)) : float2(0.0, 0.0);
  float2 u = ((H > 0.01 || abs(shoreSDF) < 3.5) && objObs <= 0.55) ? (flowC.xy * 0.72 + uSwe * 0.28) : float2(0.0, 0.0);
  float uLen = length(u);

  if (extra.y < 0.5 && uLen > 0.015)
  {
    float2 backPx = float2(p) - u * (dt / dx);
    float2 backUv = (backPx + 0.5) / 512.0;
    float2 fwdUv = (float2(p) + u * (dt / dx) + 0.5) / 512.0;
    if (all(backUv > 0.004) && all(backUv < 0.996))
    {
      float2 phiOrig = fC.gb;
      float2 phiHatHere = foamTmpTex.Load(int3(p, 0)).rg;
      float2 phiHatBack = (all(fwdUv > 0.004) && all(fwdUv < 0.996)) ? foamTmpTex.SampleLevel(linearClamp, fwdUv, 0).rg : phiHatHere;
      float2 phiMC = phiHatHere + 0.5 * (phiOrig - phiHatBack);
      int2 b00 = clamp(int2(floor(backPx)), int2(0, 0), int2(510, 510));
      float2 f00 = prevState.Load(int3(b00, 0)).gb;
      float2 f10 = prevState.Load(int3(b00 + int2(1, 0), 0)).gb;
      float2 f01 = prevState.Load(int3(b00 + int2(0, 1), 0)).gb;
      float2 f11 = prevState.Load(int3(b00 + int2(1, 1), 0)).gb;
      float2 mn = min(min(f00, f10), min(f01, f11));
      float2 mx = max(max(f00, f10), max(f01, f11));
      float2 phiAdv = clamp(phiMC, mn, mx);
      foamTrail = phiAdv.x;
      foamCore = phiAdv.y;
    }
  }

  float edgeDist = min(min((float)id.x, 511.0 - (float)id.x), min((float)id.y, 511.0 - (float)id.y));
  float sponge = saturate(edgeDist / 26.0);
  float foamAvg = foamTrail;
  float2 wpFoam = pRelXY + jitter.zw;
  float fN1 = Noise2D(wpFoam * 0.78 + float2(sim.w * 0.12, -sim.w * 0.09));
  float fN2 = Noise2D(wpFoam * 1.85 + float2(-sim.w * 0.19, sim.w * 0.14));
  float spawnClump = lerp(0.06, 1.38, smoothstep(0.26, 0.78, fN1 * 0.60 + fN2 * 0.40));
  float surfBreakerZ = 0.0;
  float surfCore = 0.0;
  float surfTrail = 0.0;
  float surfObsSplash = 0.0;
  if (extra.y < 0.5 && terrMap.w > 0.5 && extra.z > 1e-4 && shoreSDF > -4.5 && shoreSDF < 7.5)
  {
    float obsWind = 0.0;
    if (obsSDF < 3.2 && dot(shoreN, shoreN) > 1e-4)
    {
      float2 aheadUv = (pRelXY + normalize(shoreN) * 0.6 - terrMap.xy) * terrMap.z;
      if (all(aheadUv > 0.004) && all(aheadUv < 0.996))
      {
        float obsAhead = sdfTex.SampleLevel(linearClamp, aheadUv, 0).g;
        obsWind = clamp((obsSDF - obsAhead) / 0.6, -1.0, 1.0);
      }
    }
    float4 surf = EvalSurfStateCS(wpFoam, shoreSDF, obsSDF, obsWind, surfBreakerZ);
    surfCore = (surf.y * 0.65 + surf.z * 0.75 + surf.w * 1.05) * dt * 0.72 * spawnClump;
    surfTrail = (surf.y * 0.40 + surf.z * 0.52 + surf.w * 0.80) * dt * 0.52 * spawnClump;
    surfObsSplash = surf.w;
  }

  if (extra.y < 0.5 && objObs < 0.55)
  {
    if (surfObsSplash > 0.03 && obsSDF < 1.35 && H > 0.03 && (bEff + H) < 0.48)
    {
      float rockHit = surfObsSplash * smoothstep(1.35, 0.25, obsSDF) * smoothstep(0.03, 0.22, H);
      H = clamp(H + rockHit * dt * 2.1 * (0.55 + 0.45 * spawnClump), 0.0, 5.5);
    }
    float etaC = bEff + H;
    float etaL = vL.a + fL.r;
    float etaR = vR.a + fR.r;
    float etaD = vD.a + fD.r;
    float etaU = vU.a + fU.r;
    float slopeEta = length(float2(etaR - etaL, etaU - etaD)) / (2.0 * dx);
    float shoalBand = smoothstep(0.10, 0.35, H) * smoothstep(2.40, 1.10, H);
    float crestLift = smoothstep(0.08, 0.20, etaC);
    float crestBreak = saturate((slopeEta - 0.19) * 3.2) * (0.18 + 1.05 * crestLift * (0.40 + 0.75 * shoalBand)) * smoothstep(0.03, 0.18, H);
    float hydJump = saturate(comp * 1.15) * smoothstep(0.02, 0.18, H);

    float minNbrH = min(min(fL.r, fR.r), min(fD.r, fU.r));
    float isSwashFront = (H > 0.008 && H < 0.22 && (minNbrH < 0.005 || terrDepthRaw < 0.14)) ? 1.0 : 0.0;
    float frontEdge = isSwashFront * saturate((0.22 - H) * 6.5) * smoothstep(0.10, 0.42, uLen);

    float wetOrShore = max(smoothstep(0.01, 0.15, H), smoothstep(3.5, 0.5, abs(shoreSDF)));
    float obsRing = smoothstep(0.85, 0.14, obsSDF) * saturate(smoothstep(0.28, 1.00, uLen) + surfObsSplash * 1.15) * wetOrShore;
    float convSpawn = saturate((-flowC.w - 0.65) * 0.70) * wetOrShore;
    float vortSpawn = saturate((abs(flowC.z) - 1.65) * 0.35) * smoothstep(0.15, 0.65, uLen) * wetOrShore;
    float sweSlopeTrail = saturate((slopeEta - 0.14) * 3.4) * smoothstep(0.03, 0.20, H) * (0.45 + 0.55 * saturate(uLen * 0.75 + abs(flowC.z) * 0.25));

    float spawnGain = (0.44 + 0.26 * min(extra.z, 1.35)) * dt * spawnClump;
    float totalCoreSpawn = (crestBreak * 1.15 + hydJump * 0.65 + frontEdge * 1.05 + obsRing * 0.95 + convSpawn * 0.55 + sweSlopeTrail * 0.22) * spawnGain + surfCore;
    float totalTrailSpawn = (crestBreak * 0.48 + hydJump * 0.34 + frontEdge * 0.62 + obsRing * 0.80 + convSpawn * 0.45 + vortSpawn * 0.65 + sweSlopeTrail * 0.55) * spawnGain + surfTrail;
    float coreShear = saturate(abs(flowC.z) * 0.45 + smoothstep(0.35, 0.80, fN2) * 0.55) * smoothstep(0.18, 0.65, foamCore);
    foamCore = saturate(foamCore + totalCoreSpawn);
    foamAvg += (totalTrailSpawn + coreShear * dt * 0.16) * (1.0 - foamTrail * 0.65);
  }

  float deepFade = lerp(0.14, 0.30, smoothstep(4.5, 9.5, shoreSDF));
  float foamCoreNext = saturate(foamCore * exp(-dt * 0.78)) * lerp(0.84, 1.0, sponge);
  float trailDecay = deepFade + smoothstep(0.08, 0.015, uLen) * smoothstep(0.45, 0.08, foamAvg) * 0.32;

  // Physical wave-runup sand wetting + 2-phase uneven drying (fast sheen drain + slow patchy dark-sand evaporation)
  if (terrMap.w > 0.5 && extra.y < 0.5)
  {
    float2 worldXY = pRelXY + jitter.zw;
    float sweEta = (H > 0.006 && objObs <= 0.55) ? clamp(bEff + H, -0.35, 0.70) : 0.0;
    float waveZ = surfBreakerZ + sweEta + comp * 0.025;
    bool coveredByWave = (terrDepthRaw > 0.01) || (shoreSDF < 1.8 && waveZ > (-terrDepthRaw - 0.015) && (surfBreakerZ > 0.015 || H > 0.018));
    if (coveredByWave)
    {
      wetMask = lerp(wetMask, 1.0, min(dt * 14.0, 0.80));
    }
    else
    {
      if (wetMask > 0.72 && shoreSDF < 0.6 && dot(shoreN, shoreN) > 1e-4)
      {
        float drainSpd = 0.45 * smoothstep(0.72, 0.96, wetMask);
        float2 backDrainUv = (float2(p) + normalize(shoreN) * (drainSpd * dt / dx) + 0.5) / 512.0;
        if (all(backDrainUv > 0.004) && all(backDrainUv < 0.996))
        {
          float4 advD = prevState.SampleLevel(linearClamp, backDrainUv, 0);
          if (advD.a < 0.55)
            foamAvg = lerp(foamAvg, advD.g, 0.65);
        }
        trailDecay = 0.42;
      }
      float dryNoise = Noise2D(worldXY * 1.6);
      float dryPatch = lerp(0.70, 1.45, dryNoise);
      float elevDry = 1.0 + saturate(-terrDepthRaw * 2.2) * 0.65;
      if (wetMask > 0.76)
      {
        float drainFast = lerp(0.16, 0.24, dryNoise) * elevDry;
        wetMask = max(wetMask - dt * drainFast, 0.76);
      }
      else if (wetMask > 0.52)
      {
        float drainRate = lerp(0.085, 0.13, dryNoise) * elevDry;
        wetMask = max(wetMask - dt * drainRate, 0.52);
      }
      else
      {
        float evapRate = 0.021 * dryPatch * elevDry;
        wetMask = max(wetMask - dt * evapRate, 0.0);
      }
    }
  }

  float foamTrailNext = saturate(foamAvg * exp(-dt * trailDecay)) * lerp(0.84, 1.0, sponge);

  nextOut[id.xy]    = float4(H, foamTrailNext, foamCoreNext, objObs);
  nextVelOut[id.xy] = float4(eC.r, wetMask, comp, terrDepthRaw);
}

// Helper for build: extrapolate free-surface elevation eta onto rock/obstacle cells only from wet neighbors; returns (eta, isWet)
float2 EvalBuildEta(int2 p)
{
  float4 fC = LoadClampedState(p);
  float4 vC = LoadClampedVel(p);
  float H = fC.r;
  float B = vC.a;
  if (fC.a > 0.55)
  {
    float sumE = 0.0, wE = 0.0;
    int2 off[4] = {int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
    [unroll] for (int r = 1; r <= 4; r *= 2)
    {
      if (wE < 0.5)
      {
        [unroll] for (int k = 0; k < 4; k++)
        {
          float4 fN = LoadClampedState(p + off[k] * r);
          float4 vN = LoadClampedVel(p + off[k] * r);
          if (fN.a <= 0.55 && fN.r > 0.005)
          {
            sumE += vN.a + fN.r;
            wE += 1.0;
          }
        }
      }
    }
    if (wE > 0.5)
      return float2(clamp(sumE / wE, -0.22, 0.55), 1.0);
    if (H > 0.005)
      return float2(clamp(B + H, -0.22, 0.55), 1.0);
    return float2(0.0, 0.0);
  }
  if (H > 0.005)
    return float2(clamp(B + H, -0.22, 0.55), 1.0);
  return float2(0.0, 0.0);
}

// JFA Pass 1 (256x256 over 128x128m m_waterTerrain window, 0.5m/px): seed subpixel zero-crossing shore & static rock/pier obstacles
[numthreads(8, 8, 1)]
void jfaSeed(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;
  float2 uv = (float2(id.xy) + 0.5) / 256.0;
  float dC = terrDepthTex.SampleLevel(linearClamp, uv, 0);
  float2 shoreSeed = float2(-1e4, -1e4);
  if (abs(dC) < 1e-5)
  {
    shoreSeed = float2(id.xy);
  }
  else
  {
    float bestD2 = 1e9;
    [unroll] for (int dy = -1; dy <= 1; dy++)
    {
      [unroll] for (int dx = -1; dx <= 1; dx++)
      {
        if (dx == 0 && dy == 0)
          continue;
        float2 nUv = (float2(id.xy) + float2(dx, dy) + 0.5) / 256.0;
        if (all(nUv >= 0.0) && all(nUv <= 1.0))
        {
          float dN = terrDepthTex.SampleLevel(linearClamp, nUv, 0);
          if (dC * dN <= 0.0)
          {
            float denom = max(abs(dC) + abs(dN), 1e-5);
            float t = clamp(abs(dC) / denom, 0.0, 1.0);
            float2 cand = float2(id.xy) + float2(dx, dy) * t;
            float2 d = cand - float2(id.xy);
            float d2 = dot(d, d);
            if (d2 < bestD2)
            {
              bestD2 = d2;
              shoreSeed = cand;
            }
          }
        }
      }
    }
  }

  float2 obsSeed = float2(-1e4, -1e4);
  if (dC > -1.2)
  {
    float2 pRelXY = terrMap.xy + (float2(id.xy) + 0.5) * 0.5;
    float voxS = SampleVoxWaterline(pRelXY + jitter.zw, dC);
    if (voxS >= -0.5)
    {
      if (voxS > 0.5)
        obsSeed = float2(id.xy);
    }
    else
    {
      float2 simUv = (pRelXY - grid.xy) / (512.0 * grid.z);
      if (all(simUv > 0.004) && all(simUv < 0.996))
      {
        int2 s0 = clamp(int2(floor(simUv * 512.0 - 0.5)), int2(0, 0), int2(510, 510));
        float obsMask = 0.0;
        [unroll] for (int oy = 0; oy <= 1; oy++)
        {
          [unroll] for (int ox = 0; ox <= 1; ox++)
          {
            int2 sp = s0 + int2(ox, oy);
            obsMask = max(obsMask, max(prevState.Load(int3(sp, 0)).a, UnpackObsStatic(prevExtra.Load(int3(sp, 0)).r)));
          }
        }
        if (obsMask > 0.35)
          obsSeed = float2(id.xy);
      }
    }
  }
  nextOut[id.xy] = float4(shoreSeed, obsSeed);
}

// JFA Pass 2 (8 passes: step = 128, 64, 32, 16, 8, 4, 2, 1)
[numthreads(8, 8, 1)]
void jfaStep(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;
  int stepPx = max((int)round(envMeta.z), 1);
  float2 pos = float2(id.xy);
  float2 bestShore = float2(-1e4, -1e4);
  float2 bestObs = float2(-1e4, -1e4);
  float bestShoreD2 = 1e12;
  float bestObsD2 = 1e12;

  [unroll] for (int dy = -1; dy <= 1; dy++)
  {
    [unroll] for (int dx = -1; dx <= 1; dx++)
    {
      int2 q = clamp(int2(id.xy) + int2(dx, dy) * stepPx, int2(0, 0), int2(255, 255));
      float4 s = prevState.Load(int3(q, 0));
      if (s.x > -1e3)
      {
        float2 d = s.xy - pos;
        float d2 = dot(d, d);
        if (d2 < bestShoreD2)
        {
          bestShoreD2 = d2;
          bestShore = s.xy;
        }
      }
      if (s.z > -1e3)
      {
        float2 d = s.zw - pos;
        float d2 = dot(d, d);
        if (d2 < bestObsD2)
        {
          bestObsD2 = d2;
          bestObs = s.zw;
        }
      }
    }
  }
  nextOut[id.xy] = float4(bestShore, bestObs);
}

// JFA Pass 3: resolve signed Euclidean shoreSDF & obsSDF in meters
[numthreads(8, 8, 1)]
void jfaResolve(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;
  float4 jfa = prevState.Load(int3(id.xy, 0));
  float dC = terrDepthTex.SampleLevel(linearClamp, (float2(id.xy) + 0.5) / 256.0, 0);
  float shoreDistAbs = (jfa.x > -1e3) ? (length(float2(id.xy) - jfa.xy) * 0.5) : 48.0;
  float shoreSDF = clamp(((dC >= 0.0) ? 1.0 : -1.0) * shoreDistAbs, -24.0, 48.0);
  float obsSDF = (jfa.z > -1e3) ? clamp(length(float2(id.xy) - jfa.zw) * 0.5, 0.0, 24.0) : 24.0;
  nextOut[id.xy] = float4(shoreSDF, obsSDF, 0.0, 0.0);
}

float4 LoadJfaSdf(int2 p)
{
  return prevState.Load(int3(clamp(p, int2(0, 0), int2(255, 255)), 0));
}

// JFA Pass 4: smooth Sobel shoreNormal (pointing toward land) + pack RGBA16F m_waterSdf
[numthreads(8, 8, 1)]
void jfaNorm(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;
  int2 p = int2(id.xy);
  float4 c = LoadJfaSdf(p);
  float sL  = LoadJfaSdf(p + int2(-1,  0)).r;
  float sR  = LoadJfaSdf(p + int2( 1,  0)).r;
  float sD  = LoadJfaSdf(p + int2( 0, -1)).r;
  float sU  = LoadJfaSdf(p + int2( 0,  1)).r;
  float sLD = LoadJfaSdf(p + int2(-1, -1)).r;
  float sRD = LoadJfaSdf(p + int2( 1, -1)).r;
  float sLU = LoadJfaSdf(p + int2(-1,  1)).r;
  float sRU = LoadJfaSdf(p + int2( 1,  1)).r;
  float gx1 = ((sRU + 2.0 * sR + sRD) - (sLU + 2.0 * sL + sLD)) * 0.25;
  float gy1 = ((sLU + 2.0 * sU + sRU) - (sLD + 2.0 * sD + sRD)) * 0.25;
  float gx2 = (LoadJfaSdf(p + int2(2, 0)).r - LoadJfaSdf(p + int2(-2, 0)).r) * 0.5;
  float gy2 = (LoadJfaSdf(p + int2(0, 2)).r - LoadJfaSdf(p + int2(0, -2)).r) * 0.5;
  float2 gradS = 0.7 * float2(gx1, gy1) + 0.3 * float2(gx2, gy2);
  float gLen = length(gradS);
  float2 shoreNormal = (gLen > 1e-4 && abs(c.r) <= 47.0) ? ((-gradS / gLen) * saturate(gLen * 2.5)) : float2(0.0, 0.0);
  nextOut[id.xy] = float4(c.r, c.g, shoreNormal.x, shoreNormal.y);
}

// Helper for build: 3x3 smoothed 2D NS pressure from foamTmpTex (bound to m_waterPress[pressCur])
float SamplePressSmooth(int2 p)
{
  float sumP = 0.0, wP = 0.0;
  [unroll] for (int dy = -1; dy <= 1; dy++)
  {
    [unroll] for (int dx = -1; dx <= 1; dx++)
    {
      int2 q = clamp(p + int2(dx, dy), int2(0, 0), int2(511, 511));
      if (prevState.Load(int3(q, 0)).a <= 0.55)
      {
        float w = (dx == 0 && dy == 0) ? 4.0 : ((dx == 0 || dy == 0) ? 2.0 : 1.0);
        sumP += foamTmpTex.Load(int3(q, 0)).r * w;
        wP += w;
      }
    }
  }
  return (wP > 0.5) ? (sumP / wP) : 0.0;
}

// Step 5 (every rendered frame): pack normals, 3x3 smoothed surface height etaSmooth + NS Pressure WPO,
// SWE/NS velocity & depth H, 3x3 smoothed wetMask, JFA shoreSDF/shoreNormal/obsSDF, and metadata row y=2052.
[numthreads(8, 8, 1)]
void build(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 512 || id.y >= 512)
    return;
  int2 c = int2(id.xy);
  float4 fC = prevState.Load(int3(c, 0));
  float4 vC = prevVel.Load(int3(c, 0));
  float4 vL = LoadClampedVel(c + int2(-1, 0));
  float4 vD = LoadClampedVel(c + int2(0, -1));
  float4 eC = prevExtra.Load(int3(c, 0));

  float H = fC.r;
  float crispTrail = fC.g;
  float crispCore = fC.b;

  float2 ebC   = EvalBuildEta(c);
  float2 ebL   = EvalBuildEta(c + int2(-1,  0));
  float2 ebR   = EvalBuildEta(c + int2( 1,  0));
  float2 ebD   = EvalBuildEta(c + int2( 0, -1));
  float2 ebU   = EvalBuildEta(c + int2( 0,  1));
  float2 ebLD  = EvalBuildEta(c + int2(-1, -1));
  float2 ebRD  = EvalBuildEta(c + int2( 1, -1));
  float2 ebLU  = EvalBuildEta(c + int2(-1,  1));
  float2 ebRU  = EvalBuildEta(c + int2( 1,  1));

  // Masked compact 3x3 smoothed free surface (preserves crisp bullet/explosion rings and V-wakes at 96m)
  float etaSmooth = 0.0;
  float wSum = 8.0 * ebC.y
             + 2.0 * (ebL.y + ebR.y + ebD.y + ebU.y)
             + 1.0 * (ebLD.y + ebRD.y + ebLU.y + ebRU.y);
  if (wSum > 0.5)
  {
    float eSum = 8.0 * ebC.x * ebC.y
               + 2.0 * (ebL.x * ebL.y + ebR.x * ebR.y + ebD.x * ebD.y + ebU.x * ebU.y)
               + 1.0 * (ebLD.x * ebLD.y + ebRD.x * ebRD.y + ebLU.x * ebLU.y + ebRU.x * ebRU.y);
    etaSmooth = eSum / wSum;
  }

  // Masked 3x3 Sobel normal gradient from wet SWE surface (dry neighbors fall back to ebC.x)
  float wetPresence = smoothstep(0.005, 0.030, H);
  float sL  = (ebL.y  > 0.5) ? ebL.x  : ebC.x;
  float sR  = (ebR.y  > 0.5) ? ebR.x  : ebC.x;
  float sD  = (ebD.y  > 0.5) ? ebD.x  : ebC.x;
  float sU  = (ebU.y  > 0.5) ? ebU.x  : ebC.x;
  float sLD = (ebLD.y > 0.5) ? ebLD.x : ebC.x;
  float sRD = (ebRD.y > 0.5) ? ebRD.x : ebC.x;
  float sLU = (ebLU.y > 0.5) ? ebLU.x : ebC.x;
  float sRU = (ebRU.y > 0.5) ? ebRU.x : ebC.x;
  float gx = (sRU + 2.0 * sR + sRD) - (sLU + 2.0 * sL + sLD);
  float gy = (sLU + 2.0 * sU + sRU) - (sLD + 2.0 * sD + sRD);
  float nx = -gx * 0.25 * style.x * wetPresence;
  float ny = -gy * 0.25 * style.x * wetPresence;

  float2 uSwe = (H > 0.008 && fC.a <= 0.55) ? (0.5 * float2(vC.r + vL.r, vC.g + vD.g) / max(H, 0.06)) : float2(0.0, 0.0);
  float4 flowNS = prevFlow.Load(int3(c, 0));

  float pSmooth = SamplePressSmooth(c);
  float pL = SamplePressSmooth(c + int2(-1,  0));
  float pR = SamplePressSmooth(c + int2( 1,  0));
  float pD = SamplePressSmooth(c + int2( 0, -1));
  float pU = SamplePressSmooth(c + int2( 0,  1));
  float pLD = SamplePressSmooth(c + int2(-1, -1));
  float pRD = SamplePressSmooth(c + int2( 1, -1));
  float pLU = SamplePressSmooth(c + int2(-1,  1));
  float pRU = SamplePressSmooth(c + int2( 1,  1));
  float pWpoSmooth = (4.0 * pSmooth + 2.0 * (pL + pR + pD + pU) + (pLD + pRD + pLU + pRU)) * (1.0 / 16.0);
  float dpDx = (pR - pL) * (0.5 / max(grid.z, 0.05));
  float dpDy = (pU - pD) * (0.5 / max(grid.z, 0.05));
  float cL = abs(LoadClampedFlow(c + int2(-1,  0)).z);
  float cR = abs(LoadClampedFlow(c + int2( 1,  0)).z);
  float cD = abs(LoadClampedFlow(c + int2( 0, -1)).z);
  float cU = abs(LoadClampedFlow(c + int2( 0,  1)).z);
  float dcDx = (cR - cL) * (0.5 / max(grid.z, 0.05));
  float dcDy = (cU - cD) * (0.5 / max(grid.z, 0.05));
  float pWpo = clamp(pWpoSmooth * 0.024, -0.06, 0.12) * (1.0 - step(0.55, fC.a));
  etaSmooth += pWpo;
  if (eC.a > 0.0)
    etaSmooth = max(etaSmooth, -eC.a * 0.55);
  nx += (-dpDx * 0.045 - dcDx * 0.008) * style.x * wetPresence;
  ny += (-dpDy * 0.045 - dcDy * 0.008) * style.x * wetPresence;

  float distNorm = length((float2(id.xy) - 255.5) / 255.5);
  float edgeFade = smoothstep(0.96, 0.55, distNorm);

  float wC  = eC.g;
  float wL  = LoadClampedExtra(c + int2(-2,  0)).g;
  float wR  = LoadClampedExtra(c + int2( 2,  0)).g;
  float wD  = LoadClampedExtra(c + int2( 0, -2)).g;
  float wU  = LoadClampedExtra(c + int2( 0,  2)).g;
  float wLD = LoadClampedExtra(c + int2(-2, -2)).g;
  float wRD = LoadClampedExtra(c + int2( 2, -2)).g;
  float wLU = LoadClampedExtra(c + int2(-2,  2)).g;
  float wRU = LoadClampedExtra(c + int2( 2,  2)).g;
  float wetSmooth = (4.0 * wC + 2.0 * (wL + wR + wD + wU) + (wLD + wRD + wLU + wRU)) / 16.0;

  float shoreDist = 48.0;
  float obsSDF = 24.0;
  float2 shoreN = float2(0.0, 0.0);
  if (terrMap.w > 0.5)
  {
    float2 pRelXY = float2(grid.x + ((float)id.x + 0.5) * grid.z,
                           grid.y + ((float)id.y + 0.5) * grid.z);
    float2 sdfUv = (pRelXY - terrMap.xy) * terrMap.z;
    if (all(sdfUv > 0.004) && all(sdfUv < 0.996))
    {
      float4 sdf = sdfTex.SampleLevel(linearClamp, sdfUv, 0);
      float2 sdfStep = float2(1.5 / 256.0, 1.5 / 256.0);
      float4 sdfL = sdfTex.SampleLevel(linearClamp, clamp(sdfUv + float2(-sdfStep.x, 0.0), 0.002, 0.998), 0);
      float4 sdfR = sdfTex.SampleLevel(linearClamp, clamp(sdfUv + float2( sdfStep.x, 0.0), 0.002, 0.998), 0);
      float4 sdfD = sdfTex.SampleLevel(linearClamp, clamp(sdfUv + float2(0.0, -sdfStep.y), 0.002, 0.998), 0);
      float4 sdfU = sdfTex.SampleLevel(linearClamp, clamp(sdfUv + float2(0.0,  sdfStep.y), 0.002, 0.998), 0);
      shoreDist = (4.0 * sdf.r + sdfL.r + sdfR.r + sdfD.r + sdfU.r) * 0.125;
      obsSDF = sdf.g;
      float2 snSum = sdf.ba * 4.0 + sdfL.ba + sdfR.ba + sdfD.ba + sdfU.ba;
      shoreN = (dot(snSum, snSum) > 1e-4) ? normalize(snSum) : sdf.ba;
    }
  }

  float shoreEtaFade = smoothstep(-0.60, 2.40, shoreDist);
  float topW = etaSmooth * shoreEtaFade * edgeFade;
  if (style.z >= 2.5)
    topW = style.z < 3.5 ? fC.a : (style.z < 4.5 ? etaSmooth : crispTrail * style.y);

  float2 u = ((H > 0.008 || abs(shoreDist) < 3.5) && fC.a <= 0.55) ? (flowNS.xy * 0.72 + uSwe * 0.28) : float2(0.0, 0.0);

  float hSmooth = (
      4.0 * H +
      2.0 * (LoadClampedState(c + int2(-1, 0)).r + LoadClampedState(c + int2(1, 0)).r +
             LoadClampedState(c + int2(0, -1)).r + LoadClampedState(c + int2(0, 1)).r) +
      (LoadClampedState(c + int2(-1, -1)).r + LoadClampedState(c + int2(1, -1)).r +
       LoadClampedState(c + int2(-1, 1)).r + LoadClampedState(c + int2(1, 1)).r)
  ) * (1.0 / 16.0);
  float divVis = clamp(flowNS.w, -4.0, 4.0) * edgeFade;
  float comp = saturate(eC.b + saturate(-flowNS.w * 0.25) + saturate(pSmooth * 0.22) + saturate(abs(flowNS.z) * 0.08)) * edgeFade;
  float4 outTop = float4(nx * edgeFade, ny * edgeFade, crispTrail * style.y * edgeFade, topW);
  float4 outBot = float4(u.x * edgeFade, u.y * edgeFade, crispCore * style.y * edgeFade,
                         (style.z >= 2.5 && style.z < 3.5) ? UnpackObsStatic(eC.r) : hSmooth);
  float4 outAux = float4(comp, wetSmooth, eC.a, shoreDist);
  float4 outSdf = float4(shoreN.x * edgeFade, shoreN.y * edgeFade, obsSDF, divVis);

  nextOut[c] = outTop;
  if (id.y == 511)
    nextOut[int2(id.x, 512)] = outTop;
  nextOut[int2(id.x, id.y + 513)] = outBot;
  if (id.y == 511)
    nextOut[int2(id.x, 1025)] = outBot;
  nextOut[int2(id.x, id.y + 1026)] = outAux;
  if (id.y == 511)
    nextOut[int2(id.x, 1538)] = outAux;
  nextOut[int2(id.x, id.y + 1539)] = outSdf;
  if (id.y == 511)
    nextOut[int2(id.x, 2051)] = outSdf;

  if (id.y == 0 && id.x < 4)
  {
    float2 gridInt = floor(grid.xy);
    nextOut[int2(id.x, 2052)] = float4(gridInt.x, gridInt.y, 1.0 / (512.0 * grid.z), style.w);
  }
  else if (id.y == 0 && id.x >= 4 && id.x < 8)
    nextOut[int2(id.x, 2052)] = float4(style.x, style.y, style.z, sim.w);
  else if (id.y == 0 && id.x >= 8 && id.x < 12)
  {
    float2 eyeHi = floor(jitter.zw / 1024.0) * 1024.0;
    float2 eyeLo = floor(jitter.zw - eyeHi);
    nextOut[int2(id.x, 2052)] = float4(eyeLo.x, eyeLo.y, weather.z, grid.w);
  }
  else if (id.y == 0 && id.x >= 12 && id.x < 16)
    nextOut[int2(id.x, 2052)] = float4(weather.x, weather.y, oceanAnim.z, oceanAnim.x);
  else if (id.y == 0 && id.x >= 16 && id.x < 20)
    nextOut[int2(id.x, 2052)] = float4(oceanAnim.y, extra.z, envMeta.x, envMeta.y);
  else if (id.y == 0 && id.x >= 20 && id.x < 24)
  {
    float tFloor = floor(sim.w);
    float tHi = floor(tFloor / 1024.0) * 1024.0;
    float tLo = tFloor - tHi;
    float tFrac = sim.w - tFloor;
    nextOut[int2(id.x, 2052)] = float4(tLo, tFrac, tHi, extra.w);
  }
  else if (id.y == 0 && id.x >= 24 && id.x < 28)
  {
    float2 eyeHi = floor(jitter.zw / 1024.0) * 1024.0;
    float2 eyeLo = floor(jitter.zw - eyeHi);
    float2 eyeFrac = jitter.zw - eyeHi - eyeLo;
    nextOut[int2(id.x, 2052)] = float4(eyeHi.x, eyeHi.y, eyeFrac.x, eyeFrac.y);
  }
  else if (id.y == 0 && id.x >= 28 && id.x < 32)
  {
    float2 gridInt = floor(grid.xy);
    float2 gridFrac = grid.xy - gridInt;
    nextOut[int2(id.x, 2052)] = float4(gridFrac.x, gridFrac.y, riverMeta.x, riverMeta.y);
  }
}
)CRYMT"