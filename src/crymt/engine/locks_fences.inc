// CryMT engine layer: thunk builders, critical section tracking, relocation patches and GameSpy DNS (included by CryMT.cpp).

namespace
{
// Generates "call hook(arg), then jump to original" with all argument registers kept.
void* MakeHookThunk(uintptr_t original, void (*hookFn)(int), int arg)
{
    auto* p = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    uint8_t* c = p;
    auto put = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t b : bytes)
            *c++ = b;
    };
    put({0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x48, 0x83, 0xEC, 0x68});  // push rcx,rdx,r8,r9; sub rsp,0x68
    put({0x0F, 0x11, 0x44, 0x24, 0x20, 0x0F, 0x11, 0x4C, 0x24, 0x30}); // movups [rsp+0x20],xmm0; [rsp+0x30],xmm1
    put({0x0F, 0x11, 0x54, 0x24, 0x40, 0x0F, 0x11, 0x5C, 0x24, 0x50}); // movups [rsp+0x40],xmm2; [rsp+0x50],xmm3
    put({0xB9});                                                        // mov ecx, arg
    memcpy(c, &arg, 4);
    c += 4;
    put({0x48, 0xB8});                                                  // movabs rax, hook
    const auto hook = reinterpret_cast<uint64_t>(hookFn);
    memcpy(c, &hook, 8);
    c += 8;
    put({0xFF, 0xD0});                                                  // call rax
    put({0x0F, 0x10, 0x44, 0x24, 0x20, 0x0F, 0x10, 0x4C, 0x24, 0x30});
    put({0x0F, 0x10, 0x54, 0x24, 0x40, 0x0F, 0x10, 0x5C, 0x24, 0x50});
    put({0x48, 0x83, 0xC4, 0x68, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59}); // add rsp,0x68; pop r9,r8,rdx,rcx
    put({0x48, 0xB8});                                                  // movabs rax, original
    memcpy(c, &original, 8);
    c += 8;
    put({0xFF, 0xE0});                                                  // jmp rax
    DWORD old;
    VirtualProtect(p, 4096, PAGE_EXECUTE_READ, &old);
    return p;
}

// Generates "call hook(r13d), then tail-jump to original" with all argument registers and stack args intact.
void* MakeRenderObjTypeThunk(uintptr_t original, void (*hookFn)(int))
{
    auto* p = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    uint8_t* c = p;
    auto put = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t b : bytes)
            *c++ = b;
    };
    put({0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x48, 0x83, 0xEC, 0x68});  // push rcx,rdx,r8,r9; sub rsp,0x68
    put({0x0F, 0x11, 0x44, 0x24, 0x20, 0x0F, 0x11, 0x4C, 0x24, 0x30}); // movups [rsp+0x20],xmm0; [rsp+0x30],xmm1
    put({0x0F, 0x11, 0x54, 0x24, 0x40, 0x0F, 0x11, 0x5C, 0x24, 0x50}); // movups [rsp+0x40],xmm2; [rsp+0x50],xmm3
    put({0x44, 0x89, 0xE9});                                            // mov ecx, r13d (GetRenderNodeType)
    put({0x48, 0xB8});                                                  // movabs rax, hook
    const auto hook = reinterpret_cast<uint64_t>(hookFn);
    memcpy(c, &hook, 8);
    c += 8;
    put({0xFF, 0xD0});                                                  // call rax
    put({0x0F, 0x10, 0x44, 0x24, 0x20, 0x0F, 0x10, 0x4C, 0x24, 0x30});
    put({0x0F, 0x10, 0x54, 0x24, 0x40, 0x0F, 0x10, 0x5C, 0x24, 0x50});
    put({0x48, 0x83, 0xC4, 0x68, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59}); // add rsp,0x68; pop r9,r8,rdx,rcx
    put({0x48, 0xB8});                                                  // movabs rax, original
    memcpy(c, &original, 8);
    c += 8;
    put({0xFF, 0xE0});                                                  // jmp rax
    DWORD old;
    VirtualProtect(p, 4096, PAGE_EXECUTE_READ, &old);
    return p;
}

// Generates "wait for the render thread on main, then jump to original".
void* MakeFenceThunk(uintptr_t original, int reason)
{
    return MakeHookThunk(original, &FenceHook, reason);
}

void* MakeShadowFenceThunk(uintptr_t original, int site)
{
    return MakeHookThunk(original, &ShadowFenceHook, site);
}

// A shadow prep fence in front of a 6-byte virtual call sequence in CSystem::Update: the site becomes "call cave; nop",
// the cave jumps to a fence thunk, which runs `tail` (the replaced instructions, ending in a jmp through the vtable).
bool FenceVirtualCall(uintptr_t at, const uint8_t (&expect)[6], const uint8_t (&tail)[6], int fenceSite)
{
    auto* site = reinterpret_cast<uint8_t*>(at);
    if (memcmp(site, expect, sizeof(expect)) != 0)
        return false;
    auto* virt = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    memcpy(virt, tail, sizeof(tail));
    DWORD old;
    VirtualProtect(virt, 4096, PAGE_EXECUTE_READ, &old);
    void* thunk = MakeShadowFenceThunk(reinterpret_cast<uintptr_t>(virt), fenceSite);
    uint8_t* cave = nullptr;
    for (uintptr_t hint = (at & ~uintptr_t{0xFFFF}) + 0x4000000; hint < at + 0x40000000 && !cave; hint += 0x10000)
        cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!cave)
        return false;
    const auto target = reinterpret_cast<uint64_t>(thunk);
    cave[0] = 0x48; // movabs rax, thunk; jmp rax
    cave[1] = 0xB8;
    memcpy(cave + 2, &target, 8);
    cave[10] = 0xFF;
    cave[11] = 0xE0;
    VirtualProtect(cave, 4096, PAGE_EXECUTE_READ, &old);
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cave) - reinterpret_cast<intptr_t>(site + 5));
    VirtualProtect(site, sizeof(expect), PAGE_EXECUTE_READWRITE, &old);
    site[0] = 0xE8; // call cave; nop: the virtual call returns to the nop
    memcpy(site + 1, &rel, 4);
    site[5] = 0x90;
    VirtualProtect(site, sizeof(expect), old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(expect));
    return true;
}

// With the early barrier main runs on while shadow prep draws: shadow prep skins characters with their live poses
// (casters the main view did not draw) and its terrain sectors read the engine's pass state. CSystem::Update's AI update
// (0x365378E0: movaps xmm2,xmm6; call [rsi+0x20]) and entity system update (0x36537A61: mov rax,[rcx]; call
// [rax+0x10]; entity registration, animation) change both, so they wait for shadow prep.
bool FenceEntityUpdate()
{
    static const uint8_t aiExpect[6] = {0x0F, 0x28, 0xD6, 0xFF, 0x56, 0x20}, aiTail[6] = {0x0F, 0x28, 0xD6, 0xFF, 0x66, 0x20};
    static const uint8_t entExpect[6] = {0x48, 0x8B, 0x01, 0xFF, 0x50, 0x10}, entTail[6] = {0x48, 0x8B, 0x01, 0xFF, 0x60, 0x10};
    const bool ai = !GetEnvironmentVariableW(L"CRYMT_EARLYAIFENCE", nullptr, 0) || FenceVirtualCall(0x365378E0, aiExpect, aiTail, 3);
    return FenceVirtualCall(0x36537A61, entExpect, entTail, 1) && ai;
}

// Puts a fence in front of the function referenced by a vtable slot (an absolute address in .rdata).
void FenceVtableEntry(uintptr_t slotAddress, uintptr_t expected, int reason)
{
    auto* slot = reinterpret_cast<uintptr_t*>(slotAddress);
    if (*slot != expected)
        return;
    void* thunk = MakeFenceThunk(expected, reason);
    DWORD old;
    VirtualProtect(slot, 8, PAGE_READWRITE, &old);
    *slot = reinterpret_cast<uintptr_t>(thunk);
    VirtualProtect(slot, 8, old, &old);
}

void PatchVtableSlot(uintptr_t vtable, int slot, uintptr_t* original, const void* hook)
{
    auto* entry = reinterpret_cast<uintptr_t*>(vtable) + slot;
    if (original)
        *original = *entry;
    DWORD old;
    VirtualProtect(entry, 8, PAGE_READWRITE, &old);
    *entry = reinterpret_cast<uintptr_t>(hook);
    VirtualProtect(entry, 8, old, &old);
}

void PatchSkinRelease()
{
    auto* charVt = reinterpret_cast<uintptr_t*>(kCharInstanceVtable);
    auto* skinVt = reinterpret_cast<uintptr_t*>(kSkinInstanceVtable);
    if (charVt[kReleaseSlot] != kSkinRelease || skinVt[kReleaseSlot] != kSkinRelease || skinVt[kClearModelSlot] != 0x315257A0 ||
        charVt[kClearModelSlot] != 0x3151C320 ||
        charVt[kDeletingDtorSlot] != 0x31519060 || skinVt[kDeletingDtorSlot] != 0x315257B0)
    {
        SetupLog("character vtables differ from build 6156, not patched");
        return;
    }
    PatchVtableSlot(kCharInstanceVtable, kReleaseSlot, nullptr, reinterpret_cast<const void*>(&DeferredSkinRelease));
    PatchVtableSlot(kSkinInstanceVtable, kReleaseSlot, nullptr, reinterpret_cast<const void*>(&DeferredSkinRelease));
    PatchVtableSlot(kCharInstanceVtable, kDeletingDtorSlot, &g_charDeletingDtor, reinterpret_cast<const void*>(&DeferredCharDelete));
    PatchVtableSlot(kSkinInstanceVtable, kDeletingDtorSlot, &g_skinDeletingDtor, reinterpret_cast<const void*>(&DeferredSkinDelete));
    PatchVtableSlot(kSkinInstanceVtable, kClearModelSlot, &g_skinClearModel, reinterpret_cast<const void*>(&DeferredSkinClearModel));
    PatchVtableSlot(kCharInstanceVtable, kClearModelSlot, &g_charClearModel, reinterpret_cast<const void*>(&DeferredCharClearModel));
    PatchVtableSlot(kCharInstanceVtable, kSkeletonPoseSlot, &g_charGetPose, reinterpret_cast<const void*>(&HookGetPose));
    PatchVtableSlot(kSkinInstanceVtable, kSkeletonPoseSlot, &g_skinGetPose, reinterpret_cast<const void*>(&HookGetPose));
    SetupLog("character Release, deleting destructor and model clear patched");
}

// Stock CryPhysics bug (build 6156, not CryMT's): a triangle-list builder (CryPhysics+0x10D8xx) starts on a static
// pool (0x353C0C20) and, when it runs out, copies the items to a bigger heap block and moves their pointers by
// (new - old). The registers get the 64-bit difference, but the items' own pointers (+0x00, +0x08, +0x40..+0x50) get
// it sign-extended from 32 bits (movsxd r8, r11d). With the heap block more than 2 GB away from the pool, every item
// pointer is off by a multiple of 4 GB and the next walk of the list reads garbage: crashes at CryPhysics+0x10DD65
// (user 2026-11-10, island, read 0x58; a tester in the Editor on a voxel object, read -1). One byte makes it a
// 64-bit move (mov r8, r11).
void PatchPhysicsRelocation(uintptr_t base)
{
    static bool done;
    if (done || base != 0x35000000)
        return;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    static const unsigned char expect[] = {0x4C, 0x8B, 0xD8, 0x4D, 0x2B, 0xDA, 0x85, 0xFF, 0x0F, 0x8E, 0xB4, 0x00,
                                           0x00, 0x00, 0x4D, 0x63, 0xC3, 0x48, 0x8D, 0x50, 0x40};
    auto* site = reinterpret_cast<unsigned char*>(0x3510DE01);
    if (nt->FileHeader.TimeDateStamp != 0x47D6E2DF || nt->OptionalHeader.SizeOfImage != 0x451000 ||
        memcmp(site, expect, sizeof(expect)) != 0)
    {
        SetupLog("CryPhysics differs from build 6156, pointer relocation not patched");
        return;
    }
    DWORD old;
    VirtualProtect(site + 15, 1, PAGE_EXECUTE_READWRITE, &old);
    site[15] = 0x8B; // 4D 63 C3 movsxd r8, r11d -> 4D 8B C3 mov r8, r11
    VirtualProtect(site + 15, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site + 15, 1);
    done = true;
    SetupLog("CryPhysics pointer relocation made 64-bit");
}

// Particles: the flush builds vertices from containers (IParticleVertexCreator::SetVertices, 3D+0x84AE0, which
// runs CParticleContainer::UpdateParticles under the container's lock), while main destroys emitters and
// containers, e.g. dead emitters in CPartManager::Update (FUN_3007CFA0) at the start of RenderWorld. Both are
// _reference_target based: Release (slot 2) calls the scalar deleting destructor (slot 0), queued here like the
// character ones until the render thread is idle.
uintptr_t g_emitterDelete;
uintptr_t g_containerDelete;

extern "C" void* __fastcall DeferredEmitterDelete(void* self, uint64_t flags)
{
    if (DeferCharacterOpsNow())
    {
        g_pendingReleases.push_back({g_emitterDelete, self, flags});
        g_particleDeferred++;
        return self;
    }
    return reinterpret_cast<void*(__fastcall*)(void*, uint64_t)>(g_emitterDelete)(self, flags);
}

extern "C" void* __fastcall DeferredContainerDelete(void* self, uint64_t flags)
{
    if (DeferCharacterOpsNow())
    {
        g_pendingReleases.push_back({g_containerDelete, self, flags});
        g_particleDeferred++;
        return self;
    }
    return reinterpret_cast<void*(__fastcall*)(void*, uint64_t)>(g_containerDelete)(self, flags);
}

void PatchParticleDelete()
{
    if (reinterpret_cast<const uintptr_t*>(kEmitterVtable)[0] != kEmitterDeletingDtor ||
        reinterpret_cast<const uintptr_t*>(kContainerVtable)[0] != kContainerDeletingDtor)
    {
        SetupLog("particle vtables differ from build 6156, not patched");
        return;
    }
    PatchVtableSlot(kEmitterVtable, 0, &g_emitterDelete, reinterpret_cast<const void*>(&DeferredEmitterDelete));
    PatchVtableSlot(kContainerVtable, 0, &g_containerDelete, reinterpret_cast<const void*>(&DeferredContainerDelete));
    SetupLog("particle emitter and container destruction deferred");
}

// Engine locks held by main (fill mode): Cry3DEngine's imports of Enter/TryEnter/LeaveCriticalSection are
// counted for the main thread. Main waiting for the render thread while it holds one can deadlock, e.g. a
// particle container lock (container +0x110) that the flush takes in SetVertices -> UpdateParticles.
using CsFn = void(WINAPI*)(LPCRITICAL_SECTION);
using TryCsFn = BOOL(WINAPI*)(LPCRITICAL_SECTION);
// The particle system takes container locks in opposite orders on main (CPartManager::Update: parent, then the
// children, 3D+0x6C4F0) and in the flush (SetVertices -> UpdateParticles of a child, then of its parent at
// 3D+0x70DEA): with both running at once they deadlocked (watchdog). Main and the render thread therefore take
// one engine lock before their outermost Cry3DEngine critical section, so only one of them is inside the
// engine's locked regions at a time. Main never waits for the render thread inside them (counted below).
SRWLOCK g_engineLock = SRWLOCK_INIT;
thread_local int t_engineLocks;

bool EngineLockThread()
{
    const DWORD tid = GetCurrentThreadId();
    return tid == g_mainThread || tid == g_rtTid;
}

void WINAPI EngineEnterCs(LPCRITICAL_SECTION cs)
{
    const bool ours = EngineLockThread();
    if (ours && t_engineLocks++ == 0 && !TryAcquireSRWLockExclusive(&g_engineLock))
    {
        g_engineLockWaits++;
        AcquireSRWLockExclusive(&g_engineLock);
    }
    EnterCriticalSection(cs);
    if (ours && GetCurrentThreadId() == g_mainThread)
        g_mainEngineLocks++;
}

BOOL WINAPI EngineTryEnterCs(LPCRITICAL_SECTION cs)
{
    const bool ours = EngineLockThread();
    if (ours && t_engineLocks == 0 && !TryAcquireSRWLockExclusive(&g_engineLock))
        return FALSE;
    const BOOL got = TryEnterCriticalSection(cs);
    if (ours)
    {
        if (got)
        {
            t_engineLocks++;
            if (GetCurrentThreadId() == g_mainThread)
                g_mainEngineLocks++;
        }
        else if (t_engineLocks == 0)
            ReleaseSRWLockExclusive(&g_engineLock);
    }
    return got;
}

void WINAPI EngineLeaveCs(LPCRITICAL_SECTION cs)
{
    LeaveCriticalSection(cs);
    if (!EngineLockThread() || t_engineLocks == 0) // entered before the imports were patched
        return;
    if (GetCurrentThreadId() == g_mainThread && g_mainEngineLocks > 0)
        g_mainEngineLocks--;
    if (--t_engineLocks == 0)
        ReleaseSRWLockExclusive(&g_engineLock);
}

// Called by WaitIdle on main before it waits.
void NoteSyncUnderLock(int reason)
{
    if (g_mainEngineLocks <= 0)
        return;
    g_syncUnderLock++;
    for (int i = 0; i < 8; i++)
        if (!g_syncUnderLockCount[i] || g_syncUnderLockReason[i] == reason)
        {
            g_syncUnderLockReason[i] = reason;
            g_syncUnderLockCount[i]++;
            break;
        }
}

// WaitIdle on main inside an engine critical section: the flush may need another engine lock (particle
// vertices), so the shared lock is let go while main waits; main takes no locks meanwhile, so no new ordering.
// The engine's own critical section stays held: the flush needing that same one would still deadlock.
bool ReleaseEngineLockForWait()
{
    if (t_engineLocks == 0 || GetCurrentThreadId() != g_mainThread)
        return false;
    ReleaseSRWLockExclusive(&g_engineLock);
    return true;
}

void RetakeEngineLock()
{
    AcquireSRWLockExclusive(&g_engineLock);
}

// Rewrites a module's import address table entries; after load, when the loader has bound them.
int PatchImports(uintptr_t base, const char* dll, const char* const* names, const void* const* hooks, int count)
{
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int patched = 0;
    for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); dir.VirtualAddress && imp->Name; imp++)
    {
        if (_stricmp(reinterpret_cast<const char*>(base + imp->Name), dll) != 0 || !imp->OriginalFirstThunk) // no name table: the names are gone
            continue;
        auto* names_ = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->FirstThunk);
        for (; names_->u1.AddressOfData; names_++, iat++)
        {
            if (IMAGE_SNAP_BY_ORDINAL64(names_->u1.Ordinal))
                continue;
            const char* fn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names_->u1.AddressOfData)->Name;
            for (int i = 0; i < count; i++)
                if (strcmp(fn, names[i]) == 0)
                {
                    DWORD old;
                    VirtualProtect(&iat->u1.Function, 8, PAGE_READWRITE, &old);
                    iat->u1.Function = reinterpret_cast<ULONGLONG>(hooks[i]);
                    VirtualProtect(&iat->u1.Function, 8, old, &old);
                    patched++;
                }
        }
    }
    return patched;
}
} // namespace

// Export for D3DLayer.cpp.
int CryMTPatchImports(uintptr_t base, const char* dll, const char* const* names, const void* const* hooks, int count)
{
    return PatchImports(base, dll, names, hooks, count);
}

namespace
{
void TrackEngineLocks()
{
    static bool done;
    if (done)
        return;
    done = true;
    static const char* const names[] = {"EnterCriticalSection", "TryEnterCriticalSection", "LeaveCriticalSection"};
    static const void* const hooks[] = {reinterpret_cast<const void*>(&EngineEnterCs), reinterpret_cast<const void*>(&EngineTryEnterCs),
                                        reinterpret_cast<const void*>(&EngineLeaveCs)};
    char line[64];
    sprintf_s(line, "engine lock tracking: %d imports patched",
              PatchImports(reinterpret_cast<uintptr_t>(GetModuleHandleW(L"Cry3DEngine.dll")), "KERNEL32.dll", names, hooks, 3));
    SetupLog(line);
}

// RenderWorld's inner render (FUN_3010AAC0) zeroes 3D engine cvars around the pass for each flag bit it lacks;
// the flush reads some of them. The flags of the passes are counted here (fill mode) to see which apply.
using RenderInnerFn = void(__fastcall*)(void*, uint32_t, void*, void*, uint32_t, uint32_t);

extern "C" void __fastcall RenderInnerHook(void* self, uint32_t a, void* camera, void* d, uint32_t flags, uint32_t f)
{
    for (int i = 0; i < 8; i++)
        if (g_innerFlagCount[i] == 0 || g_innerFlagValue[i] == flags)
        {
            g_innerFlagValue[i] = flags;
            g_innerFlagCount[i]++;
            break;
        }
    // The main view passes all flags (0xFFFFFFFF, measured), so nothing is zeroed; secondary passes (0xC32 in
    // about 5% of frames) zero cvars the flush may read, so they wait for it.
    if (flags != 0xFFFFFFFFu && GetCurrentThreadId() == g_mainThread)
        WaitIdlePublic(431);
    reinterpret_cast<RenderInnerFn>(kRenderInnerFn)(self, a, camera, d, flags, f);
}

// GameSpy (the service ended in 2014): CryNetwork looks its names up (crysis.available.gamespy.com,
// crysis.master.gamespy.com, ...) with gethostbyname on the main thread while the engine starts; where the resolver lets
// such names time out each lookup took 10.2-10.4 s (measured here 2026-11-19; Sandbox X found it in its editor). A GameSpy
// name now gets the system's answer only if it comes within 1 s - a hosts-file or DNS redirect to a revival such as
// OpenSpy answers at once and is kept - else "no such host", and the name answers so at once for the rest of the run.
// Through WS2_32's export table (CryNetwork imports WSOCK32's ordinal 52, a forwarder to it). CRYMT_GAMESPY_DNS=0: off.
struct HostEntry // hostent (winsock.h), x64 layout
{
    char* name;
    char** aliases;
    short addrType, length;
    char** addrs;
};
using GetHostByNameFn = HostEntry*(WINAPI*)(const char*);
GetHostByNameFn g_realGetHostByName;
std::mutex g_gameSpyLock;
std::vector<std::string> g_gameSpyDead;

struct HostCopy
{
    std::string name;
    std::vector<std::string> aliases, addrs;
    short addrType = 0, length = 0;
    HostEntry entry{};
    std::vector<char*> aliasPtrs, addrPtrs;
    void From(const HostEntry* h)
    {
        name = h->name ? h->name : "";
        aliases.clear();
        addrs.clear();
        for (char** a = h->aliases; a && *a; a++)
            aliases.emplace_back(*a);
        for (char** a = h->addrs; a && *a; a++)
            addrs.emplace_back(*a, *a + h->length);
        addrType = h->addrType;
        length = h->length;
    }
    HostEntry* Build()
    {
        aliasPtrs.clear();
        addrPtrs.clear();
        for (auto& a : aliases)
            aliasPtrs.push_back(&a[0]);
        aliasPtrs.push_back(nullptr);
        for (auto& a : addrs)
            addrPtrs.push_back(&a[0]);
        addrPtrs.push_back(nullptr);
        entry = {&name[0], aliasPtrs.data(), addrType, length, addrPtrs.data()};
        return &entry;
    }
};

struct GameSpyLookup
{
    std::string name;
    HostCopy result;
    bool found = false;
    HANDLE done = nullptr;
    std::atomic<int> refs{2}; // the caller and the worker
    void Release()
    {
        if (refs.fetch_sub(1) == 1)
        {
            CloseHandle(done);
            delete this;
        }
    }
};

bool IsGameSpyName(const char* name)
{
    const size_t n = strlen(name);
    for (const char* domain : {"gamespy.com", "gamespy.net", "gamespyid.com"})
    {
        const size_t d = strlen(domain);
        if (n >= d && _stricmp(name + n - d, domain) == 0 && (n == d || name[n - d - 1] == '.'))
            return true;
    }
    return false;
}

DWORD WINAPI GameSpyLookupMain(void* param)
{
    auto* job = static_cast<GameSpyLookup*>(param);
    if (const HostEntry* h = g_realGetHostByName(job->name.c_str()))
    {
        job->result.From(h);
        job->found = true;
    }
    SetEvent(job->done);
    job->Release();
    return 0;
}

HostEntry* WINAPI HookGetHostByName(const char* name)
{
    if (!name || !IsGameSpyName(name))
        return g_realGetHostByName(name);
    {
        std::lock_guard<std::mutex> guard(g_gameSpyLock);
        for (const auto& dead : g_gameSpyDead)
            if (_stricmp(dead.c_str(), name) == 0)
            {
                SetLastError(11001); // WSAHOST_NOT_FOUND
                return nullptr;
            }
    }
    auto* job = new GameSpyLookup;
    job->name = name;
    job->done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE worker = job->done ? CreateThread(nullptr, 0, GameSpyLookupMain, job, 0, nullptr) : nullptr;
    if (!worker)
    {
        if (job->done)
            CloseHandle(job->done);
        delete job;
        return g_realGetHostByName(name);
    }
    CloseHandle(worker);
    const ULONGLONG start = GetTickCount64();
    const bool answered = WaitForSingleObject(job->done, 1000) == WAIT_OBJECT_0;
    HostEntry* result = nullptr;
    if (answered && job->found)
    {
        static thread_local HostCopy* mine = nullptr; // gethostbyname's result lives until the thread's next call
        if (!mine)
            mine = new HostCopy;
        *mine = job->result;
        result = mine->Build();
    }
    else
    {
        std::lock_guard<std::mutex> guard(g_gameSpyLock);
        g_gameSpyDead.emplace_back(name);
    }
    FocusLog("frame %llu: GameSpy name %s: %s after %llu ms", static_cast<unsigned long long>(g_frame), name,
             result ? "the system's answer" : answered ? "no such host" : "no answer within 1 s, taken as no such host",
             static_cast<unsigned long long>(GetTickCount64() - start));
    job->Release();
    if (!result)
        SetLastError(11001); // WSAHOST_NOT_FOUND
    return result;
}

// CryNetwork's import of WSOCK32's ordinal 52 (gethostbyname) through HookGetHostByName: at its load and again at the first
// frame where the slot does not hold the hook (a patch of WS2_32's export table at its load came too late: CryNetwork's
// imports were bound already, the connect test still waited 10 s). The number of slots now hooked.
int HookGameSpyLookups(uintptr_t cryNetwork)
{
    wchar_t v[8] = {};
    if (!cryNetwork || (GetEnvironmentVariableW(L"CRYMT_GAMESPY_DNS", v, 8) && wcscmp(v, L"0") == 0))
        return 0;
    if (!g_realGetHostByName)
        if (HMODULE ws2 = GetModuleHandleW(L"ws2_32.dll"))
            g_realGetHostByName = reinterpret_cast<GetHostByNameFn>(GetProcAddress(ws2, "gethostbyname"));
    if (!g_realGetHostByName)
        return 0;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(cryNetwork + reinterpret_cast<IMAGE_DOS_HEADER*>(cryNetwork)->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int hooked = 0;
    for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(cryNetwork + dir.VirtualAddress); dir.VirtualAddress && imp->Name; imp++)
    {
        if (_stricmp(reinterpret_cast<const char*>(cryNetwork + imp->Name), "WSOCK32.dll") != 0 || !imp->OriginalFirstThunk)
            continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(cryNetwork + imp->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(cryNetwork + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++)
        {
            if (!IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal) || IMAGE_ORDINAL64(names->u1.Ordinal) != 52)
                continue;
            if (iat->u1.Function != reinterpret_cast<ULONGLONG>(&HookGetHostByName))
            {
                g_gameSpySlotWrites++;
                DWORD old;
                VirtualProtect(&iat->u1.Function, 8, PAGE_READWRITE, &old);
                iat->u1.Function = reinterpret_cast<ULONGLONG>(&HookGetHostByName);
                VirtualProtect(&iat->u1.Function, 8, old, &old);
            }
            hooked++;
        }
    }
    return hooked;
}

} // namespace
