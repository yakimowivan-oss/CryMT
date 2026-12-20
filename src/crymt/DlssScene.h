// One frame's scene for DLSS, filled by CryMT on the render thread and carried with the command stream.
#pragma once
#include <cstdint>

constexpr int kGiLamps = 24; // the GI's lamps (8 until 2026-11-25: fleet has 57 within 15 m); vox.hlsl's VoxLamps has the same

struct DlssSceneInfo
{
    float view[16];         // world to view, D3DX style (row vectors, rows in memory)
    float proj[16];         // view to clip without jitter (right-handed)
    float jitterX, jitterY; // pixels: how far the projection jitter moved the image (+x right, +y down)
    float nearZ, farZ, fov, aspect;
    uint32_t frame;
    uint32_t reset; // no history: first frame, level load, camera cut
    uint32_t valid; // a main camera was seen this frame
    uint32_t pad;
    float sun[8];   // xyz towards the sun, w 1 when found; rgb its colour (HDR), a unused (the GI's voxel light)
    // The lamps for the GI's voxel light (the kGiLamps nearest the camera, not the sun), world metres: per lamp xyz position,
    // radius; rgb colour (HDR), the cosine of a projector's half angle (-2: a point light); xyz a projector's direction.
    float lamps[kGiLamps][12];
    uint32_t lampCount;
    uint32_t pad2[3];
    // The VisAreas near the camera (up to 16, the nearest), world metres: per area x, y min and max, z min and max, the
    // point count, 0, then up to 16 points of its outline (x, y).
    float visAreas[16][40];
    uint32_t visAreaCount;
    uint32_t pad3[3];
    // The camera jitter this frame's main camera got (fractions of the screen, the image moved +x right, +y down; 0
    // without DLAA), set with the camera, before the frame's draws: the deferred shadows rebuild points with it.
    float shiftU, shiftV;
    uint32_t pad4[2];
    // Forward+ test: the frame's point lamps without shadow maps (not the sun, projectors or fake lights), taken at the
    // frame's first main camera, world metres: per lamp xyz position, 1 / radius; rgba colour (a the specular
    // multiplier), as the engine's light info texture has them. The camera position (w 1) and the screen for the tiles.
    float fplusLamps[32][8];
    uint32_t fplusCount;
    uint32_t fplusWidth, fplusHeight;
    uint32_t pad5;
    float fplusCam[4];
    // The frame's game time and length (CryMT's timer snapshot, seconds: the shaders' PF_time): the wind-bent
    // vegetation's motion vectors, written per 1/60 s, are scaled to the time between frames.
    float time, frameTime;
    float oceanLevel;
    uint32_t pad6;
    // Diagnosis (2026-11-13, DLAA textures flowing on a still camera): at the hand-over, the renderer's own view (+0x50,
    // what the motion blur pass takes as now) and previous view (+0xD0), and the top of its modelview stack.
    float viewLate[16], viewPrevLate[16], viewStackLate[16];
    // The camera's place in the world (the CCamera's matrix translation, as the engine renders camera-relative; w 1 when
    // set): the reprojections take the camera's move from these, not from the view matrix's rounded translation.
    float camPos[4];
    float oceanParams0[4]; // from I3DEngine::GetOceanAnimationParams (slot 30): (1, windSpeed, wavesSpeed, wavesAmount)
    float oceanParams1[4]; // (waveSize, flowDirX, flowDirY, oceanLevel)
    uint32_t oceanParamsValid;
    uint32_t waterSplashCount;
    uint32_t padOcean[2];
    float waterSplashes[8][4]; // world x, world y, strength, radius
    int32_t sceneVp[4];        // x, y, width, height of the main scene viewport (0 when unknown)
    float waterSplashZ[8];     // world z for each entry in waterSplashes[0..waterSplashCount-1]
    float nearWaterZ;          // nearest non-ocean river/lake surface Z near camera (from I3DEngine::GetWaterLevel)
    float nearWaterFlow[2];    // horizontal flow direction/velocity from GetWaterLevel(pvPos, pvFlowDir)
    uint32_t nearWaterValid;   // 1 when a water volume/river exists near camera with |nearWaterZ - oceanLevel| > 1.0m
    float actorPos[3];         // world position of client actor (for 3rd-person wakes)
    uint32_t actorPosValid;    // 1 when actorPos is valid and within 12 m of camera
    float weaponProj[4];       // unjittered 1P weapon projection: proj[0], proj[5], proj[10], proj[14]
    float weaponNearZ, weaponFarZ;
    uint32_t weaponProjValid;
    uint32_t padWeapon;
};
