// CryMT engine layer: dynamic engine environment cube and VisArea box projection (included by CryMT.cpp).

// The engine-captured environment cube (reflections phase 4: the ocean's reflection where SSR misses, later materials):
// the renderer's own cube render (kEnvCubeRenderFn) for the last pool entry, kept at the camera, one face per flush
// (CRYMT_ENVCUBE_RATE flushes a face), all six after a jump (CRYMT_ENVCUBE_JUMP metres). It runs at the top-level flush's
// preprocess (PrePush), where the water reflection calls back into Cry3DEngine too: main is held there. The content:
// CRYMT_ENVCUBE_FLAGS (EDrawLowDetailFlags; default terrain, its water and light, static objects, far sprites). The entry
// stays busy between our updates, so the pool never hands it to another position. The back end gets its device texture.
bool Dx12WantsEngineEnvCube();                  // D3D12Backend.cpp: the water reflection reads the engine's cube
bool Dx12WaterReplacesPlanar();                 // ... the water's reflection is CryMT's (the planar pass is not needed)
void Dx12EngineEnvCube(ID3D10Resource* cube);   // ... this one (null: none)
void Dx12DumpEngineCube();                      // ... as one picture at the next present (logs\play\cube_*_envcube.bmp)
void Dx12PipelinesForLevel(const char* folder); // ... a level load: its pipelines created ahead, new ones noted for it
void Dx12SetCloudLevel(const char* folder);
bool Dx12ShouldHideVanillaClouds();
void Dx12VoxSnap(const char* name);             // D3D12Backend.cpp: the voxel grid to logs/play/voxsnap_<name>.bin
void Dx12EngineEnvCubeFov(float tanHalf);       // ... its faces' field of view (tan of the half angle; 1 = 90 degrees)
float g_envCubePos[3];
bool g_envCubeEntitiesPatched;
bool g_envCubeRefill; // EnvCubeUpdate: the cube's texture changed, draw all faces fresh
bool g_envCubeLogged;

int EnvCubeSetting(const char* name, int fallback)
{
    char v[32] = {};
    return GetEnvironmentVariableA(name, v, sizeof(v)) ? static_cast<int>(strtol(v, nullptr, 0)) : fallback;
}

// The cube render leaves the depth surface of its faces marked busy: FUN_380D4F00 then sets the cube's face as the target
// without depth, and FX_SetRenderTarget clears the old depth's flag only when given another depth (the pop then finds
// none). So the depth pool made a new 256x256 depth texture every render (1488 in 35 s: video memory ran out, every GPU
// pass 3-8 times slower). Around our call the flags are put back as they were (new surfaces free).
std::vector<uint8_t> g_envDepthBusy;

void EnvDepthSnapshot(const uint8_t* renderer)
{
    auto* const* list = *reinterpret_cast<uint8_t* const* const*>(renderer + kRdDepthPool);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(renderer + kRdDepthPoolCount);
    g_envDepthBusy.resize(list ? count : 0);
    for (uint32_t i = 0; i < g_envDepthBusy.size(); i++)
        g_envDepthBusy[i] = list[i] ? list[i][8] : 0;
}

void EnvDepthRestore(const uint8_t* renderer)
{
    auto* const* list = *reinterpret_cast<uint8_t* const* const*>(renderer + kRdDepthPool);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(renderer + kRdDepthPoolCount);
    for (uint32_t i = 0; list && i < count; i++)
    {
        const uint8_t before = i < g_envDepthBusy.size() ? g_envDepthBusy[i] : 0;
        if (list[i] && list[i][8] != before)
        {
            list[i][8] = before;
            g_envDepthFreed++;
        }
    }
}

// The player's own body and the item in the hands stay out of the engine cube's faces (the user, 2026-11-13: the legs in
// the down face, the weapon in a side face, the reflections showed them). Their render nodes get ERF_HIDDEN (0x100 in
// IRenderNode +0xC, kRenderNodeFlags, which the 3D engine skips) for the face's render and their own flags back after it; main is held there
// (preprocess). A guess by the draws' matrices in the back end was tried first and failed both ways (a hut's floor gone,
// the feet kept). The way to the nodes (the game's interfaces; slots read from the 6156 binaries, the SDK headers are off
// by 7 for IGameFramework): gEnv (the renderer's copy) +0x08 IGame, slot 9 GetIGameFramework (CGame: [this+0x10]);
// IGameFramework slot 46 GetClientActor (CCryAction; slot 47 GetClientActorId reads the actor's +0x10); the actor, the
// item and the vehicle are IGameObjectExtensions (+0x10 entity id, +0x18 IEntity*); IActor slot 33 GetCurrentItem(false)
// (CPlayer: inventory and item system lookups), slot 48 GetLinkedVehicle (the vehicle system's lookup; in a vehicle the
// cube's eye is inside it, its hull and cabin would fill the faces); each entity checked against gEnv +0x70
// IEntitySystem slot 8 GetEntity(id); IEntity slot 54 GetProxy(ENTITY_PROXY_RENDER = 0) (CEntity: a switch reading its
// proxies); IEntityRenderProxy slot 16 GetRenderNode (CRenderProxy: lea rax, [rcx + 8]). Every object's vtable must lie
// in its module (CryGame, CryAction, CryEntitySystem), so another build or a wrong pointer finds nothing instead of
// calling elsewhere. CRYMT_ENVCUBE_PLAYER=1 keeps the player in the cube.
struct CubeHiddenNode
{
    uint32_t* flags;
    uint32_t was;
};

struct ModuleSpan
{
    uintptr_t lo, hi;
    bool Has(const void* p) const { return reinterpret_cast<uintptr_t>(p) >= lo && reinterpret_cast<uintptr_t>(p) < hi; }
};

ModuleSpan ModuleSpanOf(const wchar_t* name)
{
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(name));
    if (!base)
        return {0, 0};
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return {reinterpret_cast<uintptr_t>(base), reinterpret_cast<uintptr_t>(base) + nt->OptionalHeader.SizeOfImage};
}

// Slot k of an object whose vtable and that function lie in the module; nullptr otherwise.
template <class F>
F GameSlot(const void* object, int k, const ModuleSpan& module)
{
    if (!object || !module.lo)
        return nullptr;
    auto* const* vtable = *static_cast<void* const* const*>(object);
    if (!module.Has(vtable) || !module.Has(vtable + k))
        return nullptr;
    return module.Has(vtable[k]) ? reinterpret_cast<F>(vtable[k]) : nullptr;
}

// Hides the player's nodes into out[] (0..3 of them), returns the count.
int EnvCubeHidePlayer(CubeHiddenNode out[3])
{
    static const bool keep = EnvCubeSetting("CRYMT_ENVCUBE_PLAYER", 0) != 0;
    if (keep)
        return 0;
    static const ModuleSpan game = ModuleSpanOf(L"CryGame.dll"), action = ModuleSpanOf(L"CryAction.dll"),
                            entities = ModuleSpanOf(L"CryEntitySystem.dll");
    const auto* env = *reinterpret_cast<const uint8_t* const*>(0x382E74D0);
    void* const gameObject = env ? *reinterpret_cast<void* const*>(env + 0x08) : nullptr;
    void* const entitySystem = env ? *reinterpret_cast<void* const*>(env + 0x70) : nullptr;
    const auto getFramework = GameSlot<void*(__fastcall*)(void*)>(gameObject, 9, game);
    void* const framework = getFramework ? getFramework(gameObject) : nullptr;
    const auto getActor = GameSlot<uint8_t*(__fastcall*)(void*)>(framework, 46, action);
    uint8_t* const actor = getActor ? getActor(framework) : nullptr;
    const auto getEntity = GameSlot<void*(__fastcall*)(void*, uint32_t)>(entitySystem, 8, entities);
    const auto getItem = GameSlot<uint8_t*(__fastcall*)(void*, bool)>(actor, 33, game); // the actor's vtable in CryGame
    const auto getVehicle = GameSlot<uint8_t*(__fastcall*)(void*)>(actor, 48, game);
    if (!actor || !getEntity || !getItem || !getVehicle)
    {
        g_cubePlayerMissed++;
        return 0;
    }
    // The render node flags of a game object extension's entity (the actor, the item, the vehicle).
    const auto nodeFlags = [&](const uint8_t* extension) -> uint32_t* {
        const uint32_t id = *reinterpret_cast<const uint32_t*>(extension + 0x10);
        void* const entity = *reinterpret_cast<void* const*>(extension + 0x18);
        if (!id || !entity || getEntity(entitySystem, id) != entity)
            return nullptr;
        const auto getProxy = GameSlot<void*(__fastcall*)(void*, int)>(entity, 54, entities);
        void* const proxy = getProxy ? getProxy(entity, 0) : nullptr;
        const auto getNode = GameSlot<uint8_t*(__fastcall*)(void*)>(proxy, 16, entities);
        uint8_t* const node = getNode ? getNode(proxy) : nullptr;
        return node ? reinterpret_cast<uint32_t*>(node + kRenderNodeFlags) : nullptr;
    };
    const uint8_t* const item = getItem(actor, false);
    const uint8_t* const vehicle = getVehicle(actor);
    int n = 0;
    for (const uint8_t* extension : {static_cast<const uint8_t*>(actor), item, vehicle})
        if (uint32_t* flags = extension ? nodeFlags(extension) : nullptr)
        {
            out[n] = {flags, *flags};
            *flags |= 0x100u; // ERF_HIDDEN
            n++;
        }
        else if (extension == actor) // the body first: without it nothing (the caller keeps the near plane far)
            break;
    g_cubePlayerHidden[n]++;
    static bool logged;
    if (!logged)
    {
        logged = true;
        FocusLog("engine cube: the player left out of the faces: actor %p, item %p, vehicle %p, %d render nodes hidden (their flags %x %x %x)",
                 static_cast<void*>(actor), static_cast<const void*>(item), static_cast<const void*>(vehicle), n, n > 0 ? out[0].was : 0u,
                 n > 1 ? out[1].was : 0u, n > 2 ? out[2].was : 0u);
    }
    return n;
}

void EnvCubeShowPlayer(const CubeHiddenNode* nodes, int n)
{
    for (int i = n - 1; i >= 0; i--)
        *nodes[i].flags = (*nodes[i].flags & ~0x100u) | (nodes[i].was & 0x100u);
}

// Box projection of the materials' reflections (2026-11-26, the user's stand: level 123; the reflections page's "Проекция по
// комнате", crymt_gictl envbox, CRYMT_ENVBOX; on by default, the user 2026-11-26). The engine's cube stays at the
// camera, a face a flush; a surface reads it in the direction from the cube's centre to where its reflected ray leaves the
// camera's room (Lagarde & Zanuttini's parallax-corrected cube maps, 2012), so walls, floor and lamps reflect where they
// are and stand still while the camera walks. The room: the VisArea the camera stands in (CryMT's snapshot of the level's
// areas, g_visSnap; the smallest that holds it), as its outline's smallest enclosing rectangle (a yaw) over its height
// range. Another area: the box morphs to it over 0.5 s; out of every area the projection fades out over 0.3 s. Points
// outside the box (another room seen through a portal) fade to the plain lookup within 1 m of it. Handed to the back end
// every flush (the mark "CryMT env box <n>", entry n of a ring), the box against this frame's camera, which writes it into
// the ALPHA of the materials' cubes' last two levels (RunCubeBoxData; their colour stays: shaders reading the cube by the
// hardware's own level reach them on bumpy edges - the green glints of 2026-11-26 when the data was the colour there; a
// cube of 256 or more).
struct EnvBoxShape
{
    float c[3]; // the centre, world
    float h[3]; // the half extents along the box's own x (at the yaw), y and z
    float yaw;  // radians: the box's x axis in the world's xy
};
constexpr int kEnvBoxRing = 16;
EnvPoolPacket g_envBoxRing[kEnvBoxRing];
std::atomic<uint32_t> g_envBoxRingSeq[kEnvBoxRing];
uint32_t g_envBoxSeq;

EnvCubeDrawInfo g_envDrawRing[kEnvBoxRing];
std::atomic<uint32_t> g_envDrawRingSeq[kEnvBoxRing];
uint32_t g_envDrawSeq;

// The back end at the "CryMT env box <n>" mark: entry n of the ring, false when overwritten.
bool CryMTEnvBox(uint32_t seq, EnvPoolPacket* out)
{
    std::atomic<uint32_t>& slot = g_envBoxRingSeq[seq % kEnvBoxRing];
    if (slot.load(std::memory_order_acquire) != seq)
        return false;
    memcpy(out, &g_envBoxRing[seq % kEnvBoxRing], sizeof(EnvPoolPacket));
    std::atomic_thread_fence(std::memory_order_acquire);
    return slot.load(std::memory_order_relaxed) == seq;
}

bool CryMTEnvCubeDrawInfo(uint32_t seq, EnvCubeDrawInfo* out)
{
    std::atomic<uint32_t>& slot = g_envDrawRingSeq[seq % kEnvBoxRing];
    if (slot.load(std::memory_order_acquire) != seq)
        return false;
    memcpy(out, &g_envDrawRing[seq % kEnvBoxRing], sizeof(EnvCubeDrawInfo));
    std::atomic_thread_fence(std::memory_order_acquire);
    return slot.load(std::memory_order_relaxed) == seq;
}

// A quarter turn of the box's frame swaps its x and y extents: the yaw kept within -45 .. 45 degrees.
void EnvBoxCanon(EnvBoxShape& b)
{
    constexpr float kQuarter = 1.5707963f;
    while (b.yaw >= 0.5f * kQuarter)
    {
        b.yaw -= kQuarter;
        std::swap(b.h[0], b.h[1]);
    }
    while (b.yaw < -0.5f * kQuarter)
    {
        b.yaw += kQuarter;
        std::swap(b.h[0], b.h[1]);
    }
}

bool PointInVisArea2D(const float* a, float px, float py, float* outMinEdge = nullptr)
{
    const int np = std::min(static_cast<int>(a[6]), 16);
    bool inside = false;
    float minD2 = 1e30f;
    for (int k = 0, j = np - 1; k < np; j = k++)
    {
        const float xk = a[8 + 2 * k], yk = a[9 + 2 * k], xj = a[8 + 2 * j], yj = a[9 + 2 * j];
        if ((yk > py) != (yj > py) && px < (xj - xk) * (py - yk) / (yj - yk) + xk)
            inside = !inside;
        if (outMinEdge)
        {
            const float ex = xj - xk, ey = yj - yk;
            const float len2 = ex * ex + ey * ey;
            const float t = len2 > 1e-6f ? std::min(std::max(((px - xk) * ex + (py - yk) * ey) / len2, 0.0f), 1.0f) : 0.0f;
            const float dx = px - (xk + ex * t), dy = py - (yk + ey * t);
            minD2 = std::min(minD2, dx * dx + dy * dy);
        }
    }
    if (outMinEdge)
        *outMinEdge = sqrtf(minD2);
    return inside;
}

bool EnvBoxFromVisArea(const float* a, EnvBoxShape& out)
{
    const int np = std::min(static_cast<int>(a[6]), 16);
    if (np < 3)
        return false;
    float bestArea = 1e30f;
    EnvBoxShape box{};
    for (int k = 0; k < np; k++)
    {
        const int j = (k + 1) % np;
        float ux = a[8 + 2 * j] - a[8 + 2 * k], uy = a[9 + 2 * j] - a[9 + 2 * k];
        const float len = sqrtf(ux * ux + uy * uy);
        if (len < 0.01f)
            continue;
        ux /= len;
        uy /= len;
        float u0 = 1e30f, u1 = -1e30f, v0 = 1e30f, v1 = -1e30f;
        for (int m = 0; m < np; m++)
        {
            const float x = a[8 + 2 * m], y = a[9 + 2 * m];
            const float u = x * ux + y * uy, v = y * ux - x * uy;
            u0 = std::min(u0, u);
            u1 = std::max(u1, u);
            v0 = std::min(v0, v);
            v1 = std::max(v1, v);
        }
        const float area = (u1 - u0) * (v1 - v0);
        if (area < bestArea)
        {
            bestArea = area;
            const float cu = 0.5f * (u0 + u1), cv = 0.5f * (v0 + v1);
            box.c[0] = cu * ux - cv * uy;
            box.c[1] = cu * uy + cv * ux;
            box.h[0] = 0.5f * (u1 - u0);
            box.h[1] = 0.5f * (v1 - v0);
            box.yaw = atan2f(uy, ux);
        }
    }
    if (bestArea >= 1e29f)
        return false;
    box.c[2] = 0.5f * (a[4] + a[5]);
    box.h[2] = 0.5f * (a[5] - a[4]);
    EnvBoxCanon(box);
    out = box;
    return true;
}

void EnvRoomProbePos(const float* a, const EnvBoxShape& box, float outPos[3])
{
    const float spanZ = a[5] - a[4];
    if (spanZ < 0.8f)
        outPos[2] = box.c[2];
    else
        outPos[2] = std::min(std::max(std::min(a[4] + 1.65f, box.c[2]), a[4] + 0.4f), a[5] - 0.4f);

    if (PointInVisArea2D(a, box.c[0], box.c[1]))
    {
        outPos[0] = box.c[0];
        outPos[1] = box.c[1];
        return;
    }
    const int np = std::min(static_cast<int>(a[6]), 16);
    float cx = 0, cy = 0;
    for (int k = 0; k < np; k++)
    {
        cx += a[8 + 2 * k];
        cy += a[9 + 2 * k];
    }
    cx /= std::max(np, 1);
    cy /= std::max(np, 1);
    if (PointInVisArea2D(a, cx, cy))
    {
        outPos[0] = cx;
        outPos[1] = cy;
        return;
    }
    float bestDist = -1.0f;
    outPos[0] = box.c[0];
    outPos[1] = box.c[1];
    for (int iy = 1; iy <= 5; iy++)
        for (int ix = 1; ix <= 5; ix++)
        {
            const float px = a[0] + (a[2] - a[0]) * (ix / 6.0f);
            const float py = a[1] + (a[3] - a[1]) * (iy / 6.0f);
            float ed = 0.0f;
            if (PointInVisArea2D(a, px, py, &ed) && ed > bestDist)
            {
                bestDist = ed;
                outPos[0] = px;
                outPos[1] = py;
            }
        }
}

float RoomLampSignatureLocked(const float boxAabb[6])
{
    float sig = 0.0f;
    const float pad = 2.0f;
    for (int i = 0; i < g_lampSnapCount; i++)
    {
        const float* l = g_lampSnap[i];
        const float r = l[3];
        if (l[0] + r < boxAabb[0] - pad || l[0] - r > boxAabb[2] + pad ||
            l[1] + r < boxAabb[1] - pad || l[1] - r > boxAabb[3] + pad ||
            l[2] + r < boxAabb[4] - pad || l[2] - r > boxAabb[5] + pad)
            continue;
        const float lum = 0.2126f * l[4] + 0.7152f * l[5] + 0.0722f * l[6];
        sig += lum * std::min(r, 20.0f) * 0.25f;
    }
    return sig;
}

// The VisArea the point stands in (in its outline and height range; the smallest when several hold it) as a box.
bool EnvBoxRoom(const float p[3], EnvBoxShape& out, int* outIdx = nullptr, float outProbe[3] = nullptr)
{
    bool found = false;
    float bestVolume = 1e30f;
    AcquireSRWLockShared(&g_lampLock);
    for (int i = 0; i < g_visSnapCount; i++)
    {
        const float* a = g_visSnap[i];
        if (p[0] < a[0] || p[0] > a[2] || p[1] < a[1] || p[1] > a[3] || p[2] < a[4] || p[2] > a[5])
            continue;
        if (!PointInVisArea2D(a, p[0], p[1]))
            continue;
        const float volume = (a[2] - a[0]) * (a[3] - a[1]) * (a[5] - a[4]);
        if (volume >= bestVolume)
            continue;
        EnvBoxShape box{};
        if (!EnvBoxFromVisArea(a, box))
            continue;
        out = box;
        bestVolume = volume;
        found = true;
        if (outIdx)
            *outIdx = i;
        if (outProbe)
            EnvRoomProbePos(a, box, outProbe);
    }
    ReleaseSRWLockShared(&g_lampLock);
    return found;
}

struct EnvPoolSlotState
{
    bool allocated = false;
    bool ready = false;
    bool dirty = false;
    bool isRoom = false;
    bool provisional = false;
    int visIdx = -1;
    int nextFace = 0;
    int facesDrawn = 0;
    uint32_t allocGen = 0;
    uint64_t lastUsedFlush = 0;
    uint64_t lastStartFlush = 0;
    float aabb[6] = {};
    EnvBoxShape box{};
    float probePos[3] = {};
    float lampSig = 0.0f;
};
EnvPoolSlotState g_envPool[kEnvPoolSlots];
uint32_t g_envPoolEpoch = 1;
static uint32_t g_envPoolNextSlotGen = 1;

void ResetEnvPoolState()
{
    for (int s = 0; s < kEnvPoolSlots; s++)
        g_envPool[s] = {};
    g_envPoolEpoch++;
}

int FindPoolSlotForRoom(const EnvBoxShape& box)
{
    for (int s = 1; s < kEnvPoolSlots; s++)
    {
        if (!g_envPool[s].allocated || !g_envPool[s].isRoom)
            continue;
        if (std::fabs(g_envPool[s].box.c[0] - box.c[0]) < 0.15f && std::fabs(g_envPool[s].box.c[1] - box.c[1]) < 0.15f &&
            std::fabs(g_envPool[s].box.c[2] - box.c[2]) < 0.15f && std::fabs(g_envPool[s].box.h[0] - box.h[0]) < 0.15f &&
            std::fabs(g_envPool[s].box.h[1] - box.h[1]) < 0.15f && std::fabs(g_envPool[s].box.h[2] - box.h[2]) < 0.15f)
            return s;
    }
    return -1;
}

int AllocPoolSlotForRoom(int visIdx, const float aabb[6], const EnvBoxShape& box, const float probePos[3], float lampSig, uint64_t flushNow,
                         int keepSlot)
{
    int slot = FindPoolSlotForRoom(box);
    if (slot > 0)
    {
        g_envPool[slot].lastUsedFlush = flushNow;
        g_envPool[slot].visIdx = visIdx;
        return slot;
    }
    int best = -1;
    uint64_t bestUsed = UINT64_MAX;
    for (int s = 1; s < kEnvPoolSlots; s++)
    {
        if (!g_envPool[s].allocated)
        {
            best = s;
            break;
        }
        if (s == keepSlot)
            continue;
        if (g_envPool[s].lastUsedFlush < bestUsed)
        {
            bestUsed = g_envPool[s].lastUsedFlush;
            best = s;
        }
    }
    if (best < 1)
        best = 1;
    EnvPoolSlotState& st = g_envPool[best];
    st = {};
    st.allocated = true;
    st.isRoom = true;
    st.dirty = true;
    st.allocGen = ++g_envPoolNextSlotGen;
    st.visIdx = visIdx;
    st.lastUsedFlush = flushNow;
    st.lastStartFlush = flushNow;
    memcpy(st.aabb, aabb, sizeof(st.aabb));
    st.box = box;
    memcpy(st.probePos, probePos, sizeof(st.probePos));
    st.lampSig = lampSig;
    return best;
}

// Each flush (EnvCubeUpdate on the render thread, main held): updates pool slot metadata and builds the EnvPoolPacket
// (slot 0 outdoor + slots 1..5 VisArea rooms, or legacy morphing single box when envPool==0). Returns whether the active
// render camera/slot is inside a VisArea room.
bool EnvBoxUpdate(const float cam[3], bool envPoolOn, bool envBoxOn, bool envRoomGiOn, bool envContactOn, uint64_t flushNow, int& outCamSlot)
{
    outCamSlot = 0;
    EnvPoolPacket pkt{};
    pkt.envPoolOn = envPoolOn ? 1 : 0;
    pkt.envContactOn = envContactOn ? 1 : 0;
    pkt.envRoomGiOn = envRoomGiOn ? 1 : 0;
    pkt.activeFwdSlot = 0;

    static EnvBoxShape cur, from, to, target;
    static float strength;
    static bool have;
    static int64_t last, morphStart;
    static const double freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart);
    }();
    const int64_t now = Now();
    const float dt = last ? static_cast<float>(std::min((now - last) / freq, 0.25)) : 0.0f;
    last = now;

    if (!envPoolOn)
    {
        EnvBoxShape room{};
        const bool inRoom = EnvBoxRoom(cam, room);
        if (!envBoxOn)
        {
            have = false;
            strength = 0;
        }
        else if (inRoom)
        {
            bool same = have;
            for (int k = 0; k < 3 && same; k++)
                same = std::fabs(room.c[k] - target.c[k]) < 0.01f && std::fabs(room.h[k] - target.h[k]) < 0.01f;
            same = same && std::fabs(room.yaw - target.yaw) < 1e-3f;
            if (!same)
            {
                g_envBoxChanges++;
                target = room;
                if (!have || strength < 0.01f)
                    cur = from = room;
                else
                {
                    from = cur;
                    constexpr float kQuarter = 1.5707963f;
                    for (int turn = -1; turn <= 1; turn += 2)
                    {
                        EnvBoxShape alt = target;
                        alt.yaw += turn * kQuarter;
                        std::swap(alt.h[0], alt.h[1]);
                        if (std::fabs(alt.yaw - from.yaw) < std::fabs(room.yaw - from.yaw))
                            room = alt;
                    }
                }
                to = room;
                have = true;
                morphStart = now;
            }
            const float s = static_cast<float>(std::min((now - morphStart) / freq / 0.5, 1.0));
            const float e = s * s * (3 - 2 * s);
            for (int k = 0; k < 3; k++)
            {
                cur.c[k] = from.c[k] + (to.c[k] - from.c[k]) * e;
                cur.h[k] = from.h[k] + (to.h[k] - from.h[k]) * e;
            }
            cur.yaw = from.yaw + (to.yaw - from.yaw) * e;
            strength = std::min(strength + dt / 0.3f, 1.0f);
        }
        else
            strength = std::max(strength - dt / 0.3f, 0.0f);
        if (have && strength > 0.001f)
        {
            pkt.fwdBox[0] = std::min(strength, 1.0f);
            pkt.fwdBox[1] = cur.yaw;
            for (int k = 0; k < 3; k++)
            {
                pkt.fwdBox[2 + k] = cur.h[k];
                pkt.fwdBox[5 + k] = cur.c[k] - cam[k];
            }
            g_envBoxFacesIn++;
        }
        else
            g_envBoxFacesOut++;
    }
    else
    {
        struct CandRoom
        {
            float dist;
            int idx;
            float aabb[6];
            EnvBoxShape box;
            float probe[3];
            float lampSig;
        };
        CandRoom cands[4];
        int candCount = 0;
        int camIdx = -1;
        float camBestVol = 1e30f;
        EnvBoxShape camBox{};
        float camProbe[3] = {};
        float camAabb[6] = {};
        float camLampSig = 0.0f;

        AcquireSRWLockShared(&g_lampLock);
        for (int i = 0; i < g_visSnapCount; i++)
        {
            const float* a = g_visSnap[i];
            const float dx = std::max({a[0] - cam[0], cam[0] - a[2], 0.0f});
            const float dy = std::max({a[1] - cam[1], cam[1] - a[3], 0.0f});
            const float dz = std::max({a[4] - cam[2], cam[2] - a[5], 0.0f});
            const float d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (d > 25.0f)
                continue;
            const bool inside = d == 0.0f && PointInVisArea2D(a, cam[0], cam[1]);
            EnvBoxShape box{};
            if (!EnvBoxFromVisArea(a, box))
                continue;
            float pPos[3] = {};
            EnvRoomProbePos(a, box, pPos);
            const float sig = RoomLampSignatureLocked(a);
            if (inside)
            {
                const float vol = (a[2] - a[0]) * (a[3] - a[1]) * (a[5] - a[4]);
                if (vol < camBestVol)
                {
                    camBestVol = vol;
                    camIdx = i;
                    camBox = box;
                    memcpy(camProbe, pPos, sizeof(camProbe));
                    memcpy(camAabb, a, sizeof(camAabb));
                    camLampSig = sig;
                }
            }
            else if (candCount < 4)
            {
                CandRoom cr{d, i, {}, box, {}, sig};
                memcpy(cr.aabb, a, sizeof(cr.aabb));
                memcpy(cr.probe, pPos, sizeof(cr.probe));
                cands[candCount++] = cr;
            }
            else
            {
                int worst = 0;
                for (int w = 1; w < 4; w++)
                    if (cands[w].dist > cands[worst].dist)
                        worst = w;
                if (d < cands[worst].dist)
                {
                    CandRoom cr{d, i, {}, box, {}, sig};
                    memcpy(cr.aabb, a, sizeof(cr.aabb));
                    memcpy(cr.probe, pPos, sizeof(cr.probe));
                    cands[worst] = cr;
                }
            }
        }
        for (int s = 1; s < kEnvPoolSlots; s++)
            if (g_envPool[s].allocated && g_envPool[s].isRoom && !g_envPool[s].dirty && flushNow >= g_envPool[s].lastStartFlush + 30)
            {
                const float sigNow = RoomLampSignatureLocked(g_envPool[s].aabb);
                const float diff = std::fabs(sigNow - g_envPool[s].lampSig);
                if (diff > 0.4f && diff > 0.2f * std::max(g_envPool[s].lampSig, 0.5f))
                {
                    g_envPool[s].lampSig = sigNow;
                    g_envPool[s].dirty = true;
                    g_envPool[s].nextFace = 0;
                    g_envPool[s].facesDrawn = 0;
                }
            }
        ReleaseSRWLockShared(&g_lampLock);

        std::sort(cands, cands + candCount, [](const CandRoom& a, const CandRoom& b) { return a.dist < b.dist; });
        int camSlot = 0;
        if (camIdx >= 0)
            camSlot = AllocPoolSlotForRoom(camIdx, camAabb, camBox, camProbe, camLampSig, flushNow, -1);
        for (int c = 0; c < candCount; c++)
            AllocPoolSlotForRoom(cands[c].idx, cands[c].aabb, cands[c].box, cands[c].probe, cands[c].lampSig, flushNow, camSlot);
        outCamSlot = camSlot;

        static int prevCamSlot = -1;
        if (camSlot != prevCamSlot)
        {
            prevCamSlot = camSlot;
            g_envBoxChanges++;
            if (camSlot > 0)
            {
                const EnvBoxShape& tb = g_envPool[camSlot].box;
                FocusLog("frame %llu: env pool room slot %d: centre %.2f %.2f %.2f, half %.2f %.2f %.2f, yaw %.1f deg (probe %.1f %.1f %.1f, cam %.1f %.1f %.1f)",
                         static_cast<unsigned long long>(g_frame), camSlot, tb.c[0], tb.c[1], tb.c[2], tb.h[0], tb.h[1], tb.h[2],
                         tb.yaw * 57.29578f, g_envPool[camSlot].probePos[0], g_envPool[camSlot].probePos[1], g_envPool[camSlot].probePos[2],
                         cam[0], cam[1], cam[2]);
            }
        }

        if (envBoxOn && camSlot > 0 && g_envPool[camSlot].allocated)
        {
            const EnvPoolSlotState& st = g_envPool[camSlot];
            pkt.activeFwdSlot = st.ready ? camSlot : 0;
            if (st.ready)
            {
                pkt.fwdBox[0] = 1.0f;
                pkt.fwdBox[1] = st.box.yaw;
                for (int k = 0; k < 3; k++)
                {
                    pkt.fwdBox[2 + k] = st.box.h[k];
                    pkt.fwdBox[5 + k] = st.box.c[k] - cam[k];
                    pkt.fwdBox[8 + k] = st.probePos[k] - cam[k];
                }
                pkt.fwdBox[11] = 1.0f;
            }
            g_envBoxFacesIn++;
        }
        else
            g_envBoxFacesOut++;

        for (int s = 0; s < kEnvPoolSlots; s++)
        {
            const EnvPoolSlotState& st = g_envPool[s];
            if (!st.allocated || !st.ready)
                continue;
            EnvPoolSlotMeta& m = pkt.slots[s];
            for (int k = 0; k < 3; k++)
            {
                m.probeRelCam[k] = st.probePos[k] - cam[k];
                m.boxRelCam[k] = st.box.c[k] - cam[k];
                m.halfExt[k] = st.box.h[k];
            }
            m.kind = st.isRoom ? 2.0f : 1.0f;
            m.yaw = st.box.yaw;
            m.volume = std::max(st.box.h[0] * st.box.h[1] * st.box.h[2], 1e-3f);
        }
        if (camSlot > 0)
            target = camBox;
    }

    const uint32_t seq = ++g_envBoxSeq;
    std::atomic<uint32_t>& slot = g_envBoxRingSeq[seq % kEnvBoxRing];
    slot.store(~0u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    memcpy(&g_envBoxRing[seq % kEnvBoxRing], &pkt, sizeof(pkt));
    slot.store(seq, std::memory_order_release);
    char mark[48];
    snprintf(mark, sizeof(mark), "CryMT env box %u e%u", seq, g_envPoolEpoch);
    D3DLayerPassName(mark);
    return outCamSlot > 0 || (!envPoolOn && strength > 0.5f);
}

// The objects' view distance in the cube's faces: the engine's e_recursion_view_dist_ratio (Cry3DEngine's CVars object,
// *0x3022B8E0 + 0x2B0, a float, 0.1 by default) shows a prop in a recursive pass to a tenth of its own distance, so on the
// user's stand (level 123, 2026-11-26) the far walls' tiles were missing from the cube 5-10 m away (0.3 had them all, 1.0
// the same). In a room (the camera in a VisArea) the face is drawn with CryMT's ratio (the reflections page,
// CRYMT_ENVCUBE_ROOMDIST in percent), the engine's value put back right after it; outside rooms the engine's own. The
// address is trusted only if it held the engine's default the first time (Wars' layout is assumed, not checked).
float* EnvCubeViewDistSet(bool inRoom, float& saved)
{
    static const int base = std::min(std::max(EnvCubeSetting("CRYMT_ENVCUBE_ROOMDIST", 30), 1), 400);
    const int setting = g_giControl.envCubeRoomDist.load();
    const float ratio = static_cast<float>(setting > 0 ? setting : base) / 100.0f;
    const auto cvars = *reinterpret_cast<const uintptr_t*>(0x3022B8E0);
    if (!cvars)
        return nullptr;
    auto* at = reinterpret_cast<float*>(cvars + 0x2B0);
    static int trusted = -1;
    if (trusted < 0)
    {
        trusted = std::fabs(*at - 0.1f) < 1e-6f ? 1 : 0;
        FocusLog("engine cube: e_recursion_view_dist_ratio (CVars + 0x2B0) %.3f: %s", *at,
                 trusted ? "the engine's default, CryMT's ratio in rooms" : "unexpected, left alone");
    }
    if (!trusted || !inRoom)
        return nullptr;
    saved = *at;
    if (!(saved > 0.0001f && saved < 100.0f) || saved >= ratio) // the user's own value reaches as far already
        return nullptr;
    *at = ratio;
    return at;
}

void EnvCubeUpdate()
{
    static const int flags = EnvCubeSetting("CRYMT_ENVCUBE_FLAGS", 0x89C);
    // 0: automatic (2026-11-27): a face every frame while a face costs the render thread less than the budget
    // (CRYMT_ENVCUBE_BUDGET, ms a frame, default 0.5), else every 2nd..8th frame so it stays near it. Stock levels draw a
    // face in 0.3-0.4 ms (every frame); the imported city miami in ~2-4 ms (a face every 4th frame was -2.9 ms a frame).
    static const int rateBase = std::min(std::max(EnvCubeSetting("CRYMT_ENVCUBE_RATE", 0), 0), 8);
    static const double budget = std::max(EnvCubeSetting("CRYMT_ENVCUBE_BUDGET", 50), 5) / 100.0;
    const int chosen = g_giControl.envCubeRate >= 0 ? g_giControl.envCubeRate.load() : rateBase; // the reflections page
    static uint64_t autoFlushes;
    if (chosen == 0 && autoFlushes++ % 60 == 0 && g_envCubeFaceMs > 0)
    {
        // Up at once when over the budget, down only when well under it (no flapping between two rates).
        const int want = std::min(8, std::max(1, static_cast<int>(std::ceil(g_envCubeFaceMs / budget))));
        if (want > g_envCubeAutoRate || g_envCubeFaceMs / budget < g_envCubeAutoRate - 1.5)
            g_envCubeAutoRate = want;
    }
    const int rate = chosen == 0 ? g_envCubeAutoRate : std::max(chosen, 1);
    if (chosen == 0)
        g_envCubeAutoFlushes[std::min(rate, 8)]++;
    static const float jump = static_cast<float>(std::max(EnvCubeSetting("CRYMT_ENVCUBE_JUMP", 25), 1));
    static uint64_t flushes;
    // CryMT's water reflection on (the default): the engine's planar pass off, kept so where the game sets the cvar again
    // (its settings); the panel's planar mode sends r_WaterReflections 1.
    if (D3DLayerPacketsAvailable() && Dx12WaterReplacesPlanar() && *reinterpret_cast<volatile int*>(kCvarWaterReflections) != 0)
        *reinterpret_cast<volatile int*>(kCvarWaterReflections) = 0;
    if (g_levelChange || !D3DLayerPacketsAvailable() || !Dx12WantsEngineEnvCube())
        return;
    auto* entry = reinterpret_cast<uint8_t*>(kEnvCubePool) + (kEnvCubeEntries - 1) * kEnvCubeEntryBytes;
    auto* texture = *reinterpret_cast<uint8_t**>(entry + 0x18); // SDynTexture
    auto* renderer = *reinterpret_cast<uint8_t**>(0x382E9B68);
    // The top-level flush's preprocess runs at recursion level 1 (FUN_380AA200 calls it when the level - 1 is 0).
    if (!texture || !renderer || *reinterpret_cast<const int*>(kRecurseLevel) != 1)
    {
        g_envCubeSkips++;
        if (!g_envCubeLogged)
        {
            g_envCubeLogged = true;
            FocusLog("frame %llu: engine env cube skipped: texture %p, renderer %p, recursion level %d", static_cast<unsigned long long>(g_frame),
                     static_cast<void*>(texture), static_cast<void*>(renderer), *reinterpret_cast<const int*>(kRecurseLevel));
        }
        return;
    }
    // The editor: only the scene's flush (main inside RenderWorld) moves and draws the cube; a preview's camera would have
    // carried it off (and its jump redrawn all faces) while a Material Editor or asset browser preview was showing.
    if (g_editor && !g_mainInWorld.load(std::memory_order_acquire))
    {
        if (g_envCubeOffScene++ == 0)
            FocusLog("frame %llu: engine env cube: an editor flush outside the scene passed over (a preview)", static_cast<unsigned long long>(g_frame));
        return;
    }
    const float cam[3] = {*reinterpret_cast<const float*>(renderer + kRdCameraX), *reinterpret_cast<const float*>(renderer + kRdCameraX + 0x10),
                          *reinterpret_cast<const float*>(renderer + kRdCameraX + 0x20)};
    const bool envPoolOn = g_giControl.envPool.load() != 0;
    const bool envRoomGiOn = g_giControl.envRoomGi.load() != 0;
    const bool envContactOn = g_giControl.envContact.load() != 0;
    static const int boxBase = EnvCubeSetting("CRYMT_ENVBOX", 1) != 0 ? 1 : 0;
    const int boxSet = g_giControl.envBox.load();
    const bool envBoxOn = (boxSet >= 0 ? boxSet : boxBase) != 0;
    static int prevPoolOn = -1, prevRoomGiOn = -1;
    if ((prevPoolOn >= 0 && prevPoolOn != (envPoolOn ? 1 : 0)) || (prevRoomGiOn >= 0 && prevRoomGiOn != (envRoomGiOn ? 1 : 0)))
    {
        ResetEnvPoolState();
        g_envCubeRefill = true;
    }
    prevPoolOn = envPoolOn ? 1 : 0;
    prevRoomGiOn = envRoomGiOn ? 1 : 0;

    // The box projection & pool metadata every flush, a face drawn or not.
    int camSlot = 0;
    const bool inRoom = EnvBoxUpdate(cam, envPoolOn, envBoxOn, envRoomGiOn, envContactOn, flushes, camSlot);
    flushes++;

    static int facesDrawn;
    static float lastHours = -1.0f;
    const float hours = g_giControl.timeOfDay;
    const float hourStep = hours >= 0 && lastHours >= 0 ? std::fabs(hours - lastHours) : 0.0f;
    const bool timeJump = std::min(hourStep, 24.0f - hourStep) > 0.1f;
    lastHours = hours;
    const auto* terrain = *reinterpret_cast<const uint8_t* const*>(kTerrainGlobal);
    const float ocean = terrain ? *reinterpret_cast<const float*>(terrain + kTerrainOceanLevel) : -1e9f;
    const bool underwater = cam[2] < ocean;
    static bool wasUnderwater;
    const bool waterCrossed = underwater != wasUnderwater;
    wasUnderwater = underwater;

    if (g_envCubeRefill)
    {
        g_envCubeRefill = false;
        facesDrawn = 0;
        ResetEnvPoolState();
    }

    int renderSlot = 0;
    float renderPos[3] = {cam[0], cam[1], cam[2]};
    bool renderFresh = false;
    bool renderIsRoom = inRoom;
    int renderFace = 0;

    if (!envPoolOn)
    {
        if ((flushes - 1) % rate != 0)
            return;
        const float dx = cam[0] - g_envCubePos[0], dy = cam[1] - g_envCubePos[1], dz = cam[2] - g_envCubePos[2];
        if (dx * dx + dy * dy + dz * dz > jump * jump || timeJump || waterCrossed)
        {
            *reinterpret_cast<int*>(entry + 8) = 0;
            facesDrawn = 0;
            if (++g_envCubeFull <= 10)
                FocusLog("frame %llu: engine cube moved to %.1f %.1f %.1f: all faces again", static_cast<unsigned long long>(g_frame), cam[0],
                         cam[1], cam[2]);
        }
        entry[1] = 1;
        *reinterpret_cast<int*>(0x382E984C) = 0;
        static const int downBase = EnvCubeSetting("CRYMT_ENVCUBE_DOWN", 1) != 0 ? 1 : 0;
        static const float downMove = static_cast<float>(std::max(EnvCubeSetting("CRYMT_ENVCUBE_DOWNMOVE", 4), 1));
        static float downPos[3] = {1e9f, 1e9f, 1e9f};
        const float ddx = cam[0] - downPos[0], ddy = cam[1] - downPos[1], ddz = cam[2] - downPos[2];
        const bool downMoved = ddx * ddx + ddy * ddy + ddz * ddz > downMove * downMove;
        const bool downOn = (g_giControl.envCubeDown >= 0 ? g_giControl.envCubeDown.load() : downBase) != 0 || underwater || downMoved;
        if (*reinterpret_cast<int*>(entry + 8) == 5 && facesDrawn >= 6 && !downOn)
            *reinterpret_cast<int*>(entry + 8) = 0;
        if (*reinterpret_cast<int*>(entry + 8) == 5)
            memcpy(downPos, cam, sizeof(downPos));
        renderSlot = 0;
        renderFresh = facesDrawn < 6;
        renderIsRoom = inRoom;
        renderFace = std::min(std::max(*reinterpret_cast<const int*>(entry + 8), 0), 5);
    }
    else
    {
        EnvPoolSlotState& s0 = g_envPool[0];
        bool outdoorMoved = false;
        if (!s0.allocated)
        {
            s0.allocated = true;
            s0.isRoom = false;
            s0.dirty = true;
            s0.allocGen = ++g_envPoolNextSlotGen;
            s0.nextFace = 0;
            s0.facesDrawn = 0;
            if (camSlot > 0 && g_envPool[camSlot].allocated)
            {
                s0.probePos[0] = cam[0];
                s0.probePos[1] = cam[1];
                s0.probePos[2] = g_envPool[camSlot].aabb[5] + 2.5f;
                s0.provisional = true;
            }
            else
            {
                memcpy(s0.probePos, cam, sizeof(s0.probePos));
                s0.provisional = false;
            }
        }
        else if (camSlot == 0)
        {
            const float dx0 = cam[0] - s0.probePos[0], dy0 = cam[1] - s0.probePos[1], dz0 = cam[2] - s0.probePos[2];
            const float d2 = dx0 * dx0 + dy0 * dy0 + dz0 * dz0;
            if (s0.provisional || d2 > jump * jump || waterCrossed)
            {
                memcpy(s0.probePos, cam, sizeof(s0.probePos));
                s0.provisional = false;
                s0.ready = false;
                s0.dirty = true;
                s0.nextFace = 0;
                s0.facesDrawn = 0;
            }
            else if (d2 > 0.04f)
            {
                outdoorMoved = true;
            }
        }
        if (timeJump)
        {
            for (int s = 0; s < kEnvPoolSlots; s++)
                if (g_envPool[s].allocated)
                {
                    g_envPool[s].dirty = true;
                    g_envPool[s].nextFace = 0;
                    g_envPool[s].facesDrawn = 0;
                }
        }
        int pick = -1;
        if (camSlot > 0 && g_envPool[camSlot].allocated && (!g_envPool[camSlot].ready || g_envPool[camSlot].dirty))
            pick = camSlot;
        else if (!s0.ready || s0.dirty)
            pick = 0;
        else
        {
            uint64_t bestUsed = 0;
            for (int s = 1; s < kEnvPoolSlots; s++)
                if (g_envPool[s].allocated && (!g_envPool[s].ready || g_envPool[s].dirty) && g_envPool[s].lastUsedFlush >= bestUsed)
                {
                    bestUsed = g_envPool[s].lastUsedFlush;
                    pick = s;
                }
        }
        const bool urgent = pick >= 0;
        if (urgent)
        {
            if (rate > 1 && (flushes - 1) % rate != 0)
                return;
        }
        else if (outdoorMoved && s0.ready && !s0.dirty)
        {
            if (rate > 1 && (flushes - 1) % rate != 0)
                return;
            memcpy(s0.probePos, cam, sizeof(s0.probePos));
            pick = 0;
        }
        else
        {
            const uint64_t idlePeriod = static_cast<uint64_t>(std::max(rate * 6, 12));
            if ((flushes - 1) % idlePeriod != 0)
                return;
            pick = camSlot > 0 ? camSlot : 0;
        }
        EnvPoolSlotState& st = g_envPool[pick];
        if (st.nextFace == 0)
            st.lastStartFlush = flushes;
        renderSlot = pick;
        memcpy(renderPos, st.probePos, sizeof(renderPos));
        renderFresh = !st.ready;
        renderIsRoom = st.isRoom;
        renderFace = st.nextFace % 6;
        *reinterpret_cast<int*>(entry + 8) = renderFace;
        entry[1] = 1;
        *reinterpret_cast<int*>(0x382E984C) = 0;
    }

    // The face's render target view: made anew for this face (the engine keeps the first one for all).
    if (auto* ct = *reinterpret_cast<uint8_t**>(texture + 0x98))
        if (auto*& rtv = *reinterpret_cast<ID3D10RenderTargetView**>(ct + kTextureRtv))
        {
            rtv->Release();
            rtv = nullptr;
        }
    for (int k = 0; k < 3; k++)
    {
        g_envCubePos[k] = renderPos[k];
        reinterpret_cast<float*>(entry + 0x24)[k] = renderPos[k];
        reinterpret_cast<float*>(entry + 0x30)[k] = renderPos[k];
    }
    void*& element = *reinterpret_cast<void**>(renderer + kRdRendElement);
    void* const savedElement = element;
    element = nullptr;
    entry[0] = 0;
    const int64_t t0 = Now();
    // Entities (the clouds among them) in the cube when asked (CRYMT_ENVCUBE_ENTITIES, the panel): the engine's own clearing
    // of DLD_ENTITIES taken out once (kEnvCubeNoEntities; its bytes checked), then the flag is ours to give.
    static bool entitiesPatched;
    if (!entitiesPatched)
    {
        entitiesPatched = true;
        static const uint8_t kBtr[9] = {0x0F, 0xBA, 0xB4, 0x24, 0x48, 0x01, 0x00, 0x00, 0x0A};
        static const uint8_t kNop9[9] = {0x66, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
        auto* site = reinterpret_cast<uint8_t*>(kEnvCubeNoEntities);
        DWORD old = 0;
        if (memcmp(site, kBtr, sizeof(kBtr)) == 0 && VirtualProtect(site, sizeof(kNop9), PAGE_EXECUTE_READWRITE, &old))
        {
            memcpy(site, kNop9, sizeof(kNop9));
            VirtualProtect(site, sizeof(kNop9), old, &old);
            FlushInstructionCache(GetCurrentProcess(), site, sizeof(kNop9));
            g_envCubeEntitiesPatched = true;
        }
        FocusLog("engine cube: entities %s", g_envCubeEntitiesPatched ? "can be drawn (the engine's clearing taken out)" : "not drawn: unexpected bytes");
    }
    static const int entitiesBase = EnvCubeSetting("CRYMT_ENVCUBE_ENTITIES", 1) != 0 ? 1 : 0;
    const bool entities = g_envCubeEntitiesPatched && (g_giControl.envCubeEntities >= 0 ? g_giControl.envCubeEntities.load() : entitiesBase) != 0;
    // With the entities the player's own body and weapon would be drawn too, around the cube's centre (the eye): they are
    // hidden (EnvCubeHidePlayer) and the face cameras clip at CRYMT_ENVCUBE_NEARHIDDEN centimetres (default 50: walls right
    // by the player stay in, a wall clipped away showed the outside in indoor reflections); when the player is not found,
    // at CRYMT_ENVCUBE_NEAR (default 150, the clip that used to keep the body out) rather than the engine's 0.25 m.
    // DrawCubeSide's one load of its near plane (kEnvCubeNearLoad) is pointed once at a float of ours in a page within
    // 2 GB of the renderer.
    static float* nearPlane;
    static bool nearTried;
    if (!nearTried)
    {
        nearTried = true;
        auto* site = reinterpret_cast<uint8_t*>(kEnvCubeNearLoad);
        static const uint8_t kLoad[4] = {0xF3, 0x0F, 0x10, 0x0D};
        int32_t disp = 0;
        memcpy(&disp, site + 4, 4);
        if (memcmp(site, kLoad, 4) == 0 && kEnvCubeNearLoad + 8 + static_cast<intptr_t>(disp) == kEnvCubeNearConst)
        {
            uint8_t* page = g_renderNearPage ? g_renderNearPage : AllocNearRendererPage();
            const intptr_t newDisp = page ? reinterpret_cast<intptr_t>(page) - static_cast<intptr_t>(kEnvCubeNearLoad + 8) : 0;
            DWORD old = 0;
            if (page && newDisp == static_cast<int32_t>(newDisp) && VirtualProtect(site + 4, 4, PAGE_EXECUTE_READWRITE, &old))
            {
                nearPlane = reinterpret_cast<float*>(page);
                *nearPlane = 0.25f;
                const int32_t d32 = static_cast<int32_t>(newDisp);
                memcpy(site + 4, &d32, 4);
                VirtualProtect(site + 4, 4, old, &old);
                FlushInstructionCache(GetCurrentProcess(), site, 8);
            }
            // The faces drawn wider than 90 degrees (CRYMT_ENVCUBE_FOV, default 96): neighbours overlap and the back end
            // blends them there (RunCubeUpdate), so what the engine draws differently per face camera (clouds, sprites,
            // the underwater fog, things that moved between the faces' frames) fades across the edge instead of a seam.
            const double fovDeg = std::min(std::max(EnvCubeSetting("CRYMT_ENVCUBE_FOV", 96), 90), 120);
            if (nearPlane && fovDeg > 90.0)
            {
                auto* fov = reinterpret_cast<float*>(page + 16);
                auto* invFov = reinterpret_cast<float*>(page + 20);
                auto* halfFov = reinterpret_cast<double*>(page + 24);
                *fov = static_cast<float>(fovDeg * 3.14159265358979 / 180.0);
                *invFov = 1.0f / *fov;
                *halfFov = fovDeg * 3.14159265358979 / 360.0;
                const struct
                {
                    uintptr_t load, constant;
                    const void* ours;
                    uint8_t op[4];
                } loads[3] = {{kEnvCubeFovLoad, kEnvCubeFovConst, fov, {0xF3, 0x0F, 0x10, 0x2D}},
                              {kEnvCubeInvFovLoad, kEnvCubeInvFovConst, invFov, {0xF3, 0x0F, 0x59, 0x0D}},
                              {kEnvCubeHalfFovLoad, kEnvCubeHalfFovConst, halfFov, {0xF2, 0x0F, 0x10, 0x05}}};
                bool ok = true;
                for (const auto& l : loads)
                {
                    auto* at = reinterpret_cast<uint8_t*>(l.load);
                    int32_t d = 0;
                    memcpy(&d, at + 4, 4);
                    ok = ok && memcmp(at, l.op, 4) == 0 && l.load + 8 + static_cast<intptr_t>(d) == l.constant;
                }
                for (int i = 0; ok && i < 3; i++)
                {
                    auto* at = reinterpret_cast<uint8_t*>(loads[i].load);
                    const intptr_t nd = reinterpret_cast<intptr_t>(loads[i].ours) - static_cast<intptr_t>(loads[i].load + 8);
                    DWORD o2 = 0;
                    if (nd != static_cast<int32_t>(nd) || !VirtualProtect(at + 4, 4, PAGE_EXECUTE_READWRITE, &o2))
                    {
                        ok = false;
                        break;
                    }
                    const int32_t d32 = static_cast<int32_t>(nd);
                    memcpy(at + 4, &d32, 4);
                    VirtualProtect(at + 4, 4, o2, &o2);
                    FlushInstructionCache(GetCurrentProcess(), at, 8);
                }
                if (ok)
                    Dx12EngineEnvCubeFov(static_cast<float>(std::tan(*halfFov)));
                FocusLog("engine cube: faces %s", ok ? "drawn wider (blended at the edges)" : "at 90 degrees (unexpected bytes)");
            }
        }
        FocusLog("engine cube: near plane %s", nearPlane ? "ours" : "the engine's (unexpected bytes or no page)");
    }
    static const float nearWithEntities = static_cast<float>(std::max(EnvCubeSetting("CRYMT_ENVCUBE_NEAR", 150), 1)) / 100.0f;
    static const float nearPlayerHidden = static_cast<float>(std::max(EnvCubeSetting("CRYMT_ENVCUBE_NEARHIDDEN", 50), 1)) / 100.0f;
    const uint32_t drawFlags = (static_cast<uint32_t>(flags) & ~0x400u) | (entities ? 0x400u : 0u);
    static bool tableFixed;
    if (!tableFixed)
    {
        // DrawCubeSide's camera per face (filled at the start; 7 floats each: forward, up, roll in degrees). The engine's
        // table is right as it is: its faces are all flipped vertically against D3D's cube layout, which the lookups undo
        // (Water.cfx). A -X roll of -90 set here on 2026-11-13 was a mistake made on faces that lacked their front-facing
        // geometry (the culling, EngineCubeCull). CRYMT_ENVCUBE_ROLL1 still sets that roll for tests.
        tableFixed = true;
        auto* t = reinterpret_cast<float*>(0x382AFB30);
        const float roll1 = static_cast<float>(EnvCubeSetting("CRYMT_ENVCUBE_ROLL1", static_cast<int>(t[7 + 6])));
        if (roll1 != t[7 + 6])
            FocusLog("engine cube face 1 (-X) roll %.0f -> %.0f", t[7 + 6], roll1);
        t[7 + 6] = roll1;
    }
    // Diagnosis (2026-11-13, a crash in the editor: main's GetShadowFrustumsList asked EF_Query 0x1B for a light past the
    // level's list): whether the cube render changes the renderer's per-level light lists (kRdLevelLights).
    uint64_t lightsBefore[4][2];
    for (int l = 0; l < 4; l++)
        memcpy(lightsBefore[l], renderer + kRdLevelLights + l * 16, 16);
    EnvDepthSnapshot(renderer);
    // The back end lets the encode pass read its source (Device::ReleaseOutput) and takes the face into its HDR copy at the
    // end, replacing the old one while the cube is new here (fresh). " f<n>": the engine's face this render draws (entry +8),
    // for the back end's culling per face.
    const uint32_t drawSeq = ++g_envDrawSeq;
    {
        EnvCubeDrawInfo di{};
        di.slot = renderSlot;
        di.face = renderFace;
        di.fresh = renderFresh;
        di.isRoom = renderIsRoom;
        di.envRoomGiOn = envRoomGiOn;
        di.slotGen = envPoolOn ? g_envPool[renderSlot].allocGen : 1u;
        memcpy(di.probeWorldPos, renderPos, sizeof(di.probeWorldPos));
        std::atomic<uint32_t>& ds = g_envDrawRingSeq[drawSeq % kEnvBoxRing];
        ds.store(~0u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        g_envDrawRing[drawSeq % kEnvBoxRing] = di;
        ds.store(drawSeq, std::memory_order_release);
    }
    char cubeMark[48];
    snprintf(cubeMark, sizeof(cubeMark), "CryMT engine cube q%u%s f%d", drawSeq, renderFresh ? " fresh" : "", renderFace);
    D3DLayerPassName(cubeMark);
    const EngineLightState lightsIn = ReadEngineLights();
    g_cubeLightIdCount = 0;
    // ROOT CAUSE of the camera-index crashes (Cry3DEngine+0x19FF9 / +0x1A00C, the user's game 2026-11-14 05:59 and four
    // more since 2026-11-13): main's per-object light test (0x30102440) indexes the 3D engine's light cameras (+0x7A8, 0x218
    // bytes each) by a CDLight's +0x200, which the light camera setup (0x30102F3E) writes for the lights a pass handles.
    // The cube's RenderWorld on the render thread runs that setup too and leaves its indices in lights main's octree
    // still lists but does not set up again (out of view), so main read a camera past its own array. The same shape as
    // the 0x1B ids above: each light's +0x200 (every light entity's CDLight, entity +0x38, and the frame's list) is kept
    // before the face and put back after it.
    struct CamIndex
    {
        int* at;
        int value;
    };
    static std::vector<CamIndex> camIndices;
    camIndices.clear();
    if (const auto* engine3d = *reinterpret_cast<const uint8_t* const*>(k3DEngineGlobal))
    {
        const auto* const* ents = *reinterpret_cast<const uint8_t* const* const*>(engine3d + kEngineLightEntities);
        const int nents = *reinterpret_cast<const int*>(engine3d + kEngineLightEntities + 8);
        for (int i = 0; ents && i < nents && i < 4096; i++)
            if (ents[i])
            {
                auto* at = const_cast<int*>(reinterpret_cast<const int*>(ents[i] + kLightEntityLight + 0x200));
                camIndices.push_back({at, *at});
                // Projectors (DLF_PROJECT 0x40: the only lights with a camera there; a flashlight, headlights, a lamp
                // with a texture): counted, so the stats tell whether a run had any for this to matter.
                if (*reinterpret_cast<const uint32_t*>(ents[i] + kLightEntityLight + kLightFlags) & 0x40)
                    g_cubeProjectorsSeen++;
            }
        for (int i = 0; lightsIn.list && i < lightsIn.count && i < 256; i++)
        {
            auto* at = reinterpret_cast<int*>(lightsIn.list + static_cast<uint64_t>(i) * 0x258 + 0x200);
            camIndices.push_back({at, *at});
        }
    }
    // fleet's render-thread crash (2026-11-14): an object's shadow frustum list built by main held nulls ([f, 0, 0, 0,
    // f]) 4 faces after the cube redrew all of them: the lights' ids (+0) main's masks are made of. The 3D engine's light
    // pass of a face sets +0 = -1 for every light of its list (0x300FDBF3) and the face's EF_ADDDlight renumbers only the
    // lights it draws (put back above by g_cubeLightIds). Every light's +0 is kept here and put back after the face too
    // (CRYMT_ENVCUBE_KEEPIDS=0: not).
    // fleet's crash, the list [f, 0, 0, 0, f]: GetShadowFrustumsList takes each item from the light's owner (+0x90, the
    // light entity) +0x2D0 (its shadow map info: the frustum pointers by cascade). Its first 8 pointers of every light
    // entity are compared after the face (the first changes logged; putting them back, CRYMT_ENVCUBE_KEEPGSM, changed
    // nothing and was removed 2026-11-15: tag experiments-2026-11-15).
    struct GsmSave
    {
        uint64_t* at;
        uint64_t value[8];
        int entity;
    };
    static std::vector<GsmSave> gsmSaved;
    gsmSaved.clear();
    if (const auto* engine3d = *reinterpret_cast<const uint8_t* const*>(k3DEngineGlobal))
    {
        const auto* const* ents = *reinterpret_cast<const uint8_t* const* const*>(engine3d + kEngineLightEntities);
        const int nents = *reinterpret_cast<const int*>(engine3d + kEngineLightEntities + 8);
        for (int i = 0; ents && i < nents && i < 4096; i++)
            if (ents[i])
                if (auto* info = *reinterpret_cast<uint64_t* const*>(ents[i] + 0x2D0))
                {
                    GsmSave s{info, {}, i};
                    memcpy(s.value, info, sizeof(s.value));
                    gsmSaved.push_back(s);
                }
        if (const auto* sun = *reinterpret_cast<const uint8_t* const*>(engine3d + kEngineSunEntity))
            if (auto* info = *reinterpret_cast<uint64_t* const*>(sun + 0x2D0))
            {
                GsmSave s{info, {}, -1};
                memcpy(s.value, info, sizeof(s.value));
                gsmSaved.push_back(s);
            }
    }
    static const bool keepIds = EnvCubeSetting("CRYMT_ENVCUBE_KEEPIDS", 1) != 0;
    static std::vector<CamIndex> lightIdsAll;
    lightIdsAll.clear();
    if (keepIds)
        if (const auto* engine3d = *reinterpret_cast<const uint8_t* const*>(k3DEngineGlobal))
        {
            const auto* const* ents = *reinterpret_cast<const uint8_t* const* const*>(engine3d + kEngineLightEntities);
            const int nents = *reinterpret_cast<const int*>(engine3d + kEngineLightEntities + 8);
            for (int i = 0; ents && i < nents && i < 4096; i++)
                if (ents[i])
                {
                    auto* at = const_cast<int*>(reinterpret_cast<const int*>(ents[i] + kLightEntityLight));
                    lightIdsAll.push_back({at, *at});
                }
            for (int i = 0; lightsIn.list && i < lightsIn.count && i < 256; i++)
            {
                auto* at = reinterpret_cast<int*>(lightsIn.list + static_cast<uint64_t>(i) * 0x258);
                lightIdsAll.push_back({at, *at});
            }
        }
    if (EnvCubeOwnFrame())
        ++*reinterpret_cast<volatile int*>(renderer + kFrameIdAllOffset); // the cube's own frame id (EnvCubeOwnFrame)
    CubeHiddenNode hidden[3];
    const int hiddenCount = entities ? EnvCubeHidePlayer(hidden) : 0;
    if (nearPlane)
        *nearPlane = !entities ? 0.25f : hiddenCount > 0 ? nearPlayerHidden : nearWithEntities;
    // No clouds in the cube (the user, 2026-11-14; they were drawn inside rooms too): the 3D engine's e_Clouds (its CVars
    // object k3DCVarsGlobal + 0x23C, an int registered at 0x3012F795, tools\prof\cvarfield.py) is 0 for the face's
    // render, as the engine itself zeroes its cvars around a pass. CRYMT_ENVCUBE_CLOUDS=1 / the panel's "Облака в
    // кубкарте" keeps them. The user (2026-11-14) still saw clouds with the entities on: the renderer draws them in a
    // recursive pass by CloudRecursiveHook's call, now left out for the cube's faces too (g_cubeCloudsOff).
    static const int cloudsBase = EnvCubeSetting("CRYMT_ENVCUBE_CLOUDS", 0) != 0 ? 1 : 0;
    const bool cloudsKept = (g_giControl.envCubeClouds >= 0 ? g_giControl.envCubeClouds.load() : cloudsBase) != 0;
    g_cubeCloudsOff = !cloudsKept;
    const uintptr_t cvars3d = *reinterpret_cast<const uintptr_t*>(k3DCVarsGlobal);
    int* const clouds = cvars3d && !cloudsKept ? reinterpret_cast<int*>(cvars3d + 0x23C) : nullptr;
    const int cloudsWas = clouds ? *clouds : 0;
    if (clouds)
        *clouds = 0;
    static bool cloudsLogged;
    if (clouds && !cloudsLogged)
    {
        cloudsLogged = true;
        FocusLog("engine cube: clouds left out of the faces (e_Clouds %d outside them)", cloudsWas);
    }
    // CRYMT_CUBEDIFF=1 (diagnostics, a lamp going out every 5th frame indoors, 2026-11-14): which words of the 3D engine
    // (0x1000 bytes) and the VisArea manager (0x400) a face's render changes, counted per face (CubeDiffStats).
    static const bool cubeDiff = EnvCubeSetting("CRYMT_CUBEDIFF", 0) != 0;
    const int faceNow = *reinterpret_cast<const int*>(entry + 8);
    static uint32_t engineBefore[0x400], vamBefore[0x100];
    auto* const engineObj = *reinterpret_cast<uint32_t* const*>(k3DEngineGlobal);
    auto* const vamObj = *reinterpret_cast<uint32_t* const*>(kVisAreaManagerGlobal);
    if (cubeDiff && engineObj && vamObj)
    {
        memcpy(engineBefore, engineObj, sizeof(engineBefore));
        memcpy(vamBefore, vamObj, sizeof(vamBefore));
    }
    // A lamp going out every 5th frame indoors (the user, 2026-11-14, village 1241 1551 106; with GI off too, not with
    // the cube off): the cube draws 5 faces in turn (the down one rarely) and the faces that look out of a window change
    // the VisArea manager's state (CRYMT_CUBEDIFF: +0x60 0 -> 1 on face 0 only, the count at +0x80 1 -> 2 / 4 and
    // the flags at +0x88 on faces 0, 2, 4, +0x20 and +0x98 now and then). Main's next frame started from them: the sun
    // came into its lights for that frame and the lamp went out. These words are put back as main left them after
    // each face (CRYMT_ENVCUBE_KEEPVIS, a mask: 1 +0x60, 2 the others; 3 = both, the default): the lamp then holds
    // (frame-to-frame spread on the wall 104 -> 0.09 of 255), the sun stays out. +0x60 alone did not help. Mask 4 / 8
    // (the 3D engine's pointers at +0xC90 / +0xFE8 the faces change as well) crashed the game: not for use.
    static const int keepVis = EnvCubeSetting("CRYMT_ENVCUBE_KEEPVIS", 3);
    struct KeptWord
    {
        uint32_t* at;
        uint32_t value;
    };
    KeptWord kept[16];
    int keptCount = 0;
    const auto keep = [&](uint32_t* base, int offset) {
        if (base && keptCount < 16)
            kept[keptCount++] = {base + offset / 4, base[offset / 4]};
    };
    if (keepVis & 1)
        keep(vamObj, 0x60);
    if (keepVis & 2)
        for (int o : {0x20, 0x80, 0x88, 0x98})
            keep(vamObj, o);
    if (keepVis & 4)
        for (int o : {0xC90, 0xC94, 0xC98, 0xC9C})
            keep(engineObj, o);
    if (keepVis & 8)
        for (int o : {0xFE8, 0xFEC})
            keep(engineObj, o);
    // fleet's demo (2026-11-14, the user: fleet hangs and crashes): a render-thread crash 4 frames after the cube redrew
    // all faces, every run at the same frame, none with the cube off: CryRenderD3D10 FUN_381118F0 walks a render
    // object's shadow frustums (its +0xE8 list) and one was null. GetShadowFrustumsList (FUN_300F0920) keeps one list
    // per shadow mask in two maps of the 3D engine (+0x808 + 0x30 x n, n = 0 / 1 by the first light's flag; node +0x10
    // left, +0x18 right, +0x20 the mask, +0x28 the PodArray) and refills a mask's list on every call: the cube's face,
    // asking EF_Query 0x1B at its recursion level, refilled main's lists with its own lights' frustums (null where its
    // light has none) while main's objects of this very flush pointed at them. The lists are put back as main left them
    // after each face (CRYMT_ENVCUBE_KEEPSHADOWLISTS=0: not).
    static const bool keepShadowLists = EnvCubeSetting("CRYMT_ENVCUBE_KEEPSHADOWLISTS", 1) != 0;
    struct ShadowListSave
    {
        uint8_t* list;
        uint32_t first, count;
    };
    static std::vector<ShadowListSave> shadowLists;
    static std::vector<uint64_t> shadowItems;
    shadowLists.clear();
    shadowItems.clear();
    if (keepShadowLists && engineObj)
    {
        uint8_t* stack[256];
        for (int m = 0; m < 2; m++)
        {
            const auto* head = reinterpret_cast<const uint8_t*>(engineObj) + 0x808 + m * 0x30;
            int depth = 0, visited = 0;
            if (auto* root = *reinterpret_cast<uint8_t* const*>(head + 8))
                stack[depth++] = root;
            while (depth > 0 && visited < 8192)
            {
                uint8_t* node = stack[--depth];
                visited++;
                if (node == head)
                    continue;
                if (auto* list = *reinterpret_cast<uint8_t**>(node + 0x28))
                {
                    const auto* data = *reinterpret_cast<const uint64_t* const*>(list);
                    const int count = *reinterpret_cast<const int*>(list + 8);
                    if (count >= 0 && count <= 256 && (data || count == 0))
                    {
                        shadowLists.push_back({list, static_cast<uint32_t>(shadowItems.size()), static_cast<uint32_t>(count)});
                        shadowItems.insert(shadowItems.end(), data, data + count);
                    }
                }
                for (int side : {0x10, 0x18})
                    if (auto* child = *reinterpret_cast<uint8_t* const*>(node + side); child && child != head && depth < 256)
                        stack[depth++] = child;
            }
        }
    }
    g_cubeRendering = true;
    float savedViewDist = 0;
    float* const viewDistAt = EnvCubeViewDistSet(renderIsRoom, savedViewDist); // the objects' distance in a room's faces
    reinterpret_cast<uint64_t(__fastcall*)(uint8_t*, uint32_t, uint64_t, char)>(kEnvCubeRenderFn)(entry, drawFlags, ~0ull, 0);
    if (viewDistAt)
    {
        *viewDistAt = savedViewDist;
        g_envCubeRoomFaces++;
    }
    g_cubeRendering = false;
    for (int i = 0; i < keptCount; i++)
        if (*kept[i].at != kept[i].value)
        {
            g_cubeVisKept++;
            *kept[i].at = kept[i].value;
        }
    for (const ShadowListSave& s : shadowLists)
    {
        auto* data = *reinterpret_cast<uint64_t**>(s.list);
        int& count = *reinterpret_cast<int*>(s.list + 8);
        const int capacity = *reinterpret_cast<const int*>(s.list + 12);
        const uint64_t* was = shadowItems.data() + s.first;
        const bool changed = static_cast<uint32_t>(count) != s.count || (s.count && memcmp(data, was, s.count * sizeof(uint64_t)) != 0);
        if (!changed)
            continue;
        if (data && capacity >= static_cast<int>(s.count))
        {
            if (s.count)
                memcpy(data, was, s.count * sizeof(uint64_t));
            count = static_cast<int>(s.count);
            g_cubeShadowListsKept++;
        }
        else
            g_cubeShadowListsLost++;
    }
    if (cubeDiff && engineObj && vamObj && faceNow >= 0 && faceNow < 6)
    {
        g_cubeDiffFaces[faceNow]++;
        for (int i = 0; i < 0x400; i++)
            if (engineObj[i] != engineBefore[i])
            {
                g_cubeDiffEngine[i][faceNow]++;
                g_cubeDiffEngineVal[i][faceNow][0] = engineBefore[i];
                g_cubeDiffEngineVal[i][faceNow][1] = engineObj[i];
            }
        for (int i = 0; i < 0x100; i++)
            if (vamObj[i] != vamBefore[i])
            {
                g_cubeDiffVam[i][faceNow]++;
                g_cubeDiffVamVal[i][faceNow][0] = vamBefore[i];
                g_cubeDiffVamVal[i][faceNow][1] = vamObj[i];
            }
    }
    if (clouds)
        *clouds = cloudsWas;
    EnvCubeShowPlayer(hidden, hiddenCount);
    // The face is drawn: the lights' ids as main's pass left them (in reverse, a light added twice ends as it was).
    for (int i = g_cubeLightIdCount - 1; i >= 0; i--)
    {
        const CubeLightId& r = g_cubeLightIds[i];
        if (*r.light != r.id)
            g_cubeIdsRestored++;
        const auto addr = reinterpret_cast<uintptr_t>(r.light);
        const bool inList = lightsIn.list && addr >= lightsIn.list && addr < lightsIn.list + static_cast<uint64_t>(lightsIn.count) * 0x258;
        if (!inList)
        {
            g_cubeIdsOutside++;
            static int logged;
            if (logged < 4)
            {
                logged++;
                const auto* l = reinterpret_cast<const uint8_t*>(r.light);
                const float* p = reinterpret_cast<const float*>(l + 4);
                FocusLog("frame %llu: engine cube added a light outside the 3D engine's list (%p, list %llx of %d): id %d -> %d, flags %x, at %.1f %.1f %.1f, "
                         "radius %.2f, owner %p", static_cast<unsigned long long>(g_frame), static_cast<const void*>(l),
                         static_cast<unsigned long long>(lightsIn.list), lightsIn.count, r.id, *r.light, *reinterpret_cast<const uint32_t*>(l + 0x1D4),
                         p[0], p[1], p[2], *reinterpret_cast<const float*>(l + 0x50), *reinterpret_cast<void* const*>(l + 0x90));
            }
        }
        *r.light = r.id;
    }
    // The lights' camera indices as main left them (see camIndices above).
    for (auto it = camIndices.rbegin(); it != camIndices.rend(); ++it)
        if (*it->at != it->value)
        {
            g_cubeCamIndicesRestored++;
            *it->at = it->value;
        }
    // ... the light entities' shadow frustum pointers (gsmSaved above): compared, logged, put back if asked.
    for (const GsmSave& s : gsmSaved)
        for (int k = 0; k < 8; k++)
            if (s.at[k] != s.value[k])
            {
                g_cubeGsmChanged++;
                static int logged;
                if (logged < 24)
                {
                    logged++;
                    FocusLog("frame %llu: engine cube face changed light entity %d's shadow frustum %d: %llx -> %llx%s", static_cast<unsigned long long>(g_frame),
                             s.entity, k, static_cast<unsigned long long>(s.value[k]), static_cast<unsigned long long>(s.at[k]), "");
                }
            }
    // ... and every light's id (lightIdsAll above).
    for (auto it = lightIdsAll.rbegin(); it != lightIdsAll.rend(); ++it)
        if (*it->at != it->value)
        {
            g_cubeIdsAllRestored++;
            *it->at = it->value;
        }
    const EngineLightState lightsOut = ReadEngineLights();
    {
        const bool moved = lightsOut.list != lightsIn.list, counted = lightsOut.count != lightsIn.count || lightsOut.total != lightsIn.total,
                   cams = lightsOut.cams != lightsIn.cams || lightsOut.camCount != lightsIn.camCount;
        g_cubeLightsMoved += moved;
        g_cubeLightsCounted += counted;
        g_cubeCamsMoved += cams;
        static int logged;
        if ((moved || counted || cams) && logged < 12)
        {
            logged++;
            FocusLog("frame %llu: engine cube render, 3D engine lights %llx %d/%d (+%d, %d) cams %llx %d/%d -> %llx %d/%d (+%d, %d) cams %llx %d/%d",
                     static_cast<unsigned long long>(g_frame), static_cast<unsigned long long>(lightsIn.list), lightsIn.count, lightsIn.capacity,
                     lightsIn.added, lightsIn.total, static_cast<unsigned long long>(lightsIn.cams), lightsIn.camCount, lightsIn.camCapacity,
                     static_cast<unsigned long long>(lightsOut.list), lightsOut.count, lightsOut.capacity, lightsOut.added, lightsOut.total,
                     static_cast<unsigned long long>(lightsOut.cams), lightsOut.camCount, lightsOut.camCapacity);
        }
        g_cubeLightsAfter = lightsOut;
        g_cubeLightsAfterSet.store(true, std::memory_order_release);
    }
    D3DLayerPassName("CryMT engine cube end");
    EnvDepthRestore(renderer);
    for (int l = 0; l < 4; l++)
    {
        const auto* now = reinterpret_cast<const uint64_t*>(renderer + kRdLevelLights + l * 16);
        if (now[0] != lightsBefore[l][0] || static_cast<uint32_t>(now[1]) != static_cast<uint32_t>(lightsBefore[l][1]))
        {
            g_envCubeLightLists[l]++;
            if (g_envCubeLightLists[l] <= 3)
                FocusLog("frame %llu: engine cube render changed the level %d light list: %u -> %u lights", static_cast<unsigned long long>(g_frame), l,
                         static_cast<uint32_t>(lightsBefore[l][1]), static_cast<uint32_t>(now[1]));
        }
    }
    const int64_t faceTicks = Now() - t0;
    g_envCubeTicks += faceTicks;
    g_envCubeFaces++;
    g_envCubeFaceMs = g_envCubeFaceMs <= 0 ? faceTicks * g_qpcToMs : g_envCubeFaceMs * 0.9 + faceTicks * g_qpcToMs * 0.1;
    entry[0] = 1;
    element = savedElement;
    // The D3D texture: SDynTexture +0x98 the CTexture (made by the first render), its +0x28. Asked again only when it
    // changes (the CTexture is the engine's object, not COM: only the D3D one is called).
    static ID3D10Resource* lastObject;
    static ID3D10Texture2D* lastCube;
    static UINT lastW = 0, lastH = 0;
    static DXGI_FORMAT lastFmt = DXGI_FORMAT_UNKNOWN;
    auto* ctexture = *reinterpret_cast<uint8_t**>(texture + 0x98);
    auto* object = ctexture ? *reinterpret_cast<ID3D10Resource**>(ctexture + kTextureDevice) : nullptr;
    if (object != lastObject)
    {
        ID3D10Texture2D* nextCube = nullptr;
        D3D10_TEXTURE2D_DESC d{};
        if (object && SUCCEEDED(object->QueryInterface(__uuidof(ID3D10Texture2D), reinterpret_cast<void**>(&nextCube))))
            nextCube->GetDesc(&d);
        const bool layoutChanged = !nextCube || d.Width != lastW || d.Height != lastH || d.Format != lastFmt;
        if (lastObject && layoutChanged) // another size/format (r_EnvCMResolution): refill the whole cube fresh
        {
            *reinterpret_cast<int*>(entry + 8) = 0;
            g_envCubeRefill = true;
        }
        lastObject = object;
        if (lastCube)
            lastCube->Release();
        lastCube = nextCube;
        if (nextCube)
        {
            lastW = d.Width;
            lastH = d.Height;
            lastFmt = d.Format;
        }
        else
        {
            lastW = lastH = 0;
            lastFmt = DXGI_FORMAT_UNKNOWN;
        }
        g_envCubeSwaps++;
        if (g_envCubeSwaps <= 4)
            FocusLog("frame %llu: engine env cube at %.1f %.1f %.1f: device object %p, texture %p %ux%u format %d, %u mips, array %u, misc %x, "
                     "flags %x, a face every %d flushes (layoutChanged %d)",
                     static_cast<unsigned long long>(g_frame), cam[0], cam[1], cam[2], static_cast<void*>(object), static_cast<void*>(lastCube),
                     d.Width, d.Height, static_cast<int>(d.Format), d.MipLevels, d.ArraySize, d.MiscFlags, flags, rate, layoutChanged ? 1 : 0);
    }
    // The water gets the cube once this texture has all its faces; a later refill (a jump, the time of day) keeps it (the old
    // faces until the new ones come: better than none; the back end's HDR copy swaps them face by face).
    static ID3D10Resource* filledObject;
    facesDrawn++;
    if (envPoolOn)
    {
        EnvPoolSlotState& st = g_envPool[renderSlot];
        st.nextFace = (st.nextFace + 1) % 6;
        st.facesDrawn++;
        if (st.facesDrawn >= 6)
        {
            st.ready = true;
            st.dirty = false;
        }
    }
    bool anySlotFilled = !envPoolOn && facesDrawn >= 6;
    if (envPoolOn)
        for (int s = 0; s < kEnvPoolSlots; s++)
            if (g_envPool[s].ready)
                anySlotFilled = true;
    if (anySlotFilled)
        filledObject = object;
    Dx12EngineEnvCube(filledObject == object ? lastCube : nullptr);
}

// PreThunk swaps the return address of the patched call so the callee sees the caller's exact stack
// frame; PrePost runs when it returns. Return addresses are kept per thread because the preprocess
// stage re-enters itself through nested flushes.
struct PreStack
{
    uintptr_t ret[64];
    int depth;
};
DWORD g_preTls = TLS_OUT_OF_INDEXES;

extern "C" void PrePush(uintptr_t ret)
{
    auto* s = static_cast<PreStack*>(TlsGetValue(g_preTls));
    if (!s)
    {
        s = static_cast<PreStack*>(calloc(1, sizeof(PreStack)));
        TlsSetValue(g_preTls, s);
    }
    if (s->depth == 0 && GetCurrentThreadId() == g_rtTid && g_rtDepth == 0)
    {
        g_phaseMark = Now();
        g_phaseTicks[0] += g_phaseMark - g_flushStartTick;
        EnvCubeUpdate(); // counted in the preprocess phase
    }
    s->ret[s->depth++] = ret;
}

// Shadow preparation (FUN_380BEE30, called at 0x380AA636 right after preprocess) also calls back into
// Cry3DEngine to draw terrain sectors into shadow maps. FUN_380AA200 skips it when the global below is
// zero or bit 8 of its flags (r13) is set; then the signal is raised after preprocess instead.
DWORD g_shadowTls = TLS_OUT_OF_INDEXES;
