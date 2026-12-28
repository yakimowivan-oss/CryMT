// CryMT engine layer: detours, light pick/hold/cap/opacity patches, deferred free and ocean flags (included by CryMT.cpp).

namespace
{
struct TrampPage
{
    uint8_t* base;
    size_t used;
};
constexpr size_t kTrampSlot = 16; // 12-byte abs jump + 0xCC padding
constexpr size_t kMaxTrampPages = 16;
SRWLOCK g_trampLock = SRWLOCK_INIT;
TrampPage g_trampPages[kMaxTrampPages];
int g_trampPageCount;

bool InRel32Range(uintptr_t site, uintptr_t cave)
{
    const intptr_t diff = static_cast<intptr_t>(cave) - static_cast<intptr_t>(site + 5);
    return diff >= -0x7FFE0000LL && diff <= 0x7FFE0000LL;
}

uint8_t* AllocNearTrampolinePage(uintptr_t site)
{
    const uintptr_t ref = site + 5;
    constexpr uintptr_t kMaxDist = 0x7FFE0000;
    const uintptr_t minAddr = ref > kMaxDist + 0x10000 ? ((ref - kMaxDist + 0xFFFF) & ~uintptr_t{0xFFFF}) : 0x10000;
    const uintptr_t maxAddr = (ref + kMaxDist) & ~uintptr_t{0xFFFF};

    uintptr_t addr = (site + 0x10000 + 0xFFFF) & ~uintptr_t{0xFFFF};
    while (addr < maxAddr)
    {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)))
            break;
        const uintptr_t regBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t regEnd = regBase + mbi.RegionSize;
        if (mbi.State == MEM_FREE)
        {
            const uintptr_t cand = (addr + 0xFFFF) & ~uintptr_t{0xFFFF};
            if (cand >= regBase && cand + 4096 <= regEnd && cand < maxAddr)
            {
                if (auto* page = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(cand), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)))
                {
                    memset(page, 0xCC, 4096);
                    return page;
                }
            }
        }
        if (regEnd <= addr)
            break;
        addr = (regEnd + 0xFFFF) & ~uintptr_t{0xFFFF};
        if (addr < regEnd)
            break;
    }

    addr = site & ~uintptr_t{0xFFFF};
    while (addr >= minAddr)
    {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)))
            break;
        const uintptr_t regBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t regEnd = regBase + mbi.RegionSize;
        if (mbi.State == MEM_FREE)
        {
            const uintptr_t cand = addr;
            if (cand >= regBase && cand >= minAddr && cand + 4096 <= regEnd)
            {
                if (auto* page = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(cand), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)))
                {
                    memset(page, 0xCC, 4096);
                    return page;
                }
            }
        }
        if (regBase <= minAddr + 0x10000)
            break;
        addr = (regBase - 0x10000) & ~uintptr_t{0xFFFF};
    }
    return nullptr;
}

// Points a rel32 call (or tail jump) at a 12-byte absolute jump placed within +/-2 GB of the site.
bool RedirectCall(uintptr_t site, uintptr_t expectedTarget, const void* hook)
{
    auto* p = reinterpret_cast<uint8_t*>(site);
    int32_t rel = 0;
    memcpy(&rel, p + 1, 4);
    if ((p[0] != 0xE8 && p[0] != 0xE9) || site + 5 + rel != expectedTarget)
        return false;

    const auto target = reinterpret_cast<uint64_t>(hook);
    uint8_t* cave = nullptr;
    AcquireSRWLockExclusive(&g_trampLock);
    uint8_t* pageBase = nullptr;
    for (int i = 0; i < g_trampPageCount; i++)
    {
        if (g_trampPages[i].used + kTrampSlot <= 4096 &&
            InRel32Range(site, reinterpret_cast<uintptr_t>(g_trampPages[i].base + g_trampPages[i].used)))
        {
            pageBase = g_trampPages[i].base;
            cave = pageBase + g_trampPages[i].used;
            g_trampPages[i].used += kTrampSlot;
            break;
        }
    }
    if (!cave)
    {
        pageBase = AllocNearTrampolinePage(site);
        if (!pageBase)
        {
            ReleaseSRWLockExclusive(&g_trampLock);
            return false;
        }
        cave = pageBase;
        if (g_trampPageCount < kMaxTrampPages)
            g_trampPages[g_trampPageCount++] = {pageBase, kTrampSlot};
    }
    DWORD oldPage = 0;
    VirtualProtect(pageBase, 4096, PAGE_EXECUTE_READWRITE, &oldPage);
    cave[0] = 0x48; cave[1] = 0xB8;
    memcpy(cave + 2, &target, 8);
    cave[10] = 0xFF; cave[11] = 0xE0;
    VirtualProtect(pageBase, 4096, PAGE_EXECUTE_READ, &oldPage);
    FlushInstructionCache(GetCurrentProcess(), cave, 12);
    ReleaseSRWLockExclusive(&g_trampLock);

    DWORD old = 0;
    const int32_t newRel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cave) - static_cast<intptr_t>(site + 5));
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    memcpy(p + 1, &newRel, 4);
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return true;
}

// The camera-index crash (Cry3DEngine+0x19FF9 / +0x1A00C, main, 2026-11-13 .. 14): FUN_301020B0 builds an object's
// light mask from a list of CDLight pointers; for a projector (DLF_PROJECT 0x40, a projected texture with flag bit 9)
// it tests the object's box against the light's camera, the 3D engine's +0x7A8 array + 0x218 x the light's +0x200
// (0x30102440), with FUN_300B4260 (0 outside, 1 partly, 2 inside). The user's fault 2026-11-14 17:04: the index was
// -1 (cameras 2/3, the frame's list 2 lights, no cube face): a light the frame's light setup never numbered (0x300FDC01
// writes +0x200 = the light's place in the list; the CDLight constructor -1). The read before the array is garbage
// memory: a random answer (a lamp flickering frame to frame) or an access violation. The call at 0x30102466 now comes
// here (rbx = the light, passed in r9 by the thunk): a camera outside the array counts as "inside" (the light's
// sphere test still decides), and the first such lights are kept for the stats.
constexpr uintptr_t kLightCamTestCall = 0x30102466, kLightCamTestFn = 0x300B4260;
extern "C" uint8_t LightCamTestHook(const uint8_t* camera, const void* box, int arg, const uint8_t* light)
{
    g_lightCamTests++;
    const auto* e = *reinterpret_cast<const uint8_t* const*>(k3DEngineGlobal);
    const uint64_t cams = e ? *reinterpret_cast<const uint64_t*>(e + 0x7A8) : 0;
    const int camCount = e ? *reinterpret_cast<const int*>(e + 0x7B0) : 0;
    const int64_t off = static_cast<int64_t>(reinterpret_cast<uint64_t>(camera) - cams);
    if (cams && off >= 0 && off % 0x218 == 0 && off / 0x218 < camCount)
        return reinterpret_cast<uint8_t (*)(const uint8_t*, const void*, int)>(kLightCamTestFn)(camera, box, arg);
    g_lightCamBad++;
    bool known = false;
    for (int i = 0; i < g_badLightCamN; i++)
        known |= g_badLightCams[i].light == light;
    if (!known && g_badLightCamN < 8 && light)
    {
        BadLightCam b = {};
        b.light = light;
        b.index = *reinterpret_cast<const int*>(light + 0x200);
        b.camCount = camCount;
        const uint64_t list = *reinterpret_cast<const uint64_t*>(e + 0x760);
        b.listCount = *reinterpret_cast<const int*>(e + 0x768);
        const int64_t inList = static_cast<int64_t>(reinterpret_cast<uint64_t>(light) - list);
        b.listIndex = list && inList >= 0 && inList < 0x258 * 256 ? static_cast<int>(inList / 0x258) : -1;
        b.listRem = b.listIndex >= 0 ? static_cast<int>(inList % 0x258) : 0;
        b.entity = -1;
        const auto* const* ents = *reinterpret_cast<const uint8_t* const* const*>(e + kEngineLightEntities);
        const int nents = *reinterpret_cast<const int*>(e + kEngineLightEntities + 8);
        for (int i = 0; ents && i < nents && i < 4096; i++)
            if (ents[i] && ents[i] + kLightEntityLight == light)
            {
                b.entity = i;
                b.rndFlags = *reinterpret_cast<const uint32_t*>(ents[i] + kRenderNodeFlags);
            }
        b.flags = *reinterpret_cast<const uint32_t*>(light + kLightFlags);
        b.x = *reinterpret_cast<const float*>(light + 4);
        b.y = *reinterpret_cast<const float*>(light + 8);
        b.z = *reinterpret_cast<const float*>(light + 0xC);
        b.radius = *reinterpret_cast<const float*>(light + 0x50);
        b.frame = g_frame;
        b.render = GetCurrentThreadId() == g_rtTid;
        b.cube = g_cubeRendering;
        g_badLightCams[g_badLightCamN++] = b;
    }
    return 2;
}
// Clouds in a recursive pass (the planar water reflection, the engine cube): CRECloud's draw (FUN_3807E4E0) calls
// FUN_3807BEE0 ("Cloud_Recursive", per face camera) at 0x3807E5D3 when the recursion level is above 1; the return is
// not used there. Left out while a cube face renders without clouds (EnvCubeUpdate, the render thread).
constexpr uintptr_t kCloudRecursiveCall = 0x3807E5D3, kCloudRecursiveFn = 0x3807BEE0;
uint64_t CloudRecursiveHook(void* a, void* b, void* c, void* d)
{
    if (((g_cubeRendering && g_cubeCloudsOff) || Dx12ShouldHideVanillaClouds()) && GetCurrentThreadId() == g_rtTid)
    {
        g_cubeCloudsSkipped++;
        return 0;
    }
    return reinterpret_cast<uint64_t (*)(void*, void*, void*, void*)>(kCloudRecursiveFn)(a, b, c, d);
}

// fleet's demo (2026-11-14): a crash in fmodex on the render thread: CParticleContainer::SetVertices (the renderer, on
// the render thread in CryMT) -> the container's update FUN_30070BE0 (whichever of main's Render and the renderer's
// SetVertices comes first in a frame does it) -> FUN_30070480 -> FUN_3006ED80, a sub-emitter's sound (its ISound at
// +0x90: position, parameters, play) while main's sound system runs; also seen as CrySoundSystem+0x2993D on main.
// The sound update is left to main: its calls at 0x300704EB and 0x3006FABB skip it on the render thread
// (CRYMT_PARTICLESOUND_RT=1: as the engine does).
constexpr uintptr_t kParticleSoundFn = 0x3006ED80, kParticleSoundCall1 = 0x300704EB, kParticleSoundCall2 = 0x3006FABB;
void ParticleSoundHook(void* subEmitter)
{
    if (GetCurrentThreadId() == g_rtTid)
    {
        g_particleSoundSkipped++;
        return;
    }
    reinterpret_cast<void (*)(void*)>(kParticleSoundFn)(subEmitter);
}

// The editor's crash of 2026-11-14 20:55 (and 2026-11-13 03:02 / 04:15, game 06:26 / 06:46): Cry3DEngine+0xF0DCE in
// GetShadowFrustumsList. Its mask comes from the ids (+0) of the lights affecting the object; one had id 1 while main's
// level-1 list held only the sun ("EF_Query 0x1B light 1 past main's list (fill window) ... counts 1 0 0 0": a lamp 8 m
// behind the camera, in the list frames before), so EF_Query 0x1B gave null and +0x90 of it was read. A stale id: the
// cube's ids and every light's +0 are put back after a face, this one still got through. A light the frame's list does
// not hold casts no shadow this frame: its bit is left out where the answer is used (0x300F0DCE: mov rcx, [rax + 0x90];
// mov eax, [rbx + 8]): a cave checks the answer and its +0x90 (the entity; +0x2D0 is read from it next) and on null
// goes on with the next bit (ebp 1 as the loop expects), counting it (CRYMT_NONULLLIGHTS=0: not).
constexpr uintptr_t kShadowLightUse = 0x300F0DCE, kShadowLightUseEnd = 0x300F0DD8, kShadowLightNextBit = 0x300F0E18;
bool PatchNullShadowLights()
{
    static const uint8_t kOriginal[10] = {0x48, 0x8B, 0x88, 0x90, 0x00, 0x00, 0x00, 0x8B, 0x43, 0x08};
    auto* site = reinterpret_cast<uint8_t*>(kShadowLightUse);
    if (memcmp(site, kOriginal, sizeof(kOriginal)) != 0)
        return false;
    uint8_t* cave = nullptr;
    for (uintptr_t hint = (kShadowLightUse & ~uintptr_t{0xFFFF}) + 0x4000000; hint < kShadowLightUse + 0x40000000 && !cave; hint += 0x10000)
        cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!cave)
        return false;
    // The entity's shadow info (+0x2D0, the cascades the frustum list reads next) is checked too: null there crashed
    // main in PatchNoNullFrustums's cave (harbor 2026-11-15 frame 511, with CRYMT_SYSEVENTSYNC=2).
    static const uint8_t kCave[] = {
        0x48, 0x85, 0xC0,                         // 0: test rax, rax
        0x74, 0x27,                               // 3: jz 44
        0x48, 0x8B, 0x88, 0x90, 0x00, 0x00, 0x00, // 5: mov rcx, [rax + 0x90]
        0x48, 0x85, 0xC9,                         // 12: test rcx, rcx
        0x74, 0x1B,                               // 15: jz 44
        0x48, 0x83, 0xB9, 0xD0, 0x02, 0x00, 0x00, 0x00, // 17: cmp qword [rcx + 0x2D0], 0
        0x74, 0x11,                               // 25: jz 44
        0x8B, 0x43, 0x08,                         // 27: mov eax, [rbx + 8]
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00,       // 30: jmp [rip] -> kShadowLightUseEnd (at 36)
        0, 0, 0, 0, 0, 0, 0, 0,                   // 36
        0x48, 0xFF, 0x05, 0x15, 0x00, 0x00, 0x00, // 44: inc qword [rip + 0x15] (the counter at 72)
        0xBD, 0x01, 0x00, 0x00, 0x00,             // 51: mov ebp, 1
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00,       // 56: jmp [rip] -> kShadowLightNextBit (at 62)
    };
    memcpy(cave, kCave, sizeof(kCave));
    const uint64_t back = kShadowLightUseEnd, next = kShadowLightNextBit;
    memcpy(cave + 36, &back, 8);
    memcpy(cave + 62, &next, 8);
    memset(cave + 72, 0, 8);
    g_nullShadowLights = reinterpret_cast<const volatile uint64_t*>(cave + 72);
    uint8_t patch[10];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cave) - static_cast<intptr_t>(kShadowLightUse + 5));
    memcpy(patch + 1, &rel, 4);
    DWORD old;
    VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old);
    memcpy(site, patch, sizeof(patch));
    VirtualProtect(site, sizeof(patch), old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    return true;
}

// fleet's render-thread crash (2026-11-14, CryRenderD3D10+0x111E37, frame 1272 in five runs, then gone in three runs
// of a build that only read more: timing): an object's shadow frustum list [f, 0, 0, 0, f] = the sun's cascades 1-3
// null. GetShadowFrustumsList keeps one list per shadow mask and refills it in place on every call (items: the light
// -> +0x90 its entity -> +0x2D0 the shadow map info -> [cascade]); in CryMT main refills them for the next frame while
// the flush still reads the objects of this one, and a cascade can be null then (being made again). The renderer
// uses an item only for its own fields (FUN_381118F0: +0x368), never its place, so a null one is left out where the
// list is filled (0x300F0E07: the item load, mov ebp 1, the store, count + 1): a cave does the same with a null
// check, and counts the nulls (CRYMT_NONULLFRUSTUMS=0: not).
constexpr uintptr_t kFrustumListAppend = 0x300F0E07, kFrustumListAppendEnd = 0x300F0E18;
bool PatchNoNullFrustums()
{
    static const uint8_t kOriginal[17] = {0x49, 0x8B, 0x04, 0xC4, 0xBD, 0x01, 0x00, 0x00, 0x00, 0x48, 0x89, 0x04, 0xD1, 0x83, 0x43, 0x08, 0x01};
    auto* site = reinterpret_cast<uint8_t*>(kFrustumListAppend);
    if (memcmp(site, kOriginal, sizeof(kOriginal)) != 0)
        return false;
    uint8_t* cave = nullptr;
    for (uintptr_t hint = (kFrustumListAppend & ~uintptr_t{0xFFFF}) + 0x4000000; hint < kFrustumListAppend + 0x40000000 && !cave; hint += 0x10000)
        cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!cave)
        return false;
    static const uint8_t kCave[] = {
        0xBD, 0x01, 0x00, 0x00, 0x00,             // 0: mov ebp, 1 (rax, the index, was taken from it before)
        0x4D, 0x85, 0xE4,                         // 5: test r12, r12 (the entity's cascades: null crashed, 2026-11-15)
        0x74, 0x09,                               // 8: jz 19
        0x49, 0x8B, 0x04, 0xC4,                   // 10: mov rax, [r12 + rax*8]
        0x48, 0x85, 0xC0,                         // 14: test rax, rax
        0x75, 0x09,                               // 17: jnz 28
        0x48, 0xFF, 0x05, 0x1E, 0x00, 0x00, 0x00, // 19: inc qword [rip + 0x1E] (the counter at 56)
        0xEB, 0x08,                               // 26: jmp 36
        0x48, 0x89, 0x04, 0xD1,                   // 28: mov [rcx + rdx*8], rax
        0x83, 0x43, 0x08, 0x01,                   // 32: add dword [rbx + 8], 1
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00,       // 36: jmp [rip + 0] -> kFrustumListAppendEnd (at 42)
    };
    memcpy(cave, kCave, sizeof(kCave));
    const uint64_t back = kFrustumListAppendEnd;
    memcpy(cave + 42, &back, 8);
    memset(cave + 56, 0, 8);
    g_nullFrustumsSkipped = reinterpret_cast<const volatile uint64_t*>(cave + 56);
    DWORD old;
    VirtualProtect(cave, 4096, PAGE_EXECUTE_READWRITE, &old); // the counter is written from the cave
    uint8_t patch[17];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cave) - static_cast<intptr_t>(kFrustumListAppend + 5));
    memcpy(patch + 1, &rel, 4);
    VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old);
    memcpy(site, patch, sizeof(patch));
    VirtualProtect(site, sizeof(patch), old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    return true;
}

// A player's reports (RayzenBlack, 2026-11-14, Mode=mt: the stock renderer on D3D11's runtime): at level loading (frame
// 240 every time since 11-07) a crash in d3d11 on the render thread while main was in d3d11 too, and stalls with main
// waiting in the NVIDIA driver. Main's path: CryNetwork -> CryAction -> CrySystem's event dispatch (+0x40F62) -> the
// renderer's CSystemEventListner_Render::OnSystemEvent (vtable 0x38256B40 slot 0, 0x380E7FA0) -> texture loading
// (FUN_3813A440 .. FUN_380D08C0): D3D calls on main, beside CryMT's queue. The render thread is now idle first (as for
// the other direct calls; CRYMT_SYSEVENTSYNC=0: not). The listener handles only events 10, 12, 13, 14 (the texture
// loading above) and 15, any other returns at once (0x380E7FB1..0x380E7FDB); but event 1 comes on main every frame and
// the wait for it cost harbor ~6 ms a frame (2026-11-15: 55 FPS, main waiting at 296 in 1254 of 1500 frames). So only
// the handled events wait (CRYMT_SYSEVENTSYNC=2, the default; 1 all of them as before): harbor 66 FPS. That wait had
// hidden a race: without it main crashed once in harbor (frame 511) in PatchNoNullFrustums's cave, a light entity's
// shadow info (+0x2D0) null; both caves leave such a light out now (harbor, fleet, village: no crash, 3-4 left out).
void (*g_origRenderSysEvent)(void*, int, uintptr_t, uintptr_t);
bool g_sysEventSyncAll = false; // CRYMT_SYSEVENTSYNC 1 (all events) / 2 (the handled ones only, the default)
void RenderSysEventHook(void* self, int event, uintptr_t wparam, uintptr_t lparam)
{
    const bool main = GetCurrentThreadId() == g_mainThread;
    if (main)
        g_renderSysEvents[event >= 0 && event < 31 ? event : 31]++;
    const bool handled = g_sysEventSyncAll || event == 10 || (event >= 12 && event <= 15);
    if (!FillSyncOptOn())
    {
        if ((g_fillWindow || g_async) && main)
            WaitIdlePublic(g_renderSysEventReason);
    }
    else if (!handled && g_renderSysEventKnownSwitch)
    {
        // Even unhandled events (e.g. event 1 every frame) write 1 then 0 to the non-atomic static reentrancy byte
        // at 0x382E960C (Wars 0x382EC60C); skip the original call completely.
        g_fillSyncSysEventFast.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const bool sync = (handled || !g_renderSysEventKnownSwitch) && g_async && main;
    if (sync)
    {
        WaitIdlePublic(296);
        g_renderSysEventSyncs++;
    }
    static int logged;
    if (logged < 32)
    {
        logged++;
        FocusLog("frame %llu: renderer system event %d (%s thread)%s", static_cast<unsigned long long>(g_frame), event,
                 GetCurrentThreadId() == g_mainThread ? "main" : GetCurrentThreadId() == g_rtTid ? "render" : "other",
                 sync ? ": render thread made idle first" : "");
    }
    g_origRenderSysEvent(self, event, wparam, lparam);
}

// The frame's 32 lights (Crysis6156.h kLightPrepareCall): the engine keeps the first 32 of its list that the camera and the
// portals let through, by the entities' addresses, so in a scene with more of them lamps near the camera go out as the view
// turns (the user's level 123, 2026-11-25: DLights 32 of 32). Its limit in PrepareLightSourcesForRendering is lifted to 127;
// after it the 32 most important lights stay (brightness x how large their sphere is from the camera, the ones kept before
// and shadow casters a little ahead), in the engine's order, and the others leave the list as the engine drops them. A light
// that loses its place goes out over 0.3 s and one that waited in view comes in as long; one that just came into view is
// there at once, and an important one (2.5 x) takes the weakest leaving one's place at once. The choice before 2026-11-25 02:00 was made
// before the portals and dimmed lights for ones they then rejected (blinks at portals, the user).
// CRYMT_LIGHTPICK=0 (crymt_gictl lightpick, the panel): the engine's 32.
// CRYMT_LIGHTLOG=2: lights gone for 1 to 3 frames and back, to logs\mt\crymt_lightblink.txt, with where they were lost.
bool LightPickOn()
{
    static const bool base = [] {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"CRYMT_LIGHTPICK", v, 8) && _wtoi(v) != 0;
    }();
    const int live = g_giControl.lightPick;
    return live >= 0 ? live != 0 : base;
}

struct LightKept
{
    const void* entity;
    float fade;
};
struct LightPickState
{
    LightKept kept[32];
    int keptCount = 0;
    const void* seen[128]; // the real lights that passed the engine's tests in the frame before
    int seenCount = 0;
    int64_t lastTime = 0;
};

// The light's place in importance from the pass camera.
float LightImportance(const uint8_t* l, const float* eye)
{
    const float* o = reinterpret_cast<const float*>(l + kLightOrigin);
    const float radius = std::max(*reinterpret_cast<const float*>(l + kLightRadius), 0.01f);
    const float* c = reinterpret_cast<const float*>(l + kLightColour);
    const float d = std::sqrt((o[0] - eye[0]) * (o[0] - eye[0]) + (o[1] - eye[1]) * (o[1] - eye[1]) + (o[2] - eye[2]) * (o[2] - eye[2]));
    const float reach = radius / std::max(d, 0.5f * radius);
    const float bright = std::min(std::max(c[0] * 0.2126f + c[1] * 0.7152f + c[2] * 0.0722f, 0.0f), 8.0f);
    return reach * reach * (0.25f + bright) * (*reinterpret_cast<const uint32_t*>(l + kLightFlags) & 0x10 ? 1.5f : 1.0f);
}

// Which of the `real` lights stay (keep[i]) and at what brightness (fade[i]); seconds: since the last call.
void PickLights(LightPickState& st, const uint8_t* lights, int real, const float* eye, float seconds, bool* keep, float* fade)
{
    constexpr int kLimit = 32;
    const float step = std::min(std::max(seconds, 0.0f), 0.1f) / 0.3f;
    const auto entityOf = [&](int i) { return *reinterpret_cast<const void* const*>(lights + i * kLightBytesSize + kLightEntity); };
    const auto find = [&](const void* e) {
        for (int k = 0; k < st.keptCount; k++)
            if (st.kept[k].entity == e)
                return &st.kept[k];
        return static_cast<LightKept*>(nullptr);
    };
    const auto wasSeen = [&](const void* e) {
        for (int k = 0; k < st.seenCount; k++)
            if (st.seen[k] == e)
                return true;
        return false;
    };
    int suns = 0;
    int order[128];
    int n = 0;
    float importance[128];
    for (int i = 0; i < real; i++)
    {
        keep[i] = false;
        fade[i] = 1.0f;
        if (*reinterpret_cast<const uint32_t*>(lights + i * kLightBytesSize + kLightFlags) & 0x40000)
        {
            keep[i] = true;
            suns++;
            continue;
        }
        importance[i] = LightImportance(lights + i * kLightBytesSize, eye) * (find(entityOf(i)) ? 1.3f : 1.0f);
        order[n++] = i;
    }
    const int places = std::max(kLimit - suns, 0);
    std::sort(order, order + n, [&](int a, int b) { return importance[a] > importance[b]; });
    // The wanted ones are the first `places`; the kept ones past them leave over 0.3 s, holding their place meanwhile.
    int used = 0;
    float out[128];
    for (int k = 0; k < n; k++)
    {
        const int i = order[k];
        const LightKept* was = find(entityOf(i));
        out[i] = -1;
        if (!was)
            continue;
        out[i] = k < places ? std::min(was->fade + step, 1.0f) : was->fade - step;
        keep[i] = k < places || out[i] > 0.02f; // a wanted one stays while it comes back in
        used += keep[i] ? 1 : 0;
    }
    for (int k = 0; k < std::min(n, places); k++)
    {
        const int i = order[k];
        if (keep[i])
            continue;
        if (used >= places)
        {
            // No place: the weakest of the leaving ones goes at once for a much more important light.
            int weakest = -1;
            for (int j = n - 1; j >= places && weakest < 0; j--)
                if (keep[order[j]])
                    weakest = order[j];
            if (weakest < 0 || importance[i] < 2.5f * importance[weakest])
                continue;
            keep[weakest] = false;
            used--;
        }
        keep[i] = true;
        used++;
        out[i] = wasSeen(entityOf(i)) ? step : 1.0f; // it waited in view: in from nothing; new in view: at once
        if (wasSeen(entityOf(i)))
            g_lightPickSwaps++;
    }
    st.keptCount = st.seenCount = 0;
    for (int i = 0; i < real; i++)
    {
        st.seen[st.seenCount++] = entityOf(i);
        if (!keep[i] || (*reinterpret_cast<const uint32_t*>(lights + i * kLightBytesSize + kLightFlags) & 0x40000))
            continue;
        fade[i] = std::min(std::max(out[i], 0.0f), 1.0f);
        st.kept[st.keptCount++] = {entityOf(i), fade[i]};
    }
}

// CRYMT_LIGHTLOG=2: per frame each light's stage (0 not in the engine's list, 1 in it but rejected by the engine's tests,
// 2 passed but left out by the pick, 3 drawn); a light drawn, gone for 1..3 frames and drawn again is a blink.
struct LightDropDiag
{
    const void* entity;
    const char* tag;
    int t1Main, sameArea, visDiff, portalCams, portalHit, areaOnly, age, allAreas;
    uint32_t flags;
};

void GatherLightDropDiag(const uint8_t* engine, LightDropDiag* out, int count)
{
    const uint8_t* lights = *reinterpret_cast<const uint8_t* const*>(engine + kEngineLights);
    if (!lights || count <= 0)
        return;
    const auto inView = reinterpret_cast<bool (*)(const void*, const float*)>(kSphereVisibleFn);
    const float* cam = reinterpret_cast<const float*>(kPassCamera);
    const float camPos[3] = {cam[3], cam[7], cam[11]};
    const auto* eVt = *reinterpret_cast<void* const* const*>(engine);
    const void* camVis = eVt ? reinterpret_cast<const void* (*)(const uint8_t*, const float*)>(eVt[0x380 / 8])(engine, camPos) : nullptr;
    const int curFrame = *reinterpret_cast<const int*>(kVisAreaManagerGlobal + 0x20); // 0x3022B930
    for (int i = 0; i < count; i++)
    {
        LightDropDiag& d = out[i];
        d = {};
        const uint8_t* l = lights + i * kLightBytesSize;
        const uint8_t* entity = *reinterpret_cast<const uint8_t* const*>(l + kLightEntity);
        d.entity = entity;
        d.flags = *reinterpret_cast<const uint32_t*>(l + kLightFlags);
        void* const* visSlot = entity ? *reinterpret_cast<void* const* const*>(entity + 0x10) : nullptr;
        const uint8_t* lightVis = visSlot ? static_cast<const uint8_t*>(*visSlot) : nullptr;
        const bool t0NoVis = !entity || !visSlot || !lightVis;
        const auto* entVt = entity ? *reinterpret_cast<void* const* const*>(entity) : nullptr;
        const bool allAreas = entVt ? reinterpret_cast<bool (*)(const void*)>(entVt[0x1C8 / 8])(entity) : false;
        d.allAreas = allAreas ? 1 : 0;
        const float* o = reinterpret_cast<const float*>(l + kLightOrigin);
        const float sphere[4] = {o[0], o[1], o[2], *reinterpret_cast<const float*>(l + kLightRadius)};
        const bool t1Main = t0NoVis ? ((d.flags & 2) != 0 || allAreas) : inView(reinterpret_cast<const void*>(kPassCamera), sphere);
        d.t1Main = t1Main ? 1 : 0;
        const int visFrame = lightVis ? *reinterpret_cast<const int*>(lightVis + 0xA0) : 0;
        d.visDiff = lightVis ? (curFrame - visFrame) : -1;
        const bool sameArea = (lightVis == camVis);
        d.sameArea = sameArea ? 1 : 0;
        const int portalCams = lightVis ? *reinterpret_cast<const int*>(lightVis + 0x188) : -1;
        d.portalCams = portalCams;
        bool portalHit = false;
        if (lightVis && visFrame == curFrame && !sameArea && portalCams > 0)
        {
            const uint8_t* pc = *reinterpret_cast<const uint8_t* const*>(lightVis + 0x180);
            for (int k = 0; pc && k < portalCams && k < 64 && !portalHit; k++)
                portalHit = inView(pc + k * kLightCameraBytes, sphere);
        }
        d.portalHit = portalHit ? 1 : 0;
        const bool t2Drop = (!t0NoVis && t1Main && visFrame == curFrame && !sameArea && !portalHit);
        const uint32_t* rnTmp = entity ? *reinterpret_cast<const uint32_t* const*>(entity + 0x20) : nullptr;
        const int drawFrame = rnTmp ? static_cast<int>(*rnTmp) : 0;
        d.age = curFrame - drawFrame;
        d.areaOnly = (d.flags & 0x400000) ? 1 : 0;
        const bool t3Drop = (!t0NoVis && t1Main && !t2Drop && !allAreas && !sameArea && d.areaOnly && d.age > 8);
        if (t0NoVis && !t1Main)
            d.tag = "T0_noVis";
        else if (!t0NoVis && !t1Main)
            d.tag = "T1_mainCam";
        else if (t2Drop && portalCams <= 0)
            d.tag = "T2_portalCams0";
        else if (t2Drop)
            d.tag = "T2_portalMiss";
        else if (t3Drop)
            d.tag = "T3_age";
        else
            d.tag = "other";
    }
}

uint64_t g_lightBlinks[3];
void LogLightBlinks(const uint8_t* engine, const void* const* before, const LightDropDiag* beforeDiag, int beforeCount, const void* const* passed,
                    int passedCount)
{
    struct Track
    {
        const void* entity;
        uint64_t lastDrawn, lastFrame;
        int64_t lastTime;
        int lostStage;
        float at[4];
        char lostReason[128];
    };
    static std::vector<Track> tracks;
    static uint64_t frame;
    frame++;
    LARGE_INTEGER qpc, freq;
    QueryPerformanceCounter(&qpc);
    QueryPerformanceFrequency(&freq);
    const uint8_t* lights = *reinterpret_cast<const uint8_t* const*>(engine + kEngineLights);
    const int real = *reinterpret_cast<const int*>(engine + kEngineRealLights);
    const auto has = [](const void* const* list, int n, const void* e) {
        for (int i = 0; i < n; i++)
            if (list[i] == e)
                return true;
        return false;
    };
    static FILE* file;
    for (int i = 0; i < real; i++)
    {
        const uint8_t* l = lights + i * kLightBytesSize;
        const void* e = *reinterpret_cast<const void* const*>(l + kLightEntity);
        auto it = std::find_if(tracks.begin(), tracks.end(), [e](const Track& t) { return t.entity == e; });
        if (it == tracks.end())
        {
            tracks.push_back({e, frame, frame, qpc.QuadPart, 3, {}, {}});
            it = tracks.end() - 1;
        }
        else if (it->lastDrawn + 1 < frame && it->lastDrawn + 61 >= frame)
        {
            g_lightBlinks[std::min(it->lostStage, 2)]++;
            static int lines;
            if (!file)
                fopen_s(&file, CryMTLog("crymt_lightblink.txt").c_str(), "w");
            if (file && lines++ < 2000)
            {
                const float* cam = reinterpret_cast<const float*>(kPassCamera);
                fprintf(file, "frame %llu (light frame %llu): gone %llu frames %.1f ms, lost %s; light %.1f %.1f %.1f radius %.1f colour %.2f %.2f %.2f flags %x; camera %.2f %.2f %.2f; real %d of %d passed, list %d%s%s\n",
                        static_cast<unsigned long long>(g_frame), static_cast<unsigned long long>(frame),
                        static_cast<unsigned long long>(frame - it->lastDrawn - 1), (qpc.QuadPart - it->lastTime) * 1000.0 / freq.QuadPart,
                        it->lostStage == 0 ? "before the list" : it->lostStage == 1 ? "in the engine's tests" : "in the pick",
                        *reinterpret_cast<const float*>(l + 4), *reinterpret_cast<const float*>(l + 8), *reinterpret_cast<const float*>(l + 12),
                        *reinterpret_cast<const float*>(l + kLightRadius), *reinterpret_cast<const float*>(l + kLightColour),
                        *reinterpret_cast<const float*>(l + kLightColour + 4), *reinterpret_cast<const float*>(l + kLightColour + 8),
                        *reinterpret_cast<const uint32_t*>(l + kLightFlags), cam[3], cam[7], cam[11], real, passedCount, beforeCount,
                        it->lostStage == 1 && it->lostReason[0] ? "; " : "", it->lostStage == 1 ? it->lostReason : "");
                fflush(file);
            }
        }
        it->lastDrawn = frame;
        it->lastTime = qpc.QuadPart;
        it->lostStage = 3;
        it->lostReason[0] = 0;
    }
    for (Track& t : tracks)
        if (t.lastDrawn + 1 == frame) // drawn the frame before, not now
        {
            if (has(passed, passedCount, t.entity))
            {
                t.lostStage = 2;
                t.lostReason[0] = 0;
            }
            else
            {
                int idx = -1;
                for (int i = 0; i < beforeCount && idx < 0; i++)
                    if (before[i] == t.entity)
                        idx = i;
                t.lostStage = idx >= 0 ? 1 : 0;
                if (idx >= 0)
                {
                    const LightDropDiag& d = beforeDiag[idx];
                    sprintf_s(t.lostReason, "reason=%s T1=%d sameA=%d visDiff=%d cams=%d pHit=%d areaOnly=%d age=%d allA=%d",
                              d.tag ? d.tag : "other", d.t1Main, d.sameArea, d.visDiff, d.portalCams, d.portalHit, d.areaOnly, d.age,
                              d.allAreas);
                }
                else
                    t.lostReason[0] = 0;
            }
        }
    if (tracks.size() > 4096)
        tracks.clear();
}

// Lights the engine's portal and area tests lose for 1 to 3 frames as the camera crosses a portal (level 123, 2026-11-25: 14 in
// one flight, with the engine's own choice of lights alike): a light that passed within the last 4 frames (or 0.1 s), whose sphere the
// camera sees and whose entity is in the engine's list of this frame or among the level's lights, stays at the end of the real
// lights, with its projector's camera. On by default with GI (Full); CRYMT_LIGHTHOLD=0 (crymt_gictl lighthold 0): off.
bool LightHoldBase()
{
    static const bool base = [] {
        wchar_t v[8] = {};
        if (GetEnvironmentVariableW(L"CRYMT_LIGHTHOLD", v, 8))
            return _wtoi(v) != 0;
        return GetEnvironmentVariableW(L"CRYMT_GI", v, 8) && _wtoi(v) != 0;
    }();
    return base;
}

uint64_t g_lightsHeld, g_lightHoldRefused[3];
void HoldLights(uint8_t* engine, const void* const* before, int beforeCount)
{
    struct Seen
    {
        const void* entity;
        uint64_t frame;
        bool hasCamera;
        uint8_t light[kLightBytesSize];
        uint8_t camera[kLightCameraBytes];
    };
    static std::vector<Seen> seen;
    static uint64_t frame;
    frame++;
    // The engine's gaps may be in time (its traversal, occlusion queries): 4 frames, or 0.1 s at a high frame rate.
    static int64_t stamps[64];
    LARGE_INTEGER qpc, freq;
    QueryPerformanceCounter(&qpc);
    QueryPerformanceFrequency(&freq);
    stamps[frame % 64] = qpc.QuadPart;
    const auto heldTooLong = [&](uint64_t last) {
        if (last + 4 >= frame)
            return false;
        return last + 63 < frame || (qpc.QuadPart - stamps[last % 64]) * 10 > freq.QuadPart;
    };
    const bool base = LightHoldBase();
    const int live = g_giControl.lightHold;
    int& total = *reinterpret_cast<int*>(engine + kEngineLightCount);
    int& real = *reinterpret_cast<int*>(engine + kEngineRealLights);
    int& capacity = *reinterpret_cast<int*>(engine + kEngineLightCount + 4);
    uint8_t* lights = *reinterpret_cast<uint8_t**>(engine + kEngineLights);
    uint8_t* cameras = *reinterpret_cast<uint8_t**>(engine + kEngineLightCameras);
    int& cameraCount = *reinterpret_cast<int*>(engine + kEngineLightCameras + 8);
    if (!(live >= 0 ? live != 0 : base) || !lights || real < 0 || real > 128 || real > total)
    {
        seen.clear();
        return;
    }
    const auto entityOf = [&](int i) { return *reinterpret_cast<const void* const*>(lights + i * kLightBytesSize + kLightEntity); };
    const int passed = real;
    const auto inView = reinterpret_cast<bool (*)(const void*, const float*)>(kSphereVisibleFn);
    const void* const* entities = *reinterpret_cast<const void* const* const*>(engine + kEngineLightEntities);
    const int entityCount = *reinterpret_cast<const int*>(engine + kEngineLightEntities + 8);
    for (const Seen& s : seen)
    {
        if (heldTooLong(s.frame) || s.frame == frame || real >= 127)
            continue;
        bool now = false, alive = false;
        for (int i = 0; i < passed && !now; i++)
            now = entityOf(i) == s.entity;
        if (now)
            continue;
        for (int i = 0; i < beforeCount && !alive; i++)
            alive = before[i] == s.entity;
        for (int i = 0; entities && i < entityCount && i < 4096 && !alive; i++)
            alive = entities[i] == s.entity;
        const float* o = reinterpret_cast<const float*>(s.light + kLightOrigin);
        const float sphere[4] = {o[0], o[1], o[2], *reinterpret_cast<const float*>(s.light + kLightRadius)};
        const bool visible = inView(reinterpret_cast<const void*>(kPassCamera), sphere);
        if (!alive || !visible || (s.hasCamera && !cameras))
        {
            g_lightHoldRefused[!alive ? 0 : !visible ? 1 : 2]++;
            static const bool why = [] {
                wchar_t v[8] = {};
                return GetEnvironmentVariableW(L"CRYMT_LIGHTLOG", v, 8) && _wtoi(v) == 2;
            }();
            static FILE* file;
            static int lines;
            if (why && s.frame + 1 == frame && lines < 60 && (file || fopen_s(&file, CryMTLog("crymt_lighthold.txt").c_str(), "w") == 0) && file)
            {
                lines++;
                fprintf(file, "frame %llu: hold refused (%s): light %.1f %.1f %.1f radius %.1f\n", static_cast<unsigned long long>(g_frame),
                        !alive ? "not in the engine's list nor the level's light entities" : !visible ? "sphere not in view" : "no camera array",
                        o[0], o[1], o[2], sphere[3]);
                fflush(file);
            }
            continue;
        }
        // The engine cuts the list's room to its count at the end of its preparation: grown as it grows it (count x 2 + 8).
        if (total + 1 > capacity)
        {
            void* grown = reinterpret_cast<void* (*)(void*, size_t)>(kEngineRealloc)(lights, static_cast<size_t>(total * 2 + 8) * kLightBytesSize);
            if (!grown)
                continue;
            lights = static_cast<uint8_t*>(grown);
            *reinterpret_cast<uint8_t**>(engine + kEngineLights) = lights;
            capacity = total * 2 + 8;
        }
        if (s.hasCamera && real >= *reinterpret_cast<const int*>(engine + kEngineLightCameras + 12))
        {
            reinterpret_cast<void (*)(void*, int, int)>(kLightCameraReserveFn)(engine + kEngineLightCameras, real + 8, cameraCount);
            cameras = *reinterpret_cast<uint8_t**>(engine + kEngineLightCameras);
        }
        uint8_t* at = lights + real * kLightBytesSize;
        memmove(at + kLightBytesSize, at, (total - real) * kLightBytesSize);
        memcpy(at, s.light, kLightBytesSize);
        *reinterpret_cast<int*>(at) = -1;
        memset(at + 0x118, 0, 0x80); // its render elements (the engine let them go with the light)
        if (s.hasCamera)
        {
            memcpy(cameras + real * kLightCameraBytes, s.camera, kLightCameraBytes);
            cameraCount = std::max(cameraCount, real + 1);
        }
        real++;
        total++;
        g_lightsHeld++;
    }
    // This frame's lights as they passed the engine's tests (not the held ones again).
    for (int i = 0; i < passed; i++)
    {
        const uint8_t* l = lights + i * kLightBytesSize;
        const uint32_t flags = *reinterpret_cast<const uint32_t*>(l + kLightFlags);
        if (flags & 0x40000) // the sun
            continue;
        const void* e = entityOf(i);
        auto it = std::find_if(seen.begin(), seen.end(), [e](const Seen& s) { return s.entity == e; });
        if (it == seen.end())
        {
            seen.emplace_back();
            it = seen.end() - 1;
            it->entity = e;
        }
        it->frame = frame;
        memcpy(it->light, l, kLightBytesSize);
        it->hasCamera = (flags & 0x40) && cameras && i < cameraCount;
        if (it->hasCamera)
            memcpy(it->camera, cameras + i * kLightCameraBytes, kLightCameraBytes);
    }
    seen.erase(std::remove_if(seen.begin(), seen.end(), [](const Seen& s) { return s.frame + 64 < frame; }), seen.end());
}

void CountEngineLights(const uint8_t* engine);

extern "C" void LightPrepareHook(uint8_t* engine)
{
    static const bool blinkLog = [] {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"CRYMT_LIGHTLOG", v, 8) && _wtoi(v) == 2;
    }();
    const auto original = reinterpret_cast<void (*)(uint8_t*)>(kLightPrepareFn);
    if (CryMTRenderLevel() != 0)
    {
        original(engine);
        return;
    }
    CountEngineLights(engine);
    ApplyFullOpacity();
    static const void* before[128];
    static LightDropDiag beforeDiag[128];
    static const void* passed[128];
    int beforeCount = 0, passedCount = 0;
    const auto gather = [engine](const void** out, int count) {
        const uint8_t* lights = *reinterpret_cast<const uint8_t* const*>(engine + kEngineLights);
        count = std::min(count, 128);
        for (int i = 0; i < count; i++)
            out[i] = *reinterpret_cast<const void* const*>(lights + i * kLightBytesSize + kLightEntity);
        return count;
    };
    beforeCount = gather(before, *reinterpret_cast<const int*>(engine + kEngineLightCount));
    if (blinkLog)
        GatherLightDropDiag(engine, beforeDiag, beforeCount);
    original(engine);
    int& total = *reinterpret_cast<int*>(engine + kEngineLightCount);
    int& real = *reinterpret_cast<int*>(engine + kEngineRealLights);
    uint8_t* lights = *reinterpret_cast<uint8_t**>(engine + kEngineLights);
    if (blinkLog)
        passedCount = gather(passed, real);
    HoldLights(engine, before, beforeCount);
    lights = *reinterpret_cast<uint8_t**>(engine + kEngineLights);
    static LightPickState state;
    g_lightPickFrames++;
    g_lightPickMost = std::max(g_lightPickMost, real);
    g_lightPickOver += real > 32 ? 1 : 0;
    const bool pick = LightPickOn();
    if (real > 128 || real < 0 || real > total || !lights)
        return;
    bool keep[128];
    float fade[128];
    if (pick)
    {
        LARGE_INTEGER now, freq;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&freq);
        const float* cam = reinterpret_cast<const float*>(kPassCamera);
        const float eye[3] = {cam[3], cam[7], cam[11]};
        PickLights(state, lights, real, eye, static_cast<float>(now.QuadPart - state.lastTime) / static_cast<float>(freq.QuadPart), keep, fade);
        state.lastTime = now.QuadPart;
        // Only a light added again this frame is dimmed (its colour is fresh: the others would be dimmed again and again).
        float newest = 0;
        for (int i = 0; i < real; i++)
            newest = std::max(newest, *reinterpret_cast<const float*>(lights + i * kLightBytesSize + kLightStartTime));
        for (int i = 0; i < real; i++)
        {
            uint8_t* l = lights + i * kLightBytesSize;
            if (keep[i] && fade[i] < 1 && *reinterpret_cast<const float*>(l + kLightStartTime) >= newest - 0.0005f)
                for (int c = 0; c < 3; c++)
                {
                    reinterpret_cast<float*>(l + kLightColour)[c] *= fade[i];
                    reinterpret_cast<float*>(l + kLightColour + 0x10)[c] *= fade[i];
                }
        }
    }
    else // the engine's: the first 32
    {
        for (int i = 0; i < real; i++)
            keep[i] = i < 32;
        state.keptCount = state.seenCount = 0;
    }
    int kept = 0;
    for (int i = 0; i < real; i++)
        kept += keep[i] ? 1 : 0;
    if (kept < real)
    {
        // The others leave the list (as the engine drops them); a projector's camera moves with its light.
        uint8_t* cameras = *reinterpret_cast<uint8_t**>(engine + kEngineLightCameras);
        int& cameraCount = *reinterpret_cast<int*>(engine + kEngineLightCameras + 8);
        int newCameras = 0, to = 0;
        for (int i = 0; i < real; i++)
        {
            uint8_t* l = lights + i * kLightBytesSize;
            if (!keep[i])
            {
                reinterpret_cast<void (*)(uint8_t*, uint8_t*)>(kLightFreeFn)(engine, l);
                continue;
            }
            if (to != i)
            {
                memcpy(lights + to * kLightBytesSize, l, kLightBytesSize);
                if (cameras && i < cameraCount)
                    memcpy(cameras + to * kLightCameraBytes, cameras + i * kLightCameraBytes, kLightCameraBytes);
            }
            if (i < cameraCount)
                newCameras = to + 1;
            to++;
        }
        memmove(lights + to * kLightBytesSize, lights + real * kLightBytesSize, (total - real) * kLightBytesSize);
        total -= real - to;
        real = to;
        if (cameras)
            cameraCount = std::min(cameraCount, newCameras);
    }
    if (blinkLog)
        LogLightBlinks(engine, before, beforeDiag, beforeCount, passed, passedCount);
}

// The caustics pass reads whether the ocean is seen from the 3D engine, once a frame, at its first draw (kCausticsOceanCall).
// In the fill window that is after main's next RenderScene has cleared the flag: no caustics in nearly every frame, and
// for single frames where the flush came first the whole ocean flashed (the user, Beach, 2026-11-25: 14-19 of 2000 frames,
// none with CRYMT_FILL=0). The render thread gets the flags as they were at the flush's start, main held.
// CRYMT_OCEANFLAGS=0: the engine's own read (A/B).
extern "C" uint8_t OceanFlagsHook(const uint8_t* engine3d)
{
    const uint8_t live = engine3d[kOceanRenderFlags];
    if (!g_fillOn || g_flushOceanFlags < 0 || GetCurrentThreadId() != g_rtTid)
        return live;
    g_oceanFlagReads++;
    if (((live ^ g_flushOceanFlags) & 2) != 0)
        g_oceanFlagRaced++;
    return static_cast<uint8_t>(g_flushOceanFlags);
}

bool RedirectOceanFlags()
{
    auto* p = reinterpret_cast<uint8_t*>(kCausticsOceanCall);
    if (p[0] != 0xFF || p[1] != 0x92 || p[2] != 0xB0 || p[3] || p[4] || p[5])
        return false;
    uint8_t* cave = nullptr;
    for (uintptr_t hint = (kCausticsOceanCall & ~uintptr_t{0xFFFF}) + 0x4000000; hint < kCausticsOceanCall + 0x40000000 && !cave; hint += 0x10000)
        cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!cave)
        return false;
    const auto target = reinterpret_cast<uint64_t>(&OceanFlagsHook);
    cave[0] = 0x48; cave[1] = 0xB8;
    memcpy(cave + 2, &target, 8);
    cave[10] = 0xFF; cave[11] = 0xE0;
    DWORD old;
    VirtualProtect(cave, 4096, PAGE_EXECUTE_READ, &old);
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cave) - static_cast<intptr_t>(kCausticsOceanCall + 5));
    VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE8;
    memcpy(p + 1, &rel, 4);
    p[5] = 0x90;
    VirtualProtect(p, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 6);
    return true;
}

// NVIDIA driver 591.86 (the Sandbox X chat's tester, 2026-11-28): the renderer's NVIDIA query at device init
// (kNvQueryFn, called at kNvQueryCall) comes back from NVAPI with RSI clobbered (-> 1), and the caller then reads
// [rsi+0x118]: a crash at renderer init (Crysis x64 DX10 without CryMT too). The call goes through a guard that keeps
// every register Win64 says survives a call (rbx rbp rsi rdi r12-r15, xmm6-15) and puts them back; it records the values
// before and after (g_nvGuard: before[8], after[8], calls) for the stats line. Machine code, as the other thunks here.
uint64_t* g_nvGuard; // [0..7] before, [8..15] after (rbx rbp rsi rdi r12 r13 r14 r15), [16] calls
bool g_nvGuardReported;
bool GuardNvidiaQuery()
{
    auto* page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!page)
        return false;
    g_nvGuard = reinterpret_cast<uint64_t*>(page + 2048);
    std::vector<uint8_t> c;
    const auto put = [&c](std::initializer_list<uint8_t> b) { c.insert(c.end(), b); };
    const auto imm64 = [&c](uint64_t v) { for (int i = 0; i < 8; i++) c.push_back(static_cast<uint8_t>(v >> (8 * i))); };
    const auto xmm = [&](bool store) { // movdqu [rsp+0x20+i*16], xmm(6+i)  /  movdqu xmm(6+i), [rsp+...]
        for (int i = 0; i < 10; i++)
        {
            const int reg = 6 + i;
            c.push_back(0xF3);
            if (reg >= 8)
                c.push_back(0x44); // REX.R
            put({0x0F, static_cast<uint8_t>(store ? 0x7F : 0x6F), static_cast<uint8_t>(0x84 | ((reg & 7) << 3)), 0x24});
            const uint32_t disp = 0x20 + 0x10 * static_cast<uint32_t>(i);
            for (int k = 0; k < 4; k++)
                c.push_back(static_cast<uint8_t>(disp >> (8 * k)));
        }
    };
    // mov [r11 + 8k], reg for rbx rbp rsi rdi r12 r13 r14 r15 (reg codes 3 5 6 7 and 4..7 with REX.R)
    const auto saveRegs = [&](uint64_t base) {
        put({0x49, 0xBB});
        imm64(base);
        const uint8_t regs[8] = {3, 5, 6, 7, 4, 5, 6, 7};
        for (int k = 0; k < 8; k++)
            put({static_cast<uint8_t>(k < 4 ? 0x49 : 0x4D), 0x89, static_cast<uint8_t>(0x43 | (regs[k] << 3)), static_cast<uint8_t>(8 * k)});
    };
    put({0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57}); // push rbx rbp rsi rdi r12-r15
    put({0x48, 0x81, 0xEC, 0xC8, 0x00, 0x00, 0x00});                                   // sub rsp, 0xC8 (16-aligned at the call)
    xmm(true);
    saveRegs(reinterpret_cast<uint64_t>(g_nvGuard));
    put({0x48, 0xB8});
    imm64(kNvQueryFn); // mov rax, the original
    put({0xFF, 0xD0}); // call rax
    saveRegs(reinterpret_cast<uint64_t>(g_nvGuard + 8));
    put({0x49, 0xFF, 0x43, 0x40}); // inc qword [r11 + 0x40] (the calls, g_nvGuard[16])
    xmm(false);
    put({0x48, 0x81, 0xC4, 0xC8, 0x00, 0x00, 0x00});                                   // add rsp, 0xC8
    put({0x41, 0x5F, 0x41, 0x5E, 0x41, 0x5D, 0x41, 0x5C, 0x5F, 0x5E, 0x5D, 0x5B, 0xC3}); // pop r15..rbx; ret (rax, xmm0 kept)
    memcpy(page, c.data(), c.size());
    FlushInstructionCache(GetCurrentProcess(), page, c.size());
    auto* site = reinterpret_cast<const uint8_t*>(kNvQueryCall);
    if (site[-3] != 0x48 || site[-2] != 0x8B || site[-1] != 0xCF || memcmp(reinterpret_cast<const void*>(kNvQueryFn), "\x48\x89\x5C\x24\x18\x57", 6) != 0 ||
        !RedirectCall(kNvQueryCall, kNvQueryFn, page))
    {
        VirtualFree(page, 0, MEM_RELEASE);
        g_nvGuard = nullptr;
        return false;
    }
    return true;
}
// Once, after the query ran: what the driver changed (crymt_stats.txt setup lines).
void ReportNvidiaQuery()
{
    if (!g_nvGuard || g_nvGuardReported || g_nvGuard[16] == 0)
        return;
    g_nvGuardReported = true;
    static const char* const names[8] = {"rbx", "rbp", "rsi", "rdi", "r12", "r13", "r14", "r15"};
    std::string changed;
    for (int k = 0; k < 8; k++)
        if (g_nvGuard[k] != g_nvGuard[8 + k])
        {
            char one[80];
            sprintf_s(one, " %s %llx -> %llx", names[k], static_cast<unsigned long long>(g_nvGuard[k]), static_cast<unsigned long long>(g_nvGuard[8 + k]));
            changed += one;
        }
    SetupLog(("renderer's NVIDIA query: " + std::to_string(g_nvGuard[16]) + " call(s), registers changed by the driver and put back:" +
              (changed.empty() ? std::string(" none") : changed)).c_str());
}

// The engine's own limit (cmp r12d, 0x20) lifted to 127, its list then cut by LightPrepareHook.
bool RedirectLightPrepare()
{
    auto* p = reinterpret_cast<uint8_t*>(kLightLimitCompare);
    if (p[0] != 0x41 || p[1] != 0x83 || p[2] != 0xFC || p[3] != 0x20 ||
        !RedirectCall(kLightPrepareCall, kLightPrepareFn, reinterpret_cast<const void*>(&LightPrepareHook)))
        return false;
    DWORD old;
    VirtualProtect(p, 4, PAGE_EXECUTE_READWRITE, &old);
    p[3] = 0x7F;
    VirtualProtect(p, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 4);
    return true;
}

// Lamps of a room seen through a door went out for a frame (mine 2389 2345 236: 8 times in 30 s, the engine's list 1 light in place
// of 7; golden_run's "room behind a door", 2026-11-25). The engine takes a lamp when its VisArea was seen at most 2 ids ago, the id
// moving on with every pass of the scene: 1 a frame, 2 with a planar reflection. The engine cube draws a face a frame (2), and
// where main synchronizes with the render thread between the face and its own pass (the fill window's id caught up early) the
// step is 3: every lamp of the room left out. None with the cube off, with a face every 4th frame or with CRYMT_FILL=0. The
// tolerance is 6 with the GI (Full, where the cube is): one byte, 2 ids more than the worst step seen; the lamps' other tests
// stay. CRYMT_LIGHTAREAS=<ids> (2 the engine's), crymt_gictl lightareas.
int LightAreasBase()
{
    static const int base = [] {
        wchar_t v[8] = {};
        if (GetEnvironmentVariableW(L"CRYMT_LIGHTAREAS", v, 8))
            return std::min(std::max(_wtoi(v), 2), 60);
        return GetEnvironmentVariableW(L"CRYMT_GI", v, 8) && _wtoi(v) != 0 ? 6 : 2;
    }();
    return base;
}

void ConsoleCommand(const char* command); // below
void* TimeOfDayObject();                  // below

// The time of day's "SSAO amount multiplier" (ITimeOfDay GetVariableCount slot 0, GetVariableInfo slot 1, Mod SDK order; the
// info: the name's pointer at 0, the parameter's id and type, the value at byte 16 - then its min and max), -1 not found.
// The engine's SSAO pass carries it in its amount (seen 2026-11-26: Core 2.5 = SSAO_params.x 2.5, Island 9:00 0.994 =
// 0.994); with that pass off GTAO takes it from here (GiControl::todSsao). Main, once a frame.
float TodSsaoMultiplier()
{
    void* tod = TimeOfDayObject();
    if (!tod)
        return -1.0f;
    const auto* vt = *reinterpret_cast<void* const* const*>(tod);
    const auto count = reinterpret_cast<int (*)(void*)>(vt[0]);
    const auto info = reinterpret_cast<bool (*)(void*, int, void*)>(vt[1]);
    static int index = -1;   // the variable's
    alignas(8) uint8_t buf[256]; // the info is 40 bytes
    auto named = [&](int i) {
        memset(buf, 0, sizeof(buf));
        if (!info(tod, i, buf))
            return false;
        const char* name = *reinterpret_cast<const char* const*>(buf);
        return name && strcmp(name, "SSAO amount multiplier") == 0;
    };
    const int n = count(tod);
    if (n <= 0 || n > 512)
        return -1.0f;
    if (index < 0 || index >= n || !named(index))
    {
        index = -1;
        for (int i = 0; i < n && index < 0; ++i)
            if (named(i))
                index = i;
        if (index < 0)
            return -1.0f;
        FocusLog("time of day: 'SSAO amount multiplier' variable %d of %d, %.3f", index, n, reinterpret_cast<const float*>(buf)[4]);
    }
    const float v = reinterpret_cast<const float*>(buf)[4];
    return std::isfinite(v) && v >= 0.0f && v <= 16.0f ? v : -1.0f;
}

// Vegetation's AO "GTAO alone" (GiControl.h kLeafAoDefault 3) turns the engine's SSAO pass off (r_SSAO 0: 0.25 ms at 2560x1440;
// the AO target with TerrainAO and the fill lights stays: counted, 2026-11-26) while the GI is on with GTAO (its settings:
// Dx12GtaoConfigured); on again with the GI or GTAO off, or in another mode. Main, once a frame; only what CryMT turned off is
// turned on again. GiControl::active is no test of that (any crymt_gictl sets it): with it the GI-less DLAA preset lost every AO
// (that golden run also crashed at its first frame after the load, cause not proven, 2026-11-26); a test on GTAO's last pass
// (within 0.5 s / 3 s) turned it over and over in Sandbox X, which draws no frames while idle.
void ApplySsaoOff()
{
    g_giControl.todSsao = TodSsaoMultiplier();
    static int applied = -1; // 0: CryMT turned it off
    static const int base = [] {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"CRYMT_GI_LEAFAO", v, 8) ? std::min(std::max(_wtoi(v), 0), 3) : kLeafAoDefault;
    }();
    const int mode = g_giControl.leafAo >= 0 ? g_giControl.leafAo.load() : base;
    const bool want = mode == 3 && g_giControl.enabled && g_giControl.gtao != 0;
    const bool off = want && Dx12GtaoConfigured();
    if (off && applied != 0)
    {
        ConsoleCommand("r_SSAO 0");
        applied = 0;
    }
    else if (!off && applied == 0)
    {
        ConsoleCommand("r_SSAO 1");
        applied = 1;
    }
}

// Once a frame on main, as ApplyFullOpacity; false at a site that is not the engine's.
bool ApplyLightAreas()
{
    static int state = -1; // -1 not looked at, -2 another code there, else the tolerance
    if (state == -2)
        return false;
    auto* p = reinterpret_cast<uint8_t*>(kLightAreaCompare);
    if (state == -1)
    {
        if (p[0] != 0x83 || p[1] != 0xF8 || p[2] != 0x02 || p[3] != 0x0F || p[4] != 0x8E)
        {
            state = -2;
            return false;
        }
        DWORD old;
        VirtualProtect(p, 3, PAGE_EXECUTE_READWRITE, &old);
        state = 2;
    }
    const int want = g_giControl.lightAreas >= 2 ? std::min(g_giControl.lightAreas.load(), 60) : LightAreasBase();
    if (want != state)
    {
        reinterpret_cast<volatile uint8_t*>(p)[2] = static_cast<uint8_t>(want);
        FlushInstructionCache(GetCurrentProcess(), p, 3);
        state = want;
    }
    return true;
}

int LightPortalBase()
{
    static const int base = [] {
        wchar_t v[8] = {};
        if (GetEnvironmentVariableW(L"CRYMT_LIGHTPORTAL", v, 8))
            return _wtoi(v) != 0 ? 1 : 0;
        return GetEnvironmentVariableW(L"CRYMT_GI", v, 8) && _wtoi(v) != 0 ? 1 : 0;
    }();
    return base;
}

bool ApplyLightPortal()
{
    static int state = -1; // -1 not looked at, -2 another code there, 0 engine's jne, 1 bypassed jmp
    if (state == -2)
        return false;
    auto* p = reinterpret_cast<uint8_t*>(kLightPortalTestJump);
    if (state == -1)
    {
        if (p[0] != 0x75 || p[1] != 0x68)
        {
            state = -2;
            return false;
        }
        DWORD old;
        VirtualProtect(p, 2, PAGE_EXECUTE_READWRITE, &old);
        state = 0;
    }
    const int want = g_giControl.lightPortal >= 0 ? (g_giControl.lightPortal.load() != 0 ? 1 : 0) : LightPortalBase();
    if (want != state)
    {
        *reinterpret_cast<volatile uint8_t*>(p) = want ? 0xEB : 0x75;
        FlushInstructionCache(GetCurrentProcess(), p, 2);
        state = want;
    }
    return true;
}

int LightAgeBase()
{
    static const int base = [] {
        wchar_t v[8] = {};
        if (GetEnvironmentVariableW(L"CRYMT_LIGHTAGE", v, 8))
            return std::min(std::max(_wtoi(v), 8), 60);
        return GetEnvironmentVariableW(L"CRYMT_GI", v, 8) && _wtoi(v) != 0 ? 24 : 8;
    }();
    return base;
}

bool ApplyLightAge()
{
    static int state = -1; // -1 not looked at, -2 another code there, else the age limit
    if (state == -2)
        return false;
    auto* p = reinterpret_cast<uint8_t*>(kLightAgeCompare);
    if (state == -1)
    {
        if (p[0] != 0x83 || p[1] != 0xF8 || p[2] != 0x08 || p[3] != 0x0F || p[4] != 0x8E)
        {
            state = -2;
            return false;
        }
        DWORD old;
        VirtualProtect(p, 3, PAGE_EXECUTE_READWRITE, &old);
        state = 8;
    }
    const int want = g_giControl.lightAge >= 8 ? std::min(g_giControl.lightAge.load(), 60) : LightAgeBase();
    if (want != state)
    {
        reinterpret_cast<volatile uint8_t*>(p)[2] = static_cast<uint8_t>(want);
        FlushInstructionCache(GetCurrentProcess(), p, 3);
        state = want;
    }
    return true;
}

// The 3D engine's cap on lights a frame (kLightListCapCompare1/2: 128, then the rest dropped in the order the entities add
// them, so which ones changes as the view moves: lamps blink on a city import with hundreds). CRYMT_LIGHTCAP=<n>
// (128..4096; 0 the engine's 128; default 1024), crymt_gictl lightcap <n> live (main, once a frame: AddDynamicLightSource
// runs on main). Measured 2026-11-27 on the user's miami view: 245 lights a frame want in (most 323); at 128 the set churns
// and also defeats the engine's own per-object cache of the per-triangle light test (FUN_300E7070 -> FUN_300E6B10,
// e_cull_lights_per_triangle_min_obj_radius 8): frame 34.8 ms at 128, 24.0 at 512. Stock levels stay far below 128.
int LightCapBase()
{
    static const int base = [] {
        wchar_t v[16] = {};
        return GetEnvironmentVariableW(L"CRYMT_LIGHTCAP", v, 16) ? _wtoi(v) : 1024;
    }();
    return base;
}
int g_lightCapState = -1; // -1 not looked at, -2 another code there, else the cap written
uint64_t g_lightCapFrames, g_lightCapAtCap, g_lightCapCountSum;
int g_lightCapMost;
bool ApplyLightCap()
{
    if (g_lightCapState == -2)
        return false;
    auto* a = reinterpret_cast<uint8_t*>(kLightListCapCompare1);
    auto* b = reinterpret_cast<uint8_t*>(kLightListCapCompare2);
    if (g_lightCapState == -1)
    {
        static const uint8_t code[5] = {0x3D, 0x80, 0x00, 0x00, 0x00};
        if (memcmp(a, code, 5) != 0 || memcmp(b, code, 5) != 0)
        {
            g_lightCapState = -2;
            return false;
        }
        DWORD old;
        VirtualProtect(a, 5, PAGE_EXECUTE_READWRITE, &old);
        VirtualProtect(b, 5, PAGE_EXECUTE_READWRITE, &old);
        g_lightCapState = 128;
    }
    const int asked = g_giControl.lightCap >= 0 ? g_giControl.lightCap.load() : LightCapBase();
    const int want = asked <= 0 ? 128 : std::min(std::max(asked, 128), 4096);
    if (want != g_lightCapState)
    {
        const int32_t v = want;
        memcpy(a + 1, &v, 4);
        memcpy(b + 1, &v, 4);
        FlushInstructionCache(GetCurrentProcess(), a, 5);
        FlushInstructionCache(GetCurrentProcess(), b, 5);
        g_lightCapState = want;
    }
    if (const uintptr_t engine = *reinterpret_cast<const uintptr_t*>(k3DEngineGlobal))
    {
        const int count = *reinterpret_cast<const int*>(engine + kEngineLightCount);
        g_lightCapFrames++;
        g_lightCapCountSum += static_cast<uint64_t>(std::max(count, 0));
        g_lightCapMost = std::max(g_lightCapMost, count);
        g_lightCapAtCap += count > g_lightCapState;
    }
    return true;
}
// The list as the entities left it, before PrepareLightSourcesForRendering's tests and the 32 (the main scene only): the
// call redirected here when CryMT's pick (LightPrepareHook) is off.
uint64_t g_lightListFrames, g_lightListSum, g_lightListFill, g_lightListAtCap;
int g_lightListMost;
void CountEngineLights(const uint8_t* engine)
{
    const int count = *reinterpret_cast<const int*>(engine + kEngineLightCount);
    const uint8_t* lights = *reinterpret_cast<const uint8_t* const*>(engine + kEngineLights);
    int fill = 0;
    for (int i = 0; lights && i < count; i++)
        fill += (*reinterpret_cast<const uint32_t*>(lights + i * kLightBytesSize + 0x1D4) & 0x800000) != 0; // DLF_FILL_LIGHT
    g_lightListFrames++;
    g_lightListSum += static_cast<uint64_t>(std::max(count, 0));
    g_lightListFill += static_cast<uint64_t>(fill);
    g_lightListMost = std::max(g_lightListMost, count);
    g_lightListAtCap += g_lightCapState > 0 && count > g_lightCapState;
}
extern "C" void LightCountHook(uint8_t* engine)
{
    if (CryMTRenderLevel() == 0)
        CountEngineLights(engine);
    reinterpret_cast<void (*)(uint8_t*)>(kLightPrepareFn)(engine);
}
void WriteLightCapStats(FILE* f)
{
    const double n = g_lightListFrames ? static_cast<double>(g_lightListFrames) : 1.0;
    fprintf(f, "lights a frame, the 3D engine's list before its tests (main scene): cap %d%s, mean %.1f (fill lights %.1f), most %d, frames at "
               "the cap %llu of %llu; after them (seen on main) mean %.1f, most %d\n",
            g_lightCapState, g_lightCapState == -2 ? " (code differs)" : g_lightCapState == 128 ? " (the engine's)" : "", g_lightListSum / n,
            g_lightListFill / n, g_lightListMost, static_cast<unsigned long long>(g_lightListAtCap), static_cast<unsigned long long>(g_lightListFrames),
            g_lightCapFrames ? static_cast<double>(g_lightCapCountSum) / static_cast<double>(g_lightCapFrames) : 0.0, g_lightCapMost);
}

// A transparent material (decals, glass) keeps its opacity under more than 4 lights. The engine divides it by the batch's light
// passes, for the base pass's alpha too: blood of opacity 0.99 on a floor with 8 lights was laid with 0.495, half see-through
// (the user's stands on level 123, 2026-11-25: 4 lights right, 8 pale; by the lights in view, so it changed as the camera
// turned; the game has it). The base pass is drawn once and the lights add on it, so nothing needs the division. One byte: the
// "je" over it made a "jmp". Default where the GI runs (Full; the presets without it keep the game's look); CRYMT_FULLOPACITY=0 /
// 1, crymt_gictl fullopacity, the panel (live: main writes the byte).
int FullOpacityBase()
{
    static const int base = [] {
        wchar_t v[8] = {};
        if (GetEnvironmentVariableW(L"CRYMT_FULLOPACITY", v, 8))
            return _wtoi(v) != 0 ? 1 : 0;
        return GetEnvironmentVariableW(L"CRYMT_GI", v, 8) && _wtoi(v) != 0 ? 1 : 0;
    }();
    return base;
}

int FullOpacityNow() { return g_giControl.fullOpacity >= 0 ? (g_giControl.fullOpacity != 0 ? 1 : 0) : FullOpacityBase(); }

// Once a frame on main: the byte as the switch says; false at a site that is not the engine's.
bool ApplyFullOpacity()
{
    static int state = -1; // -1 not looked at, -2 another code there
    if (state == -2)
        return false;
    auto* p = reinterpret_cast<uint8_t*>(kOpacityDivideJump);
    if (state == -1)
    {
        if (p[0] != 0x74 || p[1] != 0x10)
        {
            state = -2;
            return false;
        }
        DWORD old;
        VirtualProtect(p, 2, PAGE_EXECUTE_READWRITE, &old);
        state = 0;
    }
    const int want = FullOpacityNow();
    if (want != state)
    {
        *reinterpret_cast<volatile uint8_t*>(p) = want ? 0xEB : 0x74;
        FlushInstructionCache(GetCurrentProcess(), p, 2);
        state = want;
    }
    return true;
}

extern "C" void LightCamTestThunk();
asm(R"(
.intel_syntax noprefix
.text
.globl LightCamTestThunk
LightCamTestThunk:
    mov r9, rbx
    jmp LightCamTestHook
.att_syntax prefix
)");

void PatchRenderSceneVtable(uintptr_t base)
{
    const bool gc1 = RedirectCall(kTerrainUnloadCall, kTerrainUnloadFn, reinterpret_cast<const void*>(&DeferTerrainUnload));
    const bool gc2 = RedirectCall(kTmpPoolCall, kTmpPoolFn, reinterpret_cast<const void*>(&DeferTmpPool));
    char gcLine[64];
    sprintf_s(gcLine, "gc calls redirected: terrain=%d tmppool=%d", gc1, gc2);
    SetupLog(gcLine);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    g_sceneTls = TlsAlloc();
    g_worldTls = TlsAlloc();
    int patched = 0;
    int worldPatched = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        if (sec[i].Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_WRITE))
            continue;
        auto* from = reinterpret_cast<uintptr_t*>(base + sec[i].VirtualAddress);
        const size_t n = sec[i].Misc.VirtualSize / 8;
        for (size_t k = 0; k < n; k++)
        {
            uintptr_t replacement = 0;
            if (from[k] == kRenderSceneFn)
            {
                replacement = reinterpret_cast<uintptr_t>(&SceneThunk);
                patched++;
            }
            else if (from[k] == kRenderWorldFn)
            {
                replacement = reinterpret_cast<uintptr_t>(&WorldThunk);
                worldPatched++;
            }
            if (!replacement)
                continue;
            DWORD old;
            VirtualProtect(&from[k], 8, PAGE_READWRITE, &old);
            from[k] = replacement;
            VirtualProtect(&from[k], 8, old, &old);
        }
    }
    g_prevPoseGate.mainTid = g_mainThread;
    g_prevPoseGate.tracked = (patched > 0 && worldPatched > 0) ? 1u : 0u;
    char line[96];
    sprintf_s(line, "RenderScene vtable entries patched=%d RenderWorld=%d", patched, worldPatched);
    SetupLog(line);
}

struct LdrNotification
{
    ULONG flags;
    const UNICODE_STRING* fullName;
    const UNICODE_STRING* baseName;
    void* base;
    ULONG size;
};

void* MakeRenderObjTypeThunk(uintptr_t original, void (*hookFn)(int));

// Software coverage buffer vs vegetation/sprites (2026-12-04): COcculsionCuller draws at 256x256, so on wide
// viewports (5120x1440) bushes and far tree sprites retested every 8th frame get falsely culled for 1-2 frames.
// Mode: 0 engine, 1 skip CVegetation, 2 skip CVegetation + conservative octree AABB pad, 3 skip octree nodes too.
thread_local int t_cbRenderObjType = -1;

void NoteRenderObjType(int type) { t_cbRenderObjType = type; }

int CBufferVegBase()
{
    static const int base = [] {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"CRYMT_CBUFFER_VEG", v, 8) ? std::min(std::max(_wtoi(v), 0), 3) : 2;
    }();
    return base;
}

int CBufferVegMode()
{
    const int v = g_giControl.cbufferVeg.load(std::memory_order_relaxed);
    return v >= 0 ? std::min(std::max(v, 0), 3) : CBufferVegBase();
}

bool __fastcall CoverageVisibleHook(void* cb, const float* aabb, int objType, float dist)
{
    const int nodeType = objType == 4 ? t_cbRenderObjType : -1;
    if (objType == 4)
        t_cbRenderObjType = -1;
    const int cat = objType == 4 ? (nodeType == 2 ? 0 : 1) : (objType == 2 || objType == 3 ? 2 : 3);
    g_cbOcclCalls[cat].fetch_add(1, std::memory_order_relaxed);
    const int mode = CBufferVegMode();
    if (mode >= 1 && cat == 0)
    {
        g_cbOcclSkipped[0].fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (mode == 3 && cat == 2)
    {
        g_cbOcclSkipped[2].fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    using CbufIsVisibleFn = bool(__fastcall*)(void*, const float*, int, float);
    bool visible;
    if (mode == 2 && cat == 2 && aabb)
    {
        float box[6];
        memcpy(box, aabb, sizeof(box));
        const float pad = std::max(0.5f, dist * 0.03f);
        box[0] -= pad;
        box[1] -= pad;
        box[2] -= pad;
        box[3] += pad;
        box[4] += pad;
        box[5] += pad;
        visible = reinterpret_cast<CbufIsVisibleFn>(kCbufIsVisibleFn)(cb, box, objType, dist);
    }
    else
        visible = reinterpret_cast<CbufIsVisibleFn>(kCbufIsVisibleFn)(cb, aabb, objType, dist);
    if (!visible)
        g_cbOcclCulled[cat].fetch_add(1, std::memory_order_relaxed);
    return visible;
}

bool InstallCBufferVegPatch()
{
    void* thunk = MakeRenderObjTypeThunk(kIsBoxOccludedFn, &NoteRenderObjType);
    if (!thunk)
        return false;
    return RedirectCall(kRenderObjOcclCall, kIsBoxOccludedFn, thunk) &&
           RedirectCall(kIsBoxOcclCbufCall, kCbufIsVisibleFn, reinterpret_cast<const void*>(&CoverageVisibleHook));
}

bool InstallCBufferShadowsPatch()
{
    auto* p = reinterpret_cast<uint8_t*>(kCbufShadowsSite);
    static constexpr uint8_t kHead[10] = {0x44, 0x8B, 0x70, 0x08, 0x89, 0x50, 0x08, 0x48, 0x8B, 0x05};
    static constexpr uint8_t kTail[14] = {0x83, 0xB8, 0x64, 0x01, 0x00, 0x00, 0x00, 0x44, 0x89, 0x74, 0x24, 0x40, 0x74, 0x76};
    if (memcmp(p, kHead, sizeof(kHead)) != 0 || memcmp(p + 14, kTail, sizeof(kTail)) != 0)
        return false;
    // rax already holds g_pCVars from the single predecessor (0x3010D3E4 / Wars 0x3010D494).
    // Move `mov [rax+8], edx` after the e_hw_occlusion_culling_objects==0 jump so software cbuffer
    // never zeroes CVars->e_shadows; HW occlusion culling (if ever enabled) keeps exact original behavior.
    static constexpr uint8_t kPatch[28] = {
        0x44, 0x8B, 0x70, 0x08,                   // mov r14d, dword ptr [rax + 8]
        0x44, 0x89, 0x74, 0x24, 0x40,             // mov dword ptr [rsp + 0x40], r14d
        0x83, 0xB8, 0x64, 0x01, 0x00, 0x00, 0x00, // cmp dword ptr [rax + 0x164], 0
        0x0F, 0x84, 0x7C, 0x00, 0x00, 0x00,       // je +0x7c (site + 0x92: 0x3010D899 / Wars 0x3010D949)
        0x89, 0x50, 0x08,                         // mov dword ptr [rax + 8], edx
        0x90, 0x90, 0x90                          // nop; nop; nop
    };
    DWORD old;
    if (!VirtualProtect(p, sizeof(kPatch), PAGE_EXECUTE_READWRITE, &old))
        return false;
    memcpy(p, kPatch, sizeof(kPatch));
    VirtualProtect(p, sizeof(kPatch), old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, sizeof(kPatch));
    return true;
}

bool g_rainSmoothOn = false;
float g_rainMaxDist = 320.0f;

void ApplyRainMaxViewDist()
{
    if (!g_rainSmoothOn || !GetModuleHandleW(L"CryRenderD3D10.dll"))
        return;
    static bool applied = false;
    if (applied)
        return;
    auto* dist = reinterpret_cast<float*>(kCV_r_rain_maxviewdist);
    if (!dist)
        return;
    const float cur = *dist;
    if (cur > 31.5f && cur < 32.5f)
    {
        wchar_t buf[32] = {};
        float target = g_rainMaxDist;
        if (GetEnvironmentVariableW(L"CRYMT_RAIN_DIST", buf, 32))
        {
            const float v = static_cast<float>(_wtof(buf));
            if (v >= 32.0f)
                target = v;
        }
        *dist = target;
        applied = true;
        char msg[128];
        sprintf_s(msg, "rain layer: r_RainMaxViewDist raised 32 -> %.0f (game + editor)", target);
        SetupLog(msg);
    }
    else if (cur >= 32.5f)
    {
        applied = true;
    }
}

bool InstallRainSmoothPatch()
{
    if (!GetModuleHandleW(L"CryRenderD3D10.dll"))
        return false;
    auto* p = reinterpret_cast<uint8_t*>(kRainObjFadeMul);
    static constexpr uint8_t kExpect[4] = {0xF3, 0x0F, 0x59, 0xC8}; // mulss xmm1, xmm0
    if (memcmp(p, kExpect, sizeof(kExpect)) != 0)
        return false;
    static constexpr uint8_t kNop[4] = {0x90, 0x90, 0x90, 0x90};
    DWORD old;
    if (!VirtualProtect(p, sizeof(kNop), PAGE_EXECUTE_READWRITE, &old))
        return false;
    memcpy(p, kNop, sizeof(kNop));
    VirtualProtect(p, sizeof(kNop), old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, sizeof(kNop));
    g_rainSmoothOn = true;
    ApplyRainMaxViewDist();
    return true;
}

bool InstallShaderSlotOverflowPatch()
{
    static bool done = false;
    if (done)
        return true;
    if (reinterpret_cast<uintptr_t>(GetModuleHandleW(L"CryRenderD3D10.dll")) != kRenderBase)
        return false;
    const uintptr_t site = kSamplerSlotDispatch;
    auto* p = reinterpret_cast<uint8_t*>(site);
    static constexpr uint8_t kJeOp[2] = {0x0F, 0x84};
    static constexpr uint8_t kExpect[12] = {
        0x66, 0x41, 0x8B, 0x47, 0x0C, // mov ax, word ptr [r15 + 0xC]
        0xC1, 0xE8, 0x0E,             // shr eax, 0xE
        0x24, 0x01,                   // and al, 1
        0x0F, 0x85                    // jne texBranch
    };
    if (memcmp(p - 6, kJeOp, sizeof(kJeOp)) != 0 || memcmp(p, kExpect, sizeof(kExpect)) != 0)
        return false;
    int32_t jeRel = 0, jneRel = 0;
    memcpy(&jeRel, p - 4, 4);
    memcpy(&jneRel, p + 12, 4);
    const uintptr_t nextIter = site + jeRel;
    const uintptr_t notTex = site + 16;
    const uintptr_t texBranch = notTex + jneRel;

    constexpr size_t kStubSize = 32;
    uint8_t* cave = nullptr;
    uint8_t* pageBase = nullptr;
    AcquireSRWLockExclusive(&g_trampLock);
    for (int i = 0; i < g_trampPageCount; i++)
    {
        uint8_t* cand = g_trampPages[i].base + g_trampPages[i].used;
        const uintptr_t candAddr = reinterpret_cast<uintptr_t>(cand);
        if (g_trampPages[i].used + kStubSize <= 4096 &&
            InRel32Range(site, candAddr) &&
            InRel32Range(candAddr + 10, notTex) &&
            InRel32Range(candAddr + 21, nextIter) &&
            InRel32Range(candAddr + 27, texBranch))
        {
            pageBase = g_trampPages[i].base;
            cave = cand;
            g_trampPages[i].used += kStubSize;
            break;
        }
    }
    if (!cave)
    {
        pageBase = AllocNearTrampolinePage(site);
        const uintptr_t candAddr = reinterpret_cast<uintptr_t>(pageBase);
        if (!pageBase ||
            !InRel32Range(site, candAddr) ||
            !InRel32Range(candAddr + 10, notTex) ||
            !InRel32Range(candAddr + 21, nextIter) ||
            !InRel32Range(candAddr + 27, texBranch))
        {
            ReleaseSRWLockExclusive(&g_trampLock);
            return false;
        }
        cave = pageBase;
        if (g_trampPageCount < kMaxTrampPages)
            g_trampPages[g_trampPageCount++] = {pageBase, kStubSize};
    }

    const uintptr_t tramp = reinterpret_cast<uintptr_t>(cave);
    const int32_t relNotTex = static_cast<int32_t>(static_cast<intptr_t>(notTex) - static_cast<intptr_t>(tramp + 16));
    const int32_t relNextIter = static_cast<int32_t>(static_cast<intptr_t>(nextIter) - static_cast<intptr_t>(tramp + 27));
    const int32_t relTexBranch = static_cast<int32_t>(static_cast<intptr_t>(texBranch) - static_cast<intptr_t>(tramp + 32));
    uint8_t stub[kStubSize] = {
        0x41, 0x0F, 0xB7, 0x47, 0x0C, // +0:  movzx eax, word ptr [r15 + 0xC]
        0xA9, 0x00, 0x40, 0x00, 0x00, // +5:  test eax, 0x4000
        0x0F, 0x84, 0, 0, 0, 0,       // +10: jz notTex
        0xA9, 0xF0, 0x3F, 0x00, 0x00, // +16: test eax, 0x3FF0
        0x0F, 0x85, 0, 0, 0, 0,       // +21: jnz nextIter
        0xE9, 0, 0, 0, 0              // +27: jmp texBranch
    };
    memcpy(stub + 12, &relNotTex, 4);
    memcpy(stub + 23, &relNextIter, 4);
    memcpy(stub + 28, &relTexBranch, 4);

    DWORD oldPage = 0;
    VirtualProtect(pageBase, 4096, PAGE_EXECUTE_READWRITE, &oldPage);
    memcpy(cave, stub, sizeof(stub));
    VirtualProtect(pageBase, 4096, PAGE_EXECUTE_READ, &oldPage);
    FlushInstructionCache(GetCurrentProcess(), cave, sizeof(stub));
    ReleaseSRWLockExclusive(&g_trampLock);

    uint8_t jmpPatch[16];
    jmpPatch[0] = 0xE9;
    const int32_t relStub = static_cast<int32_t>(static_cast<intptr_t>(tramp) - static_cast<intptr_t>(site + 5));
    memcpy(jmpPatch + 1, &relStub, 4);
    memset(jmpPatch + 5, 0x90, sizeof(jmpPatch) - 5);

    DWORD old = 0;
    if (!VirtualProtect(p, sizeof(jmpPatch), PAGE_EXECUTE_READWRITE, &old))
        return false;
    memcpy(p, jmpPatch, sizeof(jmpPatch));
    VirtualProtect(p, sizeof(jmpPatch), old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, sizeof(jmpPatch));
    done = true;
    return true;
}

} // namespace

// Replaces whole, position-independent first instructions of fn (expect, 5..16 bytes) with a jump to hook through a
// cave near the module; returns a trampoline that runs them and continues in fn.
void* DetourHead(uintptr_t fn, const uint8_t* expect, size_t len, const void* hook)
{
    if (len < 5 || len > 16 || memcmp(reinterpret_cast<const void*>(fn), expect, len) != 0)
        return nullptr;
    uint8_t* cave = nullptr;
    for (uintptr_t hint = (fn & ~uintptr_t{0xFFFF}) + 0x4000000; hint < fn + 0x40000000 && !cave; hint += 0x10000)
        cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!cave)
        return nullptr;
    const auto target = reinterpret_cast<uint64_t>(hook);
    cave[0] = 0x48; cave[1] = 0xB8; // movabs rax, hook; jmp rax
    memcpy(cave + 2, &target, 8);
    cave[10] = 0xFF; cave[11] = 0xE0;
    // The moved instructions; jmp [rip+0] to fn + len, which keeps every register (heads like mov rax, rsp set rax).
    uint8_t* tramp = cave + 16;
    memcpy(tramp, expect, len);
    const uint64_t back = fn + len;
    const uint8_t jmpRip[6] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
    memcpy(tramp + len, jmpRip, 6);
    memcpy(tramp + len + 6, &back, 8);
    DWORD old;
    VirtualProtect(cave, 4096, PAGE_EXECUTE_READ, &old);
    auto* p = reinterpret_cast<uint8_t*>(fn);
    VirtualProtect(p, len, PAGE_EXECUTE_READWRITE, &old);
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cave) - static_cast<intptr_t>(fn + 5));
    p[0] = 0xE9;
    memcpy(p + 1, &rel, 4);
    for (size_t i = 5; i < len; i++)
        p[i] = 0x90;
    VirtualProtect(p, len, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, len);
    return tramp;
}

// The global mesh list: main links new meshes (CRYMT_TERRAINOWN) while the render thread runs queued deletions.
CRITICAL_SECTION g_meshListCs;
using MeshCtorFn = void*(__fastcall*)(void*, void*, void*);
using MeshDtorFn = void(__fastcall*)(void*);
MeshCtorFn g_meshCtor;
MeshDtorFn g_meshDtor;

void* __fastcall MeshCtorHook(void* self, void* type, void* source)
{
    EnterCriticalSection(&g_meshListCs);
    void* r = g_meshCtor(self, type, source);
    LeaveCriticalSection(&g_meshListCs);
    return r;
}

void __fastcall MeshDtorHook(void* self)
{
    EnterCriticalSection(&g_meshListCs);
    g_meshDtor(self);
    LeaveCriticalSection(&g_meshListCs);
}

void InstallMeshListHooks()
{
    if (!GetEnvironmentVariableW(L"CRYMT_TERRAINOWN", nullptr, 0))
        return;
    InitializeCriticalSection(&g_meshListCs);
    g_meshCtor = reinterpret_cast<MeshCtorFn>(DetourHead(kMeshCtorFn, kMeshCtorHead, sizeof(kMeshCtorHead), reinterpret_cast<const void*>(&MeshCtorHook)));
    g_meshDtor = reinterpret_cast<MeshDtorFn>(DetourHead(kMeshDtorFn, kMeshDtorHead, sizeof(kMeshDtorHead), reinterpret_cast<const void*>(&MeshDtorHook)));
    g_meshListHooked = g_meshCtor && g_meshDtor;
    g_terrainOwn = g_meshListHooked;
    SetupLog(g_terrainOwn ? "terrain ownership: mesh list guarded" : "terrain ownership: mesh constructor/destructor not hooked");
}

// CTerrainNode::RenderSector's in-place update (0x300C3139): build the vertices as for a LOD change and recreate the
// mesh, so main never edits a mesh the render thread may be drawing.
using TerrainUpdateFn = void(__fastcall*)(uintptr_t, uintptr_t, uint64_t);
using TerrainBuildFn = void(__fastcall*)(uintptr_t, int, int);

extern "C" void __fastcall TerrainReuseHook(uintptr_t node, uintptr_t buffer, uint64_t force)
{
    if (g_terrainOwn && g_fillWindow && g_async && GetCurrentThreadId() == g_mainThread)
    {
        const int lodLimit = *reinterpret_cast<const int*>(kTerrainStepBase) << (*reinterpret_cast<const int*>(node + kTerrainNodeLodShift) & 31);
        const int sector = (1 << (*reinterpret_cast<const uint8_t*>(node + kTerrainNodeLod) & 31)) * *reinterpret_cast<const int*>(kTerrainUnitSize);
        reinterpret_cast<TerrainBuildFn>(kTerrainBuildVerticesFn)(node, std::min(lodLimit, sector), 0);
        reinterpret_cast<TerrainUpdateFn>(kTerrainUpdateRenderMeshFn)(node, buffer, 1);
        g_terrainRebuilds++;
        return;
    }
    reinterpret_cast<TerrainUpdateFn>(kTerrainUpdateRenderMeshFn)(node, buffer, force);
}

// The sector texture ids (FUN_300BF050, see Crysis6156.h) go into the mesh's render element directly. In the fill
// window that write landed while the render thread still drew the previous frame: the sector got the texture slot the
// next frame assigned while that texture's new contents were still queued (texture updates run in order, after that
// flush), so it showed another sector's pooled texture for one frame (terrain under the trees flickering on the gitest
// demo end, every ~23 frames). When the ids change, the whole call is queued and runs after the flush; a mesh main
// made in this window is not drawn yet. Off by default (CRYMT_TERRAINTEX=1): it did not change the measured flicker,
// which was the coverage buffer (NOTES).
constexpr uint32_t kTerrainTexturesReason = 605;

bool TerrainTexturesChange(uintptr_t node)
{
    const uintptr_t owner = *reinterpret_cast<const uintptr_t*>(node + 0xC0);
    const uintptr_t mesh = owner ? *reinterpret_cast<const uintptr_t*>(owner + 0x40) : 0;
    if (!mesh || IsMainMesh(mesh))
        return false;
    const auto* chunks = *reinterpret_cast<const uint8_t* const*>(mesh + kMeshChunks);
    if (!chunks || !*reinterpret_cast<const int*>(chunks + 8))
        return false;
    const uintptr_t re = *reinterpret_cast<const uintptr_t*>(*reinterpret_cast<const uintptr_t*>(chunks) + 0x20);
    if (!re)
        return false;
    const int debug = *reinterpret_cast<const int*>(*reinterpret_cast<const uintptr_t*>(k3DCVarsGlobal) + 0xF4);
    const uint32_t texture = debug == 0   ? *reinterpret_cast<const uint16_t*>(node + kTerrainNodeTexture)
                             : debug == 1 ? *reinterpret_cast<const uint32_t*>(*reinterpret_cast<const uintptr_t*>(kTerrainGlobal) + 0x24)
                                          : 0;
    return *reinterpret_cast<const uint32_t*>(re + 0x18) != texture ||
           *reinterpret_cast<const uint32_t*>(re + 0x1C) != *reinterpret_cast<const uint16_t*>(node + kTerrainNodeTexture2);
}

extern "C" void __fastcall TerrainTexturesHook(uintptr_t node)
{
    if (g_terrainTexQueue && g_fillWindow && g_async && GetCurrentThreadId() == g_mainThread && TerrainTexturesChange(node))
    {
        Command& c = BeginCommand(0);
        c.slot = kTerrainTexturesReason;
        c.target = reinterpret_cast<void*>(kTerrainTexturesFn);
        c.regs = {};
        c.regs.rcx = node;
        memset(c.stack, 0, sizeof(c.stack));
        PublishCommand();
        g_terrainTexQueued++;
        return;
    }
    reinterpret_cast<void(__fastcall*)(uintptr_t)>(kTerrainTexturesFn)(node);
}

// Voxel objects and roads are rebuilt in C3DEngine::Update (see Crysis6156.h) while the render thread may still draw
// the previous frame with their old mesh data (the far relief under the trees flickered every ~24 frames on the gitest
// demo end as the camera moved). When one is queued, main waits for the render thread first (reasons 434/435); most
// frames have none. Off by default (CRYMT_COMPILEFENCE=1): the queues were empty at the measured flicker.
using CompileFn = bool(__fastcall*)(uintptr_t);

bool CompileQueued(uintptr_t countOffset)
{
    const uintptr_t engine = *reinterpret_cast<const uintptr_t*>(k3DEngineGlobal);
    return engine && *reinterpret_cast<const int*>(engine + countOffset) > 0;
}

extern "C" bool __fastcall VoxelCompileHook(uintptr_t terrain)
{
    if (g_mode == 2 && g_async && GetCurrentThreadId() == g_mainThread && CompileQueued(kVoxelQueueCount))
        WaitIdle(434);
    return reinterpret_cast<CompileFn>(kVoxelCompileFn)(terrain);
}

extern "C" bool __fastcall RoadCompileHook(uintptr_t terrain)
{
    if (g_mode == 2 && g_async && GetCurrentThreadId() == g_mainThread && CompileQueued(kRoadQueueCount))
        WaitIdle(435);
    return reinterpret_cast<CompileFn>(kRoadCompileFn)(terrain);
}

// Material reference counts: the render thread releases materials (queued mesh deletions, the destructor's
// material Release; queued SetMaterial) while main adds and drops references to the same ones, and CMatInfo
// changes its count without a lock. Both functions are rewritten in place with locked instructions.
// The destructor unregisters the material from the material manager's tables, which main reads and fills (lookups,
// level loading) without a lock: a material deleted on the render thread corrupted them (a deleted material left in the
// list the unload leak check walks, 0x300E8F9C on the third level change). The last release on another thread than
// main queues the material; main deletes it at the next frame start or level change, unless it was taken again
// (a lookup on main can AddRef a material at zero, as in the original).
std::mutex g_matLock;
std::vector<void*> g_matPending;
uint64_t g_matDeferred, g_matRevived;

void DestroyMaterial(void* mat)
{
    reinterpret_cast<void(__fastcall*)(void*, int)>((*static_cast<void* const* const*>(mat))[0])(mat, 1); // scalar deleting destructor
}

void __fastcall MaterialRelease(void* mat)
{
    if (InterlockedDecrement(reinterpret_cast<volatile LONG*>(static_cast<uint8_t*>(mat) + 0x24)) > 0)
        return;
    if (g_mode == 2 && g_mainThread && GetCurrentThreadId() != g_mainThread)
    {
        std::lock_guard<std::mutex> guard(g_matLock);
        g_matPending.push_back(mat);
        g_matDeferred++;
        return;
    }
    {
        std::lock_guard<std::mutex> guard(g_matLock);
        g_matPending.erase(std::remove(g_matPending.begin(), g_matPending.end(), mat), g_matPending.end());
    }
    DestroyMaterial(mat);
}

void RunPendingMaterialDeletes()
{
    std::vector<void*> list;
    {
        std::lock_guard<std::mutex> guard(g_matLock);
        list.swap(g_matPending);
    }
    std::sort(list.begin(), list.end());
    list.erase(std::unique(list.begin(), list.end()), list.end());
    for (void* mat : list)
        if (*reinterpret_cast<volatile LONG*>(static_cast<uint8_t*>(mat) + 0x24) <= 0)
            DestroyMaterial(mat);
        else
            g_matRevived++;
}

bool PatchMaterialRefCount()
{
    static const uint8_t kAddRef[] = {0xF0, 0x83, 0x41, 0x24, 0x01, 0xC3}; // lock add dword [rcx+0x24], 1; ret
    uint8_t release[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0}; // mov rax, MaterialRelease; jmp rax
    const uint64_t target = reinterpret_cast<uint64_t>(&MaterialRelease);
    memcpy(release + 2, &target, 8);
    static_assert(sizeof(release) <= sizeof(kMatReleaseCode), "fits the original");
    auto* add = reinterpret_cast<uint8_t*>(kMatAddRefFn);
    auto* rel = reinterpret_cast<uint8_t*>(kMatReleaseFn);
    if (memcmp(add, kMatAddRefCode, sizeof(kMatAddRefCode)) != 0 || memcmp(rel, kMatReleaseCode, sizeof(kMatReleaseCode)) != 0)
        return false;
    DWORD old;
    VirtualProtect(add, sizeof(kAddRef), PAGE_EXECUTE_READWRITE, &old);
    memcpy(add, kAddRef, sizeof(kAddRef));
    VirtualProtect(add, sizeof(kAddRef), old, &old);
    VirtualProtect(rel, sizeof(release), PAGE_EXECUTE_READWRITE, &old);
    memcpy(rel, release, sizeof(release));
    VirtualProtect(rel, sizeof(release), old, &old);
    FlushInstructionCache(GetCurrentProcess(), add, 0x40);
    return true;
}

// Terrain surface (detail layer) meshes: an existing one the render thread may draw is released through the queue
// (DeleteRenderMesh = Release, after the sector mesh's, whose destructor clears its dependents' container pointer)
// and the update creates a new one main owns.
using SurfaceUpdateFn = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t*, int, uintptr_t, uintptr_t);

extern "C" void __fastcall SurfaceUpdateHook(uintptr_t mesh, uintptr_t info, uintptr_t* slot, int axis, uintptr_t inds, uintptr_t name)
{
    if (g_terrainOwn && g_fillWindow && g_async && GetCurrentThreadId() == g_mainThread && slot && *slot && !IsMainMesh(*slot))
    {
        auto* renderer = reinterpret_cast<void*>(g_renderer);
        using DeleteMeshFn = void(__fastcall*)(void*, uintptr_t);
        reinterpret_cast<DeleteMeshFn>((*static_cast<void***>(renderer))[kDeleteRenderMesh])(renderer, *slot); // queued
        *slot = 0;
        g_surfacesRecreated++;
    }
    reinterpret_cast<SurfaceUpdateFn>(kTerrainSurfaceUpdateFn)(mesh, info, slot, axis, inds, name);
}

// Deferred reclamation: while a flush is in flight, memory freed by the main thread may still be read
// by the render thread, so CryFree/CryRealloc/CrySystemCrtFree from main are held until it is idle.
// c1-launcher exports these from Crysis.exe and the engine modules resolve them there.
using CryMallocFn = void*(__cdecl*)(size_t, size_t&);
using CryReallocFn = void*(__cdecl*)(void*, size_t, size_t&);
using CryFreeFn = size_t(__cdecl*)(void*);
using CryGetMemSizeFn = size_t(__cdecl*)(void*, size_t);
using CrtFreeFn = void(__cdecl*)(void*);
CryMallocFn g_origCryMalloc;
CryReallocFn g_origCryRealloc;
CryFreeFn g_origCryFree;
CryGetMemSizeFn g_origCryGetMemSize;
CrtFreeFn g_origCrtFree;
std::vector<void*> g_pendingFrees;
std::vector<void*> g_pendingCrtFrees;
uint64_t g_freesDeferred;

bool DeferFreesNow()
{
    return g_mode == 2 && g_async && g_frame >= g_warmupFrames && GetCurrentThreadId() == g_mainThread;
}

void RunDeferredFrees()
{
    for (void* p : g_pendingFrees)
        g_origCryFree(p);
    g_pendingFrees.clear();
    for (void* p : g_pendingCrtFrees)
        g_origCrtFree(p);
    g_pendingCrtFrees.clear();
}

extern "C" size_t __cdecl HookCryFree(void* p)
{
    if (p && DeferFreesNow())
    {
        g_pendingFrees.push_back(p);
        g_freesDeferred++;
        return g_origCryGetMemSize(p, 0);
    }
    return g_origCryFree(p);
}

extern "C" void* __cdecl HookCryRealloc(void* p, size_t size, size_t& allocated)
{
    if (p && DeferFreesNow())
    {
        const size_t oldSize = g_origCryGetMemSize(p, 0);
        void* n = g_origCryMalloc(size, allocated);
        if (n)
            memcpy(n, p, std::min(oldSize, size));
        g_pendingFrees.push_back(p);
        g_freesDeferred++;
        return n;
    }
    return g_origCryRealloc(p, size, allocated);
}

extern "C" void __cdecl HookCrtFree(void* p)
{
    if (p && DeferFreesNow())
    {
        g_pendingCrtFrees.push_back(p);
        g_freesDeferred++;
        return;
    }
    g_origCrtFree(p);
}

namespace
{
// Points an export of a module at a jump thunk placed within 4 GB above it; returns the old target.
void* PatchModuleExport(uintptr_t base, const char* name, const void* hook)
{
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress)
        return nullptr;
    auto* exp = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    auto* names = reinterpret_cast<DWORD*>(base + exp->AddressOfNames);
    auto* ordinals = reinterpret_cast<WORD*>(base + exp->AddressOfNameOrdinals);
    auto* funcs = reinterpret_cast<DWORD*>(base + exp->AddressOfFunctions);
    for (DWORD i = 0; i < exp->NumberOfNames; i++)
    {
        if (strcmp(reinterpret_cast<const char*>(base + names[i]), name) != 0)
            continue;
        DWORD* entry = &funcs[ordinals[i]];
        void* old = reinterpret_cast<void*>(base + *entry);
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        const uintptr_t maxUser = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);
        const uintptr_t imgEnd = (base + nt->OptionalHeader.SizeOfImage + 0xFFFF) & ~uintptr_t(0xFFFF);
        uint8_t* cave = nullptr;
        auto tryRange = [&](uintptr_t lo, uintptr_t hi) {
            if (hi > maxUser)
                hi = maxUser;
            for (uintptr_t hint = lo; hint + 4096 <= hi && !cave; hint += 0x10000)
                cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        };
        if (base + 0x10000000ULL < maxUser)
            tryRange(base + 0x10000000ULL, base + 0xF0000000ULL);
        if (!cave)
            tryRange(imgEnd, base + 0x10000000ULL);
        if (!cave)
            return nullptr;
        const auto target = reinterpret_cast<uint64_t>(hook);
        cave[0] = 0x48; cave[1] = 0xB8;
        memcpy(cave + 2, &target, 8);
        cave[10] = 0xFF; cave[11] = 0xE0;
        DWORD prot;
        VirtualProtect(cave, 4096, PAGE_EXECUTE_READ, &prot);
        VirtualProtect(entry, 4, PAGE_READWRITE, &prot);
        *entry = static_cast<DWORD>(reinterpret_cast<uintptr_t>(cave) - base);
        VirtualProtect(entry, 4, prot, &prot);
        return old;
    }
    return nullptr;
}

void* PatchExeExport(const char* name, const void* hook)
{
    return PatchModuleExport(reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)), name, hook);
}
} // namespace

// Exports for D3DLayer.cpp.
void* CryMTPatchModuleExport(uintptr_t base, const char* name, const void* hook)
{
    return PatchModuleExport(base, name, hook);
}

void CryMTSetupLog(const char* text)
{
    SetupLog(text);
}

int CryMTPatchImports(uintptr_t base, const char* dll, const char* const* names, const void* const* hooks, int count);
