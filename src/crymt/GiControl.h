#pragma once
#include <atomic>

// Live switches for testing and videos (CRYMT_GI_KEYS=1, the launcher's in-game keys): CryMT.cpp reads the numpad on
// main and passes it to the panel (D3D12Backend.cpp, Device::PanelKey and its item table), which writes these; the
// D3D12 back end applies them at present (scales on top of the ini values) and draws the panel. A -1 below means "as the
// ini / environment says" until the panel or the back end sets it.

// Anti-aliasing modes (GiControl::aa; D3D12 back end): none, SMAA 1x, the game's edge blur (r_UseEdgeAA 1), both, DLAA
// (only where DLSS started), FSR native AA (Fsr.cpp, where its DLLs load; FSR 4 on AMD cards the API runs it on), SMAA
// T2x (two jittered subsamples, d3d12/smaa.inc), CryMT's TAA (d3d12/taa.inc), and the debug views: SMAA's edges over a
// darkened frame, SMAA on the left half only, TAA's history use. The camera jitter runs only in the temporal modes.
enum AaMode
{
    kAaOff,
    kAaSmaa,
    kAaEdge,
    kAaSmaaEdge,
    kAaDlaa,
    kAaFsr,
    kAaSmaaT2x,
    kAaTaa,
    kAaSmaaEdgesView,
    kAaSmaaSplit,
    kAaTaaDebug,
    kAaModes
};
inline bool AaSmaa(int mode)
{
    return mode == kAaSmaa || mode == kAaSmaaEdge || mode == kAaSmaaT2x || mode == kAaSmaaEdgesView || mode == kAaSmaaSplit;
}
inline bool AaTemporal(int mode)
{
    return mode == kAaDlaa || mode == kAaFsr || mode == kAaSmaaT2x || mode == kAaTaa || mode == kAaTaaDebug;
}
inline bool AaEdge(int mode)
{
    return mode == kAaEdge || mode == kAaSmaaEdge;
}

// Vegetation's AO (CRYMT_GI_LEAFAO, the panel's "Затенение растительности"): 0 GTAO weakened on leaves (grass the engine's SSAO),
// 1 the engine's SSAO on leaves and grass, 2 GTAO in full on leaves (grass the SSAO), 3 GTAO alone: grass too, the engine's SSAO
// off (r_SSAO 0, 0.25 ms; the user 2026-11-26: as the original or better without paying for both).
constexpr int kLeafAoDefault = 3;

constexpr int kEnvPoolSlots = 6; // slot 0 = global outdoor probe, slots 1..5 = VisArea room LRU cache

struct EnvPoolSlotMeta
{
    float probeRelCam[3]; // fixed probe capture world pos minus this frame's cam
    float kind;           // 0 = invalid/not ready, 1 = outdoor (slot 0), 2 = room (slots 1..5)
    float boxRelCam[3];   // OBB center minus this frame's cam
    float yaw;            // canonical yaw in radians
    float halfExt[3];     // OBB half extents hx, hy, hz
    float volume;         // hx * hy * hz (smallest enclosing room wins)
};

struct EnvPoolPacket
{
    float fwdBox[12]; // [0] strength, [1] yaw, [2..4] halfExt, [5..7] boxCenter-cam, [8..10] probePos-cam, [11] hasProbeC (1/0)
    int activeFwdSlot; // 0..5: slot copied to 1-cube m_ldrCube/m_ldrCubeOwn for fragLib
    int envPoolOn;     // 0 or 1
    int envContactOn;  // 0 or 1
    int envRoomGiOn;   // 0 or 1
    EnvPoolSlotMeta slots[kEnvPoolSlots];
};

struct EnvCubeDrawInfo
{
    int slot;
    int face;
    bool fresh;
    bool isRoom;
    bool envRoomGiOn;
    uint32_t slotGen;
    float probeWorldPos[3];
};

bool CryMTEnvBox(uint32_t seq, EnvPoolPacket* out);
bool CryMTEnvCubeDrawInfo(uint32_t seq, EnvCubeDrawInfo* out);

struct GiControl
{
    std::atomic<bool> active{false};
    std::atomic<bool> enabled{true}, panel{true}, fastTime{false};
    std::atomic<bool> weapon{true};     // GI on the first-person view (weapon, hands, held objects)
    std::atomic<int> view{0}; // voxel debug view: 0 off, 1 wire, 2 solid
    std::atomic<int> memCheck{1};  // replayed draws' memory looked at (d3d12/memcheck.inc): 0 none, 1 every 8th draw, 2 all
    std::atomic<int> geometry{-1}; // voxel geometry: 0 off, 1 on, 2 with foliage as partly open
    std::atomic<int> voxCull{-1};  // voxel replays of objects outside a level's cells left out: 0 no, 1 yes; -1 CRYMT_GI_VOXCULL (on)
    std::atomic<int> submitDraws{-1}; // draws a command list (0 automatic: ~16 lists a frame); -1 CRYMT_SUBMITDRAWS (automatic)
    std::atomic<int> gtao{-1};     // GTAO in place of the engine's SSAO 1, the SSAO 0
    std::atomic<int> gtaoFar{-1};  // GTAO's radius grows by itself every this many metres, 0 not; -1 as CRYMT_GI_GTAOFAR
    std::atomic<int> leafAo{-1}, grassAo{-1}, gtaoFarStrength{-1}, leafShade{-1}, leafFar{-1}, gtaoFarFrom{-1}, leafBoost{-1}, leafCrown{-1}; // GTAO on leaves 0..3, grass as an occluder %, far strength %; -1 as set
    std::atomic<int> gtaoFull{-1};    // GTAO at full size 1 / half 0 (crymt_gictl gtaofull); -1 as set
    std::atomic<int> giLeafLoose{-1};    // the GI filter among leaves: their distances' tolerance x this (0 as for all); -1 as set
    std::atomic<int> giLeafTemporal{-1}; // the GI filter's history weight on leaves, percent (0 the common one); -1 as set
    std::atomic<int> gtaoLeafLoose{-1};  // GTAO's blur and history among leaves: the distances' tolerance x this (0 as for all); -1 as set
    std::atomic<int> sssOldNear{-1};     // the old contact shadows on the first-person view 1, skin and eyes 2; -1 as set (CRYMT_SSS_OLDNEAR)
    std::atomic<int> nearCs{-1};         // NearCS compute contact shadows: 0 old 12-step, 1 NearCS + denoiser, 2 NearCS raw
    std::atomic<int> nearCsStr{-1};      // NearCS strength, percent (20..200)
    std::atomic<int> nearCsRad{-1};      // NearCS radius, percent (40..200)
    std::atomic<int> microShadow{-1};    // Jimenez 2016 analytical micro-shadowing: 0 off, 1 micro+GTAO, 2 1P GI wrap safe, 3 1P GI wrap raw
    std::atomic<int> sssFoliage{-1};     // Soft grass/foliage profile in bend_sss.hlsl 1 / 0
    std::atomic<int> rainPuddles{-1};    // Dynamic rain puddles with ripple rings 1 / 0
    std::atomic<int> rainForce{-1};      // Force rain state for A/B testing 1 / 0
    std::atomic<int> localCs{-1};        // NearCS contact shadows from flashlight + 1-2 bright lamps 1 / 0
    std::atomic<int> deband{-1};         // Triangular PDF dithering for sky & dark gradients 1 / 0
    std::atomic<int> floraVar{-1};       // World-space foliage color variation 1 / 0
    std::atomic<int> floraWet{-1};       // Wet foliage sheen in rain 1 / 0
    std::atomic<int> visorRain{-1};      // Raindrops on visor/screen under open sky 1 / 0
    std::atomic<int> weaponDof{-1};      // Optional subtle 1P Weapon DOF (default OFF) 1 / 0
    std::atomic<int> opticCopy{1};       // World-only HDR scene copy + separated 1P viewmodel pass for OpticScope zoomSampler (on by default; toggle via crymt_gictl opticcopy 0/1)
    std::atomic<int> giHistRange{-1}; // the GI filter's history by the distances around 1 / 0; -1 as set (CRYMT_GI_HISTRANGE)
    std::atomic<int> gtaoRange{1};    // GTAO's history kept where its distance is among those around (the jitter's edges) 1 / 0
    std::atomic<int> gtaoClamp{-1};   // GTAO's history clamp, the current's spread x 0.1 (crymt_gictl gtaoclamp; -1: 15)
    std::atomic<int> gtao1pRadius{-1}; // 1P GTAO radius in mm (crymt_gictl gtao1pradius; -1: CRYMT_GI_GTAO1PRADIUS = 32 mm)
    std::atomic<int> gtao1pStr{-1};    // 1P GTAO output strength, percent (crymt_gictl gtao1pstr; -1: 95)
    std::atomic<int> gtaoTod{1};   // ... its strength times the level's SSAO amount 1 / 0 (A/B)
    std::atomic<float> todSsao{-1.0f}; // the time of day's "SSAO amount multiplier" now (main, TodSsaoMultiplier), -1 unknown
    std::atomic<int> foliageGi{-1}, foliageBounce{-1}, foliageScatter{-1}; // leaves: the GI's occlusion / bounce / scattering x 100; -1 as set
    std::atomic<int> gtaoHistory{-1}; // GTAO's own history weight, the panel's index: 0 off, 1 0.5, 2 0.7, 3 0.9; -1 as
                                      // CRYMT_GI_GTAOHISTORY says
    std::atomic<int> contact{-1};  // contact shadows: 0 off, 1 the old 12 steps, 2 Bend's screen-space shadows
    std::atomic<int> sssPlanar{1}; // 0: grazing ground taken as edges by the screen-space shadows (as before 2026-11-25; A/B)
    std::atomic<int> sssReach{-1}; // the screen-space shadows' reach (metres); -1 as CRYMT_SSS_REACH says
    std::atomic<int> sssFacetFirst{-1}; // the first-person view's SSS only on surfaces facing the sun, cosine x 1000 (crymt_gictl sssfacetfirst); -1 as set
    std::atomic<int> sssWeapon{-1}; // their thickness on the weapon and hands, the panel's list index; -1 as CRYMT_SSS_WEAPONTHICK
    std::atomic<int> giNear{-1};    // the GI at full strength up to (out by 2.5 x, the baked occlusion in): the panel's list
                                    // index (30 40 50 62 m); -1 as CRYMT_GI_TERRAINAONEAR
    std::atomic<int> dirLight{-1};  // the voxels' light: 0 one colour, 1 colour + direction, 2 six directions; -1 as CRYMT_GI_DIRLIGHT
    std::atomic<int> probes{-1};    // GI method: 0 the cones, 1 probes through the voxels (GI v2), 2 the probes' light with
                                    // the cones' occlusion; -1 as CRYMT_GI_PROBES
    std::atomic<int> giOpt{1};      // Full GI optimisation (occOnly cones when probes give light, skip idle L1 with 6-dir): 1 / 0
    std::atomic<int> todVox{1};     // relight off-screen voxels & wake probes on significant sun / time-of-day shift: 1 / 0
    std::atomic<int> probeView{0};  // probe debug overlay: 0 off, 1..5 cascades 0..4 light, 6 cascade 0 distances
    std::atomic<int> particles{-1}; // blended particles (smoke, dust) take the GI 1 / 0
    std::atomic<int> vfog{-1};      // the GI in the engine's fog 1 / 0 (2: a zero volume, the engine's fog); -1 as CRYMT_VFOG
    std::atomic<int> vfogGi{-1};    // ... its strength, percent; -1 as CRYMT_VFOG_GI
    std::atomic<int> vfogOut{-1};   // ... its darkening outdoors against indoors, percent; -1 as CRYMT_VFOG_OUT
    std::atomic<int> vfogSun{-1};   // ... the sun's shadow maps in it, percent (0 off); -1 as CRYMT_VFOG_SUN
    std::atomic<int> vfogHaze{-1};  // ... the near air's share of light taken, percent (0 none); -1 as CRYMT_VFOG_HAZE
    std::atomic<int> vfogSamples{-1}; // ... the sun's shadow samples per cell (1, 4, 8); -1 as CRYMT_VFOG_SAMPLES
    std::atomic<int> vfogVolumes{-1}; // local FogVolume volumetric GI & sun shadows (0 off, 1 on, 2 strong); -1 as CRYMT_VFOG_VOLUMES
    std::atomic<int> clouds{-1};           // volumetric clouds: 0 off (vanilla), 1 auto (level/material), 2 manual; -1 as CRYMT_CLOUDS
    std::atomic<int> cloudFull{-1};        // 1 full-frame (no 1/4 checkerboard), 0 1/4 temporal reprojection; -1 as CRYMT_CLOUDS_FULL
    std::atomic<int> cloudQuality{-1};     // raymarch step preset: 0 medium (32->64), 1 high (48->96, default), 2 ultra (64->128); -1 as CRYMT_CLOUDS_QUALITY
    std::atomic<int> cloudLut{-1};         // optional 128^3 R8 3D value-noise LUT (weather stays procedural): 1 fast LUT, 0 procedural ref (default); -1 as CRYMT_CLOUDS_LUT
    std::atomic<int> cloudSteps{0};        // console debug override: 0 from quality preset / material, else 16..128 (crymt_gictl cloudsteps)
    std::atomic<int> cloudHideVanilla{-1}; // hide stock CRECloud + DistanceClouds.cfx while active: 1 auto-hide, 0 keep; -1 as CRYMT_CLOUDS_HIDEVANILLA
    std::atomic<float> cloudCoverage{-1.0f}; // manual override 0..1 (<0: preset / material)
    std::atomic<float> cloudBase{-1.0f};     // manual base height m, 200..6000 (<0: preset / material)
    std::atomic<float> cloudThick{-1.0f};    // manual thickness m, 200..7000 (<0: preset / material)
    std::atomic<float> cloudDensity{-1.0f};  // manual extinction/km, 0..8 (<0: preset / material)
    std::atomic<float> cloudLight{-1.0f};    // manual sunlight scale, 0..3 (<0: preset / material)
    std::atomic<float> cloudWind{-1.0f};     // manual max wind speed m/s, 0..80 (<0: preset / material)
    std::atomic<int> ssms{-1};        // Screen Space Multiple Scattering (after OCASM/SSMS) 1 / 0; -1 as CRYMT_SSMS
    std::atomic<int> ssmsStrength{-1}; // ... strength, percent; -1 as CRYMT_SSMS_STRENGTH
    std::atomic<int> ssmsRadius{-1};   // ... blur radius blend, percent; -1 as CRYMT_SSMS_RADIUS
    std::atomic<int> tonemap{-1};   // tone mapping: 0 the engine's, 1 PBR Neutral, 2 AgX, 3 AgX punchy, 4 ACES Filmic; -1 as CRYMT_TONEMAP
    std::atomic<int> tonemapCurve{-1};    // ... shadow contrast / toe percent 0..100; -1 as CRYMT_TONEMAP_CURVE
    std::atomic<int> tonemapExposure{-1}; // ... its exposure, percent of its own; -1 as CRYMT_TONEMAP_EXPOSURE
    std::atomic<int> matSsr{-1};          // SSR on the materials 0 off, 1 on, 2 debug; -1 as CRYMT_MATSSR
    std::atomic<int> matSsrStrength{-1};  // ... its strength, percent; -1 as CRYMT_MATSSR_STRENGTH
    std::atomic<int> matSsrRough{-1};     // ... the roughness it reaches to, percent; -1 as CRYMT_MATSSR_ROUGH
    std::atomic<int> matSsrEdge{-1};      // ... the hits' fade at the screen's borders, percent; -1 as CRYMT_MATSSR_EDGE
    std::atomic<int> matSsrSmooth{-1};    // ... rough surfaces' hits smoothed 1 / 0; -1 as CRYMT_MATSSR_SMOOTH
    std::atomic<int> matSsrEnc{-1};       // ... the scene as the cube holds it 1 / as on the screen 0; -1 as CRYMT_MATSSR_ENC
    std::atomic<int> matSsrLightFree{-1}; // ... B: without the engine's light factor 1 / 0; -1 as CRYMT_MATSSR_LIGHTFREE
    std::atomic<int> matSsrSky{-1};       // ... missed rays: the sky from the screen 1 / 0; -1 as CRYMT_MATSSR_SKY
    std::atomic<int> matSsrTemporal{-1};  // ... temporal stabilization + GGX jitter 1 / 0
    std::atomic<int> matSsrFirst{-1};     // ... the first-person view's stock materials' way 0..3; -1 as CRYMT_MATSSR_FIRST
    std::atomic<int> glossEnv{-1};        // A: Illum's gloss map in the reflection's level 1 / 0; -1 as CRYMT_GLOSSENV
    std::atomic<int> giLamps{24};         // tests: how many of the GI's lamps light the voxels (8 as before 2026-11-25)
    std::atomic<int> lightAreas{-1};      // lamps in VisAreas: the engine's frame tolerance (2 its own); -1 as CRYMT_LIGHTAREAS
    std::atomic<int> lightPortal{-1};     // Test 2 portal-frustum bypass for visible VisAreas (1/0); -1 as CRYMT_LIGHTPORTAL
    std::atomic<int> lightAge{-1};        // Test 3 DLF_THIS_AREA_ONLY nDrawFrameId age window (8..60); -1 as CRYMT_LIGHTAGE
    std::atomic<int> lightCap{-1};        // the 3D engine's lights a frame (0: its own 128); -1 as CRYMT_LIGHTCAP
    std::atomic<int> maskSun{1};          // tests: 0 the shadow mask's red taken as the sun's in rooms without it, as before
    std::atomic<int> sssFacet{-1};        // the screen-space shadows' fade on grazed surfaces, cosine x 1000; -1 as CRYMT_SSS_FACET
    std::atomic<int> sssFirst{1};         // the screen-space shadows' longer pass for the first-person view 1 / 0 (A/B)
    std::atomic<int> sssTurn{0}, sssLift{0}; // tests: their sun turned / lifted, degrees x 10
    std::atomic<int> waterTest{0};        // 1: the water's mirrored ray may go below the horizon (as before 2026-11-25; A/B)
    std::atomic<int> waterFarSky{-1};     // the far water's sky: 0 the screen's, 1 the cube's; -1 as CRYMT_WATER_FARSKY
    std::atomic<int> waterBlur{-1};       // the water's SSR blur 0..3 (none, low, medium, high); -1 as CRYMT_WATER_SSR_BLUR
    std::atomic<int> waterShadow{-1};     // sun shadows on water: 0 off, 1 on, 2 strong; -1 as CRYMT_WATER_SHADOW
    std::atomic<int> waterFluid{-1};      // interactive ocean fluid simulation: 0 off, 1 on, 2 strong, 3..5 debug; -1 as CRYMT_WATER_FLUID
    std::atomic<int> waterFluidStrength{-1}; // ripples normal strength percent (50..200); -1 as CRYMT_WATER_FLUID_STRENGTH
    std::atomic<int> waterFluidFoam{-1};  // dynamic wake/ripple foam percent (0..200); -1 as CRYMT_WATER_FLUID_FOAM
    std::atomic<int> waterFluidSurf{-1};  // shore surf / shoaling waves (0 off, 1 light, 2 normal, 3 strong); -1 as CRYMT_WATERFLUID_SURF
    std::atomic<int> waterFluidSea{-1};   // ocean sea state: 0 auto (level), 1 calm, 2 windy, 3 storm; -1 as CRYMT_WATERFLUID_SEA
    std::atomic<int> waterFluidRange{-1}; // ocean sim window size: 0=32m, 1=48m, 2=64m, 3=96m, 4=128m; -1 as CRYMT_WATERFLUID_RANGE
    std::atomic<bool> waterTerrainWanted{false}; // true when D3D12 water fluid sim needs terrain heightmap
    std::atomic<int> waterFluidVort{-1};  // vorticity/swirl strength percent (0..200); -1 as CRYMT_WATERFLUID_VORT
    std::atomic<int> waterFluidDamp{-1};  // wave damping speed: 0 long, 1 normal, 2 fast; -1 as CRYMT_WATERFLUID_DAMP
    std::atomic<int> waterFluidMesh{-1};  // dense 448x640 radial ocean mesh: 1 on, 0 stock grid; -1 as CRYMT_WATERFLUID_MESH
    std::atomic<int> riverStyle{-1};      // rivers & lakes visual style: 0 vanilla (author), 1 balanced (default), 2 ocean (turquoise); -1 as CRYMT_RIVER_STYLE
    std::atomic<int> matSsrWeapon{-1};    // ... the weapon: 0 none, 1 exact, 2 the screen as a probe; -1 as CRYMT_MATSSR_WEAPON
    // GI v2's probes and the cones, live for tests in one run (crymt_gictl); -1 as their CRYMT_GI_* variables say
    std::atomic<int> probeFast{-1}, farProbes{-1}, skyOcc{-1}, cellAxes{-1};
    std::atomic<int> pomOld{-1}; // the game's parallax occlusion mapping 1 / CryMT's 0; -1 as CRYMT_POM_OLD
    std::atomic<int> pbrLite{-1}; // PBR-lite's specular AA and Fresnel 1 / 0; -1 as CRYMT_PBRLITE
    std::atomic<int> envShape{-1}; // ... the environment BRDF's strength, percent; -1 as CRYMT_PBR_ENV_STRENGTH
    std::atomic<int> suitEnv{-1};  // the nanosuit's reflection strength level 0..3 (x4 x8 x16 x32); -1 as CRYMT_SUIT_ENV
    std::atomic<int> pbrEnv{-1}, specShadow{-1}, envSun{-1}; // ... its environment shape, no highlight in shadow, the
                                                             // environment's sun hidden in shadow 1 / 0; -1 as CRYMT_*
    std::atomic<int> pbrFiles{-1}; // the .pbr companions' maps (Illum) 1 / 0; -1 as CRYMT_PBR_FILES
    std::atomic<int> truePbr{-1};  // True PBR v2 for .pbr materials 1 / 0; -1 as CRYMT_TRUEPBR (1)
    std::atomic<int> skinPbr{-1};  // Pre-integrated skin SSS + dual-lobe GGX 1 / 0; -1 as CRYMT_SKINPBR (1)
    std::atomic<int> skinTrans{50}; // SkinPBR view-dependent backlighting translucency, percent (0..200; default 50)
    std::atomic<int> skinSsss{-1}; // Screen-space SSS radius/strength percent (0..200; default 100); -1 as CRYMT_SKIN_SSSS
    std::atomic<int> pbrEmis{-1};  // .pbr emissive (_emis.dds / scalar value) on Illum: 1 / 0; -1 as CRYMT_PBR_EMISSIVE (1)
    std::atomic<int> pbrEmisScale{-1}; // .pbr emissive nits->HDR scale percent (100 = 0.01 HDR/nit); -1 as CRYMT_PBR_EMISSIVE_SCALE (100)
    std::atomic<int> taaFeedback{-1}, taaGamma{-1}, taaSharpen{-1}; // TAA tuning, percent; -1 as CRYMT_TAA_*
    std::atomic<int> taaStatic{-1}; // ... this frame's share on still pixels whose change is the jitter's, percent (0: off)
    std::atomic<int> decals{1};        // the panel's decals row: e_decals 1 / 0 sent
    std::atomic<int> fullOpacity{-1};  // a transparent material keeps its opacity under more than 4 lights 1 / the engine's 0; -1 as CRYMT_FULLOPACITY
    std::atomic<int> lightHold{-1};    // a light lost at a portal kept for up to 4 frames 1 / 0; -1 as CRYMT_LIGHTHOLD (1)
    std::atomic<bool> decalLog{false}; // CRYMT_DECALLOG: log the decal draws of the next frame
    std::atomic<int> lightPick{-1}; // more than 32 lights on the screen: the most important kept 1 / the engine's 0; -1 as CRYMT_LIGHTPICK (1)
    std::atomic<int> giTest{0};     // diagnosis (crymt_gictl gitest): 1 the probes frozen, 2 the trace's noise fixed, 16 << l the voxel level l frozen
    std::atomic<int> stream{1};     // diagnosis (crymt_gictl stream): the frame / GI streams recorded 1 / 0
    std::atomic<int> glowAa{-1};    // 0 off, 1 temporal clamped (default), 2 spatial (no trails); -1 as CRYMT_GLOWAA (1)
    // The temporal anti-aliasing's parts off one at a time (panel: Engine > "Temporal AA: debug"; 2026-11-20, the grey
    // flicker in Sandbox X's game mode with T2x / FSR / TAA): 0 all on, 1 no camera jitter, 2 no motion vectors, 3 no
    // viewport depth cut-out (the editors), 4 no hand-over work at all (the jitter alone), 5 no jitter given back to
    // batch lists that lost it (CryMT.cpp RejitterList).
    std::atomic<int> aaDebug{0};
    std::atomic<int> aa{-1}; // the anti-aliasing mode (kAa* below, panel: Engine > Anti-aliasing); -1 Auto: DLAA -> FSR -> TAA
                             // (Dx12AaDefault); SMAA T2x is manual
    std::atomic<int> pbrEnergy{-1}, pbrSmith{-1}, pbrLightFresnel{-1}; // ... Illum's lights: energy conservation, Smith G
                                                                       // and N.L, the Fresnel per light 1 / 0; -1 as CRYMT_PBR_*
    std::atomic<int> resetSerial{0}; // crymt_gictl: the GI's history (probes, accumulation) starts over at each change
    std::atomic<int> fixCopies{1}; // DLSS's picture into the copies of the scene made before it this frame
    std::atomic<int> dlssPreset{-1}; // the DLAA model, the panel's list index (K J L M F E); -1 as CRYMT_DLSS_PRESET
    std::atomic<int> dlssCompare{-1}; // a second DLAA model for the right half of the screen (same index), -1 off
    std::atomic<int> particleOut{-1}; // their darkening outdoors, percent of the indoor one (50 70 100 150 200)
    std::atomic<int> bakedOff{-1}; // the engine's baked occlusion the GI replaces (bits 2 the objects' RAM, 4 their sky
                                   // amount, 8 TerrainAO, 16 the terrain's vertex AO)
    std::atomic<float> occlusionScale{1.0f}, bounceScale{1.0f};
    std::atomic<float> timeOfDay{-1.0f}; // the time of day as main last read it (hours), -1 unknown
    std::atomic<float> startTime{11.5f}; // the time tab's default (CRYMT_GI_STARTTIME, else 11:30)
    // The panel: its tab (GI, voxels, reflections, engine, time) and the selected row on each; NumLock off (the numpad
    // then sends arrows: the panel says so).
    std::atomic<int> tab{0};
    std::atomic<int> rows[8] = {};
    std::atomic<bool> numLockOff{false};
    std::atomic<int> gsmCache{-1};     // e_gsm_cache (far shadow cascades cached) as main last read it (a float cvar)
    std::atomic<int> gsmDefault{-1};   // ... as the loader / launcher set it at the start
    std::atomic<int> fplus{-1};        // the Forward+ test 1 / 0 (no panel row: the single-pass mode it needs is broken)
    std::atomic<int> voxOpacity{-1};   // the cells' opacity 1 from the voxelized geometry only (the screen gives their
                                       // colour), 0 also from the screen; -1 as CRYMT_GI_OCCUPANCY says
    std::atomic<int> env{-1};          // environment maps 1 from the voxel grid, 0 the game's; -1 as CRYMT_ENVMAP says
    std::atomic<bool> envAll{true};    // the reflection on every material (fragLib), not only those with their own map
    std::atomic<int> waterCube{-1};    // the ocean's reflection: 0 planar, 1 the environment cube, 2 SSR + the cube (the
                                       // planar pass off for 1 and 2); -1 as CRYMT_WATERCUBE says
    std::atomic<float> waterSky{-1.0f}; // the cube's brightness on the water (where SSR misses: the sky); -1 as CRYMT_WATERSKY
    std::atomic<int> waterSource{-1};   // the water's cube: 1 the engine's own capture at the camera (CryMT.cpp EnvCubeUpdate),
                                        // 0 the voxel grid's; -1 as CRYMT_ENVCUBE says
    std::atomic<int> envCubeRate{-1};   // the engine's cube: frames per face drawn (1..8); -1 as CRYMT_ENVCUBE_RATE says
    std::atomic<int> envCubeCull{-1};   // ... its faces' culling: 0 as the engine sets it, 1 none, 2 the other side; -1 as
                                        // CRYMT_ENVCUBE_CULL says
    std::atomic<int> envCubeMip{-1};    // ... the mip level the water reads (debug), -1 as the hardware picks
    std::atomic<int> envCubeBlend{-1};  // ... a new face mixed in: 0 replaces, 1 half, 2 a quarter; -1 as CRYMT_ENVCUBE_BLEND
    std::atomic<int> envCubeDown{-1};   // ... its -Z face drawn 1 / left out 0 (the water looks up); -1 as CRYMT_ENVCUBE_DOWN
    std::atomic<int> envCubeOwnLight{-1}; // ... its light: 0 the main view's GI, 1 its mean, 2 the engine's own; -1 as CRYMT_ENVCUBE_OWNLIGHT
    std::atomic<int> envCubeEntities{-1}; // ... entities in it (vehicles, characters, objects) 1 / 0; -1 as CRYMT_ENVCUBE_ENTITIES
    std::atomic<int> envCubeClouds{-1};   // ... the clouds in it 1 / 0 (they are entities too); -1 as CRYMT_ENVCUBE_CLOUDS
    std::atomic<int> envBox{-1};          // the materials' reflections projected on the camera's room (its VisArea's box) 1 / 0;
                                          // -1 as CRYMT_ENVBOX (CryMT.cpp EnvBoxUpdate)
    std::atomic<int> envCubeRoomDist{-1}; // the objects' view distance in the cube's faces in a room, percent of their own
                                          // (the engine's recursive passes: 10); -1 as CRYMT_ENVCUBE_ROOMDIST (EnvCubeViewDistSet)
    std::atomic<float> envOwnScale{1.0f}, envAllScale{1.0f}; // their strengths
    std::atomic<int> cpuOpt{1}; // CPU hot-path + SRV table deduplication (crymt_gictl cpuopt 0/1; 1 default)
    std::atomic<int> cpuOpt2{1}; // CPU bundle 2: Hold L1, recorder filter, ZListOwn plain res, 2K SRV cache, StreamBind, L1 PSO/PBR (crymt_gictl cpuopt2 0/1; 1 default)
    std::atomic<int> rtOpt{1}; // RT engine hot-paths: CommitConstants, SetTexturesRT, CbWrite + SliceHeap batching (crymt_gictl rtopt 0/1; 1 default)
    std::atomic<int> fillSyncOpt{-1}; // live fill-window sync elimination (crymt_gictl fillsyncopt 0/1; -1 as CRYMT_FILLSYNC, default 1)
    std::atomic<int> gpuOpt{-1};      // live native-res MatSSR tile early-outs (crymt_gictl gpuopt 0/1; -1 as CRYMT_GPUOPT, default 1)
    std::atomic<int> cbufferVeg{-1}; // e_cbuffer vs vegetation/sprites: 0 engine, 1 skip CVegetation, 2 skip CVegetation + octree AABB pad, 3 skip octree nodes too; -1 as CRYMT_CBUFFER_VEG
    // GI quality pass switches (live A/B via crymt_gictl and panel):
    std::atomic<int> voxSky{1};        // off-screen voxels sky color from g_PS_SkyColor 1 / sun*skyFill 0
    std::atomic<int> voxSun{1};        // sun cascades + coarse-level march fallback in vox.hlsl::light() 1 / single level 0
    std::atomic<int> probeLeak{1};     // DDGI Chebyshev floor 0.001 + VisArea penalty + relocation hysteresis reset 1 / old 0
    std::atomic<int> voxBounce{-1};    // 2nd bounce into vox.hlsl::light() from DDGI probes, percent 0..50 (-1 = GiSettings::voxBounce)
    std::atomic<int> giBend{1};        // giBendTex wind reprojection in gi.hlsl::filter() 1 / camera reproj only 0
    std::atomic<int> giLeafNorm{1};    // stable cone/probe orientation on foliage mask in gi.hlsl::trace() 1 / depth normal 0
    std::atomic<int> foliageOpacity{-1}; // voxel foliage opacity percent (5..100), -1 as GiSettings::foliageOpacity
    std::atomic<int> voxInherit{1};    // entered voxel cells inherit from level l+1 1 / zero 0
    std::atomic<int> probeInit{1};     // new (!valid) probes inherit from cascade c+1 + 1-probe warmup margin 1 / old 0
    std::atomic<int> matSsrSpecOcc{1}; // Lagarde cubemap specular occlusion in matssr.hlsl: 0 off, 1 on, 2 strong
    std::atomic<int> matSsrVoxel{-1};  // Half-res voxel specular cone in matssr.hlsl: 1 on (default), 0 off
    std::atomic<int> envGround{-1};    // Optional outdoor ground-plane parallax (R.z < 0): 0 off (default), 1 on
    std::atomic<int> envPool{1};       // cached LRU pool of VisArea room Env Probes (TextureCubeArray) 1 / single cam cube 0
    std::atomic<int> envRoomGi{1};     // local DDGI probe GI at fixed room probe center inside cube render 1 / old 0
    std::atomic<int> envContact{1};    // contact-hardening mip modulation from BoxProject hit distance 1 / off 0
    std::atomic<int> voxNormals{1};    // Stage 2B: geometric voxel normals for thin walls / roofs 1 / gradient only 0
    std::atomic<int> probeHiRes0{1};   // Stage 2B: 14x14 (12x12 + border, cos^24) depth tile for probe cascade 0 1 / 8x8 0
    std::atomic<int> voxCascFix{1};    // Adaptive cone start/step/self-occ per cascade + L3 L2-projection & thin backfill 1 / old 0
    std::atomic<int> giNormBilat{1};   // Normal-aware bilateral weights in GI filter() & upsample() (off on foliage) 1 / 0
    std::atomic<int> voxTerrain{1};    // CTerrain 256x256 heightmap injection into voxels L0-L3 1 / 0
    std::atomic<bool> pakMismatch{false}; // Game\zzCryMT.pak version/kind/hash mismatch detected at startup
    char pakWarning[256] = {};
};
extern GiControl g_giControl;

// The vegetation's AO as a whole (the panel's "Набор AO растительности", crymt_gictl aopreset; the user, 2026-11-26: to compare
// in the game): 0 the defaults (GTAO alone, the engine's SSAO off, crowns as the SSAO's), 1 as 1a94729 had it (GTAO weaker on
// leaves - 20 % in the sun's shadow, 35 % far away -, grass with the engine's SSAO and occluding, no far strength, scattering
// 0.6, GTAO's horizons on leaves).
inline void ApplyAoPreset(int preset)
{
    const bool old = preset == 1;
    g_giControl.leafAo = old ? 0 : -1;
    g_giControl.leafShade = old ? 20 : -1;
    g_giControl.leafFar = old ? 35 : -1;
    g_giControl.grassAo = old ? 100 : -1;
    g_giControl.gtaoFarStrength = old ? 100 : -1;
    g_giControl.foliageScatter = old ? 60 : -1;
    g_giControl.gtaoFarFrom = old ? 0 : -1;
    g_giControl.leafCrown = old ? 0 : -1;
    g_giControl.leafBoost = old ? 100 : -1;
}

// The panel's keys (main thread, Device::PanelKey).
enum PanelAction
{
    kPanelShow, // Num/: show or hide
    kPanelTabPrev, kPanelTabNext, // Num7 / Num9
    kPanelUp, kPanelDown,         // Num8 / Num2
    kPanelLess, kPanelMore,       // Num4 / Num6
    kPanelDefault,                // Num5
};
void Dx12PanelKey(int action);
