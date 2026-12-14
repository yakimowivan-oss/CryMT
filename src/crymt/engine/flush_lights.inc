// CryMT engine layer: per-flush copies of lights, shadow frustums and character pose carry-back (included by CryMT.cpp).

void CaptureRtPoses();

// Fill mode: the flush works on copies of the level-1 lights and their shadow frustums, so main can rebuild the
// 3D engine's per-frame light array (C3DEngine+0x760, CDLight by value) and its frustums (InitShadowFrustums)
// for the next frame while the flush still draws this one. Measured during preprocess: during preprocess
// and shadow prep the renderer writes many frustum bytes (matrices 0x00..0x7F, update masks at +0x86, +0xC8),
// afterwards only frustum +0xC0 and light scissor shorts (+0x6E/+0x72/+0x76). So the bytes the flush changed are
// carried back to the originals: before main is released for P (main is held), at the end of the flush for the
// frustums (S), while the lights' S changes are per-frame scratch and dropped.
struct FlushCopy
{
    uint8_t* orig;
    uint8_t* copy;
    uint8_t* base; // copy contents at the start of the current phase
    size_t bytes;
};
std::vector<FlushCopy> g_flushCopies;
bool g_casterCopy = true; // CRYMT_CASTERCOPY=0: the frustum copies share the engine's caster lists (as before)
uint64_t g_castersCopied;
uint8_t* g_flushMem;
size_t g_flushUsed;
constexpr size_t kFlushMemBytes = 4u << 20;

uint8_t* FlushAlloc(size_t bytes)
{
    bytes = (bytes + 15) & ~size_t{15};
    if (!g_flushMem)
        g_flushMem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kFlushMemBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!g_flushMem || g_flushUsed + bytes > kFlushMemBytes)
        return nullptr;
    uint8_t* p = g_flushMem + g_flushUsed;
    g_flushUsed += bytes;
    return p;
}

uint8_t* FlushCopyOf(uint8_t* orig, size_t bytes)
{
    uint8_t* copy = FlushAlloc(bytes);
    uint8_t* base = FlushAlloc(bytes);
    if (!copy || !base)
        return nullptr;
    memcpy(copy, orig, bytes);
    memcpy(base, orig, bytes);
    g_flushCopies.push_back({orig, copy, base, bytes});
    return copy;
}

// CRYMT_FRUSTUMLOG=1 (diagnosis 2026-11-21, the single-frame sun shadow dropouts): the level-1 lights with shadow
// frustums as the flush uses them (the copies in fill mode), at flush start (phase 0) and end (1), every flush, to
// logs\mt\frustum_log.bin. Record: 'FRL1', g_frame, g_rtFrameSeq (uint32 each), phase, light index, frustum mask, 0,
// the light (0x258 bytes), then each present frustum (0x388 bytes).
bool g_frustumLogOn;
FILE* g_frustumLog;

void FrustumLogWrite(int phase)
{
    if (!g_frustumLogOn)
        return;
    if (!g_frustumLog)
    {
        if (fopen_s(&g_frustumLog, CryMTLog("frustum_log.bin").c_str(), "wb") != 0 || !g_frustumLog)
        {
            g_frustumLogOn = false;
            return;
        }
        setvbuf(g_frustumLog, nullptr, _IOFBF, 1 << 20);
    }
    auto* list = reinterpret_cast<uint8_t*>(g_renderer) + (1 + 0xF4) * 16;
    auto** lights = *reinterpret_cast<uint8_t***>(list);
    const int count = *reinterpret_cast<const int*>(list + 8);
    for (int i = 0; i < count && i < 16 && lights; i++)
    {
        uint8_t* light = lights[i];
        auto** frustums = light ? *reinterpret_cast<uint8_t***>(light + 0x1F0) : nullptr;
        if (!frustums)
            continue;
        uint8_t mask = 0;
        for (int k = 0; k < 8; k++)
            if (frustums[k])
                mask |= static_cast<uint8_t>(1 << k);
        if (!mask)
            continue;
        const uint32_t head[3] = {0x314C5246u, static_cast<uint32_t>(g_frame), static_cast<uint32_t>(g_rtFrameSeq)};
        const uint8_t tag[4] = {static_cast<uint8_t>(phase), static_cast<uint8_t>(i), mask, 0};
        fwrite(head, 4, 3, g_frustumLog);
        fwrite(tag, 1, 4, g_frustumLog);
        fwrite(light, 1, kLightBytes, g_frustumLog);
        for (int k = 0; k < 8; k++)
            if (frustums[k])
                fwrite(frustums[k], 1, kFrustumBytes, g_frustumLog);
    }
    static uint32_t records;
    if ((++records & 255) == 0)
        fflush(g_frustumLog);
}

// Flush start, render thread, main held.
void FlushLightsBegin()
{
    struct LogAtEnd
    {
        ~LogAtEnd() { FrustumLogWrite(0); }
    } logAtEnd; // after the copies are in the list
    g_flushCopies.clear();
    g_flushUsed = 0;
    if (!g_fillOn)
        return;
    if (const auto* engine3d = *reinterpret_cast<const uint8_t* const*>(k3DEngineGlobal))
        g_flushOceanFlags = engine3d[kOceanRenderFlags];
    auto* list = reinterpret_cast<uint8_t*>(g_renderer) + (1 + 0xF4) * 16;
    auto** lights = *reinterpret_cast<uint8_t***>(list);
    const int count = *reinterpret_cast<const int*>(list + 8);
    for (int i = 0; i < count && lights; i++)
    {
        uint8_t* light = lights[i];
        if (!light)
            continue;
        uint8_t* lightCopy = FlushCopyOf(light, kLightBytes);
        if (!lightCopy)
            return;
        auto** frustums = *reinterpret_cast<uint8_t***>(light + 0x1F0);
        if (frustums)
        {
            auto** array = reinterpret_cast<uint8_t**>(FlushAlloc(8 * sizeof(void*)));
            if (!array)
                return;
            for (int k = 0; k < 8; k++)
            {
                array[k] = frustums[k] ? FlushCopyOf(frustums[k], kFrustumBytes) : nullptr;
                // The frustum's casters (+0x110: a pointer to a PodArray the 3D engine owns, data / count / capacity) were
                // shared with the original, which main's next UpdateLightSources (start of RenderScene) clears and refills
                // in place while this flush still uses the list: walls and roofs fell out of the sun's shadow for single
                // frames (2026-11-21, Beach with every frame streamed: 10-60 pops in 50 s with the fill window, ~12 in
                // 12 s in a room with the early release; none with this copy). The copy gets its own list for the flush.
                // CRYMT_CASTERCOPY=0: shared (A/B).
                if (array[k] && g_casterCopy)
                    if (const auto* casters = *reinterpret_cast<const uint8_t* const*>(array[k] + kFrustumCasters))
                    {
                        const auto* data = *reinterpret_cast<const uint64_t* const*>(casters);
                        const int n = *reinterpret_cast<const int*>(casters + 8);
                        if (n >= 0 && n <= 65536 && (data || n == 0))
                            if (uint8_t* own = FlushAlloc(16 + static_cast<size_t>(n) * 8))
                            {
                                if (n)
                                    memcpy(own + 16, data, static_cast<size_t>(n) * 8);
                                *reinterpret_cast<uint8_t**>(own) = n ? own + 16 : nullptr;
                                *reinterpret_cast<int*>(own + 8) = n;
                                *reinterpret_cast<int*>(own + 12) = n;
                                *reinterpret_cast<uint8_t**>(array[k] + kFrustumCasters) = own;
                                // the base too, so CarryBack never takes this pointer to the original
                                *reinterpret_cast<uint8_t**>(g_flushCopies.back().base + kFrustumCasters) = own;
                                g_castersCopied++;
                            }
                    }
            }
            *reinterpret_cast<uint8_t***>(lightCopy + 0x1F0) = array;
        }
        lights[i] = lightCopy;
        g_flushLightsCopied++;
    }
}

// A byte the flush changed is carried back only if main has not written it since the copy (orig still equals base):
// in the original order the flush's write came first and main's write for the next frame after it, so main's value
// wins. The end-of-flush carry-back runs while main may already build the next frame in the fill window (2026-11-21:
// suspected of the single-frame sun shadow dropouts). CRYMT_CARRYWIN=old: the flush's value always (A/B).
bool g_carryMainWins = true;
uint64_t g_carryConflicts, g_carryConflictCalls, g_carryMainTouched, g_carryCalls;
uint32_t g_carryConflictAt[kFrustumBytes];

void CarryBack(bool frustumsOnly)
{
    bool conflict = false;
    int firstAt = -1;
    for (FlushCopy& c : g_flushCopies)
    {
        if (frustumsOnly && c.bytes != kFrustumBytes)
            continue;
        bool touched = false;
        for (size_t b = 0; b < c.bytes; b++)
        {
            const bool mainWrote = c.orig[b] != c.base[b];
            touched |= mainWrote;
            if (c.copy[b] == c.base[b] || (c.bytes == kLightBytes && b >= 0x1F0 && b < 0x1F8))
                continue;
            if (mainWrote)
            {
                g_carryConflicts++;
                if (c.bytes == kFrustumBytes)
                    g_carryConflictAt[b]++;
                if (!conflict)
                    firstAt = static_cast<int>(c.bytes == kFrustumBytes ? b : 0x1000 + b);
                conflict = true;
                if (g_carryMainWins)
                    continue;
            }
            c.orig[b] = c.copy[b];
        }
        if (touched && c.bytes == kFrustumBytes)
            g_carryMainTouched++;
        memcpy(c.base, c.copy, c.bytes);
    }
    g_carryCalls++;
    if (conflict && ++g_carryConflictCalls <= 40)
        FocusLog("frame %llu: carry-back (%s) met main's write for the next frame, first at %s +0x%X; %s",
                 static_cast<unsigned long long>(g_frame), frustumsOnly ? "end of flush" : "end of P", firstAt >= 0x1000 ? "light" : "frustum",
                 firstAt & 0xFFF, g_carryMainWins ? "main's value kept" : "overwritten (CRYMT_CARRYWIN=old)");
}

void WriteCarryStats(FILE* f)
{
    fprintf(f, "fill carry-back: calls=%llu with a conflict=%llu conflicting bytes=%llu frustums main had touched=%llu (%s); frustum offsets:",
            static_cast<unsigned long long>(g_carryCalls), static_cast<unsigned long long>(g_carryConflictCalls),
            static_cast<unsigned long long>(g_carryConflicts), static_cast<unsigned long long>(g_carryMainTouched),
            g_carryMainWins ? "main wins" : "flush wins");
    for (size_t b = 0; b < kFrustumBytes; b++)
        if (g_carryConflictAt[b])
            fprintf(f, " %zx x%u", b, g_carryConflictAt[b]);
    fprintf(f, "\n");
    fprintf(f, "fill shadow casters: frustum caster lists copied for the flush=%llu (%s)\n", static_cast<unsigned long long>(g_castersCopied),
            g_casterCopy ? "on" : "off, CRYMT_CASTERCOPY=0");
}

void SignalEngineCallbacksDone()
{
    CarryBack(false);
    CaptureRtPoses();
    g_preSignals++;
    g_preDoneTime = Now();
    if (!g_rtEarly)
        MarkShadowDone(g_rtFrameSeq);
    g_preDoneSeq.store(g_rtFrameSeq, std::memory_order_release);
}

extern "C" uintptr_t PrePop(uint64_t r13)
{
    auto* s = static_cast<PreStack*>(TlsGetValue(g_preTls));
    const uintptr_t ret = s->ret[--s->depth];
    if (s->depth == 0 && GetCurrentThreadId() == g_rtTid && g_rtDepth == 0)
    {
        g_phaseTicks[1] += Now() - g_phaseMark;
        // Shadow prep only calls back into the engine for terrain sectors; with the terrain calls of the
        // next frame's C3DEngine::Update fenced, main may continue as soon as preprocess is done.
        const bool shadowsSkipped = *reinterpret_cast<const int*>(kShadowPrepGlobal) == 0 || (r13 & 8) != 0;
        if (shadowsSkipped || g_rtEarly)
            SignalEngineCallbacksDone();
        if (shadowsSkipped)
            MarkShadowDone(g_rtFrameSeq);
    }
    return ret;
}

extern "C" void ShadowPush(uintptr_t ret)
{
    auto* s = static_cast<PreStack*>(TlsGetValue(g_shadowTls));
    if (!s)
    {
        s = static_cast<PreStack*>(calloc(1, sizeof(PreStack)));
        TlsSetValue(g_shadowTls, s);
    }
    if (s->depth == 0 && GetCurrentThreadId() == g_rtTid && g_rtDepth == 0)
        g_phaseMark = Now();
    s->ret[s->depth++] = ret;
}

extern "C" uintptr_t ShadowPop()
{
    auto* s = static_cast<PreStack*>(TlsGetValue(g_shadowTls));
    const uintptr_t ret = s->ret[--s->depth];
    if (s->depth == 0 && GetCurrentThreadId() == g_rtTid && g_rtDepth == 0)
        g_phaseTicks[2] += Now() - g_phaseMark;
    if (s->depth == 0 && GetCurrentThreadId() == g_rtTid && g_rtDepth == 0 && !g_rtEarly)
        SignalEngineCallbacksDone();
    else if (s->depth == 0 && GetCurrentThreadId() == g_rtTid && g_rtDepth == 0)
    {
        CarryBack(true); // the frustum bytes shadow prep wrote, before main's next pass computes its own
        MarkShadowDone(g_rtFrameSeq);
    }
    return ret;
}

extern "C" void ShadowThunk();
asm(R"(
.intel_syntax noprefix
.text
.globl ShadowThunk
ShadowThunk:
    push rcx
    push rdx
    push r8
    push r9
    sub rsp, 0x68
    movups [rsp+0x20], xmm0
    movups [rsp+0x30], xmm1
    movups [rsp+0x40], xmm2
    movups [rsp+0x50], xmm3
    mov rcx, [rsp+0x88]
    call ShadowPush
    movups xmm0, [rsp+0x20]
    movups xmm1, [rsp+0x30]
    movups xmm2, [rsp+0x40]
    movups xmm3, [rsp+0x50]
    add rsp, 0x68
    pop r9
    pop r8
    pop rdx
    pop rcx
    lea rax, [rip+ShadowPost]
    mov [rsp], rax
    movabs rax, 0x380BEE30
    jmp rax
ShadowPost:
    sub rsp, 0x40
    mov [rsp+0x20], rax
    movups [rsp+0x28], xmm0
    call ShadowPop
    mov r11, rax
    mov rax, [rsp+0x20]
    movups xmm0, [rsp+0x28]
    add rsp, 0x40
    jmp r11
.att_syntax prefix
)");

// Same return-address swap for C3DEngine::RenderScene (vtable slot 0x5B8/8). With CRYMT_SCENESYNC the
// main thread waits for the render thread as soon as RenderScene returns.
DWORD g_sceneTls = TLS_OUT_OF_INDEXES;
bool g_sceneSync;
void WaitIdlePublic(int reason);

// End-of-RenderScene garbage collection frees data the in-flight flush still draws. The calls are
// recorded and run on main at the start of the next RenderScene, after the render thread is idle.
void* g_pendingTerrain;
void* g_pendingTmpPool;
bool g_pendingTmpPoolAll;
uint64_t g_gcDeferred, g_gcDropped;

// The renderer draws characters through CRenderObject::m_pCharInstance (ISkinnable) without holding a
// reference. Releases made by main while a flush is in flight are queued until the render thread is idle.
// Character operations that can destroy data the flush still skins are queued in order:
// Release (slot 1), the scalar deleting destructor (slot 54) and CSkinInstance slot 30, which clears
// the model pointer at +0xE8 that GetSkeletonPose reads.
constexpr int kReleaseSlot = 1;
constexpr int kClearModelSlot = 30;
constexpr int kDeletingDtorSlot = 54;
uintptr_t g_charDeletingDtor;
uintptr_t g_skinDeletingDtor;
uintptr_t g_skinClearModel;
struct PendingOp
{
    uintptr_t fn;
    void* self;
    uint64_t arg;
};
std::vector<PendingOp> g_pendingReleases;
uint64_t g_releaseDeferred;

// Early barrier: characters only shadow prep draws (casters the main view did not draw) are skinned after main is
// released, so their poses cannot be read live. The render thread lists them (g_rtShadowSkins, render thread only while
// a flush runs); main takes their poses with the frame's others before the next flush is queued (CaptureShadowSkins),
// and forgets a character when it is destroyed or loses its model (main, render thread idle). The frame a character
// first appears only in shadows its shadow is skipped (HookGetPose returns no bones).
struct ShadowSkin
{
    void* skin;
    int lod;
    uint64_t seen; // world frame of the last miss
};
std::vector<ShadowSkin> g_rtShadowSkins;     // misses of the current flush (render thread)
uint64_t g_missFrames, g_missLastSeq;           // flushes with at least one early-mode late miss
struct RecentMiss
{
    uint64_t frame;
    uintptr_t vtable;
    int lod;
};
RecentMiss g_recentMisses[16];
uint64_t g_recentMissCount;
std::vector<ShadowSkin> g_shadowSkins;       // known shadow-only characters (main)
uint64_t g_shadowSkinCaptures, g_shadowSkinSkips, g_shadowSkinForgotten;

extern uint64_t g_casterCharPoses, g_casterCharSeen, g_casterAttachments, g_casterNodes;
extern ptrdiff_t g_charManagerOffset;
uintptr_t RenderProxyNodeVtable();

void PrintShadowSkins(FILE* f)
{
    fprintf(f, "early barrier poses: entity casters %llu (node vtable %llx), their characters seen %llu, taken on main %llu "
               "(attachments %llu, manager at +0x%llx); late misses answered with no bones %llu; listed misses taken later %llu, "
               "known %zu, forgotten %llu\n",
            static_cast<unsigned long long>(g_casterNodes), static_cast<unsigned long long>(RenderProxyNodeVtable()),
            static_cast<unsigned long long>(g_casterCharSeen), static_cast<unsigned long long>(g_casterCharPoses),
            static_cast<unsigned long long>(g_casterAttachments), static_cast<unsigned long long>(g_charManagerOffset),
            static_cast<unsigned long long>(g_shadowSkinSkips), static_cast<unsigned long long>(g_shadowSkinCaptures), g_shadowSkins.size(),
            static_cast<unsigned long long>(g_shadowSkinForgotten));
    fprintf(f, "  flushes with misses %llu; last misses (frame, skin vtable, lod):", static_cast<unsigned long long>(g_missFrames));
    for (uint64_t i = g_recentMissCount > 16 ? g_recentMissCount - 16 : 0; i < g_recentMissCount; i++)
        fprintf(f, " %llu/%llx/%d", static_cast<unsigned long long>(g_recentMisses[i % 16].frame),
                static_cast<unsigned long long>(g_recentMisses[i % 16].vtable), g_recentMisses[i % 16].lod);
    fprintf(f, "\n");
}

void ForgetPrevPose(void* skin);
void ForgetShadowSkin(void* skin)
{
    ForgetPrevPose(skin);
    for (auto* list : {&g_shadowSkins, &g_rtShadowSkins})
        for (size_t i = 0; i < list->size();)
            if ((*list)[i].skin == skin)
            {
                (*list)[i] = list->back();
                list->pop_back();
                g_shadowSkinForgotten++;
            }
            else
                i++;
}

bool DeferCharacterOpsNow()
{
    return g_mode == 2 && g_async && GetCurrentThreadId() == g_mainThread;
}

extern "C" void __fastcall DeferredSkinRelease(void* self)
{
    if (DeferCharacterOpsNow())
    {
        g_pendingReleases.push_back({kSkinRelease, self, 0});
        g_releaseDeferred++;
        return;
    }
    reinterpret_cast<void(__fastcall*)(void*)>(kSkinRelease)(self);
}

extern "C" void* __fastcall DeferredCharDelete(void* self, uint64_t flags)
{
    if (DeferCharacterOpsNow())
    {
        g_pendingReleases.push_back({g_charDeletingDtor, self, flags});
        g_releaseDeferred++;
        return self;
    }
    ForgetShadowSkin(self);
    return reinterpret_cast<void*(__fastcall*)(void*, uint64_t)>(g_charDeletingDtor)(self, flags);
}

extern "C" void* __fastcall DeferredSkinDelete(void* self, uint64_t flags)
{
    if (DeferCharacterOpsNow())
    {
        g_pendingReleases.push_back({g_skinDeletingDtor, self, flags});
        g_releaseDeferred++;
        return self;
    }
    ForgetShadowSkin(self);
    return reinterpret_cast<void*(__fastcall*)(void*, uint64_t)>(g_skinDeletingDtor)(self, flags);
}

uintptr_t g_charClearModel;

// Render-thread frame time (CryEngine 3/5 keep one per render frame). Main advances CTimer at the start
// of the next frame (UpdateOnFrameStart, slot 1) while the flush still runs, so time-dependent shaders
// such as vegetation bending got the next frame's time. Getters called from the render thread return
// values captured when the frame was queued. Slot order matches ITimer.h of the Mod SDK.
uintptr_t g_timerOrig[13];
void* g_timer;
float g_tCurr[2], g_tFrame[2], g_tReal, g_tScale, g_tRate;
int64_t g_tStart[2];
bool g_timerSnap;
