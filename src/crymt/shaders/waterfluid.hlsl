// CryMT: optional GPU interactive ocean water simulation v5.0 (Stage 2.5: 2D Shallow Water Equations
// Staggered MAC / Pipe Model with real wetting & drying on CTerrain, fixed-timestep 60 Hz, solid object
// boundary walls without craters, wave sets generated in deep water only, 3x3 smoothed surface height
// for smooth 3D mesh displacement, crisp advected foam + height-dependent wet-sand drying, packed 512x1540).
R"CRYMT(
Texture2D<float4> prevState    : register(t0); // fluid[cur/nxt]: (H, foamTrail, foamCore, objObs)
Texture2D<float>  zTarget      : register(t1); // scene Z or null
Texture2D<float4> prevVel      : register(t2); // vel[cur/nxt]:   (qX, qY, curl, B_eff)
Texture2D<float4> prevExtra    : register(t3); // extra[cur/nxt]: (obsStatic, wetMask, comp, terrDepthRaw)
Texture2D<float>  terrDepthTex : register(t4); // 128x128 R32F: oceanLevel - terrainZ (>0 water, <0 land)
Texture2D<float4> unusedTex5   : register(t5);
Texture2D<float>  hwDepthTex   : register(t6);
RWTexture2D<float4> nextOut    : register(u0); // fluid / vel / waterFluidOut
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
  float4 envMeta;        // x: waterCubeScale, y: waterCubeKind (-1 none, 0 vox, 1 rgbk, 2 hdr), zw: 0
};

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

float ComputeWaterlineObs(uint2 id, float prevObjObs, float curEta, float terrDepthRaw, out float dObs)
{
  float obsNew = prevObjObs;
  dObs = 0.0;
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
      if (sceneW > clip.w + 0.18 || opaqueZ < hSurf - 0.32)
        obsNew = lerp(prevObjObs, 0.0, 0.38);
      else if (aboveTerrain && opaqueZ > hSurf - 0.15 && opaqueZ <= hSurf + 1.45 && sceneW >= clip.w - 2.20)
        obsNew = lerp(prevObjObs, 1.0, 0.58);
    }
  }
  if (extra.y < 0.5 && shift.w < 0.5)
    dObs = obsNew - prevObjObs;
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

  if (outOfBounds)
  {
    float wetInit = (terrDepthRaw > -0.02) ? 0.52 : 0.0;
    nextOut[id.xy]    = float4(hEq, 0.0, 0.0, 0.0);
    nextVelOut[id.xy] = float4(0.0, 0.0, 0.0, bEff);
    nextExtOut[id.xy] = float4(0.0, wetInit, 0.0, terrDepthRaw);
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
  float obsStatic = eC.r;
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
  else if (hEq > 1.10)
  {
    float holdW = smoothstep(1.10, 2.00, hEq);
    H = lerp(H, hEq, dt * 0.18 * holdW);
  }

  float etaCur = bEff + H;
  float dObs = 0.0;
  float objObs = ComputeWaterlineObs(id.xy, objObsPrev, etaCur, terrDepthRaw, dObs);
  float obsStaticNew = lerp(obsStatic, objObs, min(dt * 2.2, 0.35));
  float dynMask = saturate(1.0 - obsStatic * 1.4);

  if (extra.y < 0.5)
  {
    // Dynamic obstacle push (boats, hovercraft, tanks, LTV, APC, debris):
    // dObs is ALREADY per-tick (no * dt); inject momentum & foam into wet halo cells (objObs <= 0.55) around moving hulls
    // so the solid-cell clamp (objObs > 0.55 -> q=0) does not wipe out the wake on the same tick.
    if (H > 0.02)
    {
      if (objObs <= 0.55)
      {
        int2 haloOff[8] = {
          int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
          int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2)
        };
        float2 pushSum = float2(0.0, 0.0);
        float dynMax = 0.0;
        [unroll] for (int hk = 0; hk < 8; hk++)
        {
          int2 nc = c + haloOff[hk];
          float obsN = LoadClampedState(nc).a;
          float statN = LoadClampedExtra(nc).r;
          float dynN = saturate(obsN - statN * 1.15);
          if (dynN > 0.12)
          {
            float wDist = (hk < 4) ? 1.0 : 0.55;
            float2 dirOut = -normalize(float2(haloOff[hk]));
            pushSum += dirOut * (dynN * wDist);
            dynMax = max(dynMax, dynN * wDist);
          }
        }
        float selfDyn = abs(dObs) * dynMask;
        float wakeAmt = max(dynMax * 0.85, selfDyn);
        if (wakeAmt > 0.05)
        {
          float hHull = min(H, 0.80);
          float pLen = length(pushSum);
          if (pLen > 0.01)
          {
            float2 pushDir = pushSum / pLen;
            float pushImp = min(wakeAmt * 1.35, 1.85) * hHull;
            qX += pushDir.x * pushImp;
            qY += pushDir.y * pushImp;
          }
          foamCore = saturate(foamCore + min(wakeAmt * 0.52, 0.65));
          foamTrail = saturate(foamTrail + min(wakeAmt * 0.34, 0.45));
        }
      }
      else if (abs(dObs) > 0.05 && dynMask > 0.1)
      {
        // Leave residual foam trail under the hull footprint as it moves away
        foamCore = saturate(foamCore + abs(dObs) * 0.35 * dynMask);
        foamTrail = saturate(foamTrail + abs(dObs) * 0.25 * dynMask);
      }
    }

    // Resonant wave-set generator in deep water (H_eq > 0.95m); ~5.5-6s period matched to SWE c_deep ~ 4.05 m/s
    float deepGen = smoothstep(0.95, 1.75, hEq) * sponge * radialSurf;
    if (extra.z > 0.01 && deepGen > 0.005 && objObs < 0.55)
    {
      float2 gradTerr = SampleTerrGrad(pRelXY, terrDepthRaw);
      float2 dir1, perp1;
      ComputeSurfDirs(gradTerr, dir1, perp1);
      float2 wPos = pRelXY + jitter.zw;

      float freqS = lerp(0.86, 1.12, saturate(oceanAnim.y * 0.45));
      float spdS = clamp(oceanAnim.x / 2.20, 0.75, 1.25);
      float uCoord = dot(wPos, dir1);
      float vCoord = dot(wPos, perp1);

      float setWarp = Noise2D(float2(uCoord * 0.016, vCoord * 0.020 + sim.w * 0.014)) * 4.2;
      float setWave = 0.5 + 0.5 * sin(uCoord * 0.048 - sim.w * 0.34 + setWarp);
      float setEnv = lerp(0.35, 1.65, setWave * setWave);
      float groupNoise = smoothstep(0.18, 0.85, Noise2D(float2(uCoord * 0.032 - sim.w * 0.08, vCoord * 0.024 + sim.w * 0.02))) * setEnv;
      float vortN = (Noise2D(float2(uCoord * 0.045 - sim.w * 0.10, vCoord * 0.055 - sim.w * 0.05)) - 0.5) * 1.4;

      float k1 = 0.28 * freqS;
      float ang1 = vortN * 0.24;
      float2 d1 = dir1 * cos(ang1) + perp1 * sin(ang1);
      float ph1 = dot(wPos, d1) * k1 - sim.w * (k1 * 4.05 * spdS) + vortN * 1.1;
      float w1 = sin(ph1) * groupNoise;

      float k2 = 0.46 * freqS;
      float ang2 = -0.26 - vortN * 0.20;
      float2 d2 = dir1 * cos(ang2) + perp1 * sin(ang2);
      float ph2 = dot(wPos, d2) * k2 - sim.w * (k2 * 3.85 * spdS) + setWarp * 0.35;
      float w2 = sin(ph2) * (0.45 + 0.55 * setWave) * 0.42;

      float ampGuard = saturate(1.0 - abs(etaCur) / 0.18);
      float sDrive = (w1 * 0.85 + w2 * 0.38) * deepGen * smoothstep(0.85, 0.35, length(gradTerr)) * ampGuard * extra.z;
      H = clamp(H + sDrive * dt * 0.18, 0.0, 5.5);
      float qDrive = sDrive * dt * 0.68;
      qX += d1.x * qDrive * min(hEq, 2.0);
      qY += d1.y * qDrive * min(hEq, 2.0);
    }

    // Zero-mean open-water wind chop driven by OceanAnimation WindSpeed (no DC drift)
    if (weather.z > 0.3 && objObs < 0.55 && H > 0.25 && sponge > 0.15)
    {
      float2 wPosW = pRelXY + jitter.zw;
      float wSpd = saturate((weather.z - 0.3) / 9.0);
      float wDirP = dot(wPosW, weather.xy);
      float wPerpP = dot(wPosW, float2(-weather.y, weather.x));
      float wChop = sin(wDirP * 1.45 - sim.w * (2.6 + wSpd * 2.4) + sin(wPerpP * 0.85) * 1.1)
                  * cos(wPerpP * 1.15 + sim.w * 1.3);
      float wGain = wChop * wSpd * sponge * smoothstep(0.25, 0.70, H) * dt * 0.095;
      qX += weather.x * wGain * min(H, 1.0);
      qY += weather.y * wGain * min(H, 1.0);
    }

    // Player & 1st-person vehicle wakes where actual water exists (H > 0.02m); strictly mass-conserving
    if (player.z > 0.01 && objObs < 0.55 && H > 0.02)
    {
      float speed = length(player.xy);
      float vehFactor = smoothstep(5.5, 11.0, speed);
      float wakeRad = lerp(1.30, 3.20, vehFactor);
      float distP = length(pRelXY);
      if (distP < wakeRad)
      {
        float pw = player.z * smoothstep(0.015, 0.08, H);
        float sig2 = lerp(0.22, 1.45, vehFactor);
        float g = exp(-(distP * distP) / sig2);
        float2 away = distP > 1e-3 ? (pRelXY / distP) : float2(0, 0);
        float hFoot = min(H, lerp(0.35, 0.75, vehFactor));
        float spdCap = min(speed, lerp(6.0, 16.0, vehFactor));
        float2 pImpulse = (player.xy * lerp(0.22, 0.16, vehFactor) + away * spdCap * lerp(0.16, 0.30, vehFactor)) * (g * pw * dt * 6.0);
        qX += pImpulse.x * hFoot;
        qY += pImpulse.y * hFoot;
        if (speed > 0.15)
        {
          float foamMul = lerp(1.0, 1.65, vehFactor);
          foamCore = saturate(foamCore + g * clamp(speed * 0.28, 0.0, 1.25) * pw * dt * 2.2 * foamMul);
          foamTrail = saturate(foamTrail + g * clamp(speed * 0.20, 0.0, 1.00) * pw * dt * 1.8 * foamMul);
        }
        else
        {
          float idleRip = sin(sim.w * 3.2) * 0.06 * g * pw * dt;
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
          float bigSplash = smoothstep(0.9, 2.2, sr);
          float sg = exp(-r2 / (sr * sr * 0.42));
          float dist = sqrt(r2) + 1e-4;
          float normR = dist / sr;
          float ringWave = -cos(min(normR, 1.55) * 3.8);
          float2 spDir = sd / dist;
          float spImp = splashes[k].z * sg * lerp(1.15, 2.55, bigSplash) * min(H, 0.90);
          qX += spDir.x * spImp;
          qY += spDir.y * spImp;
          float hKick = sg * lerp(0.12 + 0.08 * (0.5 + 0.5 * ringWave), 0.10 * ringWave, bigSplash) * splashes[k].z;
          H = clamp(H + hKick, 0.0, 5.5);
          float ringFoam = lerp(sg, smoothstep(0.15, 0.55, normR) * smoothstep(1.45, 0.70, normR), bigSplash * 0.75);
          foamCore = saturate(foamCore + ringFoam * splashes[k].z * 0.68);
          foamTrail = saturate(foamTrail + ringFoam * splashes[k].z * 0.45);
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
  nextExtOut[id.xy] = float4(obsStaticNew, wetMask, comp, terrDepthRaw);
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
    qX = lerp(qX, qXAvg, lerp(0.025, 0.075, smoothstep(0.22, 0.03, hEdge)));
    float fric = lerp(0.85, 0.16, smoothstep(0.006, 0.18, hEdge));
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
    qY = lerp(qY, qYAvg, lerp(0.025, 0.075, smoothstep(0.22, 0.03, hEdge)));
    float fric = lerp(0.85, 0.16, smoothstep(0.006, 0.18, hEdge));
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

// Step 4 (once per 60 Hz tick): advect foam trails along SWE velocity, spawn crisp breaking crest & swash leading-edge foam, update wetMask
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
  float2 u = (H > 0.01 && objObs <= 0.55) ? (0.5 * float2(vC.r + vL.r, vC.g + vD.g) / max(H, 0.06)) : float2(0.0, 0.0);
  float uLen = length(u);

  if (extra.y < 0.5 && uLen > 0.015)
  {
    float2 backPx = float2(p) - u * (dt / dx);
    float2 backUv = (backPx + 0.5) / 512.0;
    if (all(backUv > 0.004) && all(backUv < 0.996))
    {
      float4 adv = prevState.SampleLevel(linearClamp, backUv, 0);
      if (adv.a < 0.55)
      {
        foamTrail = lerp(foamTrail, adv.g, 0.88);
        foamCore = lerp(foamCore, adv.b, 0.88);
      }
    }
  }

  float edgeDist = min(min((float)id.x, 511.0 - (float)id.x), min((float)id.y, 511.0 - (float)id.y));
  float sponge = saturate(edgeDist / 26.0);
  float foamAvg = 0.990 * foamTrail + 0.0025 * (fL.g + fR.g + fD.g + fU.g);

  if (extra.y < 0.5 && objObs < 0.55)
  {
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

    float spawnGain = (0.55 + 0.32 * min(extra.z, 1.35)) * dt;
    float totalCoreSpawn = (crestBreak * 1.15 + hydJump * 0.65 + frontEdge * 1.05) * spawnGain;
    float totalTrailSpawn = (crestBreak * 0.48 + hydJump * 0.34 + frontEdge * 0.62) * spawnGain;
    foamCore = saturate(foamCore + totalCoreSpawn);
    foamAvg += (totalTrailSpawn + foamCore * dt * 0.24) * (1.0 - foamTrail * 0.65);
  }

  float foamCoreNext = saturate(foamCore * exp(-dt * 1.45)) * lerp(0.84, 1.0, sponge);
  float foamTrailNext = saturate(foamAvg * exp(-dt * 0.52)) * lerp(0.84, 1.0, sponge);

  // Two-phase wet-sand cycle: swash surges to 1.0, fast soak (1.0->0.55 in ~2.5-4s), slow dry (0.55->0 in ~12-20s)
  if (terrMap.w > 0.5 && extra.y < 0.5)
  {
    float2 pRel = float2(grid.x + ((float)id.x + 0.5) * dx, grid.y + ((float)id.y + 0.5) * dx);
    float2 wPos = pRel + jitter.zw;
    float wetNoise = (Noise2D(wPos * 0.85) - 0.5) * 0.035 + (Noise2D(wPos * 2.4) - 0.5) * 0.018;
    float wetTarget = (H > 0.010) ? 1.0 : smoothstep(-0.030, 0.012, terrDepthRaw + wetNoise) * 0.52;
    float dryNoise = Noise2D(wPos * 0.42 + float2(17.3, 9.1));
    float soakRate = lerp(0.115, 0.185, smoothstep(-0.01, -0.22, terrDepthRaw)) * (0.75 + 0.50 * dryNoise);
    float dryRate  = lerp(0.028, 0.048, smoothstep(-0.01, -0.22, terrDepthRaw)) * (0.65 + 0.70 * dryNoise);
    if (wetTarget > wetMask)
      wetMask = lerp(wetMask, wetTarget, min(dt * 12.0, 0.75));
    else
    {
      float rate = (wetMask > 0.55) ? soakRate : dryRate;
      wetMask = max(wetMask - dt * rate, wetTarget);
    }
  }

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

// Step 5 (every rendered frame): pack normals, 3x3 smoothed surface height etaSmooth, SWE velocity/depth H,
// 3x3 smoothed wetMask, and metadata row y=1539 into 512x1540 output texture.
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
  float2 ebL2  = EvalBuildEta(c + int2(-2,  0));
  float2 ebR2  = EvalBuildEta(c + int2( 2,  0));
  float2 ebD2  = EvalBuildEta(c + int2( 0, -2));
  float2 ebU2  = EvalBuildEta(c + int2( 0,  2));
  float2 ebLD2 = EvalBuildEta(c + int2(-2, -2));
  float2 ebRD2 = EvalBuildEta(c + int2( 2, -2));
  float2 ebLU2 = EvalBuildEta(c + int2(-2,  2));
  float2 ebRU2 = EvalBuildEta(c + int2( 2,  2));

  // Masked 5x5 Gaussian smoothed free surface for vertex displacement (smooths 1-texel spikes without dry-rock bleed)
  float etaSmooth = 0.0;
  float wSum = 16.0 * ebC.y
             + 10.0 * (ebL.y + ebR.y + ebD.y + ebU.y)
             +  6.0 * (ebLD.y + ebRD.y + ebLU.y + ebRU.y)
             +  3.0 * (ebL2.y + ebR2.y + ebD2.y + ebU2.y)
             +  1.0 * (ebLD2.y + ebRD2.y + ebLU2.y + ebRU2.y);
  if (wSum > 0.5)
  {
    float eSum = 16.0 * ebC.x * ebC.y
               + 10.0 * (ebL.x * ebL.y + ebR.x * ebR.y + ebD.x * ebD.y + ebU.x * ebU.y)
               +  6.0 * (ebLD.x * ebLD.y + ebRD.x * ebRD.y + ebLU.x * ebLU.y + ebRU.x * ebRU.y)
               +  3.0 * (ebL2.x * ebL2.y + ebR2.x * ebR2.y + ebD2.x * ebD2.y + ebU2.x * ebU2.y)
               +  1.0 * (ebLD2.x * ebLD2.y + ebRD2.x * ebRD2.y + ebLU2.x * ebLU2.y + ebRU2.x * ebRU2.y);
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

  float2 u = (H > 0.008 && fC.a <= 0.55) ? (0.5 * float2(vC.r + vL.r, vC.g + vD.g) / max(H, 0.06)) : float2(0.0, 0.0);

  float distNorm = length((float2(id.xy) - 255.5) / 255.5);
  float edgeFade = smoothstep(0.96, 0.55, distNorm);

  float topW = etaSmooth * edgeFade;
  if (style.z >= 2.5)
    topW = style.z < 3.5 ? fC.a : (style.z < 4.5 ? etaSmooth : crispTrail * style.y);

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

  float dC  = eC.a;
  float dL1 = LoadClampedExtra(c + int2(-6,  0)).a, dR1 = LoadClampedExtra(c + int2( 6,  0)).a;
  float dD1 = LoadClampedExtra(c + int2( 0, -6)).a, dU1 = LoadClampedExtra(c + int2( 0,  6)).a;
  float dL2 = LoadClampedExtra(c + int2(-12, 0)).a, dR2 = LoadClampedExtra(c + int2( 12, 0)).a;
  float dD2 = LoadClampedExtra(c + int2( 0,-12)).a, dU2 = LoadClampedExtra(c + int2( 0, 12)).a;
  float dSmooth = (4.0 * dC + 2.0 * (dL1 + dR1 + dD1 + dU1) + (dL2 + dR2 + dD2 + dU2)) / 16.0;

  float hSmooth = (
      4.0 * H +
      2.0 * (LoadClampedState(c + int2(-1, 0)).r + LoadClampedState(c + int2(1, 0)).r +
             LoadClampedState(c + int2(0, -1)).r + LoadClampedState(c + int2(0, 1)).r) +
      (LoadClampedState(c + int2(-1, -1)).r + LoadClampedState(c + int2(1, -1)).r +
       LoadClampedState(c + int2(-1, 1)).r + LoadClampedState(c + int2(1, 1)).r)
  ) * (1.0 / 16.0);
  float comp = eC.b * edgeFade;
  float4 outTop = float4(nx * edgeFade, ny * edgeFade, crispTrail * style.y * edgeFade, topW);
  float4 outBot = float4(u.x * edgeFade, u.y * edgeFade, crispCore * style.y * edgeFade,
                         (style.z >= 2.5 && style.z < 3.5) ? eC.r : hSmooth);
  float4 outAux = float4(comp, wetSmooth, eC.a, dSmooth);

  nextOut[c] = outTop;
  if (id.y == 511)
    nextOut[int2(id.x, 512)] = outTop;
  nextOut[int2(id.x, id.y + 513)] = outBot;
  if (id.y == 511)
    nextOut[int2(id.x, 1025)] = outBot;
  nextOut[int2(id.x, id.y + 1026)] = outAux;
  if (id.y == 511)
    nextOut[int2(id.x, 1538)] = outAux;

  if (id.y == 0 && id.x < 4)
    nextOut[int2(id.x, 1539)] = float4(grid.x, grid.y, 1.0 / (512.0 * grid.z), style.w);
  else if (id.y == 0 && id.x >= 4 && id.x < 8)
    nextOut[int2(id.x, 1539)] = float4(style.x, style.y, style.z, sim.w);
  else if (id.y == 0 && id.x >= 8 && id.x < 12)
    nextOut[int2(id.x, 1539)] = float4(jitter.z, jitter.w, weather.z, grid.w);
  else if (id.y == 0 && id.x >= 12 && id.x < 16)
    nextOut[int2(id.x, 1539)] = float4(weather.x, weather.y, oceanAnim.z, oceanAnim.x);
  else if (id.y == 0 && id.x >= 16 && id.x < 20)
    nextOut[int2(id.x, 1539)] = float4(oceanAnim.y, extra.z, envMeta.x, envMeta.y);
}
)CRYMT"