// CryMT: local 256x256 (64x64m, 0.25m/cell) interactive fluid + 2D vorticity layer for rivers, streams & lakes on any elevation.
R"CRYMT(
Texture2D<float4> prevState  : register(t0); // riverFluid[cur/nxt]: (H, foam, objObs, packedObsStaticAndViewAge)
Texture2D<float>  zTarget    : register(t1); // scene Z or null
Texture2D<float4> prevVel    : register(t2); // riverVel[cur/nxt]: (qX, qY, uV.x, uV.y)
Texture2D<float4> prevExtra  : register(t3); // unused
Texture2D<float>  terrMapTex : register(t4); // CTerrain 128x128 oceanLevel - terrZ (m)
Texture2D<float4> unused5    : register(t5);
Texture2D<float>  hwDepthTex : register(t6);
Texture2D<float4> unused7    : register(t7);
Texture2D<float4> unused8    : register(t8);
Texture3D<uint>   voxOcc0    : register(t9);
Texture3D<uint>   voxOcc1    : register(t10);
Texture3D<uint>   voxOcc2    : register(t11);
RWTexture2D<float4> nextOut    : register(u0);
RWTexture2D<float4> nextVelOut : register(u1);
RWTexture2D<float4> nextExtOut : register(u2);
SamplerState pointClamp  : register(s0);
SamplerState linearClamp : register(s1);

cbuffer C : register(b0)
{
  row_major float4x4 vp; // camera-relative world offset -> clip
  float4 grid;           // xy: originRelEye.xy, z: cellMeters (64/256=0.25), w: riverZ - eye.z
  float4 shift;          // xy: integer texel shift on tick 0, z: farZ, w: resetFlag
  float4 sim;            // x: dtSub (1/120), y: c2, z: damp, w: simTime
  float4 player;         // xy: playerVelXY, z: playerInWater (0..1), w: hasHwDepth (1/0)
  float4 style;          // x: normalGain, y: foamGain, z: mode, w: 4245.0
  float4 jitter;         // xy: shiftU, shiftV, zw: eye.xy (world meters)
  float4 extra;          // x: dtTick (1/60), y: warmupActive (1/0), z: riverStyle (0/1/2), w: vortScale
  float4 weather;        // xy: riverFlowXY (m/s), z: speed, w: rainGain (0..1)
  float4 oceanAnim;      // xyz: unused, w: splashCount (0..8)
  float4 splashes[8];    // xy: splashRelEye.xy, z: strength, w: radius
  float4 terrMap;        // xy: terrOrigin - eye.xy, z: 1.0/128.0, w: valid (1/0)
  float4 envMeta;        // x: oceanLevelWorld, yz: unused, w: riverZWorld
  float4 voxGrid0;       // xyz: prevGridMin[0], w: cellSize[0] (0 if invalid)
  float4 voxGrid1;       // xyz: prevGridMin[1], w: cellSize[1] (0 if invalid)
  float4 voxGrid2;       // xyz: prevGridMin[2], w: cellSize[2] (0 if invalid)
};

static const float kEqH = 1.20;

float UnpackObsStatic(float packed) { float a = abs(packed); return saturate(a - floor(a * 0.25) * 4.0); }
float UnpackViewAge(float packed)   { return floor(abs(packed) * 0.25); }
float PackObsAndAge(float obsS, float age, bool isMoving)
{
  float v = floor(clamp(age, 0.0, 6.0)) * 4.0 + saturate(obsS);
  return isMoving ? -max(v, 0.01) : v;
}

float SampleRiverTerrZ(float2 pRelXY)
{
  if (terrMap.w < 0.5)
    return -1e5;
  float2 uv = (pRelXY - terrMap.xy) * terrMap.z;
  if (any(uv <= 0.004) || any(uv >= 0.996))
    return -1e5;
  float terrDepth = terrMapTex.SampleLevel(linearClamp, uv, 0);
  return envMeta.x - terrDepth;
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

// Horizontal 3D voxel slice right around river/lake surface (avoids bridges/roofs above AND shallow streambed terrain)
float SampleVoxRiverSlice(float2 worldXY, float terrZ)
{
  if (voxGrid0.w <= 1e-4 && voxGrid1.w <= 1e-4 && voxGrid2.w <= 1e-4)
    return -1.0;
  float rz = envMeta.w;
  float bedCut = (terrZ > -1e4) ? (terrZ + 0.28) : -1e5;
  if (voxGrid0.w > 1e-4)
  {
    int3 c0 = (int3)floor(float3(worldXY, rz + 0.12) / voxGrid0.w);
    int3 g0 = (int3)round(voxGrid0.xyz);
    if (all(c0 >= g0 + 2) && all(c0 < g0 + 126))
    {
      bool hitLow  = (rz + 0.08 > bedCut) && TestVoxOcc(voxOcc0, voxGrid0, float3(worldXY, rz + 0.08));
      bool hitHigh = (rz + 0.30 > bedCut) && TestVoxOcc(voxOcc0, voxGrid0, float3(worldXY, rz + 0.30));
      return (hitLow || hitHigh) ? 1.0 : 0.0;
    }
  }
  if (voxGrid1.w > 1e-4)
  {
    int3 c1 = (int3)floor(float3(worldXY, rz + 0.22) / voxGrid1.w);
    int3 g1 = (int3)round(voxGrid1.xyz);
    if (all(c1 >= g1 + 2) && all(c1 < g1 + 126))
    {
      bool hit1 = (rz + 0.28 > bedCut) && TestVoxOcc(voxOcc1, voxGrid1, float3(worldXY, rz + 0.22));
      return hit1 ? 1.0 : 0.0;
    }
  }
  return 0.0;
}

float4 LoadClampedState(int2 p)
{
  return prevState.Load(int3(clamp(p, int2(0, 0), int2(255, 255)), 0));
}

float4 LoadClampedVel(int2 p)
{
  return prevVel.Load(int3(clamp(p, int2(0, 0), int2(255, 255)), 0));
}

float ComputeRiverWaterlineObs(uint2 id, float prevObjObs, float curEta, float terrZ, out bool inView)
{
  float obsNew = prevObjObs;
  inView = false;
  float hSurf = clamp(curEta, -0.30, 0.55);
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
      float opaqueWorldZ = envMeta.w + opaqueZ;
      bool isBankOrBed = (terrZ > -1e4) && (opaqueWorldZ <= terrZ + 0.35);
      bool hitWaterline = !isBankOrBed && opaqueZ > hSurf - 0.18 && opaqueZ < hSurf + 0.45 &&
                          sceneW >= clip.w - 1.80 && sceneW <= clip.w + 0.45;
      if (sceneW > clip.w + 0.18 || opaqueZ < hSurf - 0.25 || isBankOrBed)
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

// Step 1 (60 Hz): shift 256x256 window, sample voxel slice & screen waterline, inject player/splashes/rain
[numthreads(8, 8, 1)]
void riverInit(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;

  float2 pRelXY = float2(grid.x + ((float)id.x + 0.5) * grid.z,
                         grid.y + ((float)id.y + 0.5) * grid.z);
  int2 sh = int2(round(shift.x), round(shift.y));
  int2 c = int2(id.xy) + sh;
  bool outOfBounds = (shift.w > 0.5) || (c.x < 0 || c.y < 0 || c.x >= 256 || c.y >= 256);

  float terrZ = SampleRiverTerrZ(pRelXY);
  float voxRaw = SampleVoxRiverSlice(pRelXY + jitter.zw, terrZ);
  bool hasVox = (voxRaw >= -0.5);

  if (outOfBounds)
  {
    float vInit = hasVox ? voxRaw : 0.0;
    nextOut[id.xy]    = float4(kEqH, 0.0, vInit, PackObsAndAge(vInit, 0.0, false));
    nextVelOut[id.xy] = float4(0.0, 0.0, weather.x * 0.5, weather.y * 0.5);
    return;
  }

  float4 fC = prevState.Load(int3(c, 0));
  float4 vC = prevVel.Load(int3(c, 0));
  float H = max(fC.r, 0.0);
  float foam = fC.g;
  float objObsPrev = fC.b;
  float obsStaticPrev = UnpackObsStatic(fC.a);
  float viewAgePrev = UnpackViewAge(fC.a);
  float qX = vC.r;
  float qY = vC.g;
  float uVX = vC.b;
  float uVY = vC.a;

  float edgeDist = min(min((float)id.x, 255.0 - (float)id.x), min((float)id.y, 255.0 - (float)id.y));
  float sponge = saturate(edgeDist / 16.0);
  float dt = extra.x;

  if (sponge < 0.25)
  {
    float edgeA = saturate(sponge / 0.25);
    H = lerp(kEqH, H, edgeA);
    qX *= edgeA;
    qY *= edgeA;
  }
  else
  {
    H = lerp(H, kEqH, dt * 0.22);
  }

  float etaCur = H - kEqH;
  bool obsInView = false;
  float zObs = ComputeRiverWaterlineObs(id.xy, objObsPrev, etaCur, terrZ, obsInView);
  float obsStaticNew = obsStaticPrev;
  float objObs = objObsPrev;
  float zDiff = abs(zObs - objObsPrev);
  if (hasVox)
  {
    if (extra.y > 0.5 || shift.w > 0.5)
      obsStaticNew = max(voxRaw, obsInView ? zObs : 0.0);
    else if (obsInView && zObs > 0.35 && zDiff < 0.08)
      obsStaticNew = lerp(obsStaticPrev, max(voxRaw, zObs), min(dt * 2.8, 0.18));
    else
      obsStaticNew = (voxRaw > obsStaticPrev) ? lerp(obsStaticPrev, voxRaw, min(dt * 0.45, 0.05))
                                              : lerp(obsStaticPrev, voxRaw, min(dt * 2.2, 0.16));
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
    // Moving objects / boats / 3rd-person wading in river (only neighbors with real frame-to-frame motion)
    if (objObs <= 0.55)
    {
      int2 haloOff[8] = {
        int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
        int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1)
      };
      float2 pushSum = float2(0.0, 0.0);
      float dynMax = 0.0;
      [unroll] for (int hk = 0; hk < 8; hk++)
      {
        float4 sN = LoadClampedState(c + haloOff[hk]);
        float statN = UnpackObsStatic(sN.a);
        float ageN = UnpackViewAge(sN.a);
        float dynN = (sN.a < -0.5 && ageN >= 2.5 && statN < 0.45) ? saturate(sN.b - statN * 1.4) : 0.0;
        if (dynN > 0.12)
        {
          float wDist = (hk < 4) ? 1.0 : 0.85;
          pushSum += (-normalize(float2(haloOff[hk]))) * (dynN * wDist);
          dynMax = max(dynMax, dynN * wDist);
        }
      }
      float wakeAmt = max(dynMax * 0.85, abs(dObs) * dynMask);
      if (wakeAmt > 0.05)
      {
        float pLen = length(pushSum);
        float2 pushDir = (pLen > 0.01) ? (pushSum / pLen) : float2(0.0, 0.0);
        if (pLen > 0.01)
        {
          float pushImp = min(wakeAmt * 2.2, 2.8) * 0.75;
          qX += pushDir.x * pushImp;
          qY += pushDir.y * pushImp;
          float2 tang = float2(-pushDir.y, pushDir.x);
          uVX += (pushDir.x * 0.65 + tang.x * 0.45 * sign(dObs + 1e-4)) * pushImp * 0.65;
          uVY += (pushDir.y * 0.65 + tang.y * 0.45 * sign(dObs + 1e-4)) * pushImp * 0.65;
        }
        H = clamp(H + clamp(dObs * 0.04 * dynMask, -0.04, 0.05), 0.15, 2.6);
        foam = saturate(foam + min(wakeAmt * 0.42, 0.52));
      }
    }

    // 1st-person player wake in river/pond
    if (player.z > 0.01 && objObs < 0.55)
    {
      float speed = length(player.xy);
      float vehFactor = smoothstep(5.5, 11.0, speed);
      float wakeRad = lerp(1.35, 3.0, vehFactor);
      float distP = length(pRelXY);
      if (distP < wakeRad)
      {
        float sig2 = lerp(0.24, 1.35, vehFactor);
        float g = exp(-(distP * distP) / sig2);
        float2 away = distP > 1e-3 ? (pRelXY / distP) : float2(0, 0);
        float spdCap = min(speed, lerp(6.0, 16.0, vehFactor));
        float2 pImpulse = (player.xy * lerp(0.24, 0.18, vehFactor) + away * spdCap * lerp(0.18, 0.30, vehFactor)) * (g * player.z * dt * lerp(3.4, 5.5, vehFactor));
        qX += pImpulse.x * 0.32;
        qY += pImpulse.y * 0.32;
        uVX += pImpulse.x * 0.65;
        uVY += pImpulse.y * 0.65;
        if (speed > 0.15)
          foam = saturate(foam + g * clamp(speed * 0.25, 0.0, 1.2) * player.z * dt * lerp(1.20, 2.2, vehFactor));
      }
    }

    // Engine AddWaterSplash hook (bullets, grenades, footsteps, splashes on river/pond)
    int sc = (int)oceanAnim.w;
    for (int k = 0; k < sc; k++)
    {
      if (objObs < 0.55)
      {
        float2 sd = pRelXY - splashes[k].xy;
        float sr = max(splashes[k].w, 0.62);
        float r2 = dot(sd, sd);
        if (r2 < sr * sr * 2.50)
        {
          float smallScale = lerp(0.88, 1.0, smoothstep(0.45, 0.90, sr));
          float bigSplash = smoothstep(0.9, 2.2, sr);
          float sg = exp(-r2 / (sr * sr * 0.42));
          float dist = sqrt(r2) + 1e-4;
          float normR = dist / sr;
          float ringWave = -cos(min(normR, 1.55) * 3.8);
          float2 spDir = sd / dist;
          float spImp = splashes[k].z * sg * lerp(3.8, 6.2, bigSplash);
          qX += spDir.x * spImp;
          qY += spDir.y * spImp;
          float hKick = sg * lerp(0.36 + 0.24 * (0.5 + 0.5 * ringWave), 0.42 * ringWave, bigSplash) * splashes[k].z * smallScale;
          H = clamp(H + hKick, 0.15, 2.8);
          float ringFoam = lerp(sg, smoothstep(0.15, 0.55, normR) * smoothstep(1.45, 0.70, normR), bigSplash * 0.75);
          foam = saturate(foam + ringFoam * splashes[k].z * 0.95 * smallScale);
        }
      }
    }

    // Rain ripples on river/pond
    if (weather.w > 0.1 && objObs < 0.55)
    {
      float2 cellW = floor((pRelXY + jitter.zw) / grid.z);
      float tBucket = floor(sim.w * 12.0);
      float rHash = frac(sin(dot(cellW, float2(12.9898, 78.233)) + tBucket * 37.719) * 43758.5453);
      if (rHash > 1.0 - 0.0022 * weather.w)
        H = max(H - 0.065 * sponge, 0.15);
    }
  }

  if (objObs > 0.55)
  {
    qX = 0.0;
    qY = 0.0;
    uVX = 0.0;
    uVY = 0.0;
  }
  else
  {
    float rSpd = length(weather.xy);
    float2 rFlowClamp = (rSpd > 6.5) ? (weather.xy * (6.5 / rSpd)) : weather.xy;
    uVX = lerp(uVX, rFlowClamp.x * 0.65, dt * 0.85);
    uVY = lerp(uVY, rFlowClamp.y * 0.65, dt * 0.85);
  }

  nextOut[id.xy]    = float4(H, foam, objObs, PackObsAndAge(obsStaticNew, viewAgeNew, cellMoving));
  nextVelOut[id.xy] = float4(qX, qY, clamp(uVX, -3.2, 3.2), clamp(uVY, -3.2, 3.2));
}

// Step 2 (2 substeps per 60 Hz tick, dtSub = 1/120): Staggered SWE flux update
[numthreads(8, 8, 1)]
void riverFlux(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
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

  float dtSub = sim.x;
  float dx = grid.z;
  float gEff = 7.2;
  float edgeDist = min(min((float)id.x, 255.0 - (float)id.x), min((float)id.y, 255.0 - (float)id.y));
  float sponge = saturate(edgeDist / 16.0);
  float maxSpeed = min(5.5, 0.24 * dx / max(dtSub, 1e-5));

  float HC = fC.r, HR = fR.r, HU = fU.r;
  float qX = vC.r;
  if (fC.b > 0.55 || fR.b > 0.55 || id.x >= 255)
  {
    qX = 0.0;
  }
  else
  {
    float hEdge = 0.5 * (HC + HR);
    qX -= dtSub * gEff * hEdge * (HR - HC) / dx;
    float qXAvg = 0.25 * (vL.r + vR.r + vU.r + vD.r);
    qX = lerp(qX, qXAvg, 0.008);
    qX *= exp(-dtSub * sim.z) * lerp(0.86, 1.0, sponge);
    qX = clamp(qX, -maxSpeed * hEdge, maxSpeed * hEdge);
  }

  float qY = vC.g;
  if (fC.b > 0.55 || fU.b > 0.55 || id.y >= 255)
  {
    qY = 0.0;
  }
  else
  {
    float hEdge = 0.5 * (HC + HU);
    qY -= dtSub * gEff * hEdge * (HU - HC) / dx;
    float qYAvg = 0.25 * (vL.g + vR.g + vU.g + vD.g);
    qY = lerp(qY, qYAvg, 0.008);
    qY *= exp(-dtSub * sim.z) * lerp(0.86, 1.0, sponge);
    qY = clamp(qY, -maxSpeed * hEdge, maxSpeed * hEdge);
  }

  float2 uV = float2(0.0, 0.0);
  if (fC.b <= 0.55)
  {
    float2 vBack = (float2(p) - vC.ba * (dtSub / dx) + 0.5) / 256.0;
    uV = (all(vBack > 0.002) && all(vBack < 0.998)) ? prevVel.SampleLevel(linearClamp, vBack, 0).ba : vC.ba;
    float2 vL2 = LoadClampedVel(p + int2(-1, 0)).ba;
    float2 vR2 = LoadClampedVel(p + int2(1, 0)).ba;
    float2 vD2 = LoadClampedVel(p + int2(0, -1)).ba;
    float2 vU2 = LoadClampedVel(p + int2(0, 1)).ba;
    float curlL = (vC.a - LoadClampedVel(p + int2(-2, 0)).a - LoadClampedVel(p + int2(-1, 1)).b + LoadClampedVel(p + int2(-1, -1)).b) / (2.0 * dx);
    float curlR = (LoadClampedVel(p + int2(2, 0)).a - vC.a - LoadClampedVel(p + int2(1, 1)).b + LoadClampedVel(p + int2(1, -1)).b) / (2.0 * dx);
    float curlD = (LoadClampedVel(p + int2(1, -1)).a - LoadClampedVel(p + int2(-1, -1)).a - vC.b + LoadClampedVel(p + int2(0, -2)).b) / (2.0 * dx);
    float curlU = (LoadClampedVel(p + int2(1, 1)).a - LoadClampedVel(p + int2(-1, 1)).a - LoadClampedVel(p + int2(0, 2)).b + vC.b) / (2.0 * dx);
    float curlC = (vR2.y - vL2.y - vU2.x + vD2.x) / (2.0 * dx);
    float2 etaN = float2(abs(curlR) - abs(curlL), abs(curlU) - abs(curlD));
    float etaLen = length(etaN);
    if (etaLen > 1e-4)
    {
      etaN /= etaLen;
      float vortGain = max(extra.w, 0.25);
      uV += float2(etaN.y, -etaN.x) * (curlC * 0.14 * vortGain * dtSub);
    }
    // Obstacle shear/swirl around rocks & static solids
    float oL = LoadClampedState(p + int2(-1, 0)).b;
    float oR = LoadClampedState(p + int2(1, 0)).b;
    float oD = LoadClampedState(p + int2(0, -1)).b;
    float oU = LoadClampedState(p + int2(0, 1)).b;
    float2 obsGrad = float2(oR - oL, oU - oD);
    if (dot(obsGrad, obsGrad) > 0.04)
    {
      float2 nObs = normalize(obsGrad);
      float vn = dot(uV, nObs);
      uV -= nObs * max(vn, 0.0);
    }
    float2 sweU = float2(0.5 * (qX + vL.r), 0.5 * (qY + vD.g)) / max(HC, 0.25);
    uV = (uV + sweU * (dtSub * 1.4)) * exp(-dtSub * 0.65);
    uV = clamp(uV, -3.2, 3.2);
  }

  nextOut[id.xy] = float4(qX, qY, uV.x, uV.y);
}


// Step 3 (2 substeps per 60 Hz tick): mass-conserving height update + gentle flow advection of foam
[numthreads(8, 8, 1)]
void riverHeight(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;
  int2 p = int2(id.xy);
  float4 fC = prevState.Load(int3(p, 0));
  float4 vC = prevVel.Load(int3(p, 0));
  float4 vL = LoadClampedVel(p + int2(-1, 0));
  float4 vD = LoadClampedVel(p + int2(0, -1));

  float dtSub = sim.x;
  float dx = grid.z;
  float divQ = ((vC.r - vL.r) + (vC.g - vD.g)) / dx;
  float H = clamp(fC.r - dtSub * divQ, 0.15, 2.8);

  float foam = fC.g;
  float rSpdH = length(weather.xy);
  float2 rFlowH = (rSpdH > 6.5) ? (weather.xy * (6.5 / rSpdH)) : weather.xy;
  float2 uSwe = float2(0.5 * (vC.r + vL.r), 0.5 * (vC.g + vD.g)) / max(H, 0.25);
  float2 advFlow = uSwe + vC.ba * 0.85 + rFlowH;
  float2 backUv = (float2(p) - advFlow * (dtSub / dx) + 0.5) / 256.0;
  if (all(backUv > 0.002) && all(backUv < 0.998) && fC.b <= 0.55)
  {
    float foamAdv = prevState.SampleLevel(linearClamp, backUv, 0).g;
    foam = lerp(foam, foamAdv, 0.65);
  }
  foam = saturate(foam * exp(-dtSub * 0.42));

  nextOut[id.xy] = float4(H, foam, fC.b, fC.a);
}

// Step 4 (once per rendered frame): pack 256x515 RGBA16F output + metadata
[numthreads(8, 8, 1)]
void riverBuild(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;
  int2 c = int2(id.xy);
  float4 fC = prevState.Load(int3(c, 0));
  float4 vC = prevVel.Load(int3(c, 0));
  float4 vL = LoadClampedVel(c + int2(-1, 0));
  float4 vD = LoadClampedVel(c + int2(0, -1));

  float HL = LoadClampedState(c + int2(-1, 0)).r;
  float HR = LoadClampedState(c + int2(1, 0)).r;
  float HD = LoadClampedState(c + int2(0, -1)).r;
  float HU = LoadClampedState(c + int2(0, 1)).r;
  float nx = clamp(-(HR - HL) / (2.0 * grid.z) * 1.05 * style.x, -0.85, 0.85);
  float ny = clamp(-(HU - HD) / (2.0 * grid.z) * 1.05 * style.x, -0.85, 0.85);

  float eta = fC.r - kEqH;
  float2 u = float2(0.5 * (vC.r + vL.r), 0.5 * (vC.g + vD.g)) / max(fC.r, 0.25);
  float foam = saturate(fC.g * style.y);
  float obsStatic = UnpackObsStatic(fC.a);

  float2 vCL = LoadClampedVel(c + int2(-1, 0)).ba;
  float2 vCR = LoadClampedVel(c + int2(1, 0)).ba;
  float2 vCD = LoadClampedVel(c + int2(0, -1)).ba;
  float2 vCU = LoadClampedVel(c + int2(0, 1)).ba;
  float curlV = (vCR.y - vCL.y - vCU.x + vCD.x) / (2.0 * grid.z);

  float distNorm = length((float2(id.xy) - 127.5) / 127.5);
  float edgeFade = smoothstep(0.99, 0.82, distNorm);

  float4 outTop = float4(nx * edgeFade, ny * edgeFade, foam * edgeFade, eta * edgeFade);
  float4 outBot = float4((u.x + vC.b) * edgeFade, (u.y + vC.a) * edgeFade, clamp(curlV * 0.45, -2.5, 2.5) * edgeFade, fC.r);

  nextOut[c] = outTop;
  if (id.y == 255)
    nextOut[int2(id.x, 256)] = outTop;
  nextOut[int2(id.x, id.y + 257)] = outBot;
  if (id.y == 255)
    nextOut[int2(id.x, 513)] = outBot;

  if (id.y == 0 && id.x < 4)
  {
    float2 gridInt = floor(grid.xy);
    nextOut[int2(id.x, 514)] = float4(gridInt.x, gridInt.y, 1.0 / (256.0 * grid.z), style.w);
  }
  else if (id.y == 0 && id.x >= 8 && id.x < 12)
  {
    float tFloor = floor(sim.w);
    float tHi = floor(tFloor / 1024.0) * 1024.0;
    float tLo = tFloor - tHi;
    float tFrac = sim.w - tFloor;
    nextOut[int2(id.x, 514)] = float4(tLo, tFrac, tHi, 0.0);
  }
  else if (id.y == 0 && id.x >= 12 && id.x < 20)
  {
    float2 gridInt = floor(grid.xy);
    float2 gridFrac = grid.xy - gridInt;
    nextOut[int2(id.x, 514)] = float4(gridFrac.x, gridFrac.y, grid.w, extra.z);
  }
  else if (id.y == 0 && id.x >= 20 && id.x < 24)
  {
    nextOut[int2(id.x, 514)] = float4(weather.x, weather.y, weather.z, 0.0);
  }
}
)CRYMT"
