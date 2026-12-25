// CryMT engine layer: DLSS camera jitter, scene hand-over, lamps/VisArea snapshot and GPU pass log (included by CryMT.cpp).

// ---------------------------------------------------------------------------------------------------------------------
extern float g_tCurr[2], g_tFrame[2]; // the timer's snapshot of the frame being drawn (below: TimerGetCurrTime)
extern bool g_timerSnap;
// ---------------------------------------------------------------------------------------------------------------------
// DLSS (CRYMT_DLSS=1 with the D3D12 back end): sub-pixel camera jitter in SetCamera, and the scene handed to the back
// end before HDR post-processing, so tone mapping, bloom, motion blur and the HUD work on the anti-aliased image.
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
const uint8_t* EngineEnv(); // defined in console_save.inc
bool g_dlssOn;
bool g_batchListHooked;
uint32_t g_dlssFrame = 1;     // render thread: scenes handed over, the jitter phase
uint32_t g_dlssSceneFrame;    // the frame whose scene was handed over
uint64_t g_dlssScenes;

struct CameraSite
{
    uintptr_t caller;
    int level;
    bool real;
    int width, height;
    float fov, aspect, nearZ, farZ;
    uint64_t count;
};
CameraSite g_cameraSites[32];
SRWLOCK g_cameraSitesLock = SRWLOCK_INIT;

void NoteCamera(uintptr_t caller, int level, bool real, const uint8_t* camera)
{
    const int width = *reinterpret_cast<const int*>(camera + kCamWidth);
    const int height = *reinterpret_cast<const int*>(camera + kCamHeight);
    AcquireSRWLockExclusive(&g_cameraSitesLock);
    for (CameraSite& s : g_cameraSites)
        if (!s.count || (s.caller == caller && s.level == level && s.real == real && s.width == width && s.height == height))
        {
            s = {caller, level, real, width, height, *reinterpret_cast<const float*>(camera + kCamFov), *reinterpret_cast<const float*>(camera + kCamAspect),
                 *reinterpret_cast<const float*>(camera + kCamNear), *reinterpret_cast<const float*>(camera + kCamFar), s.count + 1};
            break;
        }
    ReleaseSRWLockExclusive(&g_cameraSitesLock);
}

// Jitter: a Halton (2, 3) sequence of 16 sub-pixel offsets, one per scene, added to the projection of every camera that
// views the screen (the main camera and the first-person weapon's near camera; shadow frustums have other shapes).
// DLSS takes the image's displacement in pixels (+x right, +y down), the convention Streamline also hands to DirectSR
// (as FSR2: translate clip space by (2 jx / W, -2 jy / H) and pass (jx, jy)). For the right-handed projection (w = -z)
// m20 -= 2 jx / W moves the image jx pixels right and m21 += 2 jy / H moves it jy pixels down. Static scenes cannot
// tell the sign apart (any accumulation of jittered frames converges to their average); CRYMT_DLSS_JITTER=-1 flips the
// value given to DLSS, "seq:..." runs comparison segments.
DlssSceneInfo g_dlssScene; // render thread: the main camera of the scene being rendered

SRWLOCK g_waterSplashLock = SRWLOCK_INIT;
float g_waterSplashes[32][5]{};
uint32_t g_waterSplashWrite = 0;
uint32_t g_waterSplashRead = 0;
std::atomic<uint64_t> g_waterSplashHits{0};

using AddWaterSplashFn = void(__fastcall*)(void* self, const float* vPos, int eST, float fForce, int Id);
static AddWaterSplashFn g_origAddWaterSplash = nullptr;

static void __fastcall HookAddWaterSplash(void* self, const float* vPos, int eST, float fForce, int Id)
{
    if (vPos && std::isfinite(vPos[0]) && std::isfinite(vPos[1]) && std::isfinite(vPos[2]))
    {
        const float f = std::min(std::max(std::fabs(fForce), 0.05f), 25.0f);
        // Scale impulse & radius from force (gentle steps/small ripples for f < 1.5, full blast for vehicles/explosions)
        const float strength = (f < 1.5f)
            ? (0.08f + 0.36f * f)
            : std::min(0.62f + (sqrtf(f) - 1.22474f) * 0.48f, 2.4f);
        const float radius = std::min(std::max(0.22f + sqrtf(f) * 0.40f, 0.25f), 3.6f);
        AcquireSRWLockExclusive(&g_waterSplashLock);
        const uint32_t idx = g_waterSplashWrite++ & 31u;
        g_waterSplashes[idx][0] = vPos[0];
        g_waterSplashes[idx][1] = vPos[1];
        g_waterSplashes[idx][2] = strength;
        g_waterSplashes[idx][3] = radius;
        g_waterSplashes[idx][4] = vPos[2];
        ReleaseSRWLockExclusive(&g_waterSplashLock);
        g_waterSplashHits.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_origAddWaterSplash)
        g_origAddWaterSplash(self, vPos, eST, fForce, Id);
}

static void EnsureWaterSplashHook(void* eng)
{
    if (!eng)
        return;
    void** vt = *reinterpret_cast<void***>(eng);
    if (!vt || vt[78] == reinterpret_cast<void*>(&HookAddWaterSplash))
        return;
    DWORD oldProt = 0;
    if (VirtualProtect(&vt[78], sizeof(void*), PAGE_READWRITE, &oldProt))
    {
        if (!g_origAddWaterSplash && vt[78] != reinterpret_cast<void*>(&HookAddWaterSplash))
            g_origAddWaterSplash = reinterpret_cast<AddWaterSplashFn>(vt[78]);
        vt[78] = reinterpret_cast<void*>(&HookAddWaterSplash);
        DWORD dummy = 0;
        VirtualProtect(&vt[78], sizeof(void*), oldProt, &dummy);
    }
}

// Terrain heightmap window (128x128 m at 1.0 m step, oceanLevel - terrainZ) via clean-room I3DEngine slots:
// slot 60 (+0x1E0): GetTerrainElevation(x, y, false); slot 64 (+0x200): GetTerrainSize() (identical in Crysis 6156 & Wars 6729).
SRWLOCK g_waterTerrainLock = SRWLOCK_INIT;
constexpr int kWaterTerrainN = 128;
float g_waterTerrainDepth[kWaterTerrainN * kWaterTerrainN]{};
int g_waterTerrainOrigin[2] = {0, 0};
uint32_t g_waterTerrainSerial = 0;
bool g_waterTerrainValid = false;
const void* g_waterTerrainPtr = nullptr;
float g_waterTerrainPrevLevel = -1e9f;

void UpdateWaterTerrain(void* eng, const void* terrain, float oceanLevel, float camX, float camY)
{
    if (!eng || !terrain || oceanLevel <= -1e5f)
    {
        if (g_waterTerrainValid)
        {
            AcquireSRWLockExclusive(&g_waterTerrainLock);
            g_waterTerrainValid = false;
            g_waterTerrainPtr = nullptr;
            ReleaseSRWLockExclusive(&g_waterTerrainLock);
        }
        return;
    }
    if (!g_giControl.waterTerrainWanted.load(std::memory_order_relaxed) &&
        g_giControl.waterFluid.load(std::memory_order_relaxed) <= 0)
        return;
    if (!std::isfinite(camX) || !std::isfinite(camY))
        return;

    void* const* vt = *reinterpret_cast<void* const* const*>(eng);
    if (!vt)
        return;
    auto getElev = reinterpret_cast<float(__fastcall*)(const void*, float, float, bool)>(vt[60]);
    auto getSize = reinterpret_cast<int(__fastcall*)(const void*)>(vt[64]);
    if (!getElev || !getSize)
        return;
    const int tSize = getSize(eng);
    if (tSize <= 0 || tSize > 65536)
        return;

    const int ox = static_cast<int>(std::floor(camX)) - (kWaterTerrainN / 2);
    const int oy = static_cast<int>(std::floor(camY)) - (kWaterTerrainN / 2);
    const int dx = ox - g_waterTerrainOrigin[0];
    const int dy = oy - g_waterTerrainOrigin[1];
    const bool full = !g_waterTerrainValid || terrain != g_waterTerrainPtr ||
                      std::fabs(oceanLevel - g_waterTerrainPrevLevel) > 0.05f ||
                      std::abs(dx) >= 16 || std::abs(dy) >= 16;
    if (!full && dx == 0 && dy == 0)
        return;

    auto sampleDepth = [&](int wx, int wy) -> float {
        const float fx = static_cast<float>(wx) + 0.5f;
        const float fy = static_cast<float>(wy) + 0.5f;
        if (fx < 0.0f || fy < 0.0f || fx >= static_cast<float>(tSize) || fy >= static_cast<float>(tSize))
            return 16.0f;
        const float z = getElev(eng, fx, fy, false);
        if (!std::isfinite(z))
            return 16.0f;
        return std::min(std::max(oceanLevel - z, -512.0f), 64.0f);
    };

    static float localBuf[kWaterTerrainN * kWaterTerrainN];
    for (int y = 0; y < kWaterTerrainN; y++)
    {
        for (int x = 0; x < kWaterTerrainN; x++)
        {
            const int sx = x + dx;
            const int sy = y + dy;
            if (!full && sx >= 0 && sx < kWaterTerrainN && sy >= 0 && sy < kWaterTerrainN)
                localBuf[y * kWaterTerrainN + x] = g_waterTerrainDepth[sy * kWaterTerrainN + sx];
            else
                localBuf[y * kWaterTerrainN + x] = sampleDepth(ox + x, oy + y);
        }
    }

    AcquireSRWLockExclusive(&g_waterTerrainLock);
    memcpy(g_waterTerrainDepth, localBuf, sizeof(localBuf));
    g_waterTerrainOrigin[0] = ox;
    g_waterTerrainOrigin[1] = oy;
    g_waterTerrainPtr = terrain;
    g_waterTerrainPrevLevel = oceanLevel;
    g_waterTerrainValid = true;
    g_waterTerrainSerial++;
    ReleaseSRWLockExclusive(&g_waterTerrainLock);
}

// GI v3 Stage 2: sliding 256x256 terrain heightmap window (2.0 m step, 512x512 m around camera) for voxels L0..L3.
SRWLOCK g_giTerrainLock = SRWLOCK_INIT;
constexpr int kGiTerrainN = 256;
constexpr float kGiTerrainStep = 2.0f;
float g_giTerrainZ[kGiTerrainN * kGiTerrainN]{};
int g_giTerrainOrigin[2] = {0, 0};
uint32_t g_giTerrainSerial = 0;
bool g_giTerrainValid = false;
const void* g_giTerrainPtr = nullptr;

void UpdateGiTerrain(void* eng, const void* terrain, float camX, float camY)
{
    if (!eng || !terrain)
    {
        if (g_giTerrainValid)
        {
            AcquireSRWLockExclusive(&g_giTerrainLock);
            g_giTerrainValid = false;
            g_giTerrainPtr = nullptr;
            ReleaseSRWLockExclusive(&g_giTerrainLock);
        }
        return;
    }
    if (g_giControl.voxTerrain.load(std::memory_order_relaxed) == 0)
        return;
    if (!std::isfinite(camX) || !std::isfinite(camY))
        return;

    void* const* vt = *reinterpret_cast<void* const* const*>(eng);
    if (!vt)
        return;
    auto getElev = reinterpret_cast<float(__fastcall*)(const void*, float, float, bool)>(vt[60]);
    auto getSize = reinterpret_cast<int(__fastcall*)(const void*)>(vt[64]);
    if (!getElev || !getSize)
        return;
    const int tSize = getSize(eng);
    if (tSize <= 0 || tSize > 65536)
        return;

    const int ox = static_cast<int>(std::floor(camX / kGiTerrainStep)) - (kGiTerrainN / 2);
    const int oy = static_cast<int>(std::floor(camY / kGiTerrainStep)) - (kGiTerrainN / 2);
    const int dx = ox - g_giTerrainOrigin[0];
    const int dy = oy - g_giTerrainOrigin[1];
    const bool full = !g_giTerrainValid || terrain != g_giTerrainPtr || std::abs(dx) >= 32 || std::abs(dy) >= 32;
    if (!full && dx == 0 && dy == 0)
        return;

    auto sampleZ = [&](int cx, int cy) -> float {
        const float fx = (static_cast<float>(cx) + 0.5f) * kGiTerrainStep;
        const float fy = (static_cast<float>(cy) + 0.5f) * kGiTerrainStep;
        if (fx < 0.0f || fy < 0.0f || fx >= static_cast<float>(tSize) || fy >= static_cast<float>(tSize))
            return -1e9f;
        const float z = getElev(eng, fx, fy, false);
        return std::isfinite(z) ? z : -1e9f;
    };

    static float localBuf[kGiTerrainN * kGiTerrainN];
    for (int y = 0; y < kGiTerrainN; y++)
    {
        for (int x = 0; x < kGiTerrainN; x++)
        {
            const int sx = x + dx;
            const int sy = y + dy;
            if (!full && sx >= 0 && sx < kGiTerrainN && sy >= 0 && sy < kGiTerrainN)
                localBuf[y * kGiTerrainN + x] = g_giTerrainZ[sy * kGiTerrainN + sx];
            else
                localBuf[y * kGiTerrainN + x] = sampleZ(ox + x, oy + y);
        }
    }

    AcquireSRWLockExclusive(&g_giTerrainLock);
    memcpy(g_giTerrainZ, localBuf, sizeof(localBuf));
    g_giTerrainOrigin[0] = ox;
    g_giTerrainOrigin[1] = oy;
    g_giTerrainPtr = terrain;
    g_giTerrainValid = true;
    g_giTerrainSerial++;
    ReleaseSRWLockExclusive(&g_giTerrainLock);
}

// Local 64x64 (64x64 m, 1.0 m/cell) river elevation + physical flow cache populated amortized from GetWaterLevel + CheckAreas.
constexpr int kRiverFieldN = 64;
SRWLOCK g_riverFieldLock = SRWLOCK_INIT;
float g_riverField[kRiverFieldN * kRiverFieldN * 4]{};
uint8_t g_riverFieldAge[kRiverFieldN * kRiverFieldN]{};
int g_riverFieldOrigin[2] = {0, 0};
uint32_t g_riverFieldSerial = 0;
uint32_t g_riverFieldCursor = 0;
bool g_riverFieldValid = false;
const void* g_riverFieldEng = nullptr;
int g_riverFieldWet = 0, g_riverFieldPhys = 0, g_riverFieldSlope = 0;
float g_riverFieldAvgSlopeSpd = 0.0f;

struct MainWaterSnapshot
{
    float oceanLevel = -1e9f;
    float oceanParams0[4]{};
    float oceanParams1[4]{};
    uint32_t oceanParamsValid = 0;
    float nearWaterZ = -1e9f;
    float nearWaterFlow[2]{};
    uint32_t nearWaterValid = 0;
    float actorPos[3]{};
    uint32_t actorPosValid = 0;
    bool valid = false;
};
SRWLOCK g_mainWaterSnapLock = SRWLOCK_INIT;
MainWaterSnapshot g_mainWaterSnap{};

struct WaterModuleSpan
{
    uintptr_t lo, hi;
    bool Has(const void* p) const { return reinterpret_cast<uintptr_t>(p) >= lo && reinterpret_cast<uintptr_t>(p) < hi; }
};

WaterModuleSpan WaterModuleSpanOf(const wchar_t* name)
{
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(name));
    if (!base)
        return {0, 0};
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return {reinterpret_cast<uintptr_t>(base), reinterpret_cast<uintptr_t>(base) + nt->OptionalHeader.SizeOfImage};
}

template <class F>
F WaterGameSlot(const void* object, int k, const WaterModuleSpan& module)
{
    if (!object || !module.lo)
        return nullptr;
    auto* const* vtable = *static_cast<void* const* const*>(object);
    if (!module.Has(vtable) || !module.Has(vtable + k))
        return nullptr;
    return module.Has(vtable[k]) ? reinterpret_cast<F>(vtable[k]) : nullptr;
}

// Clean-room client actor world position (Crysis 6156 & Wars compatible via EngineEnv + ModuleSpan validation).
bool QueryClientActorPos(float outPos[3], float camX, float camY, float camZ)
{
    static const WaterModuleSpan game = WaterModuleSpanOf(L"CryGame.dll"), action = WaterModuleSpanOf(L"CryAction.dll"),
                                 entities = WaterModuleSpanOf(L"CryEntitySystem.dll");
    const uint8_t* env = EngineEnv();
    void* const gameObject = env ? *reinterpret_cast<void* const*>(env + 0x08) : nullptr;
    void* const entitySystem = env ? *reinterpret_cast<void* const*>(env + 0x70) : nullptr;
    const auto getFramework = WaterGameSlot<void*(__fastcall*)(void*)>(gameObject, 9, game);
    void* const framework = getFramework ? getFramework(gameObject) : nullptr;
    const auto getActor = WaterGameSlot<uint8_t*(__fastcall*)(void*)>(framework, 46, action);
    uint8_t* const actor = getActor ? getActor(framework) : nullptr;
    const auto getEntity = WaterGameSlot<void*(__fastcall*)(void*, uint32_t)>(entitySystem, 8, entities);
    if (!actor || !getEntity)
        return false;
    const uint32_t id = *reinterpret_cast<const uint32_t*>(actor + 0x10);
    void* const entity = *reinterpret_cast<void* const*>(actor + 0x18);
    if (!id || !entity || getEntity(entitySystem, id) != entity)
        return false;
    const auto getWorldTm = WaterGameSlot<const float*(__fastcall*)(const void*)>(entity, 22, entities); // IEntity::GetWorldTM
    const float* const m = getWorldTm ? getWorldTm(entity) : nullptr;
    if (!m)
        return false;
    const float ax = m[3], ay = m[7], az = m[11];
    if (!std::isfinite(ax) || !std::isfinite(ay) || !std::isfinite(az))
        return false;
    const float dist = std::sqrt((ax - camX) * (ax - camX) + (ay - camY) * (ay - camY) + (az - camZ) * (az - camZ));
    if (dist >= 12.0f)
        return false;
    outPos[0] = ax;
    outPos[1] = ay;
    outPos[2] = az;
    return true;
}

// Query physical buoyancy area velocity (River Params -> Speed / pe_params_buoyancy::waterFlow)
// via ISystemGlobalEnvironment::pPhysicalWorld (+0x58) -> IPhysicalWorld::CheckAreas (vtable[64], Mod SDK 1.2).
bool QueryBuoyancyFlow(const uint8_t* sEnv, float px, float py, float waterZ, float& outX, float& outY, int zTries)
{
    void* phys = sEnv ? *reinterpret_cast<void* const*>(sEnv + 0x58) : nullptr;
    if (!phys)
        return false;
    struct CryMTBuoyancy
    {
        int type;
        float waterDensity, kwaterDensity;
        float waterDamping;
        float waterResistance, kwaterResistance;
        float waterFlow[3];
        float flowVariance;
        float waterPlane[6];
        float waterEmin;
        int iMedium;
        uint32_t pad[8];
    };
    auto isUnusedF = [](float x) {
        uint32_t b = 0;
        memcpy(&b, &x, 4);
        return (b & 0xFFA00000u) == 0xFFA00000u;
    };
    using CheckAreasFn = int(__fastcall*)(void*, const float*, float*, void*, int, const float*, void*, int);
    auto checkAreas = reinterpret_cast<CheckAreasFn>((*reinterpret_cast<void* const* const*>(phys))[64]);
    static constexpr float kZOff[2] = {-0.25f, -0.55f};
    const int nTries = (zTries < 1) ? 1 : (zTries > 2 ? 2 : zTries);
    for (int zi = 0; zi < nTries; zi++)
    {
        CryMTBuoyancy pb{};
        uint32_t* pf = reinterpret_cast<uint32_t*>(&pb.waterDensity);
        for (int k = 0; k < 16; k++)
            pf[k] = 0xFFBFFFFFu;
        pb.type = 12;
        pb.iMedium = 0;
        const float qPt[3] = {px, py, waterZ + kZOff[zi]};
        float grav[3] = {0.0f, 0.0f, -9.81f};
        const float zeroV[3] = {0.0f, 0.0f, 0.0f};
        const int ret = checkAreas(phys, qPt, grav, &pb, 1, zeroV, nullptr, 0);
        if (ret > 0 && pb.iMedium == 0 && !isUnusedF(pb.waterFlow[0]) && !isUnusedF(pb.waterFlow[1]) &&
            std::isfinite(pb.waterFlow[0]) && std::isfinite(pb.waterFlow[1]))
        {
            const float spd = std::hypot(pb.waterFlow[0], pb.waterFlow[1]);
            if (spd > 0.05f && spd < 50.0f)
            {
                outX = pb.waterFlow[0];
                outY = pb.waterFlow[1];
                return true;
            }
        }
    }
    return false;
}

void UpdateRiverField(void* eng, float oceanLevel, float camX, float camY, float camZ, bool active)
{
    if (!eng || !active || !std::isfinite(camX) || !std::isfinite(camY) || !std::isfinite(camZ))
    {
        if (g_riverFieldValid)
        {
            AcquireSRWLockExclusive(&g_riverFieldLock);
            g_riverFieldValid = false;
            g_riverFieldEng = nullptr;
            g_riverFieldWet = 0;
            g_riverFieldPhys = 0;
            g_riverFieldSlope = 0;
            g_riverFieldAvgSlopeSpd = 0.0f;
            ReleaseSRWLockExclusive(&g_riverFieldLock);
        }
        return;
    }
    using GetWaterLevelFn = float(__fastcall*)(void*, const float*, float*);
    auto getWaterLevel = reinterpret_cast<GetWaterLevelFn>((*reinterpret_cast<void* const* const*>(eng))[27]);
    if (!getWaterLevel)
        return;

    const int ox = static_cast<int>(std::floor(camX)) - 32;
    const int oy = static_cast<int>(std::floor(camY)) - 32;
    const int dxCell = ox - g_riverFieldOrigin[0];
    const int dyCell = oy - g_riverFieldOrigin[1];
    const bool full = !g_riverFieldValid || eng != g_riverFieldEng ||
                      std::abs(dxCell) >= kRiverFieldN || std::abs(dyCell) >= kRiverFieldN;

    static float localBuf[kRiverFieldN * kRiverFieldN * 4];
    static uint8_t localAge[kRiverFieldN * kRiverFieldN];
    if (full)
    {
        for (int i = 0; i < kRiverFieldN * kRiverFieldN; i++)
        {
            localBuf[i * 4 + 0] = 0.0f;
            localBuf[i * 4 + 1] = 0.0f;
            localBuf[i * 4 + 2] = -1e5f;
            localBuf[i * 4 + 3] = 0.0f;
            localAge[i] = 0;
        }
    }
    else if (dxCell != 0 || dyCell != 0)
    {
        for (int y = 0; y < kRiverFieldN; y++)
        {
            for (int x = 0; x < kRiverFieldN; x++)
            {
                const int sx = x + dxCell, sy = y + dyCell;
                const int di = y * kRiverFieldN + x;
                if (sx >= 0 && sx < kRiverFieldN && sy >= 0 && sy < kRiverFieldN)
                {
                    const int si = sy * kRiverFieldN + sx;
                    memcpy(&localBuf[di * 4], &g_riverField[si * 4], 4 * sizeof(float));
                    localAge[di] = g_riverFieldAge[si];
                }
                else
                {
                    localBuf[di * 4 + 0] = 0.0f;
                    localBuf[di * 4 + 1] = 0.0f;
                    localBuf[di * 4 + 2] = -1e5f;
                    localBuf[di * 4 + 3] = 0.0f;
                    localAge[di] = 0;
                }
            }
        }
    }
    else
    {
        memcpy(localBuf, g_riverField, sizeof(localBuf));
        memcpy(localAge, g_riverFieldAge, sizeof(localAge));
    }

    const uint8_t* sEnv = EngineEnv();
    auto evalCell = [&](int idx) {
        const int x = idx % kRiverFieldN;
        const int y = idx / kRiverFieldN;
        const float pt[3] = {static_cast<float>(ox + x) + 0.5f, static_cast<float>(oy + y) + 0.5f, camZ};
        float flow[3] = {};
        const float wl = getWaterLevel(eng, pt, flow);
        if (std::isfinite(wl) && wl > -1e4f && wl < 1e4f && std::fabs(wl - camZ) < 35.0f &&
            (oceanLevel <= -1e5f || std::fabs(wl - oceanLevel) > 1.0f))
        {
            float fx = std::isfinite(flow[0]) ? flow[0] : 0.0f;
            float fy = std::isfinite(flow[1]) ? flow[1] : 0.0f;
            if (std::hypot(fx, fy) <= 0.05f && sEnv)
                QueryBuoyancyFlow(sEnv, pt[0], pt[1], wl, fx, fy, 1);
            localBuf[idx * 4 + 0] = fx;
            localBuf[idx * 4 + 1] = fy;
            localBuf[idx * 4 + 2] = wl;
            localBuf[idx * 4 + 3] = 1.0f;
        }
        else
        {
            localBuf[idx * 4 + 0] = 0.0f;
            localBuf[idx * 4 + 1] = 0.0f;
            localBuf[idx * 4 + 2] = -1e5f;
            localBuf[idx * 4 + 3] = 0.0f;
        }
        localAge[idx] = 1;
    };

    int budget = 0;
    for (int y = 16; y < 48 && budget < 256; y++)
    {
        for (int x = 16; x < 48 && budget < 256; x++)
        {
            const int i = y * kRiverFieldN + x;
            if (localAge[i] == 0)
            {
                evalCell(i);
                budget++;
            }
        }
    }
    for (int i = 0; i < kRiverFieldN * kRiverFieldN && budget < 256; i++)
    {
        if (localAge[i] == 0)
        {
            evalCell(i);
            budget++;
        }
    }
    for (int k = 0; k < 64 && budget < 256; k++)
    {
        const uint32_t idx = (g_riverFieldCursor++) & (kRiverFieldN * kRiverFieldN - 1u);
        evalCell(static_cast<int>(idx));
        budget++;
    }

    int wetCells = 0, physCells = 0, slopeCells = 0;
    float slopeSpdSum = 0.0f;
    for (int y = 0; y < kRiverFieldN; y++)
    {
        for (int x = 0; x < kRiverFieldN; x++)
        {
            const int i = y * kRiverFieldN + x;
            if (localBuf[i * 4 + 3] <= 0.5f)
                continue;
            wetCells++;
            const float fx = localBuf[i * 4 + 0];
            const float fy = localBuf[i * 4 + 1];
            if (std::hypot(fx, fy) > 0.05f)
            {
                physCells++;
                continue;
            }
            const float zc = localBuf[i * 4 + 2];
            auto cellAt = [&](int cx, int cy, float& zOut) -> bool {
                if (cx < 0 || cy < 0 || cx >= kRiverFieldN || cy >= kRiverFieldN)
                    return false;
                const int ci = cy * kRiverFieldN + cx;
                if (localBuf[ci * 4 + 3] <= 0.5f)
                    return false;
                const float z = localBuf[ci * 4 + 2];
                if (std::fabs(z - zc) >= 0.85f)
                    return false;
                zOut = z;
                return true;
            };
            float zL = 0, zR = 0, zD = 0, zU = 0;
            const bool hL = cellAt(x - 1, y, zL);
            const bool hR = cellAt(x + 1, y, zR);
            const bool hD = cellAt(x, y - 1, zD);
            const bool hU = cellAt(x, y + 1, zU);
            const float gx = (hL && hR) ? ((zR - zL) * 0.5f) : (hR ? (zR - zc) : (hL ? (zc - zL) : 0.0f));
            const float gy = (hD && hU) ? ((zU - zD) * 0.5f) : (hU ? (zU - zc) : (hD ? (zc - zD) : 0.0f));
            const float gLen = std::hypot(gx, gy);
            if (gLen > 0.008f && gLen < 0.55f)
            {
                slopeCells++;
                slopeSpdSum += std::min(std::max(gLen * 28.0f, 0.85f), 3.6f);
            }
        }
    }

    AcquireSRWLockExclusive(&g_riverFieldLock);
    memcpy(g_riverField, localBuf, sizeof(localBuf));
    memcpy(g_riverFieldAge, localAge, sizeof(localAge));
    g_riverFieldOrigin[0] = ox;
    g_riverFieldOrigin[1] = oy;
    g_riverFieldEng = eng;
    g_riverFieldValid = true;
    g_riverFieldWet = wetCells;
    g_riverFieldPhys = physCells;
    g_riverFieldSlope = slopeCells;
    g_riverFieldAvgSlopeSpd = slopeCells ? (slopeSpdSum / static_cast<float>(slopeCells)) : 0.0f;
    g_riverFieldSerial++;
    ReleaseSRWLockExclusive(&g_riverFieldLock);
}

// A lamp for the GI's voxel light from a CDLight (DlssSceneInfo::lamps layout): false for the sun, fake lights, others.
bool LampData(const uint8_t* l, float* data)
{
    const uint32_t flags = *reinterpret_cast<const uint32_t*>(l + kLightFlags);
    const float radius = *reinterpret_cast<const float*>(l + kLightRadius);
    const float* o = reinterpret_cast<const float*>(l + kLightOrigin);
    const float* c = reinterpret_cast<const float*>(l + kLightColour);
    if ((flags & (kLightFlagSun | kLightFlagsFake)) || !(flags & (kLightFlagPoint | kLightFlagProjector)) || !(radius > 0.1f && radius < 200.0f) ||
        !(c[0] + c[1] + c[2] > 0.001f))
        return false;
    float dir[3] = {0, 0, -1}, cosHalf = -2;
    if (flags & kLightFlagProjector)
    {
        const float* m = reinterpret_cast<const float*>(l + kLightMatrix); // Matrix34, rows
        const float len = sqrtf(m[0] * m[0] + m[4] * m[4] + m[8] * m[8]);
        if (len > 1e-4f)
        {
            dir[0] = m[0] / len;
            dir[1] = m[4] / len;
            dir[2] = m[8] / len;
            cosHalf = cosf(*reinterpret_cast<const float*>(l + kLightProjectorFov) * 0.5f * 3.14159265f / 180.0f);
        }
    }
    const float lamp[12] = {o[0], o[1], o[2], radius, c[0], c[1], c[2], cosHalf, dir[0], dir[1], dir[2], 0};
    memcpy(data, lamp, sizeof(lamp));
    return true;
}

// Every lamp of the level by value (main thread at PreUpdate, before the game update may delete a light entity; the
// render thread picks from the copy): the light entities of C3DEngine + 0x788 but the sun's. Lamps a portal or the view
// culls keep lighting the voxels, broken ones (deleted entities) stop. -1: none read (the frame's lights instead).
constexpr int kLampSnapMax = 2048; // 128 until 2026-11-25, the first of the list: core has 554 lamps, fleet 368
constexpr int kVisSnapMax = 512;
float g_visSnap[kVisSnapMax][40]; // the level's VisAreas (DlssSceneInfo::visAreas layout), under g_lampLock
int g_visSnapCount;
SRWLOCK g_lampLock = SRWLOCK_INIT;
float g_lampSnap[kLampSnapMax][12];
int g_lampSnapCount = -1;

void SnapshotLamps()
{
    static float local[kLampSnapMax][12]; // main thread
    int n = -1;
    const auto* engine = *reinterpret_cast<const uint8_t* const*>(k3DEngineGlobal);
    if (engine)
    {
        const auto* const* entities = *reinterpret_cast<const uint8_t* const* const*>(engine + kEngineLightEntities);
        const int count = *reinterpret_cast<const int*>(engine + kEngineLightEntities + 8);
        const void* sun = *reinterpret_cast<void* const*>(engine + kEngineSunEntity);
        if (entities && count >= 0 && count < 100000)
        {
            n = 0;
            for (int i = 0; i < count && n < kLampSnapMax; i++)
                if (entities[i] && entities[i] != sun && LampData(entities[i] + kLightEntityLight, local[n]))
                    n++;
        }
    }
    // The VisAreas (static once a level is loaded; read here with the lamps): box, height range and outline.
    static float areas[kVisSnapMax][40];
    int na = 0;
    const auto* mgr = *reinterpret_cast<const uint8_t* const*>(kVisAreaManagerGlobal);
    if (mgr)
    {
        const uint8_t* const* list = *reinterpret_cast<const uint8_t* const* const*>(mgr + kVamVisAreas);
        const int count = *reinterpret_cast<const int*>(mgr + kVamVisAreas + 8);
        for (int i = 0; list && count >= 0 && count < 100000 && i < count && na < kVisSnapMax; i++)
        {
            const uint8_t* a = list[i];
            const float* box = reinterpret_cast<const float*>(a + kVisAreaBox);
            const float* pts = *reinterpret_cast<const float* const*>(a + kVisAreaPoints);
            const int np = std::min(*reinterpret_cast<const int*>(a + kVisAreaPoints + 8), 16);
            if (!a || a[0x17D] || !pts || np < 3)
                continue; // portals are not rooms
            float* d = areas[na++];
            memset(d, 0, sizeof(areas[0]));
            const float head[8] = {box[0], box[1], box[3], box[4], box[2], box[5], static_cast<float>(np), 0};
            memcpy(d, head, sizeof(head));
            for (int k = 0; k < np; k++)
            {
                d[8 + k * 2] = pts[k * 3];
                d[9 + k * 2] = pts[k * 3 + 1];
            }
        }
    }
    AcquireSRWLockExclusive(&g_lampLock);
    if (n > 0)
        memcpy(g_lampSnap, local, static_cast<size_t>(n) * sizeof(local[0]));
    g_lampSnapCount = n;
    memcpy(g_visSnap, areas, static_cast<size_t>(na) * sizeof(areas[0]));
    g_visSnapCount = na;
    ReleaseSRWLockExclusive(&g_lampLock);
}
float g_jitterX, g_jitterY;
float g_jitterSign = 1.0f;
uint64_t g_jitteredCameras[2], g_suspendedCameras; // main / weapon cameras given the jitter; cameras skipped while suspended
float g_mainProjPlain[16], g_mainProjJittered[16]; // the main camera's projection this frame without / with the jitter
uint32_t g_mainProjFrame = ~0u;                      // ... the scene (g_dlssFrame) they belong to
uint32_t g_mainProjWidth = 0, g_mainProjHeight = 0;  // ... the viewport size it was built for
uint64_t g_rejitteredLists;                          // batch lists whose projection lost the jitter, given it back
bool g_jitterSuspended; // after the scene is handed over, until the next frame's first camera (or top-level flush)
bool g_inTopFlush;      // true while inside top-level EF_EndEf3D replay on the render thread
uint64_t g_flushUnsuspends; // flushes that ended the suspension themselves (the frame's level-0 camera not seen)
bool g_topJittered;     // the projection on top of the stack carries this frame's jitter
uint32_t g_topJitterWidth, g_topJitterHeight; // the size that jitter was made for (undone with the same)
std::atomic<uint64_t> g_aaCamSkipLevel{0}, g_aaEditorVpRelaxed{0}, g_aaRejitterNear{0}, g_aaRejitterMiss{0}, g_aaFlushJitterFix{0},
    g_aaDoubleJitterSkip{0};
std::atomic<uint64_t> g_aaRefuse[7]{}; // 1..6 refuse reasons in DlssBeforeList
uint32_t g_aaDiagLogLines = 0;
bool g_jitterCheck;
bool g_dlssReset = true;
DWORD g_jitterSwitchTick;
// CRYMT_DLSS_JITTER="seq:<start s>:<step s>:<mode>,<mode>,..." for image comparisons: each mode is two signs (x, y)
// for the value given to DLSS, or R for a reference segment (jitter without DLSS). Times are from process start.
struct JitterMode
{
    float sx, sy;
    bool reference;
};
float g_jitterSignY = 1.0f;
std::vector<JitterMode> g_jitterModes;
DWORD g_jitterModeStart, g_jitterModeStep;
size_t g_jitterMode = SIZE_MAX;
bool g_jitterReference;

DWORD ProcessMilliseconds()
{
    FILETIME created, exited, kernel, user, now;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    GetSystemTimeAsFileTime(&now);
    const auto ticks = [](const FILETIME& t) { return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return static_cast<DWORD>((ticks(now) - ticks(created)) / 10000);
}

float Halton(uint32_t index, uint32_t base)
{
    float f = 1.0f, r = 0.0f;
    for (; index; index /= base)
    {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(index % base);
    }
    return r;
}

bool g_jitterOff; // CRYMT_DLSS_JITTER=0 (tests): DLSS without the camera jitter (temporal filter only)

void NextJitter()
{
    // SMAA T2x: its two subsamples in turn, (0.25, -0.25) and (-0.25, 0.25) with y up (SMAA.hlsl), so +-(0.25, 0.25) here.
    if (Dx12AaMode() == kAaSmaaT2x)
    {
        const float s = g_jitterOff || g_giControl.aaDebug == 1 ? 0.0f : (g_dlssFrame & 1) ? -0.25f : 0.25f;
        g_jitterX = g_jitterY = s;
        return;
    }
    const uint32_t phase = g_dlssFrame % 16 + 1;
    const bool noJitter = g_jitterOff || g_giControl.aaDebug == 1; // the panel's temporal AA debug: no jitter
    g_jitterX = noJitter ? 0.0f : Halton(phase, 2) - 0.5f;
    g_jitterY = noJitter ? 0.0f : Halton(phase, 3) - 0.5f;
}

void ApplyJitter(float* proj, uint32_t width, uint32_t height, float scale)
{
    proj[8] -= scale * 2.0f * g_jitterX / static_cast<float>(width);
    proj[9] += scale * 2.0f * g_jitterY / static_cast<float>(height);
}

bool ClearTopJitter(uintptr_t renderer)
{
    const bool hadFlag = g_topJittered;
    g_topJittered = false;
    if (!g_topJitterWidth || !g_topJitterHeight || (g_jitterX == 0.0f && g_jitterY == 0.0f))
        return false;
    float* p = **reinterpret_cast<float***>(renderer + kProjStackOffset);
    const float expX = -2.0f * g_jitterX / static_cast<float>(g_topJitterWidth);
    const float expY = 2.0f * g_jitterY / static_cast<float>(g_topJitterHeight);
    if (!hadFlag && (std::fabs(p[8] - expX) > 1e-5f || std::fabs(p[9] - expY) > 1e-5f))
        return false;
    if (std::fabs(p[8] - expX) > 1e-5f || std::fabs(p[9] - expY) > 1e-5f)
        return false;
    ApplyJitter(p, g_topJitterWidth, g_topJitterHeight, -1.0f);
    reinterpret_cast<void (*)(uintptr_t)>(kViewProjUpdateFn)(renderer);
    return true;
}

// Forward+ test (DlssSceneInfo::fplusLamps): the level's point lamps without shadow maps, once a frame at its first main
// camera (main still waits for the render thread then, so the list is this frame's). Cheap, so taken also while the
// test is off (the engine page's Num1 turns it on live).
uint32_t g_fplusFrame;
void FocusLog(const char* format, ...);
void FillFPlusLamps(uintptr_t renderer, uint32_t width, uint32_t height)
{
    if (g_fplusFrame == g_dlssFrame)
        return;
    g_fplusFrame = g_dlssFrame;
    const auto* r = reinterpret_cast<const uint8_t*>(renderer);
    const uint8_t* list = r + kRdLevelLights + 16;
    auto** lights = *reinterpret_cast<uint8_t** const*>(list);
    const int count = *reinterpret_cast<const int*>(list + 8);
    const float* cam = reinterpret_cast<const float*>(r + kCameraOffset);
    const float c4[4] = {cam[3], cam[7], cam[11], 1.0f};
    memcpy(g_dlssScene.fplusCam, c4, sizeof(c4));
    g_dlssScene.fplusWidth = width;
    g_dlssScene.fplusHeight = height;
    uint32_t n = 0;
    for (int i = 0; lights && i < count && i < 32; i++)
    {
        const uint8_t* l = lights[i];
        if (!l)
            continue;
        const uint32_t flags = *reinterpret_cast<const uint32_t*>(l + kLightFlags);
        const float radius = *reinterpret_cast<const float*>(l + kLightRadius);
        // As the engine's light info texture types them: 0x20 omni; 0x10 casts shadow maps (the engine's own then). Only
        // the level's light entities (0x400000: mine's and harbor's lamps 490020/490030/490050): the dynamic lights
        // without it (90020 radius 500 m, colour 8.2 on mine, 98020) are applied by the engine to some objects only, and
        // given to every tile they whitened terrain and buildings.
        if ((flags & (kLightFlagSun | kLightFlagsFake | kLightFlagProjector | 0x10)) || !(flags & kLightFlagPoint) || !(flags & 0x400000) ||
            !(radius > 0.01f && radius < 1000.0f))
            continue;
        const float* o = reinterpret_cast<const float*>(l + kLightOrigin);
        const float* c = reinterpret_cast<const float*>(l + kLightColour);
        const float lamp[8] = {o[0], o[1], o[2], 1.0f / radius, c[0], c[1], c[2], c[3]};
        memcpy(g_dlssScene.fplusLamps[n++], lamp, sizeof(lamp));
    }
    g_dlssScene.fplusCount = n;
    // Diagnostics: the list as the first main camera sees it, every 600 frames.
    static uint32_t fills;
    if (fills++ % 600 == 300)
    {
        char flags[160] = {};
        for (int i = 0, at = 0; lights && i < count && i < 12 && at < 140; i++)
            if (lights[i])
                at += snprintf(flags + at, sizeof(flags) - at, " %x", *reinterpret_cast<const uint32_t*>(lights[i] + kLightFlags));
        FocusLog("frame %llu: Forward+ at the first camera: %d lights, %u lamps taken; flags%s", static_cast<unsigned long long>(g_frame), count, n, flags);
        for (int i = 0; lights && i < count && i < 12; i++)
            if (const uint8_t* l = lights[i])
            {
                const float* o = reinterpret_cast<const float*>(l + kLightOrigin);
                const float* c = reinterpret_cast<const float*>(l + kLightColour);
                FocusLog("  light %d: flags %x radius %.2f colour %.2f %.2f %.2f %.2f, %.1f m from the camera", i,
                         *reinterpret_cast<const uint32_t*>(l + kLightFlags), *reinterpret_cast<const float*>(l + kLightRadius), c[0], c[1],
                         c[2], c[3], sqrtf((o[0] - c4[0]) * (o[0] - c4[0]) + (o[1] - c4[1]) * (o[1] - c4[1]) + (o[2] - c4[2]) * (o[2] - c4[2])));
            }
    }
}

// Editor diagnosis (2026-11-20: grey terrain flickering in Sandbox X's game mode whenever the camera jitter runs): from
// 3 s after the first HUD draw (game mode), a few hundred lines of cameras, batch lists and hand-overs with the
// projection's jitter terms (proj[8], proj[9]) into crymt_focus.txt: which passes draw with another jitter than the
// z-prepass. CRYMT_CAMTRACE=0: not.
std::atomic<DWORD> g_camTraceAt{0};
std::atomic<int> g_camTraceLines{600};
bool CamTraceOn()
{
    const DWORD at = g_camTraceAt.load(std::memory_order_relaxed);
    return at && static_cast<int>(GetTickCount() - at) >= 0 && g_camTraceLines.load(std::memory_order_relaxed) > 0;
}
void CamTraceArm()
{
    static const int mode = [] {
        wchar_t v[8] = {};
        if (!GetEnvironmentVariableW(L"CRYMT_CAMTRACE", v, 8))
            return 0;
        if (wcscmp(v, L"0") == 0)
            return -1;
        if (wcscmp(v, L"1") == 0)
            return 1;
        return 0;
    }();
    DWORD expected = 0;
    if ((g_editor && mode >= 0) || mode > 0)
        g_camTraceAt.compare_exchange_strong(expected, GetTickCount() + 3000);
}
const float* CamTraceProj(uintptr_t renderer)
{
    return **reinterpret_cast<float* const* const*>(renderer + kProjStackOffset);
}

// Runs on the main thread at the frame barrier (after WaitIdle(295)), never on the render thread.
void UpdateMainWaterSnapshot(uintptr_t renderer)
{
    if (!renderer)
        return;
    if (g_editor)
    {
        if (renderer != g_mainRenderer.load(std::memory_order_acquire) || !g_mainViewport.load(std::memory_order_acquire))
            return;
    }
    const float* cam = reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(renderer) + kCameraOffset);
    float camX = cam[3], camY = cam[7], camZ = cam[11];
    if (!std::isfinite(camX) || !std::isfinite(camY) || !std::isfinite(camZ) ||
        (camX == 0.0f && camY == 0.0f && camZ == 0.0f))
    {
        if (!g_dlssScene.valid || !std::isfinite(g_dlssScene.camPos[0]) || !std::isfinite(g_dlssScene.camPos[1]) ||
            !std::isfinite(g_dlssScene.camPos[2]))
            return;
        camX = g_dlssScene.camPos[0];
        camY = g_dlssScene.camPos[1];
        camZ = g_dlssScene.camPos[2];
    }

    MainWaterSnapshot snap{};
    const auto* terrain = *reinterpret_cast<const uint8_t* const*>(kTerrainGlobal);
    snap.oceanLevel = terrain ? *reinterpret_cast<const float*>(terrain + kTerrainOceanLevel) : -1e9f;
    void* eng = *reinterpret_cast<void**>(k3DEngineGlobal);
    snap.actorPosValid = QueryClientActorPos(snap.actorPos, camX, camY, camZ) ? 1u : 0u;
    bool riverFound = false;
    if (eng)
    {
        EnsureWaterSplashHook(eng);
        auto getOceanAnim = reinterpret_cast<void(__fastcall*)(const void*, float*, float*)>(
            (*reinterpret_cast<void* const* const*>(eng))[30]);
        float p0[4] = {}, p1[4] = {};
        getOceanAnim(eng, p0, p1);
        if (std::isfinite(p0[1]) && std::isfinite(p1[0]) && std::isfinite(p1[1]) && std::isfinite(p1[2]))
        {
            memcpy(snap.oceanParams0, p0, sizeof(p0));
            memcpy(snap.oceanParams1, p1, sizeof(p1));
            snap.oceanParamsValid = 1;
        }
        const int wfCtl = g_giControl.waterFluid.load(std::memory_order_relaxed);
        bool wfOn = wfCtl > 0;
        if (wfCtl < 0)
        {
            static const bool kEnvWfOn = [] {
                wchar_t buf[16] = {};
                if (GetEnvironmentVariableW(L"CRYMT_WATER_FLUID", buf, 16) > 0)
                    return _wtoi(buf) > 0;
                return true;
            }();
            wfOn = kEnvWfOn || g_giControl.waterTerrainWanted.load(std::memory_order_relaxed);
        }
        if (wfOn)
        {
            using GetWaterLevelFn = float(__fastcall*)(void*, const float*, float*);
            auto getWaterLevel = reinterpret_cast<GetWaterLevelFn>((*reinterpret_cast<void* const* const*>(eng))[27]);
            if (getWaterLevel)
            {
                static constexpr float kProbeOff[17][2] = {
                    {0.0f, 0.0f},    {2.5f, 0.0f},  {-2.5f, 0.0f},  {0.0f, 2.5f},   {0.0f, -2.5f},
                    {6.0f, 0.0f},    {-6.0f, 0.0f},  {0.0f, 6.0f},   {0.0f, -6.0f},
                    {14.0f, 0.0f},   {-14.0f, 0.0f}, {0.0f, 14.0f},  {0.0f, -14.0f}, {10.0f, 10.0f},
                    {-10.0f, 10.0f}, {10.0f, -10.0f}, {-10.0f, -10.0f}};
                float bestDist2 = 1e9f;
                float bestDz = 1e9f;
                float bestZ = -1e9f, bestFx = 0.0f, bestFy = 0.0f;
                float bestPtX = camX, bestPtY = camY;
                float flowCandD2 = 1e9f;
                float flowCandX = 0.0f, flowCandY = 0.0f, flowCandZ = -1e9f;
                bool found = false;
                for (const auto& off : kProbeOff)
                {
                    const float pt[3] = {camX + off[0], camY + off[1], camZ};
                    float flow[3] = {};
                    const float wl = getWaterLevel(eng, pt, flow);
                    if (std::isfinite(wl) && wl > -1e4f && wl < 1e4f && std::fabs(wl - camZ) < 35.0f &&
                        (snap.oceanLevel <= -1e5f || std::fabs(wl - snap.oceanLevel) > 1.0f))
                    {
                        const float d2 = off[0] * off[0] + off[1] * off[1];
                        const float dz = std::fabs(wl - camZ);
                        if (!found || d2 < bestDist2 - 1e-3f || (std::fabs(d2 - bestDist2) <= 1e-3f && dz < bestDz))
                        {
                            found = true;
                            bestDist2 = d2;
                            bestDz = dz;
                            bestZ = wl;
                            bestPtX = pt[0];
                            bestPtY = pt[1];
                            bestFx = std::isfinite(flow[0]) ? flow[0] : 0.0f;
                            bestFy = std::isfinite(flow[1]) ? flow[1] : 0.0f;
                        }
                        if (d2 < flowCandD2)
                        {
                            flowCandD2 = d2;
                            flowCandX = pt[0];
                            flowCandY = pt[1];
                            flowCandZ = wl;
                        }
                    }
                }
                if (found)
                {
                    const float curSpd = std::hypot(bestFx, bestFy);
                    if (curSpd <= 0.05f)
                    {
                        const uint8_t* sEnv = EngineEnv();
                        if (!QueryBuoyancyFlow(sEnv, bestPtX, bestPtY, bestZ, bestFx, bestFy, 2) && flowCandZ > -1e4f)
                            QueryBuoyancyFlow(sEnv, flowCandX, flowCandY, flowCandZ, bestFx, bestFy, 2);
                    }
                    snap.nearWaterZ = bestZ;
                    snap.nearWaterFlow[0] = bestFx;
                    snap.nearWaterFlow[1] = bestFy;
                    snap.nearWaterValid = 1;
                    riverFound = true;
                }
            }
            UpdateRiverField(eng, snap.oceanLevel, camX, camY, camZ, riverFound);
        }
        else
        {
            UpdateRiverField(eng, snap.oceanLevel, camX, camY, camZ, false);
        }
    }
    else
    {
        UpdateRiverField(nullptr, snap.oceanLevel, camX, camY, camZ, false);
    }
    UpdateWaterTerrain(eng, terrain, snap.oceanLevel, camX, camY);
    UpdateGiTerrain(eng, terrain, camX, camY);
    snap.valid = true;
    AcquireSRWLockExclusive(&g_mainWaterSnapLock);
    g_mainWaterSnap = snap;
    ReleaseSRWLockExclusive(&g_mainWaterSnapLock);
}

static float g_weaponProj4[4] = {};
static float g_weaponNearZ = 0.03f, g_weaponFarZ = 40.0f;
static bool g_weaponProjValid = false;

void DlssCamera(uintptr_t renderer, const uint8_t* camera, int level)
{
    uint32_t width, height;
    // The main camera goes to the back end for DLSS and for GI; the jitter only with DLSS.
    bool dlss = D3DLayerDlssScreen(&width, &height);
    if (!dlss && !D3DLayerScreen(&width, &height))
        return;
    if (level > 1)
    {
        g_aaCamSkipLevel.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    int sceneVp[4] = {0, 0, static_cast<int>(width), static_cast<int>(height)};
    if (g_editor)
    {
        // The editor (GetMainViewport.patch): a preview shares the device and may have the camera's size, but only a
        // camera on the main viewport's rectangle (the root EndEf3D's) with its aspect, not a recursive one, is the
        // scene's; the jitter is made for that viewport's size. Not in the game: there main reads the renderer's
        // viewport while the render thread still sets its own (shadow maps, reflections) for the frame before.
        const uint64_t mainViewport = g_mainViewport.load(std::memory_order_acquire);
        const int* vp = reinterpret_cast<const int*>(renderer + kViewportOffset);
        const float vpAspect = *reinterpret_cast<const float*>(camera + kCamAspect);
        if (!mainViewport || !ValidViewportRect(vp) || PackViewportRect(vp) != mainViewport ||
            std::fabs(vpAspect - static_cast<float>(vp[2]) / static_cast<float>(vp[3])) > 0.02f)
            return;
        width = static_cast<uint32_t>(vp[2]);
        height = static_cast<uint32_t>(vp[3]);
        if (width < 640 || height < 360)
            dlss = false;
        sceneVp[0] = vp[0];
        sceneVp[1] = vp[1];
        sceneVp[2] = vp[2];
        sceneVp[3] = vp[3];
    }
    g_topJittered = false;
    static float frameFov = 1.0f; // the frame's camera as the 3D engine sets it (level 0)
    if (level == 0)
    {
        g_jitterSuspended = false; // the 3D engine sets the next frame's camera
        frameFov = *reinterpret_cast<const float*>(camera + kCamFov);
    }
    const float aspect = *reinterpret_cast<const float*>(camera + kCamAspect);
    const float fov = *reinterpret_cast<const float*>(camera + kCamFov);
    const float nearZ = *reinterpret_cast<const float*>(camera + kCamNear);
    if (g_jitterSuspended && dlss)
        g_suspendedCameras++;
    // Not the screen's camera: another aspect (shadow maps, the sky's band), or a narrow one (fov < 0.2) unless it is
    // the frame's own (the binoculars' second zoom, fov 0.13, had no main camera: no DLAA, the GI of the frame before;
    // letting every narrow camera through made objects flicker - some other camera of the screen's aspect took over).
    if (g_jitterSuspended || std::fabs(aspect - static_cast<float>(width) / static_cast<float>(height)) > 0.02f ||
        (nearZ >= 0.1f && fov < 0.2f && std::fabs(fov - frameFov) > 0.002f))
        return;
    float* proj = **reinterpret_cast<float***>(renderer + kProjStackOffset);
    if (nearZ < 0.1f && level <= 1)
    {
        g_weaponProj4[0] = proj[0];
        g_weaponProj4[1] = proj[5];
        g_weaponProj4[2] = proj[10];
        g_weaponProj4[3] = proj[14];
        g_weaponNearZ = nearZ;
        g_weaponFarZ = *reinterpret_cast<const float*>(camera + kCamFar);
        g_weaponProjValid = std::fabs(proj[0]) > 1e-4f && std::fabs(proj[5]) > 1e-4f;
    }
    if (nearZ >= 0.1f) // the main camera, not the weapon's
    {
        memcpy(g_dlssScene.view, **reinterpret_cast<float***>(renderer + kModelViewStackOffset), sizeof(g_dlssScene.view));
        memcpy(g_dlssScene.proj, proj, sizeof(g_dlssScene.proj));
        const float* camMatrix = reinterpret_cast<const float*>(camera); // CCamera: Matrix34 at +0, the place in m03 m13 m23
        g_dlssScene.camPos[0] = camMatrix[3];
        g_dlssScene.camPos[1] = camMatrix[7];
        g_dlssScene.camPos[2] = camMatrix[11];
        g_dlssScene.camPos[3] = 1.0f;
        g_dlssScene.nearZ = nearZ;
        g_dlssScene.farZ = *reinterpret_cast<const float*>(camera + kCamFar);
        g_dlssScene.fov = fov;
        g_dlssScene.aspect = aspect;
        g_dlssScene.valid = 1;
        memcpy(g_dlssScene.sceneVp, sceneVp, sizeof(sceneVp));
        g_dlssScene.shiftU = dlss ? g_jitterX / static_cast<float>(width) : 0.0f;
        g_dlssScene.shiftV = dlss ? g_jitterY / static_cast<float>(height) : 0.0f;
        if (level <= 1) // not a reflection's camera
        {
            g_dlssScene.frameTime = g_timerSnap ? g_tFrame[0] : 0.0f;
            g_dlssScene.time = g_timerSnap ? g_tCurr[0] : 0.0f;
            MainWaterSnapshot snap{};
            AcquireSRWLockShared(&g_mainWaterSnapLock);
            snap = g_mainWaterSnap;
            ReleaseSRWLockShared(&g_mainWaterSnapLock);
            if (snap.valid)
            {
                g_dlssScene.oceanLevel = snap.oceanLevel;
                memcpy(g_dlssScene.oceanParams0, snap.oceanParams0, sizeof(snap.oceanParams0));
                memcpy(g_dlssScene.oceanParams1, snap.oceanParams1, sizeof(snap.oceanParams1));
                g_dlssScene.oceanParamsValid = snap.oceanParamsValid;
                g_dlssScene.nearWaterValid = snap.nearWaterValid;
                g_dlssScene.nearWaterZ = snap.nearWaterZ;
                g_dlssScene.nearWaterFlow[0] = snap.nearWaterFlow[0];
                g_dlssScene.nearWaterFlow[1] = snap.nearWaterFlow[1];
                g_dlssScene.actorPosValid = snap.actorPosValid;
                memcpy(g_dlssScene.actorPos, snap.actorPos, sizeof(snap.actorPos));
            }
            else
            {
                g_dlssScene.oceanLevel = -1e9f;
                g_dlssScene.oceanParamsValid = 0;
                g_dlssScene.nearWaterValid = 0;
                g_dlssScene.nearWaterZ = -1e9f;
                g_dlssScene.nearWaterFlow[0] = g_dlssScene.nearWaterFlow[1] = 0.0f;
                g_dlssScene.actorPosValid = 0;
            }
            AcquireSRWLockExclusive(&g_waterSplashLock);
            uint32_t avail = g_waterSplashWrite - g_waterSplashRead;
            if (avail > 32u)
            {
                g_waterSplashRead = g_waterSplashWrite - 32u;
                avail = 32u;
            }
            const uint32_t take = avail > 8u ? 8u : avail;
            for (uint32_t i = 0; i < take; i++)
            {
                const uint32_t idx = (g_waterSplashRead + i) & 31u;
                memcpy(g_dlssScene.waterSplashes[i], g_waterSplashes[idx], 4 * sizeof(float));
                g_dlssScene.waterSplashZ[i] = g_waterSplashes[idx][4];
            }
            g_waterSplashRead += take;
            ReleaseSRWLockExclusive(&g_waterSplashLock);
            g_dlssScene.waterSplashCount = take;
            memcpy(g_dlssScene.weaponProj, g_weaponProj4, sizeof(g_weaponProj4));
            g_dlssScene.weaponNearZ = g_weaponNearZ;
            g_dlssScene.weaponFarZ = g_weaponFarZ;
            g_dlssScene.weaponProjValid = g_weaponProjValid ? 1u : 0u;
            g_dlssScene.padWeapon = 0;
            FillFPlusLamps(renderer, width, height);
            D3DLayerCamera(&g_dlssScene);
        }
    }
    if (!dlss)
        return;
    const bool mainCamera = nearZ >= 0.1f;
    if (mainCamera)
        memcpy(g_mainProjPlain, proj, sizeof(g_mainProjPlain));
    const float expX = -2.0f * g_jitterX / static_cast<float>(width);
    const float expY = 2.0f * g_jitterY / static_cast<float>(height);
    if (std::fabs(proj[8] - expX) <= 1e-5f && std::fabs(proj[9] - expY) <= 1e-5f)
    {
        g_aaDoubleJitterSkip.fetch_add(1, std::memory_order_relaxed);
    }
    else
    {
        static int nonzeroProjLogs = 0;
        if ((std::fabs(proj[8]) > 1e-5f || std::fabs(proj[9]) > 1e-5f) && nonzeroProjLogs < 10)
        {
            nonzeroProjLogs++;
            FocusLog("dlss nonzero proj8/9 before jitter: near=%.3f p8=%.6f p9=%.6f exp=%.6f %.6f", nearZ, proj[8], proj[9], expX, expY);
        }
        ApplyJitter(proj, width, height, 1.0f);
    }
    if (mainCamera)
    {
        memcpy(g_mainProjJittered, proj, sizeof(g_mainProjJittered));
        g_mainProjFrame = g_dlssFrame;
        g_mainProjWidth = width;
        g_mainProjHeight = height;
    }
    g_topJittered = true;
    g_topJitterWidth = width;
    g_topJitterHeight = height;
    g_jitteredCameras[mainCamera ? 0 : 1]++;
}

// A batch list of the top scene (level 1) drawn with the main camera's projection WITHOUT this frame's jitter: the engine
// set it again past SetCamera (Sandbox X's game mode on island, 2026-11-20: after the shadow maps the first ~170 z-prepass
// lists, the terrain's among them, had proj[8] = proj[9] = 0 while DETAIL / GENERAL drew jittered; their depth-equal
// tests failed and the terrain went grey, flickering with the jitter). The jitter is put back on that exact matrix.
void RejitterList(uintptr_t renderer)
{
    if (g_giControl.aaDebug == 5 || g_jitterSuspended || g_mainProjFrame != g_dlssFrame || !g_mainProjWidth || !g_mainProjHeight ||
        (g_jitterX == 0.0f && g_jitterY == 0.0f) || *reinterpret_cast<const int*>(kRecurseLevel) != 1)
        return;
    const int list = *reinterpret_cast<const int*>(renderer + kBatchListOffset);
    if (list >= kListHdrPostProcess && list <= 11)
        return;
    float* p = **reinterpret_cast<float***>(renderer + kProjStackOffset);
    if (memcmp(p, g_mainProjPlain, sizeof(g_mainProjPlain)) == 0)
    {
        p[8] = g_mainProjJittered[8];
        p[9] = g_mainProjJittered[9];
        reinterpret_cast<void (*)(uintptr_t)>(kViewProjUpdateFn)(renderer);
        g_topJittered = true;
        g_topJitterWidth = g_mainProjWidth;
        g_topJitterHeight = g_mainProjHeight;
        g_rejitteredLists++;
        return;
    }
    if (p[8] == 0.0f && p[9] == 0.0f && std::fabs(p[11] + 1.0f) < 1e-4f && std::fabs(p[15]) < 1e-4f)
    {
        const bool offDiagZero = std::fabs(p[1]) < 1e-5f && std::fabs(p[2]) < 1e-5f && std::fabs(p[3]) < 1e-5f &&
                                 std::fabs(p[4]) < 1e-5f && std::fabs(p[6]) < 1e-5f && std::fabs(p[7]) < 1e-5f &&
                                 std::fabs(p[12]) < 1e-5f && std::fabs(p[13]) < 1e-5f;
        const bool sameScale = std::fabs(p[0] - g_mainProjPlain[0]) <= 1e-3f * std::fabs(g_mainProjPlain[0]) + 1e-5f &&
                               std::fabs(p[5] - g_mainProjPlain[5]) <= 1e-3f * std::fabs(g_mainProjPlain[5]) + 1e-5f;
        const bool nearWeaponProj = p[0] > 0.1f && p[5] > 0.1f && p[14] < 0.0f && p[14] > -0.2f &&
                                    p[10] < -0.99f && p[10] > -1.2f &&
                                    std::fabs((p[5] / p[0]) - (g_mainProjPlain[5] / g_mainProjPlain[0])) <= 0.02f;
        bool vpOk = true;
        const int* vp = reinterpret_cast<const int*>(renderer + kViewportOffset);
        if (g_editor)
        {
            const uint64_t mainViewport = g_mainViewport.load(std::memory_order_acquire);
            vpOk = (mainViewport && ValidViewportRect(vp) && PackViewportRect(vp) == mainViewport) ||
                   (vp[2] == static_cast<int>(g_mainProjWidth) && vp[3] == static_cast<int>(g_mainProjHeight));
        }
        if (offDiagZero && (sameScale || nearWeaponProj) && vpOk)
        {
            if (nearWeaponProj)
            {
                g_weaponProj4[0] = p[0];
                g_weaponProj4[1] = p[5];
                g_weaponProj4[2] = p[10];
                g_weaponProj4[3] = p[14];
                const float nEst = (p[10] < -1.0001f) ? (p[14] / (p[10] - 1.0f)) : 0.03f;
                const float fEst = (p[10] < -1.0001f) ? (p[14] / (p[10] + 1.0f)) : 40.0f;
                g_weaponNearZ = (nEst > 0.005f && nEst < 0.2f) ? nEst : 0.03f;
                g_weaponFarZ = (fEst > 1.0f && fEst < 200.0f) ? fEst : 40.0f;
                g_weaponProjValid = true;
            }
            p[8] = g_mainProjJittered[8];
            p[9] = g_mainProjJittered[9];
            reinterpret_cast<void (*)(uintptr_t)>(kViewProjUpdateFn)(renderer);
            g_topJittered = true;
            g_topJitterWidth = g_mainProjWidth;
            g_topJitterHeight = g_mainProjHeight;
            g_rejitteredLists++;
            g_aaRejitterNear.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        g_aaRejitterMiss.fetch_add(1, std::memory_order_relaxed);
        if (g_jitterCheck || g_aaDiagLogLines < 20)
        {
            g_aaDiagLogLines++;
            FocusLog("rejitter miss frame %llu list %d vp %d,%d %dx%d p=%.5g,%.5g,%.5g,%.5g vs plain %.5g,%.5g",
                     static_cast<unsigned long long>(g_frame), list, vp[0], vp[1], vp[2], vp[3], p[0], p[5], p[10], p[14],
                     g_mainProjPlain[0], g_mainProjPlain[5]);
        }
    }
}

// CRYMT_JITTERCHECK=1 (diagnosis 2026-11-21, Sandbox X's game mode: in ~3 % of frames most of the scene went pale for one
// frame with a temporal anti-aliasing): every top-scene batch list of the main renderer, after RejitterList, against this
// frame's jitter; a frame with lists off it gets one focus line at its scene hand-over (g_frame matches the frame stream's
// ids): per batch filter, lists without jitter / with another one.
uint32_t g_jcLists, g_jcNone[13], g_jcOther[13];
float g_jcOtherX, g_jcOtherY;
uint64_t g_jcFrames, g_jcBadFrames;
int g_jcLines;
// ... and per top-level flush (2026-11-21: the pale frames were flushes without a scene hand-over): the main renderer's
// top-scene lists, its top-level HDR post-processing lists, whether DlssBeforeList handed the scene over, else why not
// (1 this scene already handed over, 2 another renderer, 3 no camera this frame, 4 no main viewport, 5 bad viewport,
// 6 another viewport than the main one).
uint32_t g_jcFlushLists;
int g_jcHdr, g_jcRefuse;
bool g_jcHanded;
int g_jcVp[4];
uint64_t g_jcMainVp, g_jcNoHandover;

void JitterCheckFlushEnd()
{
    if (!g_jitterCheck)
        return;
    if (g_jcFlushLists && !g_jcHanded)
    {
        g_jcNoHandover++;
        static const char* const kWhy[] = {"-", "this scene already handed over", "another renderer", "no camera this frame", "no main viewport",
                                           "bad viewport", "another viewport"};
        if (g_jcLines++ < 4000)
            FocusLog("jittercheck frame %llu: flush without a hand-over: %u main top-scene lists, HDR post lists %d, refused: %s; viewport %d,%d %dx%d, main %d,%d %ux%u",
                     static_cast<unsigned long long>(g_frame), g_jcFlushLists, g_jcHdr, kWhy[g_jcRefuse >= 0 && g_jcRefuse <= 6 ? g_jcRefuse : 0],
                     g_jcVp[0], g_jcVp[1], g_jcVp[2], g_jcVp[3], static_cast<int16_t>(g_jcMainVp), static_cast<int16_t>(g_jcMainVp >> 16),
                     static_cast<unsigned>(static_cast<uint16_t>(g_jcMainVp >> 32)), static_cast<unsigned>(static_cast<uint16_t>(g_jcMainVp >> 48)));
    }
    g_jcFlushLists = 0;
    g_jcHdr = g_jcRefuse = 0;
    g_jcHanded = false;
    memset(g_jcVp, 0, sizeof(g_jcVp));
}

void JitterCheckList(uintptr_t renderer, uint32_t filter)
{
    if (!g_jitterCheck || g_jitterSuspended || (g_jitterX == 0.0f && g_jitterY == 0.0f) || *reinterpret_cast<const int*>(kRecurseLevel) != 1)
        return;
    const float* p = **reinterpret_cast<float* const* const*>(renderer + kProjStackOffset);
    g_jcLists++;
    const bool none = p[8] == 0.0f && p[9] == 0.0f;
    const bool other = !none && g_mainProjFrame == g_dlssFrame && (p[8] != g_mainProjJittered[8] || p[9] != g_mainProjJittered[9]);
    if (!none && !other)
        return;
    if (other)
    {
        g_jcOtherX = p[8];
        g_jcOtherY = p[9];
    }
    for (int b = 0; b < 13; b++)
        if (filter & (1u << b))
            (none ? g_jcNone : g_jcOther)[b]++;
}

void JitterCheckScene()
{
    if (!g_jitterCheck || g_jcLists == 0)
        return;
    g_jcFrames++;
    static const char* const kNames[] = {"GENERAL", "TRANSP", "DETAIL", "Z", "GLOW", "SCATTER", "PREPROC", "MOTIONBLUR", "REFRACT",
                                         "MULTILAYERS", "CAUSTICS", "CUSTOM", "RAIN"};
    char text[512];
    int n = 0;
    for (int b = 0; b < 13 && n < 440; b++)
        if (g_jcNone[b] || g_jcOther[b])
            n += snprintf(text + n, sizeof(text) - n, " %s %u/%u", kNames[b], g_jcNone[b], g_jcOther[b]);
    if (n)
    {
        g_jcBadFrames++;
        if (g_jcLines++ < 4000)
            FocusLog("jittercheck frame %llu scene %u: %u lists, off this frame's jitter (none/other):%s; jitter %.6f %.6f, other %.6f %.6f%s",
                     static_cast<unsigned long long>(g_frame), g_dlssFrame, g_jcLists, text, g_mainProjJittered[8], g_mainProjJittered[9],
                     g_jcOtherX, g_jcOtherY, g_mainProjFrame == g_dlssFrame ? "" : " (main camera not set this scene)");
    }
    g_jcLists = 0;
    memset(g_jcNone, 0, sizeof(g_jcNone));
    memset(g_jcOther, 0, sizeof(g_jcOther));
}

// Replaces SetCamera's call of the view-projection update (thunk: rdx = the CCamera from rdi, r8 = SetCamera's caller).
extern "C" void CameraMatricesHook(uintptr_t renderer, const uint8_t* camera, uintptr_t caller)
{
    const int level = *reinterpret_cast<const int*>(kRecurseLevel);
    // The editor: the renderer is gRenDev as the root EndEf3D found it (GetMainViewport.patch).
    const bool mainRenderer = renderer == (g_editor ? g_mainRenderer.load(std::memory_order_acquire) : g_renderer);
    NoteCamera(caller, level, mainRenderer, camera);
    const bool onRt = GetCurrentThreadId() == g_rtTid;
    if (mainRenderer && onRt)
        DlssCamera(renderer, camera, level);
    if (CamTraceOn())
    {
        g_camTraceLines--;
        const int* vp = reinterpret_cast<const int*>(renderer + kViewportOffset);
        const float* p = CamTraceProj(renderer);
        FocusLog("camtrace cam L%d %s rt %d caller %llx vp %d,%d %dx%d fov %.4f aspect %.4f near %.3f proj8 %.6f proj9 %.6f jit %.3f %.3f susp %d top %d",
                 level, mainRenderer ? "main" : "other", onRt ? 1 : 0, static_cast<unsigned long long>(caller), vp[0], vp[1], vp[2], vp[3],
                 *reinterpret_cast<const float*>(camera + kCamFov), *reinterpret_cast<const float*>(camera + kCamAspect),
                 *reinterpret_cast<const float*>(camera + kCamNear), p[8], p[9], g_jitterX, g_jitterY, g_jitterSuspended ? 1 : 0, g_topJittered ? 1 : 0);
    }
    reinterpret_cast<void (*)(uintptr_t)>(kViewProjUpdateFn)(renderer);
}

// Before the first HDR post-processing batch list of the top level in a frame.
void DlssBeforeList(uintptr_t renderer)
{
    if (*reinterpret_cast<const int*>(kRecurseLevel) != 1 || *reinterpret_cast<const int*>(renderer + kBatchListOffset) != kListHdrPostProcess)
        return;
    if (g_jitterCheck && GetCurrentThreadId() == g_rtTid)
        g_jcHdr++;
    if (g_dlssSceneFrame == g_dlssFrame)
    {
        g_aaRefuse[1].fetch_add(1, std::memory_order_relaxed);
        g_jcRefuse = 1;
        return;
    }
    if (g_editor)
    {
        // The editor: only the main renderer's post-processing on the main viewport, with this frame's camera seen
        // (GetMainViewport.patch); a preview's does not hand its picture over as the scene.
        const uintptr_t mainR = g_mainRenderer.load(std::memory_order_acquire);
        const uint64_t mainViewport = g_mainViewport.load(std::memory_order_acquire);
        const int* vp = reinterpret_cast<const int*>(renderer + kViewportOffset);
        int refuse = renderer != mainR               ? 2
                     : !g_dlssScene.valid            ? 3
                     : !mainViewport                 ? 4
                     : !ValidViewportRect(vp)        ? 5
                     : PackViewportRect(vp) != mainViewport ? 6
                                                     : 0;
        if (refuse == 6 && g_dlssScene.valid && g_mainProjFrame == g_dlssFrame && g_inTopFlush)
        {
            g_aaEditorVpRelaxed.fetch_add(1, std::memory_order_relaxed);
            if (g_jitterCheck || g_aaDiagLogLines < 40)
            {
                g_aaDiagLogLines++;
                FocusLog("aa diag frame %llu: editor vp relaxed before HDRPP (vp %d,%d %dx%d vs main %d,%d %ux%u)",
                         static_cast<unsigned long long>(g_frame), vp[0], vp[1], vp[2], vp[3],
                         static_cast<int16_t>(mainViewport), static_cast<int16_t>(mainViewport >> 16),
                         static_cast<unsigned>(static_cast<uint16_t>(mainViewport >> 32)),
                         static_cast<unsigned>(static_cast<uint16_t>(mainViewport >> 48)));
            }
            refuse = 0;
        }
        if (refuse)
        {
            g_aaRefuse[refuse].fetch_add(1, std::memory_order_relaxed);
            g_jcRefuse = refuse;
            memcpy(g_jcVp, vp, sizeof(g_jcVp));
            g_jcMainVp = mainViewport;
            if (g_jitterCheck || g_aaDiagLogLines < 40)
            {
                g_aaDiagLogLines++;
                FocusLog("aa diag frame %llu: DlssBeforeList refuse=%d vp %d,%d %dx%d main %d,%d %ux%u valid %d topFlush %d",
                         static_cast<unsigned long long>(g_frame), refuse, vp[0], vp[1], vp[2], vp[3],
                         static_cast<int16_t>(mainViewport), static_cast<int16_t>(mainViewport >> 16),
                         static_cast<unsigned>(static_cast<uint16_t>(mainViewport >> 32)),
                         static_cast<unsigned>(static_cast<uint16_t>(mainViewport >> 48)), g_dlssScene.valid ? 1 : 0, g_inTopFlush ? 1 : 0);
            }
            if (renderer == mainR && g_inTopFlush)
                ClearTopJitter(renderer);
            return;
        }
    }
    g_jcHanded = true;
    g_dlssSceneFrame = g_dlssFrame;
    g_dlssScenes++;
    // CRYMT_LIGHTLOG=1 (diagnostics): the frame's level-1 lights whenever the set changes from the frame before (world
    // frames 100-1500), to logs\mt\crymt_lightlog.txt: lamps that come and go for a frame.
    static const bool lightLog = GetEnvironmentVariableW(L"CRYMT_LIGHTLOG", nullptr, 0) != 0;
    if (lightLog && g_frame >= 100 && g_frame <= 1500)
    {
        static std::string previous;
        const auto* r = reinterpret_cast<const uint8_t*>(renderer);
        const uint8_t* list = r + kRdLevelLights + 16;
        auto** lights = *reinterpret_cast<uint8_t** const*>(list);
        const int count = *reinterpret_cast<const int*>(list + 8);
        std::string now;
        char item[160];
        for (int i = 0; lights && i < count && i < 32; i++)
        {
            const float* o = reinterpret_cast<const float*>(lights[i] + kLightOrigin);
            const float* c = reinterpret_cast<const float*>(lights[i] + kLightColour);
            sprintf_s(item, " (%.1f %.1f %.1f r%.1f c%.2f f%x)", o[0], o[1], o[2], *reinterpret_cast<const float*>(lights[i] + kLightRadius),
                      c[0] + c[1] + c[2], *reinterpret_cast<const uint32_t*>(lights[i] + kLightFlags));
            now += item;
        }
        if (now != previous)
        {
            FILE* f = nullptr;
            if (fopen_s(&f, CryMTLog("crymt_lightlog.txt").c_str(), g_frame == 100 || previous.empty() ? "w" : "a") == 0 && f)
            {
                fprintf(f, "frame %llu: %d lights%s\n", static_cast<unsigned long long>(g_frame), count, now.c_str());
                fclose(f);
            }
            previous = now;
        }
    }
    if (g_jitterSwitchTick && GetTickCount() >= g_jitterSwitchTick)
    {
        g_jitterSwitchTick = 0;
        g_jitterSign = -g_jitterSign;
        g_jitterSignY = -g_jitterSignY;
        g_dlssReset = true;
    }
    if (!g_jitterModes.empty())
    {
        const DWORD now = ProcessMilliseconds();
        const size_t mode = now < g_jitterModeStart ? 0 : std::min<size_t>((now - g_jitterModeStart) / g_jitterModeStep, g_jitterModes.size() - 1);
        if (mode != g_jitterMode)
        {
            g_jitterMode = mode;
            g_jitterSign = g_jitterModes[mode].sx;
            g_jitterSignY = g_jitterModes[mode].sy;
            g_jitterReference = g_jitterModes[mode].reference;
            g_dlssReset = true;
        }
    }
    g_dlssScene.jitterX = g_jitterSign * g_jitterX;
    g_dlssScene.jitterY = g_jitterSignY * g_jitterY;
    if (g_jitterReference)
        g_dlssScene.valid = 0; // reference segment: jitter without DLSS
    g_dlssScene.frame = g_dlssFrame;
    g_dlssScene.reset = g_dlssReset;
    g_dlssScene.time = g_timerSnap ? g_tCurr[0] : 0.0f;
    g_dlssScene.frameTime = g_timerSnap ? g_tFrame[0] : 0.0f;
    memcpy(g_dlssScene.viewLate, reinterpret_cast<const uint8_t*>(renderer) + 0x50, sizeof(g_dlssScene.viewLate));
    memcpy(g_dlssScene.viewPrevLate, reinterpret_cast<const uint8_t*>(renderer) + 0xD0, sizeof(g_dlssScene.viewPrevLate));
    memcpy(g_dlssScene.viewStackLate, **reinterpret_cast<float***>(renderer + kModelViewStackOffset), sizeof(g_dlssScene.viewStackLate));
    g_dlssReset = false;
    // The sun for the GI's voxel light: the level-1 light farthest away (its origin is the sun ~1000 km out; CRYMT_SUNDUMP
    // on island: one light, origin (-823130, 509032, 252289), colour at +0x1C 8.25 6.90 5.16 1).
    {
        const auto* r = reinterpret_cast<const uint8_t*>(renderer);
        const uint8_t* list = r + kRdLevelLights + 16;
        auto** lights = *reinterpret_cast<uint8_t** const*>(list);
        const int count = *reinterpret_cast<const int*>(list + 8);
        const float* cam = reinterpret_cast<const float*>(r + kCameraOffset);
        float best = 1e8f; // squared metres: 10 km
        static uint32_t handovers;
        if (handovers++ % 600 == 300)
        {
            char flags[160] = {};
            for (int i = 0, at = 0; lights && i < count && i < 12 && at < 140; i++)
                if (lights[i])
                    at += snprintf(flags + at, sizeof(flags) - at, " %x", *reinterpret_cast<const uint32_t*>(lights[i] + kLightFlags));
            FocusLog("frame %llu: Forward+ at the hand-over: %d lights; flags%s", static_cast<unsigned long long>(g_frame), count, flags);
        }
        memset(g_dlssScene.sun, 0, sizeof(g_dlssScene.sun));
        for (int i = 0; lights && i < count && i < 32; i++)
        {
            const float* o = reinterpret_cast<const float*>(lights[i] + kLightOrigin);
            const float d[3] = {o[0] - cam[3], o[1] - cam[7], o[2] - cam[11]};
            const float dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
            if (dd <= best)
                continue;
            best = dd;
            const float inv = 1.0f / sqrtf(dd);
            const float* c = reinterpret_cast<const float*>(lights[i] + kLightColour);
            const float sun[8] = {d[0] * inv, d[1] * inv, d[2] * inv, 1, c[0], c[1], c[2], 0};
            memcpy(g_dlssScene.sun, sun, sizeof(sun));
        }
        // The lamps: the level's lamps (SnapshotLamps) or, without them, the frame's point lights and projectors but
        // those within 1.5 m of the camera (the flashlight, muzzle flashes: they move with the view); the kGiLamps nearest the
        // camera: those whose radius holds it first, by how deep it is in it, then by their edge (by the edge alone a big
        // lamp far away went before the small ones around the camera); those taken the last time keep a little lead. The player's flashlight (a projector within 1.5 m) is taken in either case: it is no
        // level lamp, and only lit the voxels through the screen's colour (the user, 2026-11-15: the shotgun's flashlight
        // showed in the GI with the voxel cones, not with the probes). CRYMT_GI_FLASHLIGHT=0: not.
        struct Lamp
        {
            float key;
            float data[12];
        };
        static Lamp found[kLampSnapMax];
        int lampCount = 0;
        const auto lampKey = [&cam](const float* l) {
            const float d[3] = {l[0] - cam[3], l[1] - cam[7], l[2] - cam[11]};
            const float dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            return dist < l[3] ? dist / l[3] - 1.0f : dist - l[3];
        };
        // The VisAreas: the 16 nearest the camera within 40 m of their box.
        struct Area
        {
            float key;
            int index;
        };
        static Area nearAreas[kVisSnapMax];
        int areaCount = 0;
        AcquireSRWLockShared(&g_lampLock);
        const bool level = g_lampSnapCount >= 0;
        for (int i = 0; level && i < g_lampSnapCount; i++)
            if (lampKey(g_lampSnap[i]) < 70.0f) // the geometry's voxels reach +-64 m
                memcpy(found[lampCount++].data, g_lampSnap[i], sizeof(g_lampSnap[i]));
        for (int i = 0; i < g_visSnapCount; i++)
        {
            const float* a = g_visSnap[i];
            const float dx = std::max({a[0] - cam[3], cam[3] - a[2], 0.0f}), dy = std::max({a[1] - cam[7], cam[7] - a[3], 0.0f}),
                        dz = std::max({a[4] - cam[11], cam[11] - a[5], 0.0f});
            const float key = sqrtf(dx * dx + dy * dy + dz * dz);
            if (key < 40.0f)
                nearAreas[areaCount++] = {key, i};
        }
        std::sort(nearAreas, nearAreas + areaCount, [](const Area& a, const Area& b) { return a.key < b.key; });
        g_dlssScene.visAreaCount = static_cast<uint32_t>(std::min(areaCount, 16));
        for (uint32_t i = 0; i < g_dlssScene.visAreaCount; i++)
            memcpy(g_dlssScene.visAreas[i], g_visSnap[nearAreas[i].index], sizeof(g_dlssScene.visAreas[i]));
        ReleaseSRWLockShared(&g_lampLock);
        for (int i = 0; !level && lights && i < count && i < 32; i++)
        {
            const float* o = reinterpret_cast<const float*>(lights[i] + kLightOrigin);
            const float d[3] = {o[0] - cam[3], o[1] - cam[7], o[2] - cam[11]};
            if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] >= 1.5f * 1.5f && LampData(lights[i], found[lampCount].data))
                lampCount++;
        }
        static const bool flashlight = !(GetEnvironmentVariableW(L"CRYMT_GI_FLASHLIGHT", nullptr, 0) &&
                                         [] {
                                             wchar_t v[8] = {};
                                             GetEnvironmentVariableW(L"CRYMT_GI_FLASHLIGHT", v, 8);
                                             return wcscmp(v, L"0") == 0;
                                         }());
        for (int i = 0; flashlight && lights && i < count && i < 32 && lampCount < kLampSnapMax; i++)
        {
            const uint32_t flags = *reinterpret_cast<const uint32_t*>(lights[i] + kLightFlags);
            const float* o = reinterpret_cast<const float*>(lights[i] + kLightOrigin);
            const float d[3] = {o[0] - cam[3], o[1] - cam[7], o[2] - cam[11]};
            if ((flags & kLightFlagProjector) && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < 1.5f * 1.5f &&
                LampData(lights[i], found[lampCount].data))
            {
                lampCount++;
                g_flashlightLamps++;
            }
        }
        for (int i = 0; i < lampCount; i++)
        {
            const float* l = found[i].data;
            found[i].key = lampKey(l);
            for (uint32_t k = 0; k < g_dlssScene.lampCount; k++)
                if (!memcmp(g_dlssScene.lamps[k], l, 4 * sizeof(float)))
                {
                    found[i].key -= found[i].key < 0 ? 0.1f : 1.0f;
                    break;
                }
        }
        std::sort(found, found + lampCount, [](const Lamp& a, const Lamp& b) { return a.key < b.key; });
        g_dlssScene.lampCount = static_cast<uint32_t>(std::min(lampCount, kGiLamps));
        for (uint32_t i = 0; i < g_dlssScene.lampCount; i++)
            memcpy(g_dlssScene.lamps[i], found[i].data, sizeof(found[i].data));
    }
    if (CamTraceOn())
    {
        g_camTraceLines--;
        FocusLog("camtrace scene done: jitter %.3f %.3f, top jittered %d (%ux%u)", g_jitterX, g_jitterY, g_topJittered ? 1 : 0, g_topJitterWidth,
                 g_topJitterHeight);
    }
    JitterCheckScene();
    // Commit deferred render targets and depth before hand-over so SceneDone sees the real targets.
    reinterpret_cast<void(__fastcall*)(uintptr_t, int)>(kSetTargetsFn)(renderer, 0);
    D3DLayerSceneDone(&g_dlssScene);
    g_dlssScene.valid = 0;
    // Post-processing and the HUD see the camera without jitter: undo it on the current projection.
    // With the size the jitter was made for (the editor's viewport is not the screen's: GetMainViewport.patch).
    ClearTopJitter(renderer);
    g_jitterSuspended = true;
    g_dlssFrame++;
    NextJitter();
}

void DlssFlushEnd(uintptr_t renderer)
{
    if (!g_dlssOn)
        return;
    if (ClearTopJitter(renderer))
    {
        g_aaFlushJitterFix.fetch_add(1, std::memory_order_relaxed);
        g_jitterSuspended = true;
        if (g_aaDiagLogLines < 40)
        {
            g_aaDiagLogLines++;
            FocusLog("aa diag frame %llu: flush ended with jitter still on proj stack, cleared", static_cast<unsigned long long>(g_frame));
        }
    }
}

// LightSortHook's counts: frames sorted, with more than 32 lights in view, lights that came in for another; the most in view.
uint64_t g_lightPickFrames, g_lightPickOver, g_lightPickSwaps;
int g_lightPickMost;
extern uint64_t g_lightsHeld, g_lightHoldRefused[3];
int FullOpacityNow(); // below: the opacity under many lights kept, now
bool ApplyFullOpacity(); // below: the switch's byte written (main, once a frame)
void WriteLightCapStats(FILE* f); // below: the 3D engine's lights a frame vs its cap
void DlssWriteStats(FILE* f)
{
    if (!g_dlssOn)
        return;
    if (g_editor)
    {
        const uint64_t viewport = g_mainViewport.load(std::memory_order_acquire);
        fprintf(f, "editor's main viewport: gRenDev %llx, EndEf3D %llx, rect %d,%d %dx%d\n", static_cast<unsigned long long>(g_mainRenderer.load()),
                static_cast<unsigned long long>(g_renderer), static_cast<int16_t>(viewport), static_cast<int16_t>(viewport >> 16),
                static_cast<uint16_t>(viewport >> 32), static_cast<uint16_t>(viewport >> 48));
    }
    WriteLightCapStats(f);
    fprintf(f, "\nlights held at portals %llu (refused: not alive %llu, not in view %llu, no cameras %llu); opacity under many lights kept %d",
            static_cast<unsigned long long>(g_lightsHeld), static_cast<unsigned long long>(g_lightHoldRefused[0]),
            static_cast<unsigned long long>(g_lightHoldRefused[1]), static_cast<unsigned long long>(g_lightHoldRefused[2]), FullOpacityNow());
    fprintf(f, "\nlights: frames %llu, with more than 32 past the engine's tests %llu (most %d), lights that came in for another %llu\n",
            static_cast<unsigned long long>(g_lightPickFrames), static_cast<unsigned long long>(g_lightPickOver), g_lightPickMost,
            static_cast<unsigned long long>(g_lightPickSwaps));
    fprintf(f, "dlss: batch lists given the jitter back (their projection had lost it) %llu (nearZ/farZ fallback %llu, missed %llu)\n",
            static_cast<unsigned long long>(g_rejitteredLists),
            static_cast<unsigned long long>(g_aaRejitterNear.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_aaRejitterMiss.load(std::memory_order_relaxed)));
    fprintf(f, "dlss: cam skip level>1 %llu, editor vp relaxed %llu, flush jitter fixes %llu, double jitter skipped %llu, refuse[1..6] %llu %llu %llu %llu %llu %llu\n",
            static_cast<unsigned long long>(g_aaCamSkipLevel.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_aaEditorVpRelaxed.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_aaFlushJitterFix.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_aaDoubleJitterSkip.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_aaRefuse[1].load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_aaRefuse[2].load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_aaRefuse[3].load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_aaRefuse[4].load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_aaRefuse[5].load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_aaRefuse[6].load(std::memory_order_relaxed)));
    fprintf(f, "dlss: top-level flushes that ended the jitter's suspension (the frame's level-0 camera unseen) %llu\n",
            static_cast<unsigned long long>(g_flushUnsuspends));
    if (g_jitterCheck)
        fprintf(f, "jitter check: scenes checked %llu, with lists off the frame's jitter %llu; flushes with main lists but no hand-over %llu\n",
                static_cast<unsigned long long>(g_jcFrames), static_cast<unsigned long long>(g_jcBadFrames),
                static_cast<unsigned long long>(g_jcNoHandover));
    fprintf(f, "dlss: scenes handed over %llu, jittered cameras: main %llu, weapon %llu, skipped while suspended %llu\n"
               "SetCamera calls (caller, level, real renderer, viewport, fov, aspect, near, far, count):\n",
            static_cast<unsigned long long>(g_dlssScenes), static_cast<unsigned long long>(g_jitteredCameras[0]),
            static_cast<unsigned long long>(g_jitteredCameras[1]), static_cast<unsigned long long>(g_suspendedCameras));
    AcquireSRWLockShared(&g_cameraSitesLock);
    for (const CameraSite& s : g_cameraSites)
        if (s.count)
            fprintf(f, "  %llx L%d %s %dx%d fov %.4f aspect %.4f near %.3f far %.1f  %llu\n", static_cast<unsigned long long>(s.caller), s.level,
                    s.real ? "real" : "fake", s.width, s.height, s.fov, s.aspect, s.nearZ, s.farZ, static_cast<unsigned long long>(s.count));
    ReleaseSRWLockShared(&g_cameraSitesLock);
}
} // namespace

// The renderer's matrices on top of its stacks (modelview, projection) when they changed since the last call; render
// thread only. Shadow maps (vf207, 0x380BC560) put the light's view-projection on the modelview stack and the identity
// as the projection: the D3D12 back end voxelizes their draws for GI (geometry around the player, not only in view).
bool CryMTGetWaterTerrain(uint32_t& inOutSerial, int outOrigin[2], float* out128x128, bool& outChanged)
{
    AcquireSRWLockShared(&g_waterTerrainLock);
    if (!g_waterTerrainValid)
    {
        ReleaseSRWLockShared(&g_waterTerrainLock);
        outChanged = false;
        return false;
    }
    outOrigin[0] = g_waterTerrainOrigin[0];
    outOrigin[1] = g_waterTerrainOrigin[1];
    if (inOutSerial != g_waterTerrainSerial)
    {
        memcpy(out128x128, g_waterTerrainDepth, sizeof(g_waterTerrainDepth));
        inOutSerial = g_waterTerrainSerial;
        outChanged = true;
    }
    else
    {
        outChanged = false;
    }
    ReleaseSRWLockShared(&g_waterTerrainLock);
    return true;
}

bool CryMTGetGiTerrain(uint32_t& inOutSerial, float outOriginWorld[2], float* out256x256, bool& outChanged)
{
    AcquireSRWLockShared(&g_giTerrainLock);
    if (!g_giTerrainValid)
    {
        ReleaseSRWLockShared(&g_giTerrainLock);
        outChanged = false;
        return false;
    }
    outOriginWorld[0] = static_cast<float>(g_giTerrainOrigin[0]) * kGiTerrainStep;
    outOriginWorld[1] = static_cast<float>(g_giTerrainOrigin[1]) * kGiTerrainStep;
    if (inOutSerial != g_giTerrainSerial)
    {
        memcpy(out256x256, g_giTerrainZ, sizeof(g_giTerrainZ));
        inOutSerial = g_giTerrainSerial;
        outChanged = true;
    }
    else
    {
        outChanged = false;
    }
    ReleaseSRWLockShared(&g_giTerrainLock);
    return true;
}

bool CryMTGetRiverField(uint32_t& inOutSerial, int outOrigin[2], float* out64x64x4, bool& outChanged)
{
    AcquireSRWLockShared(&g_riverFieldLock);
    if (!g_riverFieldValid)
    {
        ReleaseSRWLockShared(&g_riverFieldLock);
        outChanged = false;
        return false;
    }
    outOrigin[0] = g_riverFieldOrigin[0];
    outOrigin[1] = g_riverFieldOrigin[1];
    if (inOutSerial != g_riverFieldSerial)
    {
        memcpy(out64x64x4, g_riverField, sizeof(g_riverField));
        inOutSerial = g_riverFieldSerial;
        outChanged = true;
    }
    else
    {
        outChanged = false;
    }
    ReleaseSRWLockShared(&g_riverFieldLock);
    return true;
}

void CryMTGetRiverFieldStats(int& wetCells, int& physCells, int& slopeCells, float& avgSlopeSpd)
{
    AcquireSRWLockShared(&g_riverFieldLock);
    if (!g_riverFieldValid)
    {
        wetCells = 0;
        physCells = 0;
        slopeCells = 0;
        avgSlopeSpd = 0.0f;
    }
    else
    {
        wetCells = g_riverFieldWet;
        physCells = g_riverFieldPhys;
        slopeCells = g_riverFieldSlope;
        avgSlopeSpd = g_riverFieldAvgSlopeSpd;
    }
    ReleaseSRWLockShared(&g_riverFieldLock);
}

bool CryMtPassMatrices(float* out)
{
    static float last[32];
    if (!g_renderer || GetCurrentThreadId() != g_rtTid)
        return false;
    const float* mv = **reinterpret_cast<float* const* const*>(g_renderer + kModelViewStackOffset);
    const float* proj = **reinterpret_cast<float* const* const*>(g_renderer + kProjStackOffset);
    if (!memcmp(last, mv, 64) && !memcmp(last + 16, proj, 64))
        return false;
    memcpy(last, mv, 64);
    memcpy(last + 16, proj, 64);
    memcpy(out, last, sizeof(last));
    return true;
}

// Pass names for frame debuggers (CRYMT_RENDERDOC or CRYMT_MARKERS): each outermost render list the render thread draws
// becomes a named range, "L<recursion level> <list> <filters>" (level 1 the scene, 2 shadow maps and reflections), so
// RenderDoc's event browser shows passes instead of thousands of loose draws. Nested calls (the own z-prepass hands
// its bases to the original one by one) stay inside their caller's range.
bool g_passNames;
int g_passNameDepth; // render thread only

void PassNameBegin(uintptr_t renderer, uint32_t filter, const char* tag)
{
    if (!g_passNames || GetCurrentThreadId() != g_rtTid || g_passNameDepth++ != 0)
        return;
    static const char* const kLists[] = {"?", "PREPROCESS", "GENERAL", "TERRAINLAYER", "DECAL", "WATER_VOLUMES", "TRANSP", "WATER",
                                         "HDRPOSTPROCESS", "AFTER_HDRPOSTPROCESS", "POSTPROCESS", "AFTER_POSTPROCESS", "SHADOW_GEN",
                                         "SHADOW_PASS", "REFRACTPASS"};
    static const char* const kFilters[] = {"GENERAL", "TRANSPARENT", "DETAIL", "Z", "GLOW", "SCATTER", "PREPROCESS", "MOTIONBLUR",
                                           "REFRACTIVE", "MULTILAYERS", "CAUSTICS", "CUSTOM_RENDER", "RAIN"};
    const uint32_t level = static_cast<uint32_t>(*reinterpret_cast<const int*>(kRecurseLevel)) & 0xF;
    const uint32_t list = static_cast<uint32_t>(*reinterpret_cast<const int*>(renderer + kBatchListOffset));
    const int afterWater = *reinterpret_cast<const int*>(renderer + 0xF0C);
    char text[192];
    int n = snprintf(text, sizeof(text), "L%u %s%s:", level, list < std::size(kLists) ? kLists[list] : "?", afterWater ? " after water" : "");
    for (int b = 0; b < static_cast<int>(std::size(kFilters)) && n < static_cast<int>(sizeof(text)) - 24; b++)
        if (filter & (1u << b))
            n += snprintf(text + n, sizeof(text) - n, " %s", kFilters[b]);
    if (tag)
        snprintf(text + n, sizeof(text) - n, " [%s]", tag);
    D3DLayerPassName(text);
}

void PassNameEnd()
{
    if (!g_passNames || GetCurrentThreadId() != g_rtTid || --g_passNameDepth != 0)
        return;
    D3DLayerPassName(nullptr);
}

extern "C" void __fastcall GpuBatchList(uintptr_t renderer, int first, int last, uint32_t filter)
{
    if (g_dlssOn && first != last && GetCurrentThreadId() == g_rtTid &&
        renderer == (g_editor ? g_mainRenderer.load(std::memory_order_acquire) : g_renderer))
    {
        RejitterList(renderer);
        JitterCheckList(renderer, filter);
        if (g_jitterCheck && *reinterpret_cast<const int*>(kRecurseLevel) == 1)
            g_jcFlushLists++;
    }
    if (first != last && CamTraceOn())
    {
        g_camTraceLines--;
        const float* p = CamTraceProj(renderer);
        const int* vp = reinterpret_cast<const int*>(renderer + kViewportOffset);
        FocusLog("camtrace list %d..%d filter %x L%d rt %d %s vp %d,%d %dx%d proj8 %.6f proj9 %.6f m %.6g %.6g %.6g %.6g %.6g %.6g | plain %.6g %.6g %.6g %.6g %.6g %.6g",
                 first, last, filter, *reinterpret_cast<const int*>(kRecurseLevel), GetCurrentThreadId() == g_rtTid ? 1 : 0,
                 renderer == (g_editor ? g_mainRenderer.load(std::memory_order_acquire) : g_renderer) ? "main" : "other", vp[0], vp[1], vp[2], vp[3], p[8], p[9],
                 p[0], p[5], p[10], p[11], p[14], p[15], g_mainProjPlain[0], g_mainProjPlain[5], g_mainProjPlain[10], g_mainProjPlain[11],
                 g_mainProjPlain[14], g_mainProjPlain[15]);
    }
    if (g_dlssOn && first != last && GetCurrentThreadId() == g_rtTid)
        DlssBeforeList(renderer);
    // The top scene's glow lists (filter 0x10), marked for the back end in stream order: their target is drawn with the
    // camera's jitter before the scene's hand-over, so no anti-aliasing resolves it (d3d12/glow.inc).
    const bool glow = g_dlssOn && (filter & 0x10) && first != last && GetCurrentThreadId() == g_rtTid &&
                      *reinterpret_cast<const int*>(kRecurseLevel) == 1 &&
                      renderer == (g_editor ? g_mainRenderer.load(std::memory_order_acquire) : g_renderer);
    if (glow)
        D3DLayerPassName("CryMT glow");
    const bool named = g_passNames && first != last;
    if (named)
        PassNameBegin(renderer, filter, nullptr);
    if (!g_gpuCur || first == last || GetCurrentThreadId() != g_rtTid)
        g_batchList(renderer, first, last, filter);
    else
    {
        const uint32_t level = static_cast<uint32_t>(*reinterpret_cast<const int*>(kRecurseLevel)) & 0xF;
        const uint32_t list = static_cast<uint32_t>(*reinterpret_cast<const int*>(renderer + kBatchListOffset)) & 0xFF;
        GpuMark(kGpuList << 28 | level << 20 | list << 12 | (filter & 0xFFF));
        g_batchList(renderer, first, last, filter);
        GpuMark(kGpuAfterList << 28 | level << 20 | list << 12);
    }
    if (named)
        PassNameEnd();
    if (glow)
        D3DLayerPassName("CryMT glow end");
}

// Jumps from the first 13 bytes of FUN_380A4480 to GpuBatchList; the trampoline runs them and continues.
bool InstallGpuProf()
{
    if (g_batchListHooked)
        return true;
    auto* fn = reinterpret_cast<uint8_t*>(kBatchListFn);
    if (memcmp(fn, kBatchListPrologue, sizeof(kBatchListPrologue)) != 0)
        return false;
    auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!tramp)
        return false;
    const auto jumpAbs = [](uint8_t* at, uint64_t target) {
        at[0] = 0x49; at[1] = 0xBB; // movabs r11, target
        memcpy(at + 2, &target, 8);
        at[10] = 0x41; at[11] = 0xFF; at[12] = 0xE3; // jmp r11
    };
    memcpy(tramp, fn, sizeof(kBatchListPrologue));
    jumpAbs(tramp + sizeof(kBatchListPrologue), kBatchListFn + sizeof(kBatchListPrologue));
    DWORD old;
    VirtualProtect(tramp, 4096, PAGE_EXECUTE_READ, &old);
    g_batchList = reinterpret_cast<BatchListFn>(tramp);
    VirtualProtect(fn, sizeof(kBatchListPrologue), PAGE_EXECUTE_READWRITE, &old);
    jumpAbs(fn, reinterpret_cast<uint64_t>(&GpuBatchList));
    VirtualProtect(fn, sizeof(kBatchListPrologue), old, &old);
    FlushInstructionCache(GetCurrentProcess(), fn, sizeof(kBatchListPrologue));
    g_batchListHooked = true;
    return true;
}

namespace
{
bool RedirectCall(uintptr_t site, uintptr_t expectedTarget, const void* hook);
}

// The batch list detour (shared with the GPU pass timer) and SetCamera's view-projection call through a thunk:
//   mov rdx, rdi; mov r8, [rsp+0x210]; mov rax, CameraMatricesHook; jmp rax
void InstallDlssHooks()
{
    auto* thunk = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    bool camera = false;
    if (thunk)
    {
        const uint8_t code[] = {0x48, 0x89, 0xFA, 0x4C, 0x8B, 0x84, 0x24, 0x10, 0x02, 0x00, 0x00, 0x48, 0xB8};
        memcpy(thunk, code, sizeof(code));
        const auto hook = reinterpret_cast<uint64_t>(&CameraMatricesHook);
        memcpy(thunk + sizeof(code), &hook, 8);
        thunk[sizeof(code) + 8] = 0xFF;
        thunk[sizeof(code) + 9] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), thunk, 32);
        camera = RedirectCall(kSetCameraMatricesCall, kViewProjUpdateFn, thunk);
    }
    const bool lists = InstallGpuProf();
    wchar_t sign[32] = {};
    if (GetEnvironmentVariableW(L"CRYMT_DLSS_JITTER", sign, 32))
    {
        if ((sign[0] == L'+' || sign[0] == L'-') && (sign[1] == L'+' || sign[1] == L'-') && !sign[2]) // per axis: "+-" flips y
        {
            g_jitterSign = sign[0] == L'-' ? -1.0f : 1.0f;
            g_jitterSignY = sign[1] == L'-' ? -1.0f : 1.0f;
        }
        else if (sign[0] == L'-')
            g_jitterSign = g_jitterSignY = -1.0f;
        else if (wcscmp(sign, L"0") == 0)
            g_jitterOff = true;
        else if (wcsncmp(sign, L"switch:", 7) == 0) // flip the value given to DLSS after this many seconds (same run, same view)
            g_jitterSwitchTick = GetTickCount() + static_cast<DWORD>(_wtoi(sign + 7)) * 1000;
        else if (wcsncmp(sign, L"seq:", 4) == 0)
        {
            const wchar_t* p = sign + 4;
            g_jitterModeStart = static_cast<DWORD>(_wtoi(p)) * 1000;
            p = wcschr(p, L':');
            g_jitterModeStep = p ? static_cast<DWORD>(_wtoi(p + 1)) * 1000 : 3000;
            p = p ? wcschr(p + 1, L':') : nullptr;
            for (p = p ? p + 1 : nullptr; p && *p;)
            {
                if (*p == L'R')
                    g_jitterModes.push_back({1.0f, 1.0f, true}), p++;
                else if (p[1])
                    g_jitterModes.push_back({p[0] == L'-' ? -1.0f : 1.0f, p[1] == L'-' ? -1.0f : 1.0f, false}), p += 2;
                else
                    break;
                if (*p == L',')
                    p++;
            }
        }
    }
    NextJitter();
    char line[96];
    sprintf_s(line, "dlss hooks: camera=%d batch lists=%d jitter sign %+.0f", camera, lists, g_jitterSign);
    SetupLog(line);
    g_dlssOn = camera && lists;
}

void GpuLabelName(uint32_t key, char* out, size_t size)
{
    const uint32_t kind = key >> 28, level = key >> 20 & 0xF, list = key >> 12 & 0xFF, filter = key & 0xFFF;
    switch (kind)
    {
    case kGpuList: snprintf(out, size, "L%u.list%u.f%x", level, list, filter); break;
    case kGpuAfterList: snprintf(out, size, "L%u.after%u", level, list); break;
    case kGpuFlushStart: snprintf(out, size, "flushStart"); break;
    case kGpuAfterFlush: snprintf(out, size, "hud2d"); break;
    case kGpuEndFrame: snprintf(out, size, "endFrame"); break;
    case kGpuInner: snprintf(out, size, "%s", kGpuInnerSites[key & 0xFF].name); break;
    default: snprintf(out, size, "end"); break;
    }
}

void WriteGpuLog()
{
    if (!g_gpuProf && !g_gpuDev)
        return;
    FILE* f = nullptr;
    if (fopen_s(&f, CryMTLog("crymt_gpu.txt").c_str(), "w") != 0 || !f)
        return;
    const int labels = g_gpuLabelCount;
    fprintf(f, "seq");
    for (int pass = 0; pass < 2; pass++)
        for (int l = 0; l < labels; l++)
        {
            char name[48];
            GpuLabelName(g_gpuLabelKey[l], name, sizeof(name));
            fprintf(f, " %s%s", pass ? "cpu:" : "", name);
        }
    fprintf(f, "\n");
    for (uint32_t i = 0; i < kGpuFrames; i++)
    {
        if (!g_gpuSeq[i])
            continue;
        fprintf(f, "%u", g_gpuSeq[i]);
        for (int l = 0; l < labels; l++)
            fprintf(f, " %.3f", g_gpuMs[i][l]);
        for (int l = 0; l < labels; l++)
            fprintf(f, " %.3f", g_cpuMs[i][l]);
        fprintf(f, "\n");
    }
    fclose(f);
}
