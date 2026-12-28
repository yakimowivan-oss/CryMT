// CryMT D3D12 back end, class Device: the GI settings (ini, panel) and the scene colour copy.
// Included inside the class in D3D12Backend.cpp, where this text stood.

    // ---- queries
    void QueryBegin(Query12* q);
    void QueryEnd(Query12* q);
    HRESULT QueryData(Query12* q, void* data, UINT size, UINT flags);
    HRESULT QueryPeek(Query12* q, void* data, UINT size, UINT flags, uint64_t* flushSerial);
    HRESULT QueryRead(Query12* q, void* data, UINT size);
    void QueryFree(Query12* q);

    // ---- presentation
    HRESULT PresentFrame(IDXGISwapChain3* chain, ID3D12Resource* target, TextureCore* backbuffer, UINT sync, UINT flags);

    // ---- DLSS: the scene is complete, before HDR post-processing. The bound render target is the scene's HDR color
    // (RGBA16F) and the bound depth stencil its depth; DLAA's output replaces the color.
    // ---- CryMT GI, screen space (CRYMT_GI) ------------------------------------------------------------------------
    // At SceneDone the HDR scene colour is copied (the bounce source for the next frame) and the projection kept. The
    // next frame's first draw that reads the GI placeholder (general pass, after the z-prepass) runs a compute pass over
    // the scene depth: per half-resolution pixel, horizons along 4 screen directions (both ways) within a radius in
    // metres give the sky occlusion (a: share of the engine's flat ambient removed) and the light seen above the
    // horizon (rgb, cosine weighted), blended with the previous result. Pixel shaders then see this texture in place
    // of the placeholder. Own design after the horizon-based AO/indirect-light literature.
    struct GiSettings
    {
        bool on = false;
        float temporal = 0.75f, maxDistance = 120.0f, debug = 0.0f;
        bool upsample = true;    // CRYMT_GI_UPSAMPLE=0: the engine reads the half-size GI directly (v1.3)
        bool fixedNoise = false; // CRYMT_GI_FIXEDNOISE=1: the same sample pattern every frame
        bool nearest = false;    // CRYMT_GI_NEAREST=1: a GI texel stands for the nearest depth of its 2x2 block
        bool narrowNormals = false; // CRYMT_GI_NARROWNORMALS=1: normals one GI texel wide only (faces show on round meshes)
        bool weaponGi = true;       // CRYMT_GI_WEAPON=0: no GI on the first-person view (weapon, hands, held objects)
        float occFar = 16;          // CRYMT_GI_OCCRANGE (m): the cones' occlusion full to half of it, gone at it (0: no limit)
        float occStrength = 1;      // CRYMT_GI_OCCSTRENGTH: occlusion strength under cover (Num4 / Num7 multiply it)
        bool voxels = false;     // CRYMT_GI_VOXELS=1: the voxel grid around the camera (kVoxShader)
        float voxelSize = 0.25f; // CRYMT_GI_VOXELSIZE, metres (the finest level)
        float voxelView = 0;     // CRYMT_GI_VOXELVIEW: 1 wire faces over the frame + GI inset, 2 solid voxels (implies VOXELS)
        float voxelMix = 0;      // CRYMT_GI_VOXELS value: 1 the cones through the grid (the GI), 4 the grid without cones (cost)
        float voxelStrength = 3.0f, voxelReach = 64.0f; // CRYMT_GI_VOXELSTRENGTH (bounce light of the cones), CRYMT_GI_VOXELREACH (m)
        float voxelOcclusion = 1.2f; // CRYMT_GI_VOXELAO: how much of the flat ambient the cones' occlusion removes
        bool geometry = true;        // the z-prepass draws voxelized into level 0 (RunVoxelGeometry); CRYMT_GI_GEOMETRY=0 off
                                     // (default on since 2026-11-06, the user's choice: ~5-7 FPS)
        bool geometryFoliage = false; // CRYMT_GI_GEOMETRY=2: foliage too (mostly open cells)
        bool geometryPersist = true;  // CRYMT_GI_GEOMPERSIST=0: voxelized geometry only from the last three voxelizations
        bool opacityGeometry = true;  // the cells' opacity from the voxelized geometry only, the screen gives only their colour
                                      // (levels with geometry; the coarsest keeps the screen); CRYMT_GI_OCCUPANCY=screen: also
                                      // from the screen (before 2026-11-10: 12 x the cells coming and going on a still camera)
        float foliageOpacity = 0.25f; // CRYMT_GI_FOLIAGE: an alpha-tested material's cell opacity (by leaf shape with materials)
        bool materials = true;        // CRYMT_GI_MATERIALS=0: geometry without textures (no albedo, no alpha test)
        float coneLift = 0.5f, coneStart = 1; // CRYMT_GI_CONELIFT, CRYMT_GI_CONESTART: the near cones', cells of level 0
        float nearOcclusion = 0;           // CRYMT_GI_NEAROCC: strength of the near occlusion cones (0 none; Num3 sets 1)
        float sunAlbedo = 0.3f;            // CRYMT_GI_SUNALBEDO: the albedo assumed for sunlit geometry cells (0: none)
        float skyFill = 0.15f;             // CRYMT_GI_SKYFILL: their light from the sky, a share of the sun's
        int sunMarch = 128;                // CRYMT_GI_SUNMARCH: cells the light pass marches towards the sun in a level, up to
                                           // 128 (the grid). 24 before 2026-11-13 (6 m at level 0): mine at noon, the light
                                           // change of cells coming into view (inside, level 1) mean 12.9 -> 4.7 / 255, > 48:
                                           // 16% -> 2% of cells; +0.05 ms
        bool shadowGeometry = false;       // CRYMT_GI_SHADOWGEOM=1: also the shadow maps' casters (off: their vertex shaders
                                           // put the depth elsewhere, none of their draws landed in the grid - a capture)
        bool cubeGeometry = false;         // CRYMT_GI_CUBEGEOM=1: the engine cube's face draws (solid only) into the geometry
                                           // levels, their stamps to fill what the camera does not see. OFF: it does not work
                                           // (2026-11-13, mine): the general pass places objects by a per-object matrix that
                                           // already holds the camera, so replacing the frame's view-projection left them in the
                                           // face's perspective - streaks through the whole grid (voxsnap_views.py)
        bool cubeInject = false;           // CRYMT_GI_CUBEINJECT=1: cells from the engine cube's faces (kVoxShader "inject": the
                                           // surfaces each face's depth shows, with its lit colour, outside the view). Off: on
                                           // mine (2026-11-13, noon) it added only 3-5k level-0 cells, the cells found on
                                           // turning were 93-98% surfaces the cube cannot see (backs, hidden parts), and
                                           // inside the light change on turning grew (> 48/255: 14% of cells vs 1.4%)
        float lampLight = 1.0f;            // CRYMT_GI_LAMPS: the lamps' light on the geometry's cells (0 none)
        bool cellAxes = false;             // CRYMT_GI_CELLAXES=1: a cone's own surface test by the cell read, not the cone's width
                                           // (mine yard 2026-11-15: occlusion -0.01..-0.04, light up to x2: mixed, off)
        bool pomOld = false;               // CRYMT_POM_OLD=1: the game's parallax occlusion mapping (fragLib's CryMT_POM off)
        bool pbrLite = true;               // CRYMT_PBRLITE=0: no specular AA, Fresnel and environment BRDF on the materials
                                           // (fragLib's kPbrLite; on by default again, the user's panel of 2026-11-15)
        bool pbrEnv = true;                // CRYMT_PBR_ENV=0: ... no environment BRDF and horizon on the reflection
        bool specShadow = true;            // CRYMT_SPECSHADOW=0: ... the lights' highlights keep the engine's 5 % in shadow
        bool envSun = true;                // CRYMT_ENVSUN=0: ... the environment's sun not hidden in the sun's shadow
        bool pbrEnergy = true;             // CRYMT_PBR_ENERGY=0: ... Illum's diffuse without energy conservation (2026-11-19)
        bool pbrSmith = true;              // CRYMT_PBR_SMITH=0: ... Illum's lights' highlight without Smith G and N.L
        bool pbrLightFresnel = true;       // CRYMT_PBR_LIGHTFRESNEL=0: ... the view's Fresnel on Illum's lights (not per light)
        bool truePbr = true;               // CRYMT_TRUEPBR=0: True PBR v2 for .pbr materials off (legacy PBR-lite)
        bool skinPbr = true;               // CRYMT_SKINPBR=0: HumanSkin Pre-Integrated SSS + Dual-Lobe GGX off (stock skin)
        int skinSsss = 100;                // CRYMT_SKIN_SSSS: HumanSkin 2-pass Separable Screen-Space SSS radius/strength, percent (0..200; 0 off)
        int envShape = 100;                // CRYMT_PBR_ENV_STRENGTH: ... the environment BRDF's strength, percent (0 25 50 75 100)
        int suitEnv = 0;                   // CRYMT_SUIT_ENV (4 8 16 32): the nanosuit's reflection strength, as a level 0..3 (x4 .. x32);
                                           // default x8 (the user, 2026-11-18)
        bool farProbes = false;            // CRYMT_GI_FARPROBES=0: the cones' occlusion everywhere (with the probes past 32 m:
                                           // their occlusion, no cones traced there)
        int voxBounce = 30;                // 2nd bounce percent (0..50) from DDGI probes into vox.hlsl::light()
        bool skyOcclusion = false;         // CRYMT_GI_SKYOCC=1: the cones' occlusion from their part above the horizon only (the
                                           // engine's ambient is the sky; the ground below is bounce, not lost sky)
        bool probeFast = true;             // CRYMT_GI_PROBEFAST=0: GI v2's probes at their fixed pace (no faster response to a
                                           // change beyond their rays' noise: kGiShader "probes")
        bool lampTest = false;             // CRYMT_GI_LAMPTEST=1: also on cells the screen coloured (to see it in the voxel view)
        int mipOpacity = 4;                // CRYMT_GI_MIPOPACITY: coarse cells' opacity, 0 the mean, 1/2/3 by rays through, 4 per axis (downsample)
        float ambientFloor = 0.1f;         // CRYMT_GI_FLOOR: the share of the flat ambient full occlusion keeps (Strengthen)
        float outdoorStrength = 0.7f;      // CRYMT_GI_OUTDOOR: the occlusion strength outdoors (Num4 / Num7 set the indoor one);
                                           // 1.0 before 2026-11-14 (with the voxels' occlusion 1.2 the cones darkened open
                                           // yards x0.15-0.2 against no GI; the indoor strength keeps the rooms dark), then
                                           // 0.45 (forest lighter than no GI), 0.7 the user's pick (forest 44.7, no GI 49.9)
        bool roofCells = false;            // CRYMT_GI_ROOFCELLS=1: the roof texture (kVoxShader "roof") as well as the ray
        bool thinFix = true;               // CRYMT_GI_THIN=0: thin features keep their own (chance) GI
        bool roomLight = true;             // CRYMT_GI_ROOMLIGHT=0: cones from inside a VisArea take light from outside it too
                                           // (2026-11-13: sunlit roofs and outer walls leaked in through the coarse mips)
        int dirLight = 2;                  // CRYMT_GI_DIRLIGHT: the cells' light, 0 one colour for all directions, 1 a colour
                                           // and the direction it goes out stronger (L1: a thin wall lit outside stays dark
                                           // inside; the voxels page; default 2026-11-14..25), 2 six directions (+-X, +-Y,
                                           // +-Z, ~220 MB more; default since 2026-11-25, the user: +0.9 ms GPU at QHD)
        int probes = 2;                    // CRYMT_GI_PROBES=0: cones only; 2: DDGI probes' bounce with the cones' occlusion (0..155 m)
        bool probeVisibility = true;       // CRYMT_GI_PROBEVIS=0: no visibility test (measures the light it keeps out)
        float probeStrength = 3.0f;        // CRYMT_GI_PROBESTRENGTH: their bounce light's factor (the cones' is voxelStrength
                                           // 1.5: coarse mips lose light; the probes' thin rays see the cells' full light).
                                           // 1.0 until 2026-11-14 (at 1.5 the loop through the screen's colour once lit
                                           // closed rooms by itself, before the probes' fixes); 1.5: the user's +50%
        float gtaoRadius = 0.5f;          // CRYMT_GI_GTAORADIUS, metres
        float gtao1pRadius = 0.032f;      // CRYMT_GI_GTAO1PRADIUS, metres (1P weapon cavity GTAO)
        bool contactShadows = true;        // CRYMT_CONTACTSHADOWS=0: no screen-space contact shadows in the sun's shadow mask
        float contactLength = 0.35f;       // CRYMT_CONTACTLENGTH: the march's length at 10 m (metres; scales with distance)
        bool contactFoliage = true;        // CRYMT_CONTACTFOLIAGE=0: foliage (the z-prepass mask) casts no contact shadows (default on since 2026-11-10, the user)
        bool sss = true;                   // CRYMT_SSS=0: the old contact shadows (12 noisy steps in the shadow mask) in place of
                                           // Bend Studio's screen-space shadows (RunSss, BendSss.h)
        int sssSamples = 60;               // CRYMT_SSS_SAMPLES: their length in screen pixels (Bend: 60; compiled in)
        float sssThickness = 0.005f;       // CRYMT_SSS_THICKNESS: a pixel's assumed thickness, a share of its depth (Bend: 0.005)
        float sssContrast = 4.0f;          // CRYMT_SSS_CONTRAST (Bend: 2..4)
        float sssEdge = 0.02f;             // CRYMT_SSS_EDGE: a depth step taken as an edge, a share of the depth (Bend: 0.02)
        float sssReach = 4000.0f;          // CRYMT_SSS_REACH: metres from the camera; faded over the last quarter (the
                                           // materials take them beyond the shadow maps too: fragLib, Terrain). 4000 m
                                           // since 2026-11-12 (the user; 0.235 ms at 5120x1440 against 0.231 at 1000 m)
        int leafAo = kLeafAoDefault;       // CRYMT_GI_LEAFAO: vegetation's ambient occlusion (GiControl.h kLeafAoDefault)
        int leafShade = 20, leafFar = 50;  // CRYMT_GI_LEAFSHADE / CRYMT_GI_LEAFFAR: GTAO on leaves in the sun's shadow / far away, percent
        int gtaoFarFrom = 30;              // CRYMT_GI_GTAOFARFROM: metres from which the far weakenings count on leaves (0 until
                                           // 2026-11-26: crowns at 20-30 m lost their depth)
        int leafBoost = 100;               // CRYMT_GI_LEAFBOOST: GTAO's occlusion on leaves, percent
        int leafCrown = 15;                // CRYMT_GI_LEAFCROWN: leaves' occlusion as the SSAO's (covered part of a disc), its
                                           // radius x 0.1 GTAO's (1..31); 0 GTAO's horizons (until 2026-11-26)
        int grassOcclusion = 50;           // CRYMT_GI_GRASSAO: grass blades as GTAO's occluders, percent (0 none, 1 = 100; they let light
                                           // through: the user 2026-11-26, more depth with them but dark at 100; 50: the grass as bright
                                           // as with the game's SSAO, 56 vs 55, village 15:00 in shade; off that morning for the band)
        int gtaoFarStrength = 60;          // CRYMT_GI_GTAOFARSTR: percent of GTAO's strength in the part its radius grows by distance
        float sssFacet = 0.08f;            // CRYMT_SSS_FACET: no shadow on surfaces the sun grazes (its cosine to their geometry
                                           // under this, fading; 0: as Bend's)
        float sssNear = 0.0f;              // CRYMT_SSS_NEAR: metres; nearer pixels get none
        int sssOldNear = 1;                // CRYMT_SSS_OLDNEAR: the old 12-step contact shadows in place of SSS on the first-person view
                                           // (1) and on skin and eyes (2); 1 keeps old 12-step on 1P arms/weapon when nearCs=0
        int nearCs = 1;                    // CRYMT_SSS_NEARCS: 0 old 12-step, 1 NearCS + denoiser, 2 NearCS raw (no denoiser)
        int nearCsStr = 100;               // CRYMT_SSS_NEARCS_STR: NearCS intensity percent (20..200)
        int nearCsRad = 100;               // CRYMT_SSS_NEARCS_RAD: NearCS ray radius percent (40..200)
        int microShadow = 1;               // CRYMT_MICROSHADOW: 0 off, 1 micro+GTAO, 2 1P GI wrap safe, 3 1P GI wrap raw
        bool sssFoliage = true;            // CRYMT_SSS_FOLIAGE: soft grass/foliage profile in bend_sss.hlsl
        bool rainPuddles = false;          // CRYMT_RAIN_PUDDLES: rain puddles with animated drop ripples (opt-in until WetLayer rework)
        bool rainForce = false;            // CRYMT_RAIN_FORCE: force rain active for A/B testing
        bool localCs = true;               // CRYMT_NEARCS_LIGHTS: NearCS contact shadows from flashlight + bright lamps
        bool deband = true;                // CRYMT_DEBAND: triangular PDF debanding before 8-bit output
        bool floraVar = true;              // CRYMT_FLORA_VAR: world-space color variation on grass/leaves
        bool floraWet = true;              // CRYMT_FLORA_WET: wet sheen on grass/leaves in rain
        bool visorRain = false;            // CRYMT_VISOR_RAIN: raindrops on screen in rain (masked by m_voxRoof)
        bool weaponDof = false;            // CRYMT_WEAPON_DOF: subtle near 1P weapon DOF (default off)
        float sssFacetFirst = 0.25f;       // CRYMT_SSS_FACETFIRST: the first-person view's SSS only on surfaces facing the sun by more
                                           // than this cosine (0 everywhere; the user 2026-11-26: a hard false band on the glove)
        // Tree crowns' GI under the DLAA / TAA jitter (the user, 2026-11-26: crowns boiled walking, only with the GI): a GI
        // texel's depth sample is a leaf in front in one frame and the crown's inside behind it in the next (a texel 90 <->
        // 217 / 255 in a still view), and by distance the filter took only its own kind around and the history went with the
        // jump. Among leaves (the foliage mask) the distances' tolerance x leafLoose for the blur and the history, the history
        // leafTemporal on leaves; GTAO's blur the same x gtaoLeafLoose. Crowns' GI flicker 4.9 -> 2.5 / 255 still, mean the same;
        // walking at 2560x1440 the picture's crown flicker -7 % (the rest: crowns half as bright with the GI, 2/3 of it).
        int leafLoose = 6;                 // CRYMT_GI_LEAFLOOSE (0: as for all)
        int leafTemporal = 90;             // CRYMT_GI_LEAFTEMPORAL, percent (0: the common weight)
        int gtaoLeafLoose = 8;             // CRYMT_GI_GTAOLEAFLOOSE (0: as for all)
        float sssWeaponThickness = 0.1f;   // CRYMT_SSS_WEAPONTHICK: the first-person view's thickness, a share of its depth (at
                                           // the world's 0.005 the weapon cast no shadow on the hands)
        float gtao = 1.5f;                 // CRYMT_GI_GTAO=<strength>: GTAO in place of the engine's SSAO, a factor on the GI's
                                           // result as the SSAO was (village rooms: darkening 41.8/68.7/48.2% at 1.5 against the
                                           // SSAO's 44.1/69.8/54.2%; creases darker than the SSAO, open walls not darkened)
        bool replaceSsao = true;           // CRYMT_GI_SSAO=1: keep the engine's SSAO (on top of the GI's occlusion: it doubled
                                           // it; without GTAO the creases came out light, the user saw light in the corners)
        int bakedOff = 30;                 // the baked occlusion the GI replaces near the camera, bits 2 the objects' RAM, 4 their
                                           // sky amount, 8 TerrainAO (under trees), 16 the terrain's vertex AO: by default all
                                           // (the user: our GI near, the baked further, in full far away); CRYMT_GI_BAKED=engine
                                           // none (the engine's everywhere, under the GI), or a list (ram,sky,terrainao,vertex)
        float terrainAoNear = 62.0f;       // CRYMT_GI_TERRAINAONEAR: metres up to which the GI alone works; over 1.5 x that
                                           // the GI fades out and the baked terms in (far trees are sprites, beyond the voxels);
                                           // 62 (the panel's top, "up to 155") since 2026-11-14, the user (30 before)
        bool gtaoFull = false;             // CRYMT_GI_GTAOFULL=1: GTAO at full size (island 5120x1440: 3.5 ms against 1.2)
        bool gtaoNoFoliage = false;        // CRYMT_GI_GTAOFOLIAGE=0: grass and leaves (the foliage mask) occlude nothing in GTAO
                                           // (the user: plants looked worse without their occlusion)
        float foliageBounce = 0.5f;        // CRYMT_GI_FOLIAGEBOUNCE: the bounce light on leaves times this (their occlusion
                                           // keeps CRYMT_GI_FOLIAGEGI); 0.5 with the bounce +50% overall = half of before
                                           // (the user, 2026-11-14)
        float foliageScatter = 0.8f;       // CRYMT_GI_FOLIAGESCATTER: the share of the light leaves stop that goes on among them
                                           // (0 .. 0.95): canopies and bushes in the shade less black (trees at dawn were black,
                                           // village 2026-11-25; 0: as before; 0.8 the user's pick 2026-11-26)
        float grassGi = 1.0f;              // CRYMT_GI_GRASSGI: the same for grass (marked apart by the z-prepass), which keeps
                                           // the engine's SSAO in place of GTAO (2026-11-10, the user: grass flat, too bright)
        float foliageGi = 1.5f;            // CRYMT_GI_FOLIAGEGI: the GI's occlusion and bounce on grass and leaves (the foliage
                                           // mask) times this (the user: more of the voxel GI on grass); 1 as everything else
        bool particlesGi = true;           // CRYMT_GI_PARTICLES=0 (key "-"): blended particles (smoke, dust) without the GI
        int vfog = 1;                      // CRYMT_VFOG: the GI in the engine's fog (RunVfog, the patched FogPass): 0 off, 1
                                           // on, 2 the volume made but zero (must give the engine's fog exactly: a check)
        float vfogGi = 1.0f;               // CRYMT_VFOG_GI: its strength (the particles' ambient share lost, times this)
        float vfogSun = 1.0f;              // CRYMT_VFOG_SUN: the sun's shadow maps in the fog (stage 2: its haze dark where the
                                           // cascades see shade, outdoors too); 0 off (stage 1: the voxels' sun indoors)
        float vfogHaze = 0.0f;             // CRYMT_VFOG_HAZE: the near air - the share of light a haze of its own takes over
                                           // its reach (0 none; the engine's fog near the camera is thin, the sun's shafts
                                           // hardly show without it; the user's panel row "Плотность воздуха вблизи")
        float vfogHazeReach = 60.0f;       // CRYMT_VFOG_HAZEREACH: its reach (m): full density to half of it, none at it
        int vfogSamples = 8;               // CRYMT_VFOG_SAMPLES: the sun's shadow samples per cell, 1 / 4 / 8 (one drew the
                                           // shadows' edges in the fog as steps of whole tiles: the user, Sponza 2026-11-15;
                                           // 8 by default, the user)
        float vfogOutdoor = 1.0f;          // CRYMT_VFOG_OUT: its darkening outdoors against indoors (the fog's own; the
                                           // particles' 200% made the path under palms too dark, the user 2026-11-14)
        int vfogVolumes = 1;               // CRYMT_VFOG_VOLUMES: volumetric GI & sun shadows in local FogVolumes (0 off, 1 on, 2 strong)
        int waterShadow = 1;               // CRYMT_WATER_SHADOW: sun shadows on water (0 off, 1 on, 2 strong)
        int waterFluid = 1;                // CRYMT_WATER_FLUID: interactive GPU ocean waves & foam (0 off, 1 on, 2 strong, 3..5 debug)
        float waterFluidStrength = 1.0f;   // CRYMT_WATER_FLUID_STRENGTH: normal ripple strength (percent 50..200 -> 0.5..2.0)
        float waterFluidFoam = 1.0f;       // CRYMT_WATER_FLUID_FOAM: dynamic wake/ripple foam (percent 0..200 -> 0.0..2.0)
        int waterFluidSurf = 2;            // CRYMT_WATERFLUID_SURF: shore surf / shoaling waves (0 off, 1 light, 2 normal, 3 strong)
        int waterFluidSea = 0;             // CRYMT_WATERFLUID_SEA: 0 auto (level OceanAnimation), 1 calm, 2 windy, 3 storm
        int waterFluidRange = 3;           // CRYMT_WATERFLUID_RANGE: sim window metres (0=32, 1=48, 2=64, 3=96, 4=128)
        float waterFluidVort = 1.0f;       // CRYMT_WATERFLUID_VORT: vorticity swirl scale (percent 0..200 -> 0.0..2.0)
        int waterFluidDamp = 1;            // CRYMT_WATERFLUID_DAMP: wave damping (0 long, 1 normal, 2 fast)
        bool waterFluidMesh = true;        // CRYMT_WATERFLUID_MESH: dense 448x640 radial ocean mesh (1 on, 0 off)
        int riverStyle = 1;                // CRYMT_RIVER_STYLE: 0 vanilla (author), 1 balanced (default), 2 ocean (turquoise)
        bool ssms = false;                 // CRYMT_SSMS: Screen Space Multiple Scattering (1 on, 0 off; default 0)
        float ssmsStrength = 0.75f;        // CRYMT_SSMS_STRENGTH: SSMS intensity (percent 10..200 -> 0.1..2.0)
        float ssmsRadius = 0.75f;          // CRYMT_SSMS_RADIUS: SSMS pyramid diffusion radius blend (percent 30..95 -> 0.3..0.95)
        float particleCell = 1.5f;         // CRYMT_GI_PARTICLECELL: their coarse occlusion volume's cell (m; 64 x 64 x 32 cells)
        float particleFineCell = 0.5f;     // CRYMT_GI_PARTICLEFINE: the fine one's (rooms' walls and ceilings)
        float particleOutdoor = 2.0f;      // CRYMT_GI_PARTICLEOUT: the darkening outdoors against indoors (key "=" 50 / 70 / 100 /
                                           // 150 / 200%; the user wanted more than 100%; thin particles keep more of their light)
        float particleMax = 0.85f;         // CRYMT_GI_PARTICLEMAX: at most this share of a particle's ambient goes
        float particleTint = 0.5f;         // CRYMT_GI_PARTICLETINT: their ambient takes this much of the voxels' light hue
        bool gtaoFoliageShade = true;      // CRYMT_GI_GTAOFOLIAGESHADE=0: GTAO at full strength also on foliage in the sun's
                                           // shadow (the user: there it was too strong; in sunlight fine): 0.2 there
        bool gtaoHistory = true;           // CRYMT_GI_GTAOHISTORY=0: none. Its own history (0.9): the slice turns move each frame and it
                                           // averages them, reprojected by the camera and the bent vegetation's move, 2x2 bilinear,
                                           // kept where its distance is among those around (the DLAA jitter's edges). Off until
                                           // 2026-11-26 (it swam: point samples, a fixed pattern); on: GTAO's own change a frame
                                           // 10 -> 4 / 255 in a still view, 11.5 -> 5.4 walking, the final picture's boiling at the
                                           // game's SSAO's (grass 9.10 -> 8.74, SSAO 8.76; village, the user's place)
        float gtaoHistoryWeight = 0.9f;    // ... the history's weight: CRYMT_GI_GTAOHISTORY=<under 1> or the AO page's
                                           // "Накопление GTAO" (the user, 2026-11-14: GTAO noisy on small objects and
                                           // leaves while moving; 0.9 swam)
    };
    static const GiSettings& GiBase() // the ini / environment values
    {
        static const GiSettings s = [] {
            GiSettings v;
            wchar_t text[32] = {};
            v.on = GetEnvironmentVariableW(L"CRYMT_GI", text, 32) && wcscmp(text, L"0") != 0;
            const auto read = [](const wchar_t* name, float& value) {
                wchar_t t[32] = {};
                if (GetEnvironmentVariableW(name, t, 32))
                    value = static_cast<float>(_wtof(t));
            };
            read(L"CRYMT_GI_TEMPORAL", v.temporal);
            read(L"CRYMT_GI_DISTANCE", v.maxDistance);
            read(L"CRYMT_GI_DEBUG", v.debug);
            v.upsample = !(GetEnvironmentVariableW(L"CRYMT_GI_UPSAMPLE", text, 32) && wcscmp(text, L"0") == 0);
            v.fixedNoise = GetEnvironmentVariableW(L"CRYMT_GI_FIXEDNOISE", text, 32) && wcscmp(text, L"0") != 0;
            v.nearest = GetEnvironmentVariableW(L"CRYMT_GI_NEAREST", text, 32) && wcscmp(text, L"0") != 0;
            v.narrowNormals = GetEnvironmentVariableW(L"CRYMT_GI_NARROWNORMALS", text, 32) && wcscmp(text, L"0") != 0;
            v.weaponGi = !(GetEnvironmentVariableW(L"CRYMT_GI_WEAPON", text, 32) && wcscmp(text, L"0") == 0);
            read(L"CRYMT_GI_OCCRANGE", v.occFar);
            read(L"CRYMT_GI_OCCSTRENGTH", v.occStrength);
            // The voxel cones are the GI; CRYMT_GI_VOXELS=0: no grid (no GI, to measure), 4 the grid without cones.
            const bool voxelVar = GetEnvironmentVariableW(L"CRYMT_GI_VOXELS", text, 32) != 0;
            v.voxels = voxelVar ? wcscmp(text, L"0") != 0 : v.on;
            v.voxelMix = !v.voxels ? 0.0f : voxelVar && _wtof(text) == 4 ? 4.0f : 1.0f;
            read(L"CRYMT_GI_VOXELSTRENGTH", v.voxelStrength);
            read(L"CRYMT_GI_VOXELREACH", v.voxelReach);
            read(L"CRYMT_GI_VOXELAO", v.voxelOcclusion);
            read(L"CRYMT_GI_VOXELSIZE", v.voxelSize);
            read(L"CRYMT_GI_VOXELVIEW", v.voxelView);
            v.voxels = v.voxels || v.voxelView > 0;
            const bool geometryVar = GetEnvironmentVariableW(L"CRYMT_GI_GEOMETRY", text, 32) != 0;
            v.geometry = v.voxels && !(geometryVar && wcscmp(text, L"0") == 0);
            v.geometryFoliage = v.geometry && geometryVar && wcscmp(text, L"2") == 0;
            v.geometryPersist = !(GetEnvironmentVariableW(L"CRYMT_GI_GEOMPERSIST", text, 32) && wcscmp(text, L"0") == 0);
            read(L"CRYMT_GI_FOLIAGE", v.foliageOpacity);
            v.opacityGeometry = !(GetEnvironmentVariableW(L"CRYMT_GI_OCCUPANCY", text, 32) && _wcsicmp(text, L"screen") == 0);
            v.materials = !(GetEnvironmentVariableW(L"CRYMT_GI_MATERIALS", text, 32) && wcscmp(text, L"0") == 0);
            read(L"CRYMT_GI_CONELIFT", v.coneLift);
            read(L"CRYMT_GI_CONESTART", v.coneStart);
            read(L"CRYMT_GI_NEAROCC", v.nearOcclusion);
            read(L"CRYMT_GI_SUNALBEDO", v.sunAlbedo);
            read(L"CRYMT_GI_SKYFILL", v.skyFill);
            {
                float steps = static_cast<float>(v.sunMarch);
                read(L"CRYMT_GI_SUNMARCH", steps);
                v.sunMarch = std::min(std::max(static_cast<int>(steps), 1), 128);
            }
            v.shadowGeometry = GetEnvironmentVariableW(L"CRYMT_GI_SHADOWGEOM", text, 32) && wcscmp(text, L"0") != 0;
            v.cubeGeometry = GetEnvironmentVariableW(L"CRYMT_GI_CUBEGEOM", text, 32) && wcscmp(text, L"0") != 0;
            v.cubeInject = GetEnvironmentVariableW(L"CRYMT_GI_CUBEINJECT", text, 32) && wcscmp(text, L"0") != 0;
            read(L"CRYMT_GI_LAMPS", v.lampLight);
            v.probeFast = !(GetEnvironmentVariableW(L"CRYMT_GI_PROBEFAST", text, 32) && wcscmp(text, L"0") == 0);
            v.skyOcclusion = GetEnvironmentVariableW(L"CRYMT_GI_SKYOCC", text, 32) && wcscmp(text, L"0") != 0;
            v.cellAxes = GetEnvironmentVariableW(L"CRYMT_GI_CELLAXES", text, 32) && wcscmp(text, L"0") != 0;
            v.farProbes = GetEnvironmentVariableW(L"CRYMT_GI_FARPROBES", text, 32) && wcscmp(text, L"0") != 0;
            v.pomOld = GetEnvironmentVariableW(L"CRYMT_POM_OLD", text, 32) && wcscmp(text, L"0") != 0;
            v.pbrLite = !(GetEnvironmentVariableW(L"CRYMT_PBRLITE", text, 32) && wcscmp(text, L"0") == 0);
            v.pbrEnv = !(GetEnvironmentVariableW(L"CRYMT_PBR_ENV", text, 32) && wcscmp(text, L"0") == 0);
            v.specShadow = !(GetEnvironmentVariableW(L"CRYMT_SPECSHADOW", text, 32) && wcscmp(text, L"0") == 0);
            v.envSun = !(GetEnvironmentVariableW(L"CRYMT_ENVSUN", text, 32) && wcscmp(text, L"0") == 0);
            v.pbrEnergy = !(GetEnvironmentVariableW(L"CRYMT_PBR_ENERGY", text, 32) && wcscmp(text, L"0") == 0);
            v.pbrSmith = !(GetEnvironmentVariableW(L"CRYMT_PBR_SMITH", text, 32) && wcscmp(text, L"0") == 0);
            v.pbrLightFresnel = !(GetEnvironmentVariableW(L"CRYMT_PBR_LIGHTFRESNEL", text, 32) && wcscmp(text, L"0") == 0);
            v.truePbr = !(GetEnvironmentVariableW(L"CRYMT_TRUEPBR", text, 32) && wcscmp(text, L"0") == 0);
            v.skinPbr = !(GetEnvironmentVariableW(L"CRYMT_SKINPBR", text, 32) && wcscmp(text, L"0") == 0);
            if (GetEnvironmentVariableW(L"CRYMT_SKIN_SSSS", text, 32))
                v.skinSsss = std::min(std::max(_wtoi(text), 0), 200);
            if (GetEnvironmentVariableW(L"CRYMT_PBR_ENV_STRENGTH", text, 32))
                v.envShape = std::min(std::max(_wtoi(text), 0), 100);
            if (GetEnvironmentVariableW(L"CRYMT_SUIT_ENV", text, 32))
            {
                const int m = _wtoi(text);
                v.suitEnv = m >= 32 ? 3 : m >= 16 ? 2 : m >= 8 ? 1 : 0;
            }
            v.lampTest = GetEnvironmentVariableW(L"CRYMT_GI_LAMPTEST", text, 32) && wcscmp(text, L"0") != 0;
            if (GetEnvironmentVariableW(L"CRYMT_GI_MIPOPACITY", text, 32))
                v.mipOpacity = _wtoi(text);
            read(L"CRYMT_GI_FLOOR", v.ambientFloor);
            read(L"CRYMT_GI_OUTDOOR", v.outdoorStrength);
            v.roofCells = GetEnvironmentVariableW(L"CRYMT_GI_ROOFCELLS", text, 32) && wcscmp(text, L"0") != 0;
            v.thinFix = !(GetEnvironmentVariableW(L"CRYMT_GI_THIN", text, 32) && wcscmp(text, L"0") == 0);
            v.roomLight = !(GetEnvironmentVariableW(L"CRYMT_GI_ROOMLIGHT", text, 32) && wcscmp(text, L"0") == 0);
            if (GetEnvironmentVariableW(L"CRYMT_GI_DIRLIGHT", text, 32))
                v.dirLight = std::min(std::max(_wtoi(text), 0), 2);
            if (GetEnvironmentVariableW(L"CRYMT_GI_PROBES", text, 32))
                v.probes = _wtoi(text) > 0 ? 2 : 0;
            read(L"CRYMT_GI_PROBESTRENGTH", v.probeStrength);
            v.probeVisibility = !(GetEnvironmentVariableW(L"CRYMT_GI_PROBEVIS", text, 32) && wcscmp(text, L"0") == 0);
            v.replaceSsao = !(GetEnvironmentVariableW(L"CRYMT_GI_SSAO", text, 32) && wcscmp(text, L"0") != 0);
            read(L"CRYMT_GI_GTAO", v.gtao);
            read(L"CRYMT_GI_GTAORADIUS", v.gtaoRadius);
            read(L"CRYMT_GI_GTAO1PRADIUS", v.gtao1pRadius);
            v.contactShadows = !(GetEnvironmentVariableW(L"CRYMT_CONTACTSHADOWS", text, 32) && wcscmp(text, L"0") == 0);
            read(L"CRYMT_CONTACTLENGTH", v.contactLength);
            v.contactFoliage = !(GetEnvironmentVariableW(L"CRYMT_CONTACTFOLIAGE", text, 32) && wcscmp(text, L"0") == 0);
            v.sss = !(GetEnvironmentVariableW(L"CRYMT_SSS", text, 32) && wcscmp(text, L"0") == 0);
            if (GetEnvironmentVariableW(L"CRYMT_SSS_SAMPLES", text, 32))
                v.sssSamples = std::min(std::max(_wtoi(text), 16), 256);
            read(L"CRYMT_SSS_THICKNESS", v.sssThickness);
            read(L"CRYMT_SSS_CONTRAST", v.sssContrast);
            read(L"CRYMT_SSS_EDGE", v.sssEdge);
            read(L"CRYMT_SSS_REACH", v.sssReach);
            read(L"CRYMT_SSS_NEAR", v.sssNear);
            read(L"CRYMT_SSS_FACET", v.sssFacet);
            if (GetEnvironmentVariableW(L"CRYMT_GI_LEAFAO", text, 32))
                v.leafAo = std::min(std::max(_wtoi(text), 0), 3);
            if (GetEnvironmentVariableW(L"CRYMT_GI_GRASSAO", text, 32))
            {
                const int g = _wtoi(text);
                v.grassOcclusion = g == 1 ? 100 : std::min(std::max(g, 0), 100);
            }
            if (GetEnvironmentVariableW(L"CRYMT_GI_LEAFSHADE", text, 32))
                v.leafShade = std::min(std::max(_wtoi(text), 0), 100);
            if (GetEnvironmentVariableW(L"CRYMT_GI_LEAFFAR", text, 32))
                v.leafFar = std::min(std::max(_wtoi(text), 0), 100);
            if (GetEnvironmentVariableW(L"CRYMT_GI_GTAOFARFROM", text, 32))
                v.gtaoFarFrom = std::min(std::max(_wtoi(text), 0), 255);
            if (GetEnvironmentVariableW(L"CRYMT_GI_LEAFBOOST", text, 32))
                v.leafBoost = std::min(std::max(_wtoi(text), 0), 250);
            if (GetEnvironmentVariableW(L"CRYMT_GI_LEAFCROWN", text, 32))
                v.leafCrown = std::min(std::max(_wtoi(text), 0), 31);
            if (GetEnvironmentVariableW(L"CRYMT_GI_GTAOFARSTR", text, 32))
                v.gtaoFarStrength = std::min(std::max(_wtoi(text), 0), 100);
            read(L"CRYMT_SSS_WEAPONTHICK", v.sssWeaponThickness);
            read(L"CRYMT_SSS_FACETFIRST", v.sssFacetFirst);
            if (GetEnvironmentVariableW(L"CRYMT_SSS_OLDNEAR", text, 32))
                v.sssOldNear = std::min(std::max(_wtoi(text), 0), 3);
            if (GetEnvironmentVariableW(L"CRYMT_SSS_NEARCS", text, 32))
                v.nearCs = std::min(std::max(_wtoi(text), 0), 2);
            if (GetEnvironmentVariableW(L"CRYMT_SSS_NEARCS_STR", text, 32))
                v.nearCsStr = std::min(std::max(_wtoi(text), 20), 200);
            if (GetEnvironmentVariableW(L"CRYMT_SSS_NEARCS_RAD", text, 32))
                v.nearCsRad = std::min(std::max(_wtoi(text), 40), 200);
            if (GetEnvironmentVariableW(L"CRYMT_MICROSHADOW", text, 32))
                v.microShadow = std::min(std::max(_wtoi(text), 0), 3);
            v.sssFoliage = !(GetEnvironmentVariableW(L"CRYMT_SSS_FOLIAGE", text, 32) && wcscmp(text, L"0") == 0);
            v.rainPuddles = GetEnvironmentVariableW(L"CRYMT_RAIN_PUDDLES", text, 32) && wcscmp(text, L"0") != 0;
            v.rainForce = GetEnvironmentVariableW(L"CRYMT_RAIN_FORCE", text, 32) && wcscmp(text, L"0") != 0;
            v.localCs = !(GetEnvironmentVariableW(L"CRYMT_NEARCS_LIGHTS", text, 32) && wcscmp(text, L"0") == 0);
            v.deband = !(GetEnvironmentVariableW(L"CRYMT_DEBAND", text, 32) && wcscmp(text, L"0") == 0);
            v.floraVar = !(GetEnvironmentVariableW(L"CRYMT_FLORA_VAR", text, 32) && wcscmp(text, L"0") == 0);
            v.floraWet = !(GetEnvironmentVariableW(L"CRYMT_FLORA_WET", text, 32) && wcscmp(text, L"0") == 0);
            v.visorRain = GetEnvironmentVariableW(L"CRYMT_VISOR_RAIN", text, 32) && wcscmp(text, L"0") != 0;
            v.weaponDof = GetEnvironmentVariableW(L"CRYMT_WEAPON_DOF", text, 32) && wcscmp(text, L"0") != 0;
            if (GetEnvironmentVariableW(L"CRYMT_GI_LEAFLOOSE", text, 32))
                v.leafLoose = std::min(std::max(_wtoi(text), 0), 15);
            if (GetEnvironmentVariableW(L"CRYMT_GI_LEAFTEMPORAL", text, 32))
                v.leafTemporal = std::min(std::max(_wtoi(text), 0), 99);
            if (GetEnvironmentVariableW(L"CRYMT_GI_GTAOLEAFLOOSE", text, 32))
                v.gtaoLeafLoose = std::min(std::max(_wtoi(text), 0), 15);
            if (GetEnvironmentVariableW(L"CRYMT_GI_BAKED", text, 32))
            {
                _wcslwr_s(text);
                v.bakedOff = wcscmp(text, L"0") == 0 ? 30 : wcscmp(text, L"engine") == 0 ? 0
                                                     : (wcsstr(text, L"ram") ? 2 : 0) | (wcsstr(text, L"sky") ? 4 : 0) | (wcsstr(text, L"terrainao") ? 8 : 0) |
                                                           (wcsstr(text, L"vertex") ? 16 : 0);
            }
            read(L"CRYMT_GI_TERRAINAONEAR", v.terrainAoNear);
            v.gtaoFull = GetEnvironmentVariableW(L"CRYMT_GI_GTAOFULL", text, 32) && wcscmp(text, L"0") != 0;
            if (GetEnvironmentVariableW(L"CRYMT_GI_GTAOHISTORY", text, 32))
                v.gtaoHistory = wcscmp(text, L"0") != 0;
            if (v.gtaoHistory && GetEnvironmentVariableW(L"CRYMT_GI_GTAOHISTORY", text, 32))
            {
                const float w = static_cast<float>(_wtof(text));
                v.gtaoHistoryWeight = w > 0.0f && w < 1.0f ? w : 0.9f; // "1": the old 0.9
            }
            v.gtaoNoFoliage = GetEnvironmentVariableW(L"CRYMT_GI_GTAOFOLIAGE", text, 32) && wcscmp(text, L"0") == 0;
            read(L"CRYMT_GI_FOLIAGEGI", v.foliageGi);
            read(L"CRYMT_GI_FOLIAGEBOUNCE", v.foliageBounce);
            read(L"CRYMT_GI_FOLIAGESCATTER", v.foliageScatter);
            read(L"CRYMT_GI_GRASSGI", v.grassGi);
            v.particlesGi = !(GetEnvironmentVariableW(L"CRYMT_GI_PARTICLES", text, 32) && wcscmp(text, L"0") == 0);
            if (GetEnvironmentVariableW(L"CRYMT_VFOG", text, 32))
                v.vfog = std::min(std::max(_wtoi(text), 0), 2);
            read(L"CRYMT_VFOG_GI", v.vfogGi);
            v.vfogGi = std::min(std::max(v.vfogGi, 0.0f), 3.0f);
            read(L"CRYMT_VFOG_SUN", v.vfogSun);
            v.vfogSun = std::min(std::max(v.vfogSun, 0.0f), 1.0f);
            read(L"CRYMT_VFOG_HAZE", v.vfogHaze);
            v.vfogHaze = std::min(std::max(v.vfogHaze, 0.0f), 0.9f);
            if (GetEnvironmentVariableW(L"CRYMT_VFOG_SAMPLES", text, 32))
                v.vfogSamples = _wtoi(text) >= 8 ? 8 : _wtoi(text) >= 4 ? 4 : 1;
            read(L"CRYMT_VFOG_HAZEREACH", v.vfogHazeReach);
            v.vfogHazeReach = std::min(std::max(v.vfogHazeReach, 5.0f), 128.0f);
            read(L"CRYMT_VFOG_OUT", v.vfogOutdoor);
            v.vfogOutdoor = std::min(std::max(v.vfogOutdoor, 0.0f), 3.0f);
            if (GetEnvironmentVariableW(L"CRYMT_VFOG_VOLUMES", text, 32))
                v.vfogVolumes = std::min(std::max(_wtoi(text), 0), 2);
            if (GetEnvironmentVariableW(L"CRYMT_WATER_SHADOW", text, 32))
                v.waterShadow = std::min(std::max(_wtoi(text), 0), 2);
            if (GetEnvironmentVariableW(L"CRYMT_WATER_FLUID", text, 32))
                v.waterFluid = std::min(std::max(_wtoi(text), 0), 5);
            if (GetEnvironmentVariableW(L"CRYMT_WATER_FLUID_STRENGTH", text, 32))
                v.waterFluidStrength = std::min(std::max(_wtof(text), 50.0), 200.0) / 100.0;
            if (GetEnvironmentVariableW(L"CRYMT_WATER_FLUID_FOAM", text, 32))
                v.waterFluidFoam = std::min(std::max(_wtof(text), 0.0), 200.0) / 100.0;
            if (GetEnvironmentVariableW(L"CRYMT_WATERFLUID_SURF", text, 32))
                v.waterFluidSurf = std::min(std::max(_wtoi(text), 0), 3);
            if (GetEnvironmentVariableW(L"CRYMT_WATERFLUID_SEA", text, 32))
                v.waterFluidSea = std::min(std::max(_wtoi(text), 0), 3);
            if (GetEnvironmentVariableW(L"CRYMT_WATERFLUID_RANGE", text, 32))
                v.waterFluidRange = std::min(std::max(_wtoi(text), 0), 4);
            if (GetEnvironmentVariableW(L"CRYMT_WATERFLUID_VORT", text, 32))
                v.waterFluidVort = std::min(std::max(_wtof(text), 0.0), 200.0) / 100.0;
            if (GetEnvironmentVariableW(L"CRYMT_WATERFLUID_DAMP", text, 32))
                v.waterFluidDamp = std::min(std::max(_wtoi(text), 0), 2);
            if (GetEnvironmentVariableW(L"CRYMT_WATERFLUID_MESH", text, 32))
                v.waterFluidMesh = _wtoi(text) != 0;
            if (GetEnvironmentVariableW(L"CRYMT_RIVER_STYLE", text, 32))
                v.riverStyle = std::min(std::max(_wtoi(text), 0), 2);
            if (GetEnvironmentVariableW(L"CRYMT_SSMS", text, 32))
                v.ssms = _wtoi(text) != 0;
            if (GetEnvironmentVariableW(L"CRYMT_SSMS_STRENGTH", text, 32))
                v.ssmsStrength = std::min(std::max(_wtof(text), 10.0), 200.0) / 100.0;
            if (GetEnvironmentVariableW(L"CRYMT_SSMS_RADIUS", text, 32))
                v.ssmsRadius = std::min(std::max(_wtof(text), 30.0), 95.0) / 100.0;
            read(L"CRYMT_GI_PARTICLECELL", v.particleCell);
            v.particleCell = v.particleCell > 0.25f ? v.particleCell : 1.5f;
            read(L"CRYMT_GI_PARTICLEFINE", v.particleFineCell);
            v.particleFineCell = v.particleFineCell > 0.1f ? v.particleFineCell : 0.5f;
            read(L"CRYMT_GI_PARTICLEOUT", v.particleOutdoor);
            read(L"CRYMT_GI_PARTICLEMAX", v.particleMax);
            read(L"CRYMT_GI_PARTICLETINT", v.particleTint);
            v.gtaoFoliageShade = !(GetEnvironmentVariableW(L"CRYMT_GI_GTAOFOLIAGESHADE", text, 32) && wcscmp(text, L"0") == 0);
            v.voxelSize = v.voxelSize > 0.05f ? v.voxelSize : 0.25f;
            return v;
        }();
        return s;
    }

    // The live values: the ini's, with the GI test keys' switches applied at present (stream thread, as every reader).
    static GiSettings& Gi()
    {
        static GiSettings live = GiBase();
        return live;
    }

    // The contact shadows' mode as the ini says: 0 off, 1 the old ones, 2 Bend's screen-space shadows.
    static int BaseContact()
    {
        const GiSettings& b = GiBase();
        return b.contactShadows ? (b.sss ? 2 : 1) : 0;
    }

    int m_giResetSerial = 0; // the last crymt_gictl change seen (GiApplyControl: the history starts over)

    void GiApplyControl()
    {
        static const bool fixCopiesEnv = [] { // CRYMT_DLSS_FIXCOPIES=0: off from the start (key "]")
            wchar_t text[8] = {};
            if (GetEnvironmentVariableW(L"CRYMT_DLSS_FIXCOPIES", text, 8) && wcscmp(text, L"0") == 0)
                g_giControl.fixCopies = 0;
            return true;
        }();
        (void)fixCopiesEnv;
        if (!g_giControl.active)
            return;
        const GiSettings& b = GiBase();
        GiSettings& g = Gi();
        const float occlusion = g_giControl.occlusionScale, bounce = g_giControl.bounceScale;
        const bool wasOn = g.on;
        if (g_giControl.resetSerial != m_giResetSerial)
        {
            m_giResetSerial = g_giControl.resetSerial;
            m_giReset = true;
            m_paramsFrame = ~0ull;
        }
        g.on = b.on && g_giControl.enabled;
        if (g.on && !wasOn)
        {
            m_giReset = true; // the history is from before
            m_giFullZeroed = false;
            m_paramsFrame = ~0ull;
        }
        if (wasOn && !g.on && !m_giSrv)
        {
            m_giCpu = {}; // shaders see the placeholder until GI turns back on
            m_giFullZeroed = false;
            m_paramsFrame = ~0ull;
            m_paramsTruePbr = false;
        }
        g.occStrength = b.occStrength * occlusion; // Num4 / Num7: where there is cover above (Strengthen), not everywhere
        g.voxelStrength = b.voxelStrength * bounce;
        g.probeStrength = b.probeStrength * bounce; // GI v2 too (the user liked Sponza's strong bounce)
        g.voxels = b.on; // the grid keeps up, so the cones and the view switch on at once
        g.voxelMix = b.voxelMix == 4 ? 4.0f : 1.0f; // the cones (as the grid, they keep up with GI on)
        g.weaponGi = b.weaponGi && g_giControl.weapon;
        g.voxelView = static_cast<float>(g_giControl.view.load());
        // Num3: the voxel geometry with the near occlusion cones; off gives the ini's settings exactly.
        if (g_giControl.geometry < 0)
            g_giControl.geometry = b.geometry ? (b.geometryFoliage ? 2 : 1) : 0;
        const int geometry = g_giControl.geometry;
        g.geometry = b.voxels && geometry > 0;
        g.geometryFoliage = geometry == 2;
        g.nearOcclusion = geometry > 0 ? (b.nearOcclusion > 0 ? b.nearOcclusion : 1.0f) : 0.0f;
        if (g_giControl.foliageOpacity > 0)
            g.foliageOpacity = std::min(std::max(g_giControl.foliageOpacity / 100.0f, 0.05f), 1.0f);
        else
            g.foliageOpacity = b.foliageOpacity;
        // Voxels page Num0: where the cells' opacity comes from.
        if (g_giControl.voxOpacity < 0)
            g_giControl.voxOpacity = b.opacityGeometry ? 1 : 0;
        g.opacityGeometry = g_giControl.voxOpacity == 1 && g.geometry;
        // Voxels page Num1: unchanged objects every 4th frame or every frame.
        // PgDn: GTAO in place of the engine's SSAO, or the SSAO; Home: contact shadows.
        if (g_giControl.gtao < 0)
            g_giControl.gtao = b.replaceSsao ? 1 : 0;
        g.replaceSsao = g_giControl.gtao > 0;
        if (g_giControl.contact < 0)
            g_giControl.contact = BaseContact();
        g.contactShadows = g_giControl.contact > 0;
        g.sss = g_giControl.contact == 2;
        g.sssReach = g_giControl.sssReach > 0 ? static_cast<float>(g_giControl.sssReach) : b.sssReach;
        g.sssWeaponThickness = g_giControl.sssWeapon >= 0 && g_giControl.sssWeapon < 5 ? kSssWeaponThick[g_giControl.sssWeapon] : b.sssWeaponThickness;
        g.terrainAoNear = g_giControl.giNear >= 0 && g_giControl.giNear < 4 ? static_cast<float>(kGiNears[g_giControl.giNear]) : b.terrainAoNear;
        g.dirLight = g_giControl.dirLight >= 0 ? std::min(g_giControl.dirLight.load(), 2) : b.dirLight;
        g.probes = g_giControl.probes >= 0 ? (g_giControl.probes.load() > 0 ? 2 : 0) : b.probes;
        g.probeFast = g_giControl.probeFast >= 0 ? g_giControl.probeFast != 0 : b.probeFast;
        g.farProbes = g_giControl.farProbes >= 0 ? g_giControl.farProbes != 0 : b.farProbes;
        g.skyOcclusion = g_giControl.skyOcc >= 0 ? g_giControl.skyOcc != 0 : b.skyOcclusion;
        g.cellAxes = g_giControl.cellAxes >= 0 ? g_giControl.cellAxes != 0 : b.cellAxes;
        g.pomOld = g_giControl.pomOld >= 0 ? g_giControl.pomOld != 0 : b.pomOld;
        g.pbrLite = g_giControl.pbrLite >= 0 ? g_giControl.pbrLite != 0 : b.pbrLite;
        g.pbrEnv = g_giControl.pbrEnv >= 0 ? g_giControl.pbrEnv != 0 : b.pbrEnv;
        g.specShadow = g_giControl.specShadow >= 0 ? g_giControl.specShadow != 0 : b.specShadow;
        g.envSun = g_giControl.envSun >= 0 ? g_giControl.envSun != 0 : b.envSun;
        g.pbrEnergy = g_giControl.pbrEnergy >= 0 ? g_giControl.pbrEnergy != 0 : b.pbrEnergy;
        g.pbrSmith = g_giControl.pbrSmith >= 0 ? g_giControl.pbrSmith != 0 : b.pbrSmith;
        g.pbrLightFresnel = g_giControl.pbrLightFresnel >= 0 ? g_giControl.pbrLightFresnel != 0 : b.pbrLightFresnel;
        g.truePbr = g_giControl.truePbr >= 0 ? g_giControl.truePbr != 0 : b.truePbr;
        g.skinPbr = g_giControl.skinPbr >= 0 ? g_giControl.skinPbr != 0 : b.skinPbr;
        g.skinSsss = g_giControl.skinSsss >= 0 ? std::min(std::max(g_giControl.skinSsss.load(), 0), 200) : b.skinSsss;
        g.envShape = g_giControl.envShape >= 0 ? g_giControl.envShape.load() : b.envShape;
        g.suitEnv = g_giControl.suitEnv >= 0 ? std::min(g_giControl.suitEnv.load(), 3) : b.suitEnv;
        g.gtaoFull = g_giControl.gtaoFull >= 0 ? g_giControl.gtaoFull != 0 : b.gtaoFull;
        if (g_giControl.gtaoHistory >= 0) // the AO page's "Накопление GTAO": off, 0.5, 0.7, 0.9
        {
            static constexpr float kWeights[5] = {0.0f, 0.5f, 0.7f, 0.9f, 0.95f};
            const int i = std::min(g_giControl.gtaoHistory.load(), 4);
            g.gtaoHistory = i > 0;
            g.gtaoHistoryWeight = i > 0 ? kWeights[i] : b.gtaoHistoryWeight;
        }
        if (g_giControl.particles < 0)
            g_giControl.particles = b.particlesGi ? 1 : 0;
        g.particlesGi = g_giControl.particles > 0;
        if (g_giControl.vfog < 0)
            g_giControl.vfog = b.vfog;
        g.vfog = std::min(g_giControl.vfog.load(), 2);
        g.vfogGi = g_giControl.vfogGi >= 0 ? g_giControl.vfogGi / 100.0f : b.vfogGi;
        g.vfogOutdoor = g_giControl.vfogOut >= 0 ? g_giControl.vfogOut / 100.0f : b.vfogOutdoor;
        g.vfogSun = g_giControl.vfogSun >= 0 ? std::min(g_giControl.vfogSun / 100.0f, 1.0f) : b.vfogSun;
        g.vfogHaze = g_giControl.vfogHaze >= 0 ? std::min(g_giControl.vfogHaze / 100.0f, 0.9f) : b.vfogHaze;
        g.vfogSamples = g_giControl.vfogSamples >= 0 ? (g_giControl.vfogSamples >= 8 ? 8 : g_giControl.vfogSamples >= 4 ? 4 : 1) : b.vfogSamples;
        g.vfogVolumes = g_giControl.vfogVolumes >= 0 ? std::min(std::max(g_giControl.vfogVolumes.load(), 0), 2) : b.vfogVolumes;
        g.waterShadow = g_giControl.waterShadow >= 0 ? std::min(std::max(g_giControl.waterShadow.load(), 0), 2) : b.waterShadow;
        g.waterFluid = g_giControl.waterFluid >= 0 ? std::min(std::max(g_giControl.waterFluid.load(), 0), 5) : b.waterFluid;
        g.waterFluidStrength = g_giControl.waterFluidStrength >= 0 ? std::min(std::max(g_giControl.waterFluidStrength / 100.0f, 0.5f), 2.0f) : b.waterFluidStrength;
        g.waterFluidFoam = g_giControl.waterFluidFoam >= 0 ? std::min(std::max(g_giControl.waterFluidFoam / 100.0f, 0.0f), 2.0f) : b.waterFluidFoam;
        g.waterFluidSurf = g_giControl.waterFluidSurf >= 0 ? std::min(std::max(g_giControl.waterFluidSurf.load(), 0), 3) : b.waterFluidSurf;
        g.waterFluidSea = g_giControl.waterFluidSea >= 0 ? std::min(std::max(g_giControl.waterFluidSea.load(), 0), 3) : b.waterFluidSea;
        g.waterFluidRange = g_giControl.waterFluidRange >= 0 ? std::min(std::max(g_giControl.waterFluidRange.load(), 0), 4) : b.waterFluidRange;
        g.waterFluidVort = g_giControl.waterFluidVort >= 0 ? std::min(std::max(g_giControl.waterFluidVort / 100.0f, 0.0f), 2.0f) : b.waterFluidVort;
        g.waterFluidDamp = g_giControl.waterFluidDamp >= 0 ? std::min(std::max(g_giControl.waterFluidDamp.load(), 0), 2) : b.waterFluidDamp;
        g.waterFluidMesh = g_giControl.waterFluidMesh >= 0 ? (g_giControl.waterFluidMesh != 0) : b.waterFluidMesh;
        g.riverStyle = g_giControl.riverStyle >= 0 ? std::min(std::max(g_giControl.riverStyle.load(), 0), 2) : b.riverStyle;
        g.ssms = g_giControl.ssms >= 0 ? g_giControl.ssms != 0 : b.ssms;
        g.ssmsStrength = g_giControl.ssmsStrength >= 0 ? std::min(std::max(g_giControl.ssmsStrength / 100.0f, 0.1f), 2.0f) : b.ssmsStrength;
        g.ssmsRadius = g_giControl.ssmsRadius >= 0 ? std::min(std::max(g_giControl.ssmsRadius / 100.0f, 0.3f), 0.95f) : b.ssmsRadius;
        if (g_giControl.particleOut < 0)
            g_giControl.particleOut = static_cast<int>(b.particleOutdoor * 100.0f + 0.5f);
        g.particleOutdoor = g_giControl.particleOut / 100.0f;
        if (g_giControl.bakedOff < 0)
            g_giControl.bakedOff = b.bakedOff;
        g.bakedOff = g_giControl.bakedOff & 30;
    }

    // A null state is D3D10's default rasterizer: solid. The editor's wireframe views share the main renderer and the
    // scene's targets; they must not become the GI's source nor run its pass (GetMainViewport.patch, 2026-11-14).
    bool GiSolidFill() const { return !m_raster || m_raster->desc.FillMode == D3D10_FILL_SOLID; }

    // The finished scene kept for the SSR's previous frame (the water's and the materials') where the GI, whose copy it is
    // otherwise, is off.
    void SceneCopyDone(const DlssSceneInfo* info, TextureCore* colorOverride = nullptr, TextureCore* depthOverride = nullptr)
    {
        TextureCore* color = colorOverride ? colorOverride : (m_rtv[0] && m_rtv[0]->info && !m_rtv[0]->info->buffer ? static_cast<TextureCore*>(m_rtv[0]->info) : nullptr);
        if (!WaterSsrOn() || !GiSolidFill() || !info || !info->valid || !color)
            return;
        if (!color->res || color->samples != 1 || color->format != DXGI_FORMAT_R16G16B16A16_FLOAT)
            return;
        if (!m_sceneCopy || m_sceneCopyW != color->width || m_sceneCopyH != color->height || m_sceneCopyFormat != color->format)
        {
            ClearSsrPrev(m_sceneCopy);
            m_sceneCopyFrame = ~0ull;
            DeferRelease(m_sceneCopy);
            m_sceneCopy = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = color->width;
            d.Height = color->height;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = color->format;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSrvState, nullptr, __uuidof(ID3D12Resource),
                                                      reinterpret_cast<void**>(&m_sceneCopy))))
            {
                m_sceneCopy = nullptr;
                return;
            }
            if (!m_sceneCopyUav.ptr)
                m_sceneCopyUav = g_srvCpu.Alloc();
            g.dev->CreateUnorderedAccessView(m_sceneCopy, nullptr, nullptr, m_sceneCopyUav);
            m_sceneCopyW = color->width;
            m_sceneCopyH = color->height;
            m_sceneCopyFormat = color->format;
            Log("SSR without the GI: the previous frame's scene %ux%u", m_sceneCopyW, m_sceneCopyH);
        }
        TextureCore* depth = depthOverride ? depthOverride : (m_dsv ? static_cast<TextureCore*>(m_dsv->info) : nullptr);
        if (!CopySceneMasked(color, depth, m_sceneCopy, m_sceneCopyUav, color->width, color->height))
        {
            Require(color, D3D12_RESOURCE_STATE_COPY_SOURCE);
            m_barriers.push_back(Transition(m_sceneCopy, kSrvState, D3D12_RESOURCE_STATE_COPY_DEST));
            FlushBarriers();
            m_list->CopyResource(m_sceneCopy, color->res);
            m_barriers.push_back(Transition(m_sceneCopy, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState));
        }
        m_sceneCopyFrame = m_frame;
    }

    void GiSceneDone(const DlssSceneInfo* info, TextureCore* colorOverride = nullptr, TextureCore* depthOverride = nullptr)
    {
        if (!Gi().on)
            SceneCopyDone(info, colorOverride, depthOverride);
        TextureCore* color = colorOverride ? colorOverride : (m_rtv[0] && m_rtv[0]->info && !m_rtv[0]->info->buffer ? static_cast<TextureCore*>(m_rtv[0]->info) : nullptr);
        TextureCore* depth = depthOverride ? depthOverride : (m_dsv && m_dsv->info && !m_dsv->info->buffer ? static_cast<TextureCore*>(m_dsv->info) : nullptr);
        if (!Gi().on || !GiSolidFill() || !info || !info->valid || !color || !depth)
            return;
        if (::CryMTIsEditor() && g_screenWidth.load() >= 640 && g_screenHeight.load() >= 360 &&
            (color->width < 640 || color->height < 360))
            return;
        if (depth->width < color->width || depth->height < color->height || color->samples != 1 || depth->samples != 1 ||
            !EnsureGi(color->width, color->height, color->format))
            return;
        m_giSceneDepth = depth;
        memcpy(m_giSun, info->sun, sizeof(m_giSun));
        memcpy(m_giLamps, info->lamps, sizeof(m_giLamps));
        m_giLampCount = std::min<uint32_t>(info->lampCount, kGiLamps);
        memcpy(m_giVisAreas, info->visAreas, sizeof(m_giVisAreas));
        m_giVisAreaCount = std::min<uint32_t>(info->visAreaCount, 16);
        if (color != m_giSceneColor)
        {
            m_giSceneColorPrev = m_giSceneColor;
            m_giSceneColor = color;
        }
        if (!m_giColorHasUav || !CopySceneMasked(color, depth, m_giColor, m_giColorUav, color->width, color->height))
        {
            Require(color, D3D12_RESOURCE_STATE_COPY_SOURCE);
            m_barriers.push_back(Transition(m_giColor, kSrvState, D3D12_RESOURCE_STATE_COPY_DEST));
            FlushBarriers();
            m_list->CopyResource(m_giColor, color->res);
            m_barriers.push_back(Transition(m_giColor, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState));
        }
        m_giColorFrame = m_frame;
        m_giFrame++;
    }
