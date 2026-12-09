// CryMT: local 256x256 (64x64m, 0.25m/cell) 2D SWE + Navier-Stokes pressure projection + vorticity + MacCormack foam for rivers, streams & lakes.
R"CRYMT(
Texture2D<float4> prevState       : register(t0); // riverFluid[cur/nxt]: (H, foam, objObs, packedObsStaticAndViewAge)
Texture2D<float>  zTarget         : register(t1); // scene Z or null
Texture2D<float4> prevVel         : register(t2); // riverVel[cur/nxt]: (qX, qY, uV.x, uV.y)
Texture2D<float4> riverFieldTex   : register(t3); // 32x32 RGBA32F (64x64m, 2m/cell): (flowX, flowY, riverZ, inRiver)
Texture2D<float>  terrMapTex      : register(t4); // CTerrain 128x128 oceanLevel - terrZ (m)
Texture2D<float4> riverPressTex   : register(t5); // riverPress[cur/nxt]: (P, divPre, 0, 0)
Texture2D<float>  hwDepthTex      : register(t6);
Texture2D<float4> riverFoamTmpTex : register(t7); // 256x256 RGBA16F: (foamHat, 0, 0, 0)
Texture2D<float4> unused8         : register(t8);
Texture3D<uint>   voxOcc0         : register(t9);
Texture3D<uint>   voxOcc1         : register(t10);
Texture3D<uint>   voxOcc2         : register(t11);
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
  float4 riverFieldMeta; // xy: fieldOrigin - eye.xy, z: 1.0/64.0, w: fieldReady (1/0)
  float4 actorPosRel;    // xy: actorPos - eye.xy, z: hasActorPos (1/0), w: 0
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

float4 LoadRiverFieldCell(int2 p)
{
  return riverFieldTex.Load(int3(clamp(p, int2(0, 0), int2(31, 31)), 0));
}

void SampleRiverField(float2 pRelXY, out float2 flowXY, out float localZ, out float inRiver, out float2 surfGrad)
{
  flowXY = float2(0.0, 0.0);
  localZ = envMeta.w;
  inRiver = 1.0;
  surfGrad = float2(0.0, 0.0);
  if (riverFieldMeta.w < 0.5)
  {
    flowXY = weather.xy;
    return;
  }
  float2 uv = (pRelXY - riverFieldMeta.xy) * riverFieldMeta.z;
  if (any(uv <= 0.004) || any(uv >= 0.996))
  {
    flowXY = weather.xy;
    return;
  }
  float2 fPos = uv * 32.0 - 0.5;
  int2 ci = clamp((int2)round(fPos), int2(0, 0), int2(31, 31));
  float4 cc = LoadRiverFieldCell(ci);
  inRiver = cc.w;
  if (inRiver > 0.5)
  {
    localZ = cc.z;
    flowXY = cc.xy;
    // Compute 3x3 smoothed water-surface slope fallback only when CheckAreas returned no buoyancy flow
    if (length(flowXY) < 0.10)
    {
      float2 gSum = float2(0.0, 0.0);
      float wSum = 0.0;
      [unroll] for (int oy = -1; oy <= 1; oy++)
      {
        [unroll] for (int ox = -1; ox <= 1; ox++)
        {
          int2 q = ci + int2(ox, oy);
          float4 cq = LoadRiverFieldCell(q);
          if (cq.w > 0.5 && abs(cq.z - cc.z) < 1.2)
          {
            float4 cL = LoadRiverFieldCell(q + int2(-1, 0));
            float4 cR = LoadRiverFieldCell(q + int2( 1, 0));
            float4 cD = LoadRiverFieldCell(q + int2( 0,-1));
            float4 cU = LoadRiverFieldCell(q + int2( 0, 1));
            float gx = (cL.w > 0.5 && cR.w > 0.5 && abs(cL.z - cq.z) < 1.2 && abs(cR.z - cq.z) < 1.2) ? ((cR.z - cL.z) * 0.25) : 0.0;
            float gy = (cD.w > 0.5 && cU.w > 0.5 && abs(cD.z - cq.z) < 1.2 && abs(cU.z - cq.z) < 1.2) ? ((cU.z - cD.z) * 0.25) : 0.0;
            float w = (ox == 0 && oy == 0) ? 2.0 : 1.0;
            if (abs(gx) + abs(gy) > 1e-4)
            {
              gSum += float2(gx, gy) * w;
              wSum += w;
            }
          }
        }
      }
      if (wSum > 0.5)
      {
        surfGrad = gSum / wSum;
        float gLen = length(surfGrad);
        if (gLen > 0.015 && gLen < 0.60)
          flowXY = -(surfGrad / gLen) * clamp(gLen * 20.0, 0.55, 3.4);
      }
    }
  }
  else
  {
    inRiver = 0.0;
    flowXY = float2(0.0, 0.0);
  }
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

// Horizontal 3D voxel slice right around local river/lake surface (avoids bridges above AND shallow streambed terrain)
float SampleVoxRiverSlice(float2 worldXY, float terrZ, float localRiverZ)
{
  if (voxGrid0.w <= 1e-4 && voxGrid1.w <= 1e-4 && voxGrid2.w <= 1e-4)
    return -1.0;
  float rz = localRiverZ;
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

float4 LoadClampedState(int2 p)  { return prevState.Load(int3(clamp(p, int2(0, 0), int2(255, 255)), 0)); }
float4 LoadClampedVel(int2 p)    { return prevVel.Load(int3(clamp(p, int2(0, 0), int2(255, 255)), 0)); }
float4 LoadClampedPress(int2 p)  { return riverPressTex.Load(int3(clamp(p, int2(0, 0), int2(255, 255)), 0)); }

bool IsRiverSolid(int2 p)
{
  if (p.x <= 0 || p.y <= 0 || p.x >= 255 || p.y >= 255)
    return true;
  if (LoadClampedState(p).b > 0.55)
    return true;
  if (riverFieldMeta.w > 0.5)
  {
    float2 pRel = float2(grid.x + ((float)p.x + 0.5) * grid.z, grid.y + ((float)p.y + 0.5) * grid.z);
    float2 uv = (pRel - riverFieldMeta.xy) * riverFieldMeta.z;
    if (all(uv > 0.004) && all(uv < 0.996))
    {
      int2 ci = clamp((int2)round(uv * 32.0 - 0.5), int2(0, 0), int2(31, 31));
      if (LoadRiverFieldCell(ci).w < 0.25)
        return true;
    }
  }
  return false;
}

float ComputeRiverWaterlineObs(uint2 id, float prevObjObs, float curEta, float terrZ, float localRiverZ, out bool inView)
{
  float obsNew = prevObjObs;
  inView = false;
  float hSurf = clamp(curEta, -0.30, 0.55);
  float relWaterZ = grid.w + (localRiverZ - envMeta.w);
  float3 pRel = float3(grid.x + ((float)id.x + 0.5) * grid.z,
                       grid.y + ((float)id.y + 0.5) * grid.z,
                       relWaterZ + hSurf);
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
      float opaqueZ = pRel.z * (sceneW / clip.w) - relWaterZ;
      float opaqueWorldZ = localRiverZ + opaqueZ;
      bool isUnderwaterBed = (terrZ > -1e4) && (opaqueZ < hSurf - 0.04) && (opaqueWorldZ <= terrZ + 0.25);
      bool isDryBank = (terrZ > -1e4) && (terrZ >= localRiverZ - 0.04) && (opaqueWorldZ <= terrZ + 0.22);
      bool isBankOrBed = isUnderwaterBed || isDryBank;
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

// Step 1 (60 Hz): shift 256x256 window, sample local river height/flow & voxel slice & screen waterline, inject player/splashes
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

  float2 localFlow = float2(0.0, 0.0);
  float localRiverZ = envMeta.w;
  float inRiver = 1.0;
  float2 surfGrad = float2(0.0, 0.0);
  SampleRiverField(pRelXY, localFlow, localRiverZ, inRiver, surfGrad);
  float fSpd = length(localFlow);
  if (fSpd > 6.5)
    localFlow *= (6.5 / fSpd);

  float terrZ = SampleRiverTerrZ(pRelXY);
  float voxRaw = SampleVoxRiverSlice(pRelXY + jitter.zw, terrZ, localRiverZ);
  bool hasVox = (voxRaw >= -0.5);

  if (outOfBounds)
  {
    float vInit = hasVox ? voxRaw : 0.0;
    nextOut[id.xy]    = float4(kEqH, 0.0, vInit, PackObsAndAge(vInit, 0.0, false));
    nextVelOut[id.xy] = float4(0.0, 0.0, localFlow.x * 0.75, localFlow.y * 0.75);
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
  float zObs = ComputeRiverWaterlineObs(id.xy, objObsPrev, etaCur, terrZ, localRiverZ, obsInView);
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
    if (obsInView && zDiff > 0.06)
      obsStaticNew = lerp(obsStaticPrev, 0.0, min(dt * 12.0, 0.45));
    else if (obsInView && zObs > 0.35 && zDiff < 0.08)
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

    // Player wake in river/pond (1st-person or real 3rd-person actorPosRel)
    if (player.z > 0.01 && objObs < 0.55)
    {
      float speed = length(player.xy);
      float vehFactor = smoothstep(5.5, 11.0, speed);
      float wakeRad = lerp(1.50, 3.10, vehFactor);
      float2 pFromPlayer = (actorPosRel.z > 0.5) ? (pRelXY - actorPosRel.xy) : pRelXY;
      float distP = length(pFromPlayer);
      if (distP < wakeRad)
      {
        float sig2 = lerp(0.28, 1.35, vehFactor);
        float g = exp(-(distP * distP) / sig2);
        float2 away = distP > 1e-3 ? (pFromPlayer / distP) : float2(0, 0);
        float spdCap = min(speed, lerp(6.0, 16.0, vehFactor));
        float2 pImpulse = (player.xy * lerp(0.32, 0.20, vehFactor) + away * spdCap * lerp(0.24, 0.32, vehFactor)) * (g * player.z * dt * lerp(4.2, 5.8, vehFactor));
        qX += pImpulse.x * 0.36;
        qY += pImpulse.y * 0.36;
        uVX += pImpulse.x * 0.65;
        uVY += pImpulse.y * 0.65;
        if (speed > 0.15)
          foam = saturate(foam + g * clamp(speed * 0.25, 0.0, 1.2) * player.z * dt * lerp(1.25, 2.2, vehFactor));
        else
        {
          float idleRip = sin(sim.w * 3.2) * 0.065 * g * player.z * dt;
          qX += away.x * idleRip;
          qY += away.y * idleRip;
        }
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

  if (objObs > 0.55 || inRiver < 0.25)
  {
    qX = 0.0;
    qY = 0.0;
    uVX = 0.0;
    uVY = 0.0;
  }
  else
  {
    uVX = lerp(uVX, localFlow.x * 0.95, min(dt * 2.2, 0.25));
    uVY = lerp(uVY, localFlow.y * 0.95, min(dt * 2.2, 0.25));
  }

  nextOut[id.xy]    = float4(H, foam, objObs, PackObsAndAge(obsStaticNew, viewAgeNew, cellMoving));
  nextVelOut[id.xy] = float4(qX, qY, clamp(uVX, -4.5, 4.5), clamp(uVY, -4.5, 4.5));
}

// Step 2 (2 substeps per 60 Hz tick, dtSub = 1/120): Staggered SWE flux + NS advection & vorticity confinement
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
  if (!IsRiverSolid(p))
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
      float vortGain = max(extra.w, 0.35);
      uV += float2(etaN.y, -etaN.x) * (clamp(curlC, -16.0, 16.0) * 0.24 * vortGain * dtSub);
    }

    float2 pRelXY = float2(grid.x + ((float)id.x + 0.5) * dx, grid.y + ((float)id.y + 0.5) * dx);
    float2 localFlow, surfGrad;
    float localZ, inRiv;
    SampleRiverField(pRelXY, localFlow, localZ, inRiv, surfGrad);
    float flowSpd = min(length(localFlow), 6.5);
    if (flowSpd > 0.15 && inRiv > 0.5)
    {
      float2 wPos = pRelXY + jitter.zw;
      float turbA = sin(wPos.x * 0.85 + wPos.y * 0.65 - sim.w * 1.4);
      float turbB = cos(wPos.x * 0.60 - wPos.y * 0.90 + sim.w * 1.1);
      uV += float2(turbA, turbB) * (flowSpd * 0.06 * dtSub);
      uV = lerp(uV, localFlow, min(dtSub * 1.1, 0.08));
    }

    // Free-slip / no-penetration deflection around rocks & banks
    float oL = IsRiverSolid(p + int2(-1, 0)) ? 1.0 : LoadClampedState(p + int2(-1, 0)).b;
    float oR = IsRiverSolid(p + int2( 1, 0)) ? 1.0 : LoadClampedState(p + int2( 1, 0)).b;
    float oD = IsRiverSolid(p + int2( 0,-1)) ? 1.0 : LoadClampedState(p + int2( 0,-1)).b;
    float oU = IsRiverSolid(p + int2( 0, 1)) ? 1.0 : LoadClampedState(p + int2( 0, 1)).b;
    float2 obsGrad = float2(oR - oL, oU - oD);
    if (dot(obsGrad, obsGrad) > 0.04)
    {
      float2 nObs = normalize(obsGrad);
      float vn = dot(uV, nObs);
      if (vn > 0.0)
        uV -= nObs * vn;
    }

    float2 sweU = float2(0.5 * (qX + vL.r), 0.5 * (qY + vD.g)) / max(HC, 0.25);
    uV = (uV + sweU * (dtSub * 1.4)) * exp(-dtSub * 0.45);
    uV = clamp(uV, -4.5, 4.5);
  }

  nextOut[id.xy] = float4(qX, qY, uV.x, uV.y);
}

// Step 3 (2 substeps per 60 Hz tick): mass-conserving SWE height update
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
  nextOut[id.xy] = float4(H, fC.g, fC.b, fC.a);
}

// Step 4a (once per 60 Hz tick): velocity divergence for 2D NS pressure solver
[numthreads(8, 8, 1)]
void riverNsDiv(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;
  int2 p = int2(id.xy);
  if (IsRiverSolid(p))
  {
    nextOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
    return;
  }
  float dx = grid.z;
  float2 uC = prevVel.Load(int3(p, 0)).ba;
  float2 uL = IsRiverSolid(p + int2(-1, 0)) ? float2(0.0, uC.y) : LoadClampedVel(p + int2(-1, 0)).ba;
  float2 uR = IsRiverSolid(p + int2( 1, 0)) ? float2(0.0, uC.y) : LoadClampedVel(p + int2( 1, 0)).ba;
  float2 uD = IsRiverSolid(p + int2( 0,-1)) ? float2(uC.x, 0.0) : LoadClampedVel(p + int2( 0,-1)).ba;
  float2 uU = IsRiverSolid(p + int2( 0, 1)) ? float2(uC.x, 0.0) : LoadClampedVel(p + int2( 0, 1)).ba;
  float divPre = 0.5 * ((uR.x - uL.x) + (uU.y - uD.y)) / dx;
  int2 sh = int2(round(shift.x), round(shift.y));
  int2 c = p + sh;
  bool oob = (shift.w > 0.5) || (c.x < 0 || c.y < 0 || c.x >= 256 || c.y >= 256);
  float pWarm = oob ? 0.0 : clamp(riverPressTex.Load(int3(c, 0)).r * 0.82, -2.5, 2.5);
  nextOut[id.xy] = float4(pWarm, clamp(divPre, -12.0, 12.0), 0.0, 0.0);
}

// Step 4b (4 iterations per tick): Neumann pressure Jacobi solve around rocks & banks
[numthreads(8, 8, 1)]
void riverNsJacobi(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;
  int2 p = int2(id.xy);
  if (IsRiverSolid(p))
  {
    nextOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
    return;
  }
  float dx = grid.z;
  float4 prC = riverPressTex.Load(int3(p, 0));
  float pC = prC.r;
  float pL = IsRiverSolid(p + int2(-1, 0)) ? pC : LoadClampedPress(p + int2(-1, 0)).r;
  float pR = IsRiverSolid(p + int2( 1, 0)) ? pC : LoadClampedPress(p + int2( 1, 0)).r;
  float pD = IsRiverSolid(p + int2( 0,-1)) ? pC : LoadClampedPress(p + int2( 0,-1)).r;
  float pU = IsRiverSolid(p + int2( 0, 1)) ? pC : LoadClampedPress(p + int2( 0, 1)).r;
  float pNew = clamp(0.25 * (pL + pR + pD + pU - prC.g * dx * dx), -2.5, 2.5);
  nextOut[id.xy] = float4(pNew, prC.g, 0.0, 0.0);
}

// Step 4c: project NS velocity to divergence-free flow around rocks
[numthreads(8, 8, 1)]
void riverNsProject(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;
  int2 p = int2(id.xy);
  float4 vC = prevVel.Load(int3(p, 0));
  if (IsRiverSolid(p))
  {
    nextOut[id.xy] = float4(vC.rg, 0.0, 0.0);
    return;
  }
  float dx = grid.z;
  float pC = riverPressTex.Load(int3(p, 0)).r;
  float pL = IsRiverSolid(p + int2(-1, 0)) ? pC : LoadClampedPress(p + int2(-1, 0)).r;
  float pR = IsRiverSolid(p + int2( 1, 0)) ? pC : LoadClampedPress(p + int2( 1, 0)).r;
  float pD = IsRiverSolid(p + int2( 0,-1)) ? pC : LoadClampedPress(p + int2( 0,-1)).r;
  float pU = IsRiverSolid(p + int2( 0, 1)) ? pC : LoadClampedPress(p + int2( 0, 1)).r;
  float2 uV = vC.ba - 0.5 * float2(pR - pL, pU - pD) / dx;
  nextOut[id.xy] = float4(vC.rg, clamp(uV, -4.5, 4.5));
}

// Step 5a: forward semi-Lagrangian estimate for MacCormack/BFECC river foam transport
[numthreads(8, 8, 1)]
void riverFoamAdvectFwd(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;
  int2 p = int2(id.xy);
  float4 fC = prevState.Load(int3(p, 0));
  float foamHat = fC.g;
  if (extra.y < 0.5 && fC.b <= 0.55)
  {
    float dt = extra.x;
    float dx = grid.z;
    float4 vC = prevVel.Load(int3(p, 0));
    float4 vL = LoadClampedVel(p + int2(-1, 0));
    float4 vD = LoadClampedVel(p + int2(0, -1));
    float2 uSwe = float2(0.5 * (vC.r + vL.r), 0.5 * (vC.g + vD.g)) / max(fC.r, 0.25);
    float2 advFlow = uSwe + vC.ba * 0.90;
    float2 backUv = (float2(p) - advFlow * (dt / dx) + 0.5) / 256.0;
    if (all(backUv > 0.002) && all(backUv < 0.998))
    {
      float4 adv = prevState.SampleLevel(linearClamp, backUv, 0);
      if (adv.b <= 0.55)
        foamHat = adv.g;
    }
  }
  nextOut[id.xy] = float4(foamHat, 0.0, 0.0, 0.0);
}

// Step 5b: MacCormack/BFECC clamped foam advection + bow-impact/wake/riffle foam spawn & bow wave lift
[numthreads(8, 8, 1)]
void riverFoamStep(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= 256 || id.y >= 256)
    return;
  int2 p = int2(id.xy);
  float4 fC = prevState.Load(int3(p, 0));
  float H = fC.r;
  float foam = fC.g;
  float objObs = fC.b;

  float dt = extra.x;
  float dx = grid.z;
  float2 pRelXY = float2(grid.x + ((float)id.x + 0.5) * dx, grid.y + ((float)id.y + 0.5) * dx);
  float4 vC = prevVel.Load(int3(p, 0));
  float4 vL = LoadClampedVel(p + int2(-1, 0));
  float4 vR = LoadClampedVel(p + int2( 1, 0));
  float4 vD = LoadClampedVel(p + int2( 0,-1));
  float4 vU = LoadClampedVel(p + int2( 0, 1));
  float4 prC = riverPressTex.Load(int3(p, 0));

  float2 localFlow, surfGrad;
  float localZ, inRiv;
  SampleRiverField(pRelXY, localFlow, localZ, inRiv, surfGrad);
  float terrZ = SampleRiverTerrZ(pRelXY);
  float flowSpd = (inRiv > 0.5) ? length(localFlow) : 0.0;

  if (extra.y < 0.5 && objObs <= 0.55)
  {
    float2 uSwe = float2(0.5 * (vC.r + vL.r), 0.5 * (vC.g + vD.g)) / max(H, 0.25);
    float2 advFlow = uSwe + vC.ba * 0.90;
    float advSpd = length(advFlow);
    if (advSpd > 0.015)
    {
      float2 backUv = (float2(p) - advFlow * (dt / dx) + 0.5) / 256.0;
      if (all(backUv > 0.002) && all(backUv < 0.998))
      {
        float2 backPix = backUv * 256.0 - 0.5;
        int2 b0 = clamp((int2)floor(backPix), int2(0, 0), int2(255, 255));
        float g00 = LoadClampedState(b0).g;
        float g10 = LoadClampedState(b0 + int2(1, 0)).g;
        float g01 = LoadClampedState(b0 + int2(0, 1)).g;
        float g11 = LoadClampedState(b0 + int2(1, 1)).g;
        float gMin = min(min(g00, g10), min(g01, g11));
        float gMax = max(max(g00, g10), max(g01, g11));
        float phiBwd = prevState.SampleLevel(linearClamp, backUv, 0).g;
        float2 fwdUv = (float2(p) + advFlow * (dt / dx) + 0.5) / 256.0;
        float phiRet = all(fwdUv > 0.002) && all(fwdUv < 0.998) ? riverFoamTmpTex.SampleLevel(linearClamp, fwdUv, 0).r : phiBwd;
        foam = clamp(phiBwd + 0.5 * (fC.g - phiRet), gMin, gMax);
      }
    }

    if (flowSpd > 0.25 && inRiv > 0.5)
    {
      float nearObs = 0.0;
      [unroll] for (int oy = -2; oy <= 2; oy++)
      {
        [unroll] for (int ox = -2; ox <= 2; ox++)
        {
          if (LoadClampedState(p + int2(ox, oy)).b > 0.55)
            nearObs = max(nearObs, (abs(ox) <= 1 && abs(oy) <= 1) ? 1.0 : 0.65);
        }
      }
      float windwardP = saturate(prC.r * 5.0) * saturate((-prC.g - 0.15) * 1.4);
      if (nearObs > 0.1 && (prC.r > 0.08 || -prC.g > 0.20))
      {
        // Bow wave height lift on windward rock faces + standing ripple oscillation
        float bowWave = (0.045 * windwardP + 0.015 * sin(sim.w * 7.5 - pRelXY.x * 3.0)) * nearObs * saturate(flowSpd * 0.65);
        H = clamp(H + bowWave * dt * 8.0, 0.15, 2.8);
      }
      float bowHit = (prC.r > 0.14 && -prC.g > 0.40) ? 1.0 : 0.0;
      float bowFoam = nearObs * bowHit * saturate((prC.r - 0.14) * 4.0) * saturate((-prC.g - 0.40) * 1.5) * saturate(flowSpd * 0.65);
      float curlV = abs((vR.a - vL.a - vU.b + vD.b) / (2.0 * dx));
      float wakeShear = nearObs * bowHit * saturate((curlV - 1.45) * 0.45) * saturate(flowSpd * 0.65);
      float riffleFoam = saturate((length(surfGrad) - 0.055) * 6.0) * saturate(flowSpd * 0.45);
      foam = saturate(foam + (bowFoam * 1.00 + wakeShear * 0.60 + riffleFoam * 0.22) * dt * 0.95);
    }
  }

  float edgeDist = min(min((float)id.x, 255.0 - (float)id.x), min((float)id.y, 255.0 - (float)id.y));
  float sponge = saturate(edgeDist / 16.0);
  foam = saturate(foam * exp(-dt * 0.42)) * lerp(0.80, 1.0, sponge);
  nextOut[id.xy] = float4(H, foam, objObs, fC.a);
}

// Step 6 (once per rendered frame): pack 256x515 RGBA16F output + metadata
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

  // Add smoothed NS pressure gradient into surface normal & WPO elevation
  float pC = LoadClampedPress(c).r;
  float pL = LoadClampedPress(c + int2(-1, 0)).r;
  float pR = LoadClampedPress(c + int2( 1, 0)).r;
  float pD = LoadClampedPress(c + int2( 0,-1)).r;
  float pU = LoadClampedPress(c + int2( 0, 1)).r;
  float pSmooth = 0.5 * pC + 0.125 * (pL + pR + pD + pU);
  float pWpo = clamp(pSmooth * 0.16, -0.04, 0.09);

  float nx = clamp((-(HR - HL) * 1.05 - (pR - pL) * 0.35) / (2.0 * grid.z) * style.x, -0.85, 0.85);
  float ny = clamp((-(HU - HD) * 1.05 - (pU - pD) * 0.35) / (2.0 * grid.z) * style.x, -0.85, 0.85);

  float eta = clamp((fC.r - kEqH) + pWpo, -0.35, 0.65);
  float2 u = float2(0.5 * (vC.r + vL.r), 0.5 * (vC.g + vD.g)) / max(fC.r, 0.25);
  float foam = saturate(fC.g * style.y);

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
  else if (id.y == 0 && id.x >= 4 && id.x < 8)
  {
    nextOut[int2(id.x, 514)] = float4(jitter.z, jitter.w, 0.0, 0.0);
  }
  else if (id.y == 0 && id.x >= 8 && id.x < 12)
  {
    float s = sim.w;
    float sHi = floor(s / 1024.0) * 1024.0;
    float sLo = floor(s - sHi);
    float sFr = s - sHi - sLo;
    nextOut[int2(id.x, 514)] = float4(sHi, sLo, sFr, 0.0);
  }
  else if (id.y == 0 && id.x >= 12 && id.x < 18)
  {
    float2 gridFrac = grid.xy - floor(grid.xy);
    nextOut[int2(id.x, 514)] = float4(gridFrac.x, gridFrac.y, grid.w, extra.z);
  }
  else if (id.y == 0 && id.x >= 18 && id.x < 20)
  {
    float2 eyeHi = floor(jitter.zw / 1024.0) * 1024.0;
    float2 eyeLo = floor(jitter.zw - eyeHi);
    nextOut[int2(id.x, 514)] = float4(eyeHi.x, eyeHi.y, eyeLo.x, eyeLo.y);
  }
  else if (id.y == 0 && id.x >= 20 && id.x < 24)
  {
    nextOut[int2(id.x, 514)] = float4(weather.x, weather.y, weather.z, 0.0);
  }
}
)CRYMT";
