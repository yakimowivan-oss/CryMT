// CryMT engine layer: render thread loop, proxy marshaling, mirror calls, overlay and HookEndEf3D (included by CryMT.cpp).

namespace
{
constexpr uintptr_t kHandled = 1;

void ExecuteCommand(Command& c)
{
    if (_mm_getcsr() != c.mxcsr)
        _mm_setcsr(c.mxcsr);
    const int64_t start = Now();
    const uint8_t* renderer = reinterpret_cast<const uint8_t*>(c.regs.rcx);
    // The HUD (queued Scaleform draws) starts: the D3D12 back end's SMAA runs on the frame before it (once a frame there).
    {
        static bool lastWasSf;
        const bool sf = c.slot == kSfDrawTriList || c.slot == kSfDrawLineStrip || c.slot == kSfDrawGlyphClear;
        if (sf && !lastWasSf)
        {
            D3DLayerPassName("CryMT HUD");
            CamTraceArm(); // the editor's game mode: the camera trace 3 s later
        }
        lastWasSf = sf;
    }
    if (c.slot == kEndEf3DSlot)
    {
        if (g_levelWatch)
            LevelWatchArm(g_threadLevel);
        g_rtFrameSeq = c.count;
        g_rtEarly = !g_shadowBarrier && c.count > g_warmupFrames + 1;
        memcpy(g_fake + kViewportOffset, renderer + kViewportOffset, 16);
        memcpy(g_fake + kCameraOffset, renderer + kCameraOffset, kCameraBytes);
        memcpy(g_snapMv, **reinterpret_cast<float* const* const*>(renderer + kModelViewStackOffset), 64);
        memcpy(g_snapProj, **reinterpret_cast<float* const* const*>(renderer + kProjStackOffset), 64);
        using QueryFn = uint64_t(__fastcall*)(const void*, uint64_t, uint64_t);
        for (int q = 0; q < 4; q++)
            g_querySnap[q] = reinterpret_cast<QueryFn>(g_orig[kEfQuery])(renderer, kSnapQueries[q], 0);
        g_snapSeq.store(c.count, std::memory_order_release);
    }
    if (c.kind == Kind::DrawDynVB)
    {
        using GetDynFn = void*(__fastcall*)(void*, int, int*, int);
        int offs = 0;
        void* dst = reinterpret_cast<GetDynFn>(g_orig[kGetDynVBPtr])(reinterpret_cast<void*>(c.regs.rcx), c.count, &offs, 0);
        if (dst)
            memcpy(dst, c.payload, c.count * kDynVertexSize);
    }
    if (c.kind == Kind::ProxyGet)
    {
        auto* p = static_cast<ProxyObj*>(const_cast<void*>(c.payload));
        p->real = reinterpret_cast<GetObjectRealFn>(g_realGetObject)(reinterpret_cast<void*>(c.regs.rcx), 1, 0xFFFFFFFFu, 0);
        g_rtBusyTicks.fetch_add(Now() - start, std::memory_order_relaxed);
        return;
    }
    if (c.kind == Kind::ProxyCall)
    {
        auto* s = static_cast<const ProxySnap*>(c.payload);
        ApplyProxyImage(s->proxy, s->obj, s->hasEntries, s->entries, s->hasObjData, s->objData);
        if (!s->proxy->real)
            return;
        uint64_t& objArg = s->objReg < 4 ? (&c.regs.rcx)[s->objReg] : c.stack[s->objReg - 4];
        objArg = reinterpret_cast<uint64_t>(s->proxy->real);
    }
    else if (c.kind == Kind::Call && g_proxies && c.slot < static_cast<uint32_t>(kAuxBase))
        TranslateQueued(&c.regs.rdx, 3, c.stack, ProxyStackArgs(c.slot));
    if (c.slot == kEndEf3DSlot)
    {
        if (g_threadLevel && GetCurrentThreadId() == g_rtTid)
            SetThreadRenderLevel(0); // the flush runs as if inside main's RenderScene
        GpuFrameBegin(c.regs.rcx, c.count);
        g_topFlushSerial++;
        // A new top-level flush: the jitter's suspension (since the last hand-over) ends here too, not only at the next
        // frame's level-0 camera. That one can run on main (a sync point, the fill window off, the editor's own camera),
        // where DlssCamera does not see it, and its frame then had no hand-over at all: drawn without CryMT's GI and
        // anti-aliasing between frames with them (Sandbox X's game mode, 2026-11-21: ~3 % of frames, the user's flicker;
        // with CRYMT_FILL=0 every frame). In the game with the fill window that camera has come before: nothing changes.
        if (g_dlssOn && g_jitterSuspended)
        {
            g_jitterSuspended = false;
            g_flushUnsuspends++;
        }
        g_inTopFlush = true;
        FlushLightsBegin();
        g_flushStartTick = Now();
        g_phaseFrames++;
    }
    else if (c.slot == kEndFrame)
        GpuMark(kGpuEndFrame << 28);
    ReplayCall(c.target, &c.regs, c.stack);
    if (c.slot == kAddParticles)
    {
        const auto* gs = reinterpret_cast<const ParticleGs*>(c.stack[2]);
        g_particleGsChecks++;
        if (gs->value != gs->expect)
            g_particleGsMismatch++;
    }
    if (g_occlusionReadMethod >= 0 && c.slot == static_cast<uint32_t>(kMethodReasonBase + g_occlusionReadMethod) && c.payload)
        static_cast<std::atomic<uint8_t>*>(const_cast<void*>(c.payload))->store(static_cast<uint8_t>(c.regs.rax), std::memory_order_relaxed);
    if (c.slot == kDownloadToVideoMemory && c.payload)
    {
        g_texUpdateChecks++;
        if (static_cast<int>(c.regs.rax) != *static_cast<const int*>(c.payload))
            g_texUpdateMismatch++;
    }
    if (c.slot == kPushFogContrib && c.payload)
    {
        g_fogChecks++;
        if (static_cast<uint16_t>(c.regs.rax) != *static_cast<const uint32_t*>(c.payload))
            g_fogMismatch++;
    }
    if (c.slot == kAddDLight && c.payload)
    {
        g_lightIdChecks++;
        if (*reinterpret_cast<const int*>(c.regs.rdx) != *static_cast<const int*>(c.payload))
            g_lightIdMismatch++;
    }
    if ((c.slot == kSetCamera || c.slot == kSetViewport) && c.payload)
    {
        g_mirrorChecks++;
        if (!MirrorMatches(renderer, *static_cast<const MirrorExpect*>(c.payload), c.slot == kSetViewport))
            g_mirrorMismatch++;
    }
    if (c.slot == kEndEf3DSlot)
    {
        g_inTopFlush = false;
        DlssFlushEnd(reinterpret_cast<uintptr_t>(renderer));
        if (g_threadLevel && GetCurrentThreadId() == g_rtTid)
            SetThreadRenderLevel(-1);
        GpuMark(kGpuAfterFlush << 28);
        FrustumLogWrite(1);
        CarryBack(true);
        JitterCheckFlushEnd();
    }
    else if (c.slot == kEndFrame)
        GpuFrameEnd();
    const int64_t end = Now();
    if (c.slot == kAddParticles)
        CryMTParticleNoteAddCall(end - start);
    g_rtBusyTicks.fetch_add(end - start, std::memory_order_relaxed);
    if (c.slot == kBeginFrame || c.slot == kEndFrame)
    {
        // The snapshot is kept across frame boundaries; check that they leave the view state alone.
        g_boundaryChecks++;
        const uint64_t before = g_boundaryMismatch;
        const bool vp = memcmp(g_fake + kViewportOffset, renderer + kViewportOffset, 16) != 0;
        const bool cam = memcmp(g_fake + kCameraOffset, renderer + kCameraOffset, 0x80) != 0;
        const bool mv = memcmp(g_snapMv, **reinterpret_cast<float* const* const*>(renderer + kModelViewStackOffset), 64) != 0;
        const bool pr = memcmp(g_snapProj, **reinterpret_cast<float* const* const*>(renderer + kProjStackOffset), 64) != 0;
        if (c.slot == kBeginFrame)
        {
            g_bfChanged[0] += vp;
            g_bfChanged[1] += cam;
            g_bfChanged[2] += mv;
            g_bfChanged[3] += pr;
        }
        if (vp || cam || mv || pr)
            g_boundaryMismatch++;
        if (c.slot == kEndFrame && g_boundaryMismatch != before)
            g_endFrameMismatch++;
    }
    if (c.slot == kEndEf3DSlot)
    {
        g_rtEndEfTicks.fetch_add(end - start, std::memory_order_relaxed);
        g_rtFlush[c.count % kMaxDetail] = static_cast<float>((end - start) * g_qpcToMs);
        const bool signalled = g_preDoneSeq.load(std::memory_order_relaxed) == c.count;
        g_rtPre[c.count % kMaxDetail] = static_cast<float>(((signalled ? g_preDoneTime : end) - start) * g_qpcToMs);
        static uint64_t lastPhase[4];
        const uint64_t phase[4] = {g_phaseTicks[0], g_phaseTicks[1], g_phaseTicks[2], g_shadowDrawTicks};
        for (int k = 0; k < 4; k++)
        {
            g_rtPhase[k][c.count % kMaxDetail] = static_cast<float>((phase[k] - lastPhase[k]) * g_qpcToMs);
            lastPhase[k] = phase[k];
        }
        // The snapshot stands in for the state main would see after the flush; count frames where
        // the flush left a different view state behind.
        g_snapChecks++;
        if (memcmp(g_fake + kViewportOffset, renderer + kViewportOffset, 16) != 0 ||
            memcmp(g_snapMv, **reinterpret_cast<float* const* const*>(renderer + kModelViewStackOffset), 64) != 0 ||
            memcmp(g_snapProj, **reinterpret_cast<float* const* const*>(renderer + kProjStackOffset), 64) != 0)
            g_snapMismatch++;
        using QueryFn = uint64_t(__fastcall*)(const void*, uint64_t, uint64_t);
        for (int q = 0; q < 4; q++)
            if (reinterpret_cast<QueryFn>(g_orig[kEfQuery])(renderer, kSnapQueries[q], 0) != g_querySnap[q])
                g_queryMismatch++;
    }
}

DWORD WINAPI RenderThreadMain(void*)
{
    CryMTCorePinRenderThread();
    for (;;)
    {
        const uint64_t r = g_read.load(std::memory_order_relaxed);
        if (r == g_write.load(std::memory_order_acquire))
        {
            bool got = false;
            for (int i = 0; i < 20000 && !got; i++)
            {
                _mm_pause();
                got = r != g_write.load(std::memory_order_acquire);
            }
            if (!got)
            {
                g_rtSleeping.store(1, std::memory_order_seq_cst);
                if (r == g_write.load(std::memory_order_seq_cst))
                    WaitForSingleObject(g_rtWake, 2);
                g_rtSleeping.store(0, std::memory_order_relaxed);
            }
            continue;
        }
        ExecuteCommand(g_ring[r & (kRingSize - 1)]);
        g_read.store(r + 1, std::memory_order_release);
    }
}

void RefreshShadows()
{
    g_shadowFog = *reinterpret_cast<uint8_t*>(g_renderer + kFogFlagOffset);
    g_shadowFrameId = *reinterpret_cast<int*>(g_renderer + kFrameIdOffset);
    g_shadowFrameIdAll = *reinterpret_cast<int*>(g_renderer + kFrameIdAllOffset);
    g_shadowLevel = *reinterpret_cast<int*>(kRecurseLevel);
    g_auxObject = *reinterpret_cast<uintptr_t*>(g_renderer + kAuxObjectOffset);
    if (g_auxObject)
        g_shadowAuxFlags = *reinterpret_cast<uint32_t*>(g_auxObject + kAuxFlagsOffset);
    CryMTPostParamOnAsyncBegin(reinterpret_cast<const uint8_t*>(g_renderer));
}

bool g_noPump;

void PumpSentMessages()
{
    if (g_noPump)
        return;
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
}

// Main's last sync points (reason, frame, whether shadow prep of the last dispatched flush was done), printed with a
// fault on the render thread: main often waits inside a generated thunk, which the unwinder cannot walk past.
struct MainSync
{
    int reason;
    uint32_t frame;
    bool shadowDone;
};
MainSync g_mainSyncs[16];
uint32_t g_mainSyncCount;

void WaitIdle(int reason)
{
    if (!g_async)
        return;
    if (GetCurrentThreadId() == g_mainThread)
        g_mainSyncs[g_mainSyncCount++ % 16] = {reason, static_cast<uint32_t>(g_frame),
                                               g_shadowDoneSeq.load(std::memory_order_relaxed) == g_frameSeq};
    NoteSyncUnderLock(reason);
    const uint64_t target = g_write.load(std::memory_order_relaxed);
    const int64_t start = Now();
    const bool lockDropped = ReleaseEngineLockForWait();
    for (uint32_t spin = 0; g_read.load(std::memory_order_acquire) != target; spin++)
    {
        _mm_pause();
        if ((spin & 0xFFF) == 0xFFF)
            PumpSentMessages();
    }
    if (lockDropped)
        RetakeEngineLock();
    CryMTPostParamOnWaitIdle();
    g_pendingMeshCount = 0; // the render thread has run every queued mesh edit
    const int64_t waited = Now() - start;
    NoteFrameWait(reason, waited);
    g_lastSyncSlot = reason;
    g_snapInvalid = true;
    g_invalidReason = 1000 + reason;
    g_async = false;
    RunDeferredFrees();
    g_arenaUsed = 0;
    g_dynPtr = nullptr;
    g_mainWaitTicks += waited;
    if (reason >= 0)
    {
        SyncStats& s = g_sync[reason];
        s.waits++;
        s.waitTicks += waited;
        if (!g_firstSyncSeen)
        {
            g_firstSyncSeen = true;
            s.first++;
            s.firstTicks += start - g_dispatchTime;
        }
    }
}

} // namespace

void WaitIdlePublic(int reason)
{
    WaitIdle(reason);
}

namespace
{
Command& BeginCommand(uint32_t slot)
{
    if (!g_async)
    {
        RefreshShadows();
        g_async = true;
    }
    const uint64_t w = g_write.load(std::memory_order_relaxed);
    if (w - g_read.load(std::memory_order_acquire) >= kRingSize)
    {
        g_ringFullWaits++;
        const bool lockDropped = ReleaseEngineLockForWait();
        while (w - g_read.load(std::memory_order_acquire) >= kRingSize)
            _mm_pause();
        if (lockDropped)
            RetakeEngineLock();
    }
    Command& c = g_ring[w & (kRingSize - 1)];
    c.kind = Kind::Call;
    c.slot = slot;
    c.mxcsr = _mm_getcsr();
    c.count = 0;
    c.target = g_orig[slot];
    c.payload = nullptr;
    return c;
}

void PublishCommand()
{
    g_write.store(g_write.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    g_commands++;
    if (g_rtSleeping.load(std::memory_order_seq_cst))
        SetEvent(g_rtWake);
}

void StartRenderThread()
{
    if (g_rtThread)
        return;
    g_rtWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_arena = static_cast<uint8_t*>(VirtualAlloc(nullptr, kArenaSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_fake = static_cast<uint8_t*>(VirtualAlloc(nullptr, kFakeSize + 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_fakeMvStack = g_fake + kFakeSize;
    g_fakeProjStack = g_fake + kFakeSize + 64;
    *reinterpret_cast<float**>(g_fakeMvStack) = g_snapMv;
    *reinterpret_cast<float**>(g_fakeProjStack) = g_snapProj;
    *reinterpret_cast<uint8_t**>(g_fake + kModelViewStackOffset) = g_fakeMvStack;
    *reinterpret_cast<uint8_t**>(g_fake + kProjStackOffset) = g_fakeProjStack;
    {
        const auto aux = *reinterpret_cast<uintptr_t*>(g_renderer + 0x2D898);
        const auto vt = aux ? *reinterpret_cast<uintptr_t*>(aux) : 0;
        char line[1200];
        int n = sprintf_s(line, "aux object %llx vtable %llx slots:", static_cast<unsigned long long>(aux), static_cast<unsigned long long>(vt));
        for (int i = 0; vt && i < 40; i++)
        {
            const auto fn = reinterpret_cast<const uintptr_t*>(vt)[i];
            if (fn - kRenderBase >= kRenderSize)
                break;
            n += sprintf_s(line + n, sizeof(line) - n, " %d:%llX", i, static_cast<unsigned long long>(fn - kRenderBase));
        }
        SetupLog(line);
    }
    g_rtThread = CreateThread(nullptr, 16 * 1024 * 1024, RenderThreadMain, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, &g_rtTid);
    SetThreadPriority(g_rtThread, THREAD_PRIORITY_ABOVE_NORMAL);
}

void* ArenaAlloc(size_t bytes)
{
    bytes = (bytes + 15) & ~size_t{15};
    if (g_arenaUsed + bytes > kArenaSize)
        return nullptr;
    void* p = g_arena + g_arenaUsed;
    g_arenaUsed += bytes;
    return p;
}
} // namespace

void* ArenaAllocPublic(size_t bytes)
{
    return ArenaAlloc(bytes);
}

namespace
{

void TrackViewState(uint32_t slot, const CallFrame* f)
{
    switch (slot)
    {
    case kSet2DMode:
        g_matrixDepth += (f->rdx & 0xFF) ? 1 : -1;
        break;
    case kFontSetState:
        g_matrixDepth++;
        break;
    case kFontRestoreState:
        g_matrixDepth--;
        break;
    case kSetViewport:
        g_snapInvalid = true;
        g_invalidReason = static_cast<int>(slot);
        break;
    case kResetToDefault:
        g_snapInvalid = true;
        g_snapMatrixInvalid = true;
        g_invalidReason = static_cast<int>(slot);
        break;
    case kBeginFrame: // measured: changes the modelview matrix every frame, never viewport, camera or projection
        // BeginFrame (0x380E4860) loads the identity into the modelview stack's top (FUN_380F0B80) first thing; the
        // fake's modelview (g_snapMv) does the same, so the snapshot stays usable. The 3D engine's light scissors
        // (3D+0xFE5A4, before this frame's SetCamera) asked GetProjection/GetModelView twice a frame, a sync point
        // each at the user's village spot (2026-11-12). Inside 2D mode or font state the top is another matrix.
        if (g_bfIdentity && g_matrixDepth == 0)
        {
            static const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            memcpy(g_snapMv, kIdentity, sizeof(kIdentity));
            if (FillSyncOptOn() && g_fakeOwned && g_fakeStacks[0].top && g_fakeStacks[0].depth == 0)
                memcpy(g_fakeStacks[0].top, kIdentity, sizeof(kIdentity));
        }
        else
        {
            g_snapMatrixInvalid = true;
            g_invalidReason = static_cast<int>(slot);
        }
        break;
    }
}

bool SnapshotUsable()
{
    return !g_snapInvalid && !g_snapMatrixInvalid && g_matrixDepth == 0 && g_snapSeq.load(std::memory_order_acquire) == g_frameSeq;
}

void DeferCall(uint32_t slot, CallFrame* f, const uintptr_t* rbp)
{
    TrackViewState(slot, f);
    Command& c = BeginCommand(slot);
    c.regs = *f;
    memcpy(c.stack, rbp + 6, sizeof(c.stack));
    if (slot == kSetClearColor)
    {
        memcpy(c.stack, reinterpret_cast<const void*>(f->rdx), 12);
        c.regs.rdx = reinterpret_cast<uint64_t>(c.stack);
    }
    PublishCommand();
}

} // namespace

int QueueOcclusionRead(int method, const uint64_t* frame)
{
    const uintptr_t re = frame[3];
    QueryReady* slot = nullptr;
    for (int i = 0; i < g_queryReadyCount && !slot; i++)
        if (g_queryReady[i].re == re)
            slot = &g_queryReady[i];
    if (!slot)
    {
        if (g_queryReadyCount == 64)
            return 0;
        slot = &g_queryReady[g_queryReadyCount++];
        slot->re = re;
        slot->ready.store(0, std::memory_order_relaxed);
    }
    Command& c = BeginCommand(0);
    c.slot = kMethodReasonBase + method;
    c.target = reinterpret_cast<void*>(g_methodOrig[method]);
    c.regs = {};
    c.regs.rcx = re;
    memset(c.stack, 0, sizeof(c.stack));
    c.payload = &slot->ready;
    PublishCommand();
    g_occlusionReadsQueued++;
    return 1 + slot->ready.load(std::memory_order_relaxed);
}

// CRenderMesh::SetIndices (mesh, inds, count; the indices copied) or SetChunk (mesh, material, four ints, chunk id,
// flag; all by value) from the fill thunk, queued; the mesh counts as pending until WaitIdle.
bool QueueMeshEdit(int method, const uint64_t* frame)
{
    const uintptr_t mesh = frame[3];
    if (!MeshEditPending(mesh) && g_pendingMeshCount == kPendingMeshMax)
        return false;
    const bool indices = IsMeshMethod(method, kMeshSetIndices);
    const uint32_t count = static_cast<uint32_t>(frame[1]);
    void* inds = nullptr;
    float* box = nullptr;
    if (IsMeshMethod(method, kMeshSetBBox))
    {
        box = static_cast<float*>(ArenaAlloc(24));
        if (!box)
            return false;
        memcpy(box, reinterpret_cast<const void*>(frame[2]), 12);
        memcpy(box + 3, reinterpret_cast<const void*>(frame[1]), 12);
    }
    if (indices && frame[2] && count)
    {
        inds = count <= 0x100000 ? ArenaAlloc(count * 2) : nullptr;
        if (!inds)
        {
            g_arenaFullWaits++;
            return false;
        }
        memcpy(inds, reinterpret_cast<const void*>(frame[2]), count * 2);
    }
    Command& c = BeginCommand(0);
    c.slot = kMethodReasonBase + method;
    c.target = reinterpret_cast<void*>(g_methodOrig[method]);
    c.regs = {};
    c.regs.rcx = mesh;
    c.regs.rdx = indices ? reinterpret_cast<uint64_t>(inds) : box ? reinterpret_cast<uint64_t>(box) : frame[2];
    c.regs.r8 = box ? reinterpret_cast<uint64_t>(box + 3) : frame[1];
    c.regs.r9 = frame[0];
    memset(c.stack, 0, sizeof(c.stack));
    if (!indices)
        memcpy(c.stack, frame + 9, 4 * sizeof(uint64_t));
    PublishCommand();
    if (!MeshEditPending(mesh))
        g_pendingMeshes[g_pendingMeshCount++] = mesh;
    (indices ? g_meshIndicesQueued : g_meshChunksQueued)++;
    return true;
}

void QueueResourceAddRef(int method, const uint64_t* frame)
{
    Command& c = BeginCommand(0);
    c.slot = kMethodReasonBase + method;
    c.target = reinterpret_cast<void*>(g_methodOrig[method]);
    c.regs = {};
    c.regs.rcx = frame[3];
    memset(c.stack, 0, sizeof(c.stack));
    PublishCommand();
    g_resourceAddRefsQueued++;
}

// Special calls that change renderer state and are queued even when the render thread is idle.
bool IsSpecialMutator(uint32_t idx)
{
    if (idx >= static_cast<uint32_t>(kAuxBase))
    {
        const int slot = static_cast<int>(idx) - kAuxBase;
        return slot == kAuxFlush || kAuxSpecs[slot].copy;
    }
    return idx == kBeginFrame || idx == kSwapFogFlag || idx == kDrawDynVB || idx == kGetDynVBPtr || idx == kDraw2dLabel ||
           (g_sfQueue && (idx == kSfDrawTriList || idx == kSfDrawLineStrip || idx == kSfDrawGlyphClear || idx == kClearBuffer));
}

namespace
{
uint64_t& ArgRef(Command& c, int arg)
{
    switch (arg)
    {
    case 1:
        return c.regs.rdx;
    case 2:
        return c.regs.r8;
    case 3:
        return c.regs.r9;
    default:
        return c.stack[arg - 4];
    }
}

// Queues an aux geometry call with its pointer arguments copied into the arena. Returns false when
// the arena is full; the caller then syncs and calls the object directly.
bool DeferAux(int slot, CallFrame* f, const uintptr_t* rbp)
{
    Command& c = BeginCommand(kAuxBase + slot);
    c.regs = *f;
    memcpy(c.stack, rbp + 6, sizeof(c.stack));
    for (const ArgCopy& a : kAuxSpecs[slot].args)
    {
        if (a.elem == 0)
            break;
        uint64_t& value = ArgRef(c, a.arg);
        if (!value)
            continue;
        const size_t count = a.countArg < 0 ? 1 : static_cast<uint32_t>(ArgRef(c, a.countArg));
        const size_t bytes = count * a.elem;
        if (bytes == 0)
            continue;
        void* p = ArenaAlloc(bytes);
        if (!p)
        {
            g_arenaFullWaits++;
            return false;
        }
        memcpy(p, reinterpret_cast<const void*>(value), bytes);
        value = reinterpret_cast<uint64_t>(p);
    }
    PublishCommand();
    g_auxDeferred++;
    return true;
}

uintptr_t HandleAux(uint32_t idx, CallFrame* f, const uintptr_t* rbp)
{
    const int slot = static_cast<int>(idx) - kAuxBase;
    if (slot == kAuxGetFlags)
    {
        *reinterpret_cast<uint32_t*>(f->rdx) = g_shadowAuxFlags;
        f->rax = f->rdx;
        return kHandled;
    }
    if (slot == kAuxNoOp)
    {
        f->rax = 0;
        return kHandled;
    }
    if (slot == kAuxFlush || kAuxSpecs[slot].copy)
    {
        const uint32_t newFlags = slot == kAuxSetFlags ? *reinterpret_cast<const uint32_t*>(f->rdx) : 0;
        const bool queued = slot == kAuxFlush ? (DeferCall(idx, f, rbp), true) : DeferAux(slot, f, rbp);
        if (queued)
        {
            if (slot == kAuxSetFlags)
                g_shadowAuxFlags = newFlags;
            f->rax = 0;
            return kHandled;
        }
    }
    WaitIdle(static_cast<int>(idx));
    return reinterpret_cast<uintptr_t>(g_orig[idx]);
}

// EF_ADDDlight in the fill window: main writes the id the renderer will assign (light count of the level, -1 for
// fake lights per EF_IsFakeDLight, -1 beyond 32 lights) and queues the call; the render thread checks the id.
int g_fillLightCount[9];
void* g_fillLights[9][32]; // the pointers EF_ADDDlight stores in the level's list, for EF_Query 0x1B

uintptr_t DeferAddDLight(uint32_t idx, CallFrame* f, const uintptr_t* rbp)
{
    auto* light = reinterpret_cast<int*>(f->rdx);
    const int level = g_shadowLevel;
    auto* expect = static_cast<int*>(ArenaAlloc(sizeof(int)));
    if (!light || !expect || level < 1 || level > 8)
    {
        WaitIdle(static_cast<int>(idx));
        return reinterpret_cast<uintptr_t>(g_orig[idx]);
    }
    using IsFakeFn = bool(__fastcall*)(void*, void*);
    int id;
    if (reinterpret_cast<IsFakeFn>(g_orig[kIsFakeDLight])(reinterpret_cast<void*>(f->rcx), light))
        id = -1;
    else if (g_fillLightCount[level] > 0x1F)
        id = -1;
    else
    {
        id = g_fillLightCount[level]++;
        g_fillLights[level][id] = light;
    }
    *light = id;
    *expect = id;
    Command& c = BeginCommand(idx);
    c.regs = *f;
    memcpy(c.stack, rbp + 6, sizeof(c.stack));
    c.payload = expect;
    PublishCommand();
    f->rax = 0;
    return kHandled;
}

// EF_GetObject(temp) in the fill window: a proxy initialized like a reused temp object (EF_GetObject 0x38102010).
uintptr_t ProxyGetObject(CallFrame* f)
{
    if (!g_proxies)
        g_proxies = static_cast<ProxyObj*>(VirtualAlloc(nullptr, 2 * kProxyMax * sizeof(ProxyObj), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!g_proxies || g_proxyUsed == kProxyMax)
    {
        WaitIdle(kEfGetObject);
        return reinterpret_cast<uintptr_t>(g_orig[kEfGetObject]);
    }
    ProxyObj* p = g_proxies + static_cast<size_t>(g_proxyHalf) * kProxyMax + g_proxyUsed++;
    memset(p, 0, sizeof(*p));
    const uint32_t one = *reinterpret_cast<const uint32_t*>(kConstOne);
    auto set16 = [&](size_t off, uint16_t v) { memcpy(p->obj + off, &v, 2); };
    auto set32 = [&](size_t off, uint32_t v) { memcpy(p->obj + off, &v, 4); };
    const uint64_t vt = kRenderObjectVtable;
    memcpy(p->obj, &vt, 8);
    set16(0xC, 0xFFFF);
    set16(0xE, 0xFFFF);
    set16(0xCE, 0xFFFF);
    set16(0xD0, 0xFFFF);
    for (size_t off : {0x44, 0x48, 0x4C, 0x50, 0xE4, 0xF8})
        set32(off, one);
    g_frameObjects.push_back(reinterpret_cast<uintptr_t>(p));
    g_proxyCount++;
    f->rax = reinterpret_cast<uint64_t>(p);
    return kHandled;
}

ProxySnap* SnapProxy(ProxyObj* p, int objReg)
{
    auto* s = static_cast<ProxySnap*>(ArenaAlloc(sizeof(ProxySnap)));
    if (!s)
        return nullptr;
    s->proxy = p;
    s->objReg = objReg;
    s->hasEntries = p->hasEntries;
    s->hasObjData = p->hasObjData;
    memcpy(s->obj, p->obj, sizeof(s->obj));
    memcpy(s->entries, p->entries, sizeof(s->entries));
    memcpy(s->objData, p->objData, sizeof(s->objData));
    if (p->hasObjData && *reinterpret_cast<const uint64_t*>(p->objData + 0x18) != kEmptyArray)
        g_proxyDataArrays++;
    return s;
}

// EF_AddEf (slot 114: pRE, SShaderItem*, object, list, after-water) with a proxy object.
uintptr_t RecordProxyAddEf(uint32_t idx, CallFrame* f, const uintptr_t* rbp)
{
    auto* item = static_cast<uint8_t*>(ArenaAlloc(0x18));
    ProxySnap* s = SnapProxy(reinterpret_cast<ProxyObj*>(f->r9), 3);
    if (!item || !s)
    {
        WaitIdle(static_cast<int>(idx));
        ApplyProxyLive(reinterpret_cast<ProxyObj*>(f->r9));
        f->r9 = reinterpret_cast<uint64_t>(reinterpret_cast<ProxyObj*>(f->r9)->real);
        return reinterpret_cast<uintptr_t>(g_orig[idx]);
    }
    memcpy(item, reinterpret_cast<const void*>(f->r8), 0x18);
    Command& c = BeginCommand(idx);
    c.kind = Kind::ProxyCall;
    c.regs = *f;
    c.regs.r8 = reinterpret_cast<uint64_t>(item);
    memcpy(c.stack, rbp + 6, sizeof(c.stack));
    c.payload = s;
    PublishCommand();
    f->rax = 0;
    return kHandled;
}

// EF_AddPolygonToScene (slot 92: SShaderItem&, numPts, verts, tangs, object, inds, ninds, nAW, bMerge) copies the
// polygon into renderer arrays and returns the object, or an equal object merged earlier. Its callers in the fill
// window (decals, 3D+0x9C49F/0xE67CA) ignore the result, so the call is queued with its data copied.

bool DeferAddPolygon(uint32_t idx, CallFrame* f, const uintptr_t* rbp)
{
    const uint64_t* stack = reinterpret_cast<const uint64_t*>(rbp + 6);
    const uint32_t pts = static_cast<uint32_t>(f->r8);
    const uint64_t obj = stack[1];
    const uint32_t ninds = stack[2] ? static_cast<uint32_t>(stack[3]) : 0;
    if (!f->rdx || !f->r9 || pts == 0 || pts > 4096 || ninds > 3 * 4096 || (InProxyPool(obj) && !IsProxy(obj)))
        return false;
    auto* item = static_cast<uint8_t*>(ArenaAlloc(0x18));
    auto* verts = static_cast<uint8_t*>(ArenaAlloc(pts * kDynVertexSize));
    auto* tangs = stack[0] ? static_cast<uint8_t*>(ArenaAlloc(pts * kTangentsBytes)) : nullptr;
    auto* inds = ninds ? static_cast<uint8_t*>(ArenaAlloc(ninds * 2)) : nullptr;
    ProxySnap* s = IsProxy(obj) ? SnapProxy(reinterpret_cast<ProxyObj*>(obj), 5) : nullptr;
    if (!item || !verts || (stack[0] && !tangs) || (ninds && !inds) || (IsProxy(obj) && !s))
    {
        g_arenaFullWaits++;
        return false;
    }
    memcpy(item, reinterpret_cast<const void*>(f->rdx), 0x18);
    memcpy(verts, reinterpret_cast<const void*>(f->r9), pts * kDynVertexSize);
    if (tangs)
        memcpy(tangs, reinterpret_cast<const void*>(stack[0]), pts * kTangentsBytes);
    if (inds)
        memcpy(inds, reinterpret_cast<const void*>(stack[2]), ninds * 2);
    Command& c = BeginCommand(idx);
    c.kind = s ? Kind::ProxyCall : Kind::Call;
    c.regs = *f;
    c.regs.rdx = reinterpret_cast<uint64_t>(item);
    c.regs.r9 = reinterpret_cast<uint64_t>(verts);
    memcpy(c.stack, stack, sizeof(c.stack));
    c.stack[0] = reinterpret_cast<uint64_t>(tangs);
    if (inds)
        c.stack[2] = reinterpret_cast<uint64_t>(inds);
    c.payload = s;
    PublishCommand();
    g_polysQueued++;
    f->rax = obj;
    return true;
}

// EF_AddParticlesToScene (slot 87, 0x38104840: SShaderItem&, object, IParticleVertexCreator*, SParticleRenderInfo&,
// nAW, bool& canUseGS) merges the object, takes a CREParticle that keeps the creator and the first 24 bytes of the
// render info, and leaves canUseGS = in && r_UseGSParticles && technique flag 0x100000 (FUN_3816ED90, +0x18). Its
// caller (CParticleContainer::Render, 3D+0x71E9F) keeps only canUseGS; containers outlive the flush (deferred release).
bool DeferAddParticles(uint32_t idx, CallFrame* f, const uintptr_t* rbp)
{
    const uint64_t* stack = reinterpret_cast<const uint64_t*>(rbp + 6);
    auto* canUseGs = reinterpret_cast<uint8_t*>(stack[2]);
    const uint64_t obj = f->r8;
    if (!f->rdx || !stack[0] || !canUseGs || (InProxyPool(obj) && !IsProxy(obj)))
        return false;
    auto* item = static_cast<uint64_t*>(ArenaAlloc(0x18));
    auto* info = static_cast<uint8_t*>(ArenaAlloc(0x18));
    auto* gs = static_cast<ParticleGs*>(ArenaAlloc(sizeof(ParticleGs)));
    ProxySnap* s = IsProxy(obj) ? SnapProxy(reinterpret_cast<ProxyObj*>(obj), 2) : nullptr;
    if (!item || !info || !gs || (IsProxy(obj) && !s))
    {
        g_arenaFullWaits++;
        return false;
    }
    memcpy(item, reinterpret_cast<const void*>(f->rdx), 0x18);
    memcpy(info, reinterpret_cast<const void*>(stack[0]), 0x18);
    const auto* shader = reinterpret_cast<const uint8_t*>(item[0]);
    const int tech = std::max(static_cast<int>(item[2]), 0);
    const uint8_t* technique = shader && tech < *reinterpret_cast<const int*>(shader + kShaderTechniqueCount)
                                   ? reinterpret_cast<const uint8_t* const*>(*reinterpret_cast<const uint64_t*>(shader + kShaderTechniques))[tech]
                                   : nullptr;
    gs->value = *canUseGs;
    gs->expect = *canUseGs && *reinterpret_cast<const int*>(kCvarUseGSParticles) && technique &&
                 (*reinterpret_cast<const uint32_t*>(technique + kTechniqueFlags) & kTechniqueGSParticles);
    Command& c = BeginCommand(idx);
    c.kind = s ? Kind::ProxyCall : Kind::Call;
    c.regs = *f;
    c.regs.rdx = reinterpret_cast<uint64_t>(item);
    memcpy(c.stack, stack, sizeof(c.stack));
    c.stack[0] = reinterpret_cast<uint64_t>(info);
    c.stack[2] = reinterpret_cast<uint64_t>(&gs->value);
    c.payload = s;
    PublishCommand();
    g_particlesQueued++;
    *canUseGs = gs->expect;
    f->rax = obj;
    return true;
}

// DownLoadToVideoMemory with an existing texture id (CTextureCache::GetTexture, 3D+0xB6AA0: terrain sector textures,
// many while explosions deform the terrain) only updates level 0 from the data and returns the id: queued with the
// data copied, the render thread checks the id.
bool DeferTextureUpdate(uint32_t idx, CallFrame* f, const uintptr_t* rbp)
{
    const uint64_t* stack = reinterpret_cast<const uint64_t*>(rbp + 6);
    const int id = static_cast<int>(stack[5]);
    const int w = static_cast<int>(f->r8);
    const int h = static_cast<int>(f->r9);
    if (id < 1 || !f->rdx || stack[6] || w < 1 || h < 1 || w > 4096 || h > 4096)
        return false;
    const int bytes = reinterpret_cast<int(__fastcall*)(int, int, int, int, int)>(kTextureDataSizeFn)(w, h, 1, 1, static_cast<int>(stack[0]));
    if (bytes <= 0 || bytes > 16 * 1024 * 1024)
        return false;
    void* data = ArenaAlloc(static_cast<size_t>(bytes));
    auto* expect = static_cast<int*>(ArenaAlloc(sizeof(int)));
    if (!data || !expect)
    {
        g_arenaFullWaits++;
        return false;
    }
    memcpy(data, reinterpret_cast<const void*>(f->rdx), static_cast<size_t>(bytes));
    *expect = id;
    Command& c = BeginCommand(idx);
    c.regs = *f;
    c.regs.rdx = reinterpret_cast<uint64_t>(data);
    memcpy(c.stack, stack, sizeof(c.stack));
    c.payload = expect;
    PublishCommand();
    g_texUpdatesQueued++;
    f->rax = static_cast<uint32_t>(id);
    return true;
}

// Main, render thread idle (after a sync point): proxies among the arguments become their real objects.
void TranslateProxies(uint64_t* regs, int nregs, uint64_t* stack, int nstack)
{
    for (int i = 0; i < nregs + nstack; i++)
    {
        uint64_t& v = i < nregs ? regs[i] : stack[i - nregs];
        if (!InProxyPool(v))
            continue;
        ProxyObj* p = ProxyContaining(v);
        const uint64_t off = v - reinterpret_cast<uint64_t>(p);
        ApplyProxyLive(p);
        uint8_t* real = p->real;
        if (!real)
            continue;
        if (off < kRenderObjectBytes)
            v = reinterpret_cast<uint64_t>(real + off);
        else if (off < offsetof(ProxyObj, entries) + kObjEntryBytes)
        {
            uint8_t* e = RealEntries(real);
            if (!e)
                continue;
            v = reinterpret_cast<uint64_t>(e + (off - offsetof(ProxyObj, entries)));
        }
        else if (off < offsetof(ProxyObj, objData) + kObjDataBytes)
        {
            uint8_t* od = reinterpret_cast<ObjSlot1Fn>(g_objSlot1)(real, 1);
            if (!od)
                continue;
            v = reinterpret_cast<uint64_t>(od + (off - offsetof(ProxyObj, objData)));
        }
        else
            continue;
        g_proxyTranslated++;
    }
}

bool HasProxyArg(const uint64_t* regs, int nregs, const uint64_t* stack, int nstack)
{
    for (int i = 0; i < nregs; i++)
        if (InProxyPool(regs[i]))
            return true;
    for (int i = 0; i < nstack; i++)
        if (InProxyPool(stack[i]))
            return true;
    return false;
}

// CRenderObject slots 0/1 and CRenderMesh::Render, patched over the fill thunks (InstallProxyHooks).
using MeshRenderFn = void(__fastcall*)(void*, void*, void*, void*, char);
uintptr_t g_meshRender;
constexpr int kObjSlotReason = 600; // 600/601 slot 0/1 on a real object, 602 CRenderMesh::Render

extern "C" void __fastcall ObjSlot0Hook(uint8_t* obj, uint8_t** out)
{
    if (IsProxy(reinterpret_cast<uint64_t>(obj)))
    {
        auto* p = reinterpret_cast<ProxyObj*>(obj);
        if (!p->hasEntries)
        {
            const uint32_t one = 1;
            memcpy(p->entries, &one, 4);
            memcpy(p->entries + 0x14, &one, 4);
            p->hasEntries = true;
        }
        if (out)
        {
            out[0] = p->entries;
            out[1] = p->entries + 0x14;
        }
        return;
    }
    if (g_fillWindow && GetCurrentThreadId() == g_mainThread)
        WaitIdle(kObjSlotReason);
    reinterpret_cast<ObjSlot0Fn>(g_objSlot0)(obj, out);
}

extern "C" uint8_t* __fastcall ObjSlot1Hook(uint8_t* obj, char create)
{
    if (IsProxy(reinterpret_cast<uint64_t>(obj)))
    {
        auto* p = reinterpret_cast<ProxyObj*>(obj);
        if (!p->hasObjData)
        {
            if (!create)
                return nullptr;
            const uint64_t empty = kEmptyArray;
            memcpy(p->objData + 0x18, &empty, 8);
            p->hasObjData = true;
        }
        return p->objData;
    }
    if (g_fillWindow && GetCurrentThreadId() == g_mainThread)
        WaitIdle(kObjSlotReason + 1);
    return reinterpret_cast<ObjSlot1Fn>(g_objSlot1)(obj, create);
}

extern "C" void __fastcall MeshRenderHook(void* mesh, uint8_t* params, uint8_t* obj, void* mtl, char flag)
{
    const bool onMain = GetCurrentThreadId() == g_mainThread;
    if (onMain && !g_mainMeshes.empty())
        HandOffMesh(reinterpret_cast<uintptr_t>(mesh));
    if (g_fillWindow && onMain && IsProxy(reinterpret_cast<uint64_t>(obj)))
    {
        auto* paramsCopy = static_cast<uint8_t*>(ArenaAlloc(0xB0));
        ProxySnap* s = SnapProxy(reinterpret_cast<ProxyObj*>(obj), 2);
        if (paramsCopy && s)
        {
            memcpy(paramsCopy, params, 0xB0);
            Command& c = BeginCommand(0);
            c.kind = Kind::ProxyCall;
            c.slot = kObjSlotReason + 2;
            c.target = reinterpret_cast<void*>(g_meshRender);
            c.regs = {};
            c.regs.rcx = reinterpret_cast<uint64_t>(mesh);
            c.regs.rdx = reinterpret_cast<uint64_t>(paramsCopy);
            c.regs.r8 = reinterpret_cast<uint64_t>(obj);
            c.regs.r9 = reinterpret_cast<uint64_t>(mtl);
            memset(c.stack, 0, sizeof(c.stack));
            c.stack[0] = static_cast<uint8_t>(flag);
            c.payload = s;
            PublishCommand();
            return;
        }
    }
    if (g_fillWindow && onMain)
    {
        WaitIdle(kObjSlotReason + 2);
        if (IsProxy(reinterpret_cast<uint64_t>(obj)))
        {
            ApplyProxyLive(reinterpret_cast<ProxyObj*>(obj));
            obj = reinterpret_cast<ProxyObj*>(obj)->real;
        }
    }
    reinterpret_cast<MeshRenderFn>(g_meshRender)(mesh, params, obj, mtl, flag);
}

// CRenderMesh slot 24 (0x38158900): adds the mesh's render elements for an object
// (mesh, object, list, after water, material, sort), called from 3D+0xC1508/0xC1920 about 85 times a frame.
using MeshAddReFn = void(__fastcall*)(void*, uint8_t*, uint64_t, uint64_t, void*, uint64_t);
uintptr_t g_meshAddRe;

extern "C" void __fastcall MeshAddReHook(void* mesh, uint8_t* obj, uint64_t list, uint64_t afterWater, void* mtl, uint64_t sort)
{
    const bool onMain = GetCurrentThreadId() == g_mainThread;
    if (onMain && !g_mainMeshes.empty())
        HandOffMesh(reinterpret_cast<uintptr_t>(mesh));
    if (g_fillWindow && onMain && IsProxy(reinterpret_cast<uint64_t>(obj)))
        if (ProxySnap* s = SnapProxy(reinterpret_cast<ProxyObj*>(obj), 1))
        {
            Command& c = BeginCommand(0);
            c.kind = Kind::ProxyCall;
            c.slot = kObjSlotReason + 3;
            c.target = reinterpret_cast<void*>(g_meshAddRe);
            c.regs = {};
            c.regs.rcx = reinterpret_cast<uint64_t>(mesh);
            c.regs.rdx = reinterpret_cast<uint64_t>(obj);
            c.regs.r8 = list;
            c.regs.r9 = afterWater;
            memset(c.stack, 0, sizeof(c.stack));
            c.stack[0] = reinterpret_cast<uint64_t>(mtl);
            c.stack[1] = sort;
            c.payload = s;
            PublishCommand();
            return;
        }
    if (g_fillWindow && onMain)
    {
        WaitIdle(kObjSlotReason + 3);
        if (IsProxy(reinterpret_cast<uint64_t>(obj)))
        {
            ApplyProxyLive(reinterpret_cast<ProxyObj*>(obj));
            obj = reinterpret_cast<ProxyObj*>(obj)->real;
        }
    }
    reinterpret_cast<MeshAddReFn>(g_meshAddRe)(mesh, obj, list, afterWater, mtl, sort);
}

// CRenderMesh slot 40 (0x381587A0): adds the chunks' render elements for (object, material, list, after water),
// via FUN_38101D80; called from 3D+0xB2C6A about 42 times a frame.
using MeshAddRe2Fn = void(__fastcall*)(void*, uint8_t*, void*, uint64_t, uint64_t);
uintptr_t g_meshAddRe2;

extern "C" void __fastcall MeshAddRe2Hook(void* mesh, uint8_t* obj, void* mtl, uint64_t list, uint64_t afterWater)
{
    const bool onMain = GetCurrentThreadId() == g_mainThread;
    if (onMain && !g_mainMeshes.empty())
        HandOffMesh(reinterpret_cast<uintptr_t>(mesh));
    if (g_fillWindow && onMain && IsProxy(reinterpret_cast<uint64_t>(obj)))
        if (ProxySnap* s = SnapProxy(reinterpret_cast<ProxyObj*>(obj), 1))
        {
            Command& c = BeginCommand(0);
            c.kind = Kind::ProxyCall;
            c.slot = kObjSlotReason + 4;
            c.target = reinterpret_cast<void*>(g_meshAddRe2);
            c.regs = {};
            c.regs.rcx = reinterpret_cast<uint64_t>(mesh);
            c.regs.rdx = reinterpret_cast<uint64_t>(obj);
            c.regs.r8 = reinterpret_cast<uint64_t>(mtl);
            c.regs.r9 = list;
            memset(c.stack, 0, sizeof(c.stack));
            c.stack[0] = afterWater;
            c.payload = s;
            PublishCommand();
            return;
        }
    if (g_fillWindow && onMain)
    {
        WaitIdle(kObjSlotReason + 4);
        if (IsProxy(reinterpret_cast<uint64_t>(obj)))
        {
            ApplyProxyLive(reinterpret_cast<ProxyObj*>(obj));
            obj = reinterpret_cast<ProxyObj*>(obj)->real;
        }
    }
    reinterpret_cast<MeshAddRe2Fn>(g_meshAddRe2)(mesh, obj, mtl, list, afterWater);
}

void InstallProxyHooks()
{
    int objFirst = -1;
    int meshFirst = -1;
    for (const RendererClass& cls : g_rendererClasses)
    {
        if (cls.vtable == kRenderObjectVtable)
            objFirst = cls.first;
        if (strcmp(cls.name, ".?AUCRenderMesh@@") == 0)
            meshFirst = cls.first;
    }
    if (objFirst < 0 || meshFirst < 0 || g_methodOrig[objFirst] != 0x38100760 || g_methodOrig[objFirst + 1] != 0x38108C00 ||
        g_methodOrig[meshFirst + 47] != 0x38161B40 || g_methodOrig[meshFirst + 24] != 0x38158900 ||
        g_methodOrig[meshFirst + 40] != 0x381587A0)
    {
        SetupLog("proxy hooks: renderer vtables differ, not installed");
        return;
    }
    g_objSlot0 = g_methodOrig[objFirst];
    g_objSlot1 = g_methodOrig[objFirst + 1];
    g_meshRender = g_methodOrig[meshFirst + 47];
    PatchRendererMethod(objFirst, reinterpret_cast<const void*>(&ObjSlot0Hook));
    PatchRendererMethod(objFirst + 1, reinterpret_cast<const void*>(&ObjSlot1Hook));
    PatchRendererMethod(meshFirst + 47, reinterpret_cast<const void*>(&MeshRenderHook));
    g_meshAddRe = g_methodOrig[meshFirst + 24];
    PatchRendererMethod(meshFirst + 24, reinterpret_cast<const void*>(&MeshAddReHook));
    g_meshAddRe2 = g_methodOrig[meshFirst + 40];
    PatchRendererMethod(meshFirst + 40, reinterpret_cast<const void*>(&MeshAddRe2Hook));
    g_translateProxies = &TranslateProxies;
    SetupLog("proxy hooks installed");
}

// Fill mode view setters (SetCamera, SetViewport): run on the fake for main, then queued for the render thread
// with a copy of the camera and what the fake ended up with, which the render thread compares after the real
// call. The fake stays main's exact view, so the view getters never need a sync point.
bool IsMirrored(uint32_t idx, const CallFrame* f)
{
    return f->rcx == g_renderer && g_fakeOwned && (idx == kSetCamera || idx == kSetViewport);
}

uintptr_t MirrorCall(uint32_t idx, CallFrame* f, const uintptr_t* rbp)
{
    const size_t argBytes = idx == kSetCamera ? kCameraArgBytes : 0;
    auto* arg = argBytes ? static_cast<uint8_t*>(ArenaAlloc(argBytes)) : nullptr;
    auto* expect = static_cast<MirrorExpect*>(ArenaAlloc(sizeof(MirrorExpect)));
    if ((argBytes && !arg) || !expect)
    {
        g_fakeOwned = false;
        g_snapInvalid = true;
        g_snapMatrixInvalid = true;
        WaitIdle(static_cast<int>(idx));
        return reinterpret_cast<uintptr_t>(g_orig[idx]);
    }
    if (arg)
        memcpy(arg, reinterpret_cast<const void*>(f->rdx), argBytes);
    CallFrame onFake = *f;
    onFake.rcx = reinterpret_cast<uint64_t>(g_fake);
    g_depth++;
    g_mirroring = true;
    ReplayCall(g_orig[idx], &onFake, rbp + 6);
    g_mirroring = false;
    g_depth--;
    MirrorCapture(g_fake, *expect);
    Command& c = BeginCommand(idx);
    c.regs = *f;
    if (arg)
        c.regs.rdx = reinterpret_cast<uint64_t>(arg);
    memcpy(c.stack, rbp + 6, sizeof(c.stack));
    c.payload = expect;
    PublishCommand();
    // The camera loads both matrices, so the fake is exact again after BeginFrame changed the view matrix.
    if (idx == kSetCamera)
        g_snapMatrixInvalid = false;
    g_mirrorCalls++;
    f->rax = 0;
    return kHandled;
}

// Scaleform draws (the HUD's Flash movies, GRendererXRender in CrySystem): queued with a copy of their parameters and of
// what those point to (vertices, 16-bit indices, the transform), so the HUD no longer stops main mid-update until the
// render thread finished the frame before (2026-11-12, the user's village spot: 5.7 ms a frame, 49 -> 76 FPS without the
// HUD). Textures are referenced by id; SF_CreateTexture and SF_UpdateTexture stay sync points, which run in order.

bool QueueSfDraw(uint32_t idx, CallFrame* f, const uintptr_t* rbp)
{
    const uintptr_t paramsAt = idx == kSfDrawTriList ? rbp[8] : idx == kSfDrawLineStrip ? f->r9 : f->rdx;
    const auto* src = reinterpret_cast<const uint8_t*>(paramsAt);
    if (!src)
        return false;
    const int fmt = *reinterpret_cast<const int*>(src + 4);
    const size_t stride = fmt == 1 ? 4 : fmt == 2 ? 8 : fmt == 3 ? 12 : fmt == 4 ? 20 : 0;
    const void* verts = *reinterpret_cast<const void* const*>(src + 8);
    const size_t vertBytes = verts ? stride * *reinterpret_cast<const uint32_t*>(src + 0x10) : 0;
    const void* indices = *reinterpret_cast<const void* const*>(src + 0x18);
    const size_t indexBytes = indices ? 2 * size_t{*reinterpret_cast<const uint32_t*>(src + 0x20)} : 0;
    const void* matrix = *reinterpret_cast<const void* const*>(src + 0x28);
    if ((verts && !stride) || vertBytes > (4u << 20) || indexBytes > (4u << 20))
        return false;
    auto* params = static_cast<uint8_t*>(ArenaAlloc(kSfParamsBytes));
    void* vertCopy = vertBytes ? ArenaAlloc(vertBytes) : nullptr;
    void* indexCopy = indexBytes ? ArenaAlloc(indexBytes) : nullptr;
    void* matrixCopy = matrix ? ArenaAlloc(kSfMatrixBytes) : nullptr;
    if (!params || (vertBytes && !vertCopy) || (indexBytes && !indexCopy) || (matrix && !matrixCopy))
        return false;
    memcpy(params, src, kSfParamsBytes);
    if (vertCopy)
        memcpy(vertCopy, verts, vertBytes);
    if (indexCopy)
        memcpy(indexCopy, indices, indexBytes);
    if (matrixCopy)
        memcpy(matrixCopy, matrix, kSfMatrixBytes);
    *reinterpret_cast<void**>(params + 8) = verts ? vertCopy : nullptr;
    *reinterpret_cast<void**>(params + 0x18) = indices ? indexCopy : nullptr;
    *reinterpret_cast<void**>(params + 0x28) = matrixCopy;
    Command& c = BeginCommand(idx);
    c.regs = *f;
    memcpy(c.stack, rbp + 6, sizeof(c.stack));
    if (idx == kSfDrawTriList)
        c.stack[2] = reinterpret_cast<uint64_t>(params);
    else if (idx == kSfDrawLineStrip)
        c.regs.r9 = reinterpret_cast<uint64_t>(params);
    else
        c.regs.rdx = reinterpret_cast<uint64_t>(params);
    PublishCommand();
    g_sfQueued++;
    g_sfBytes += kSfParamsBytes + vertBytes + indexBytes;
    f->rax = 0;
    return true;
}

// A null answer of EF_Query 0x1B (the light at an index of the renderer's current recursion level's list; the editor crash
// of 2026-11-13: main's CObjManager::GetShadowFrustumsList read +0x90 of it): the thread, CryMT's call depths, the level,
// the light counts per level, the asked index, the caller and the engine cube renders so far. FocusLog closes its file.
void LogNullLightQuery(const CallFrame* f, const uintptr_t* rbp, const char* path)
{
    const int level = *reinterpret_cast<const int*>(kRecurseLevel);
    const auto* list = reinterpret_cast<const uint8_t*>(f->rcx) + kRdLevelLights;
    const DWORD tid = GetCurrentThreadId();
    FocusLog("frame %llu: EF_Query 0x1B light %u gave null (%s; thread %s, depth %d, render-thread depth %d) at recursion level %d; "
             "light counts by level %d %d %d %d; caller %p; engine cube renders so far %llu",
             static_cast<unsigned long long>(g_frame), static_cast<uint32_t>(f->r8), path,
             tid == g_mainThread ? "main" : tid == g_rtTid ? "render" : "other", g_depth, g_rtDepth, level, *reinterpret_cast<const int*>(list + 8),
             *reinterpret_cast<const int*>(list + 24), *reinterpret_cast<const int*>(list + 40), *reinterpret_cast<const int*>(list + 56),
             reinterpret_cast<void*>(rbp[1]), static_cast<unsigned long long>(g_envCubeFaces));
}

// The same null answered by main's own list in the fill window (the game crash of 2026-11-13 06:26 at village: no log on
// that path): the index, main's level and its counts, and the 3D engine's lights (their renderer ids at +0, flags +0x1D4,
// list index +0x200), to see which light carries an id past the list and which level gave it.
void LogNullFillLight(uint32_t n, const uintptr_t* rbp)
{
    static int logged;
    if (logged >= 3)
        return;
    logged++;
    FocusLog("frame %llu: EF_Query 0x1B light %u past main's list (fill window) at main's level %d; main's counts by level 1-4: %d %d %d %d; "
             "caller %p; engine cube renders so far %llu",
             static_cast<unsigned long long>(g_frame), n, g_shadowLevel, g_fillLightCount[1], g_fillLightCount[2], g_fillLightCount[3],
             g_fillLightCount[4], reinterpret_cast<void*>(rbp[1]), static_cast<unsigned long long>(g_envCubeFaces));
    const auto* e = *reinterpret_cast<const uint8_t* const*>(k3DEngineGlobal);
    if (!e)
        return;
    const auto* lights = *reinterpret_cast<const uint8_t* const*>(e + 0x760);
    const int count = *reinterpret_cast<const int*>(e + 0x768), total = *reinterpret_cast<const int*>(e + 0x780);
    for (int i = 0; lights && i < count && i < 16; i++)
    {
        const uint8_t* l = lights + static_cast<size_t>(i) * 0x258;
        const float* p = reinterpret_cast<const float*>(l + 4);
        FocusLog("  3D engine light %d of %d (processed %d) %p: id %d, flags %x, index %d, at %.1f %.1f %.1f, radius %.2f", i, count, total,
                 static_cast<const void*>(l), *reinterpret_cast<const int*>(l), *reinterpret_cast<const uint32_t*>(l + 0x1D4),
                 *reinterpret_cast<const int*>(l + 0x200), p[0], p[1], p[2], *reinterpret_cast<const float*>(l + 0x50));
    }
    for (int level = 1; level <= 3; level++)
        for (int k = 0; k < g_fillLightCount[level] && k < 8; k++)
            FocusLog("  main's level %d light %d: %p", level, k, g_fillLights[level][k]);
}

uintptr_t HandleSpecial(uint32_t idx, CallFrame* f, const uintptr_t* rbp)
{
    if (idx >= static_cast<uint32_t>(kAuxBase))
        return HandleAux(idx, f, rbp);
    switch (idx)
    {
    case kGetViewport:
    case kGetCamera:
    case kProjectToScreen:
    case kUnProjectFromScreen: // the 3D engine, ~0.2 a frame on harbor; its nested matrix and viewport calls land here too
    case kGetModelView:
    case kGetProjection:
        // Set2DMode and the font state push matrices only, so the viewport and camera stay valid at
        // any matrix depth.
        // In fill mode the fake gets every SetCamera/SetViewport (MirrorCall), so it stays exact after sync points.
        if (f->rcx != g_renderer)
            break;
        if (!(idx == kGetViewport || idx == kGetCamera
                  ? g_fakeOwned || (!g_snapInvalid && g_snapSeq.load(std::memory_order_acquire) == g_frameSeq)
                  : SnapshotUsable()))
        {
            if (g_async)
            {
                const int r = g_snapInvalid || g_snapMatrixInvalid ? g_invalidReason : g_matrixDepth != 0 ? 2000 + g_matrixDepth : 3000;
                for (int k = 0; k < 16; k++)
                    if (g_missReason[k][0] == r || g_missReason[k][1] == 0)
                    {
                        g_missReason[k][0] = r;
                        g_missReason[k][1]++;
                        break;
                    }
            }
            break;
        }
        g_snapHits++;
        if (CryMTFillSyncVerifyOn() && g_async && FillSyncOptOn() &&
            (idx == kProjectToScreen || idx == kUnProjectFromScreen || idx == kGetModelView || idx == kGetProjection))
        {
            const bool isMat = idx == kGetModelView || idx == kGetProjection;
            float fakeMat[16] = {};
            float fakeOut[3] = {};
            CallFrame fakeFrame = *f;
            fakeFrame.rcx = reinterpret_cast<uint64_t>(g_fake);
            uint64_t fakeStack[kStackArgs];
            memcpy(fakeStack, rbp + 6, sizeof(fakeStack));
            if (isMat)
                fakeFrame.rdx = reinterpret_cast<uint64_t>(fakeMat);
            else
            {
                fakeStack[0] = reinterpret_cast<uint64_t>(&fakeOut[0]);
                fakeStack[1] = reinterpret_cast<uint64_t>(&fakeOut[1]);
                fakeStack[2] = reinterpret_cast<uint64_t>(&fakeOut[2]);
            }
            ReplayCall(g_orig[idx], &fakeFrame, fakeStack);
            WaitIdle(static_cast<int>(idx));
            const bool unjit = g_topJittered && g_topJitterWidth && g_topJitterHeight && (g_jitterX != 0.0f || g_jitterY != 0.0f);
            float* realProj = unjit ? **reinterpret_cast<float***>(g_renderer + kProjStackOffset) : nullptr;
            if (realProj)
                ApplyJitter(realProj, g_topJitterWidth, g_topJitterHeight, -1.0f);
            g_depth++;
            ReplayCall(g_orig[idx], f, rbp + 6);
            g_depth--;
            if (realProj)
                ApplyJitter(realProj, g_topJitterWidth, g_topJitterHeight, 1.0f);
            if (isMat)
            {
                const float* realMat = reinterpret_cast<const float*>(f->rdx);
                const bool ok = realMat && memcmp(fakeMat, realMat, sizeof(fakeMat)) == 0;
                char detail[160] = {};
                if (!ok && realMat)
                    sprintf_s(detail, "mat diff [0]=%.5f/%.5f [8]=%.5f/%.5f [9]=%.5f/%.5f [12]=%.5f/%.5f",
                              fakeMat[0], realMat[0], fakeMat[8], realMat[8], fakeMat[9], realMat[9], fakeMat[12], realMat[12]);
                CryMTViewVerifyNote(static_cast<int>(idx), ok, detail);
            }
            else
            {
                const float* rx = reinterpret_cast<const float*>(rbp[6]);
                const float* ry = reinterpret_cast<const float*>(rbp[7]);
                const float* rz = reinterpret_cast<const float*>(rbp[8]);
                const bool ok = rx && ry && rz &&
                                std::fabs(fakeOut[0] - *rx) <= 1e-3f &&
                                std::fabs(fakeOut[1] - *ry) <= 1e-3f &&
                                std::fabs(fakeOut[2] - *rz) <= 1e-3f;
                char detail[160] = {};
                if (!ok && rx && ry && rz)
                    sprintf_s(detail, "vec diff (%.4f,%.4f,%.4f) vs (%.4f,%.4f,%.4f)",
                              fakeOut[0], fakeOut[1], fakeOut[2], *rx, *ry, *rz);
                CryMTViewVerifyNote(static_cast<int>(idx), ok, detail);
            }
            return kHandled;
        }
        f->rcx = reinterpret_cast<uint64_t>(g_fake);
        return reinterpret_cast<uintptr_t>(g_orig[idx]);
    case kGetFrameID:
        f->rax = static_cast<uint32_t>((f->rdx & 0xFF) ? g_shadowFrameIdAll : g_shadowFrameId);
        return kHandled;
    case kSfDrawTriList:
    case kSfDrawLineStrip:
    case kSfDrawGlyphClear:
        if (QueueSfDraw(idx, f, rbp))
            return kHandled;
        g_sfFallbacks++;
        break;
    case kClearBuffer: // queued, with a copy of the colour when there is one
    {
        void* color = f->r8 ? ArenaAlloc(16) : nullptr;
        if (f->r8 && !color)
            break;
        if (color)
            memcpy(color, reinterpret_cast<const void*>(f->r8), 16);
        Command& c = BeginCommand(idx);
        c.regs = *f;
        if (color)
            c.regs.r8 = reinterpret_cast<uint64_t>(color);
        memcpy(c.stack, rbp + 6, sizeof(c.stack));
        PublishCommand();
        g_sfClears++;
        f->rax = 0;
        return kHandled;
    }
    case kDraw2dLabel:
    {
        // Draw2dLabel(x, y, size, float* color, bool center, fmt, ...) formats into 256 bytes and
        // appends to the text list; format here, queue the call with "%s".
        static const char kPercentS[] = "%s";
        char* text = static_cast<char*>(ArenaAlloc(256));
        float* color = rbp[6] ? static_cast<float*>(ArenaAlloc(16)) : nullptr;
        if (!text || (rbp[6] && !color))
            break;
        vsnprintf(text, 256, reinterpret_cast<const char*>(rbp[8]), reinterpret_cast<va_list>(const_cast<uintptr_t*>(rbp + 9)));
        if (color)
            memcpy(color, reinterpret_cast<const void*>(rbp[6]), 16);
        Command& c = BeginCommand(idx);
        c.regs = *f;
        memcpy(c.stack, rbp + 6, sizeof(c.stack));
        c.stack[0] = reinterpret_cast<uint64_t>(color);
        c.stack[2] = reinterpret_cast<uint64_t>(kPercentS);
        c.stack[3] = reinterpret_cast<uint64_t>(text);
        PublishCommand();
        f->rax = 0;
        return kHandled;
    }
    case kSwapFogFlag:
    {
        const uint8_t old = g_shadowFog;
        DeferCall(idx, f, rbp);
        g_shadowFog = static_cast<uint8_t>(f->rdx);
        f->rax = old;
        return kHandled;
    }
    case kEfQuery:
    {
        const uint32_t id = static_cast<uint32_t>(f->rdx);
        if (id == kQueryRecurseLevel)
        {
            f->rax = static_cast<uint64_t>(static_cast<int64_t>(g_shadowLevel));
            return kHandled;
        }
        // A fixed answer (Crysis6156.h): this sync point alone held main ~4.5 ms a frame at the user's village spot
        // (2026-11-12), the game update waiting for the render thread to finish the frame before.
        if (g_query17 && id == kQueryConstFlag && reinterpret_cast<uintptr_t>(g_orig[kRendererSlot201]) == kReturnFalseStub)
        {
            *reinterpret_cast<volatile uint32_t*>(kQueryFlag17) = 0;
            g_queryHits++;
            f->rax = kQueryFlag17;
            return kHandled;
        }
        // Diagnosis (2026-11-13, a crash in the editor): EF_Query 0x1B (the light at an index of the current recursion
        // level's list) gave null to main's CObjManager::GetShadowFrustumsList, which read +0x90 of it. As before (sync,
        // the original), but a null answer is logged with the level and the list's length first.
        if ((id & 0xFF) == 0x1B && GetCurrentThreadId() == g_mainThread)
        {
            if (g_async)
                NoteFillSync(-1 - static_cast<int>(idx), rbp[1], f->rdx, f->r8);
            WaitIdle(static_cast<int>(idx));
            using QueryPtrFn = uintptr_t (*)(void*, uint64_t, uint64_t);
            const uintptr_t light = reinterpret_cast<QueryPtrFn>(g_orig[idx])(reinterpret_cast<void*>(f->rcx), f->rdx, f->r8);
            if (!light)
                LogNullLightQuery(f, rbp, "main, sync");
            f->rax = light;
            return kHandled;
        }
        if (g_snapSeq.load(std::memory_order_acquire) == g_frameSeq)
            for (int q = 0; q < 4; q++)
                if (id == kSnapQueries[q])
                {
                    g_queryHits++;
                    f->rax = g_querySnap[q];
                    return kHandled;
                }
        break;
    }
    case kBeginFrame:
        DeferCall(idx, f, rbp);
        g_shadowFrameId++;
        g_shadowFrameIdAll++;
        f->rax = 0;
        return kHandled;
    case kGetDynVBPtr:
    {
        if (static_cast<int>(f->r9) != 0)
            break;
        const uint32_t verts = static_cast<uint32_t>(f->rdx);
        void* p = ArenaAlloc(verts * kDynVertexSize);
        if (!p)
        {
            g_arenaFullWaits++;
            break;
        }
        *reinterpret_cast<int*>(f->r8) = 0;
        g_dynPtr = p;
        g_dynVerts = verts;
        f->rax = reinterpret_cast<uint64_t>(p);
        return kHandled;
    }
    case kDrawDynVB:
    {
        if (!g_dynPtr)
            break;
        Command& c = BeginCommand(idx);
        c.kind = Kind::DrawDynVB;
        c.regs = *f;
        memcpy(c.stack, rbp + 6, sizeof(c.stack));
        c.payload = g_dynPtr;
        c.count = std::min<uint32_t>(g_dynVerts, static_cast<uint32_t>(f->r9));
        g_dynPtr = nullptr;
        PublishCommand();
        f->rax = 0;
        return kHandled;
    }
    }
    if (g_async) // the callers and arguments of these sync points too (crymt_stats.txt, "fill sync" lines)
        NoteFillSync(-1 - static_cast<int>(idx), rbp[1], f->rdx, f->r8);
    WaitIdle(static_cast<int>(idx));
    return reinterpret_cast<uintptr_t>(g_orig[idx]);
}
} // namespace

// Main, at BeginFrame: the engine would change the display mode in it (kRendererModeCvars). On the render thread its window
// calls (DXGI's ResizeTarget, SetWindowPos, ShowWindow..) wait for main's answer, and a listener of the size event on main
// that uses the renderer waits for the render thread: the picture stopped for good at r_Width in a window (2026-11-25).
// Such a BeginFrame runs on main, the render thread idle, as the game runs it.
bool ModeChangePending()
{
    static int inRow;
    if (g_editor || !g_renderer || inRow > 120)
        return false;
    const auto* r = reinterpret_cast<const uint8_t*>(g_renderer);
    void* const* cvars = reinterpret_cast<void* const*>(r + kRendererModeCvars);
    int v[4];
    for (int i = 0; i < 4; i++)
    {
        if (!cvars[i])
            return false;
        v[i] = (*reinterpret_cast<int (***)(void*)>(cvars[i]))[1](cvars[i]);
    }
    const bool pending = v[0] != *reinterpret_cast<const int*>(r + kRendererWidth) || v[1] != *reinterpret_cast<const int*>(r + kRendererHeight) ||
                         v[2] != r[kRendererFullscreen] || v[3] != *reinterpret_cast<const int*>(r + kRendererColorBits);
    inRow = pending ? inRow + 1 : 0; // a mode the renderer never takes must not keep every frame's BeginFrame on main
    if (pending && inRow <= 3)
        FocusLog("frame %llu: display mode change (%d x %d fullscreen %d, %d bits; now %d x %d %d %d): BeginFrame on main",
                 static_cast<unsigned long long>(g_frame), v[0], v[1], v[2], v[3], *reinterpret_cast<const int*>(r + kRendererWidth),
                 *reinterpret_cast<const int*>(r + kRendererHeight), r[kRendererFullscreen], *reinterpret_cast<const int*>(r + kRendererColorBits));
    return pending;
}

// rbp points at the gate's saved rbp: [1] is the caller's return address, [6..] its stack arguments.
extern "C" uintptr_t GateC(uint32_t idx, CallFrame* f, const uintptr_t* rbp)
{
    const uintptr_t orig = reinterpret_cast<uintptr_t>(g_orig[idx]);
    // CREMesh for a chunk of a mesh main edits directly (SetChunk -> slot 27 -> EF_CreateRE(9), renderer code calling
    // the renderer): from the pool, since a constructor here would race the render thread on the element list.
    if (idx == kCreateRE && g_terrainOwn && static_cast<int>(f->rdx) == kRETypeMesh && g_fillWindow && g_async &&
        GetCurrentThreadId() == g_mainThread)
    {
        if (!g_rePool.empty())
        {
            f->rax = reinterpret_cast<uint64_t>(g_rePool.back());
            g_rePool.pop_back();
            g_rePoolUsed++;
            return kHandled;
        }
        g_rePoolEmpty++;
        WaitIdle(static_cast<int>(idx));
        return orig;
    }
    // Diagnosis (the editor crash of 2026-11-13, twice, after game mode on / off / on): a null EF_Query 0x1B answer on the
    // paths that go straight to the renderer (another thread, main inside a renderer call) is logged as on main's.
    if (idx == kEfQuery && (f->rdx & 0xFF) == 0x1B && (GetCurrentThreadId() != g_mainThread || g_depth != 0))
    {
        using QueryPtrFn = uintptr_t (*)(void*, uint64_t, uint64_t);
        const uintptr_t light = reinterpret_cast<QueryPtrFn>(orig)(reinterpret_cast<void*>(f->rcx), f->rdx, f->r8);
        if (!light)
            LogNullLightQuery(f, rbp, "straight to the renderer");
        f->rax = light;
        return kHandled;
    }
    if (idx == kAddDLight && g_cubeRendering && f->rdx && GetCurrentThreadId() == g_rtTid)
    {
        if (g_cubeLightIdCount < static_cast<int>(sizeof(g_cubeLightIds) / sizeof(g_cubeLightIds[0])))
        {
            auto* light = reinterpret_cast<int*>(f->rdx);
            g_cubeLightIds[g_cubeLightIdCount++] = {light, *light};
        }
        else
            g_cubeIdsOverflow++;
    }
    if (GetCurrentThreadId() != g_mainThread || g_depth != 0)
        return orig;
    const uintptr_t ret = rbp[1];
    if (ret - kRenderBase < kRenderSize)
        return orig;

    if (g_mode != 2)
    {
        if (g_inWindow)
        {
            if (g_frame == g_traceFrame && g_traceCount < kMaxTrace)
                g_trace[g_traceCount++] = {idx, ret, f->rdx, Now() - g_windowStart};
            if (idx == kEfQuery)
                g_queryHist[f->rdx & 0xFF]++;
            SlotStats& s = g_slots[idx];
            s.calls++;
            if (s.stamp != g_frame)
            {
                s.stamp = g_frame;
                s.framesSeen++;
                s.firstSum += Now() - g_windowStart;
            }
        }
        return orig;
    }

    if (IsMirrored(idx, f))
        return MirrorCall(idx, f, rbp);
    if (g_fillWindow)
        switch (idx)
        {
        case kStartEf:
            // The flush draws copies of the lights, so the frame start is queued; main tracks the level and
            // its own light counter for the ids.
            DeferCall(idx, f, rbp);
            if (g_shadowLevel == 0)
                g_fogContribs = 0;
            if (g_shadowLevel >= 0 && g_shadowLevel < 8)
                g_fillLightCount[g_shadowLevel + 1] = 0;
            g_shadowLevel++;
            f->rax = 0;
            return kHandled;
        case kResetLevelField:
            if (g_shadowLevel >= 0 && g_shadowLevel <= 8)
                g_fillLightCount[g_shadowLevel] = 0; // it zeroes the level's light count
            [[fallthrough]];
        case kUpdateDLight:
            DeferCall(idx, f, rbp);
            f->rax = 0;
            return kHandled;
        case kIsFakeDLight:
            return orig;
        case kAddDLight:
            return DeferAddDLight(idx, f, rbp);
        case kEfGetObject:
            if ((f->rdx & 0xFF) && static_cast<int32_t>(f->r8) < 0)
                return ProxyGetObject(f);
            // A permanent object by id (render nodes such as clouds, 3D+0x97018): only adds it to the frame's list.
            if (!(f->rdx & 0xFF) && static_cast<uint32_t>(f->r8) < kPermObjectMax)
                if (void* obj = g_permObjects[static_cast<uint32_t>(f->r8)].load(std::memory_order_relaxed))
                {
                    DeferCall(idx, f, rbp);
                    f->rax = reinterpret_cast<uint64_t>(obj);
                    g_frameObjects.push_back(f->rax);
                    g_permQueued++;
                    return kHandled;
                }
            break;
        case kEfQuery:
            // 0x1B: the n-th light of the recursion level (renderer+0xF40 + level*16), 0 past the end.
            if (static_cast<uint32_t>(f->rdx) == kQueryLevelLight && g_shadowLevel >= 1 && g_shadowLevel <= 8)
            {
                const uint32_t n = static_cast<uint32_t>(f->r8);
                f->rax = n < static_cast<uint32_t>(g_fillLightCount[g_shadowLevel]) ? reinterpret_cast<uint64_t>(g_fillLights[g_shadowLevel][n]) : 0;
                g_levelLightQueries++;
                if (!f->rax)
                    LogNullFillLight(n, rbp);
                return kHandled;
            }
            break;
        case kCreateRenderMesh:
            if (g_terrainOwn && g_async && g_meshListHooked)
            {
                // Only system copies (no external vertex container p13, no p15); precache p16 off, so the render thread
                // creates the buffers when it first draws the mesh. The new mesh belongs to main for this fill window.
                auto* stack = const_cast<uint64_t*>(reinterpret_cast<const uint64_t*>(rbp + 6));
                if (stack[8] == 0 && (stack[10] & 0xFF) == 0)
                {
                    stack[11] &= ~uint64_t{0xFF};
                    g_inMeshCreate = true;
                    g_depth++;
                    ReplayCall(g_orig[idx], f, rbp + 6);
                    g_depth--;
                    g_inMeshCreate = false;
                    if (f->rax)
                    {
                        g_mainMeshes.push_back(f->rax);
                        g_mainMeshesCreated++;
                    }
                    return kHandled;
                }
            }
            break;
        case kEfAddEf:
            // A chunk element of a mesh main created: the render thread will use the mesh from now on.
            if (!g_mainMeshes.empty() && f->rdx && *reinterpret_cast<const uintptr_t*>(f->rdx) == kREMeshVtable)
                HandOffMesh(*reinterpret_cast<const uintptr_t*>(f->rdx + 0x48));
            if (IsProxy(f->r9))
                return RecordProxyAddEf(idx, f, rbp);
            if (f->r8 && !InProxyPool(f->r9))
            {
                // A permanent or real object: only the shader item needs a copy.
                auto* item = static_cast<uint8_t*>(ArenaAlloc(0x18));
                if (!item)
                    break;
                memcpy(item, reinterpret_cast<const void*>(f->r8), 0x18);
                Command& c = BeginCommand(idx);
                c.regs = *f;
                c.regs.r8 = reinterpret_cast<uint64_t>(item);
                memcpy(c.stack, rbp + 6, sizeof(c.stack));
                PublishCommand();
                f->rax = 0;
                return kHandled;
            }
            break;
        case kAddPolygon:
            if (DeferAddPolygon(idx, f, rbp))
                return kHandled;
            break;
        case kAddParticles:
            if (DeferAddParticles(idx, f, rbp))
                return kHandled;
            break;
        case kSetFog:
            if (rbp[6])
                if (auto* color = static_cast<float*>(ArenaAlloc(16)))
                {
                    memcpy(color, reinterpret_cast<const void*>(rbp[6]), 12);
                    Command& c = BeginCommand(idx);
                    c.regs = *f;
                    memcpy(c.stack, rbp + 6, sizeof(c.stack));
                    c.stack[0] = reinterpret_cast<uint64_t>(color);
                    PublishCommand();
                    f->rax = 0;
                    return kHandled;
                }
            break;
        case kAddFillLight:
            // C3DEngine::PrepareLightSourcesForRendering (3D+0x102DD3) once a fill light; it was a sync point every frame
            // at the user's village spot (2026-11-12). Queued with a copy of the light, as the render thread appends it.
            // CRYMT_FILLLIGHTQ=0 keeps the sync point (A/B for the GPU hangs of 2026-11-12).
            if (g_fillLightQueue && g_async && f->rdx)
                if (auto* light = static_cast<uint8_t*>(ArenaAlloc(kFillLightBytes)))
                {
                    memcpy(light, reinterpret_cast<const void*>(f->rdx), kFillLightBytes);
                    Command& c = BeginCommand(idx);
                    c.regs = *f;
                    c.regs.rdx = reinterpret_cast<uint64_t>(light);
                    memcpy(c.stack, rbp + 6, sizeof(c.stack));
                    PublishCommand();
                    g_fillLightsQueued++;
                    f->rax = 0;
                    return kHandled;
                }
            break;
        case kSetTerrainAONodes:
            if (f->rdx)
            {
                // PodArray: elements, count, allocated. The engine refills its array every frame.
                const auto* src = reinterpret_cast<const uint8_t*>(f->rdx);
                const int count = *reinterpret_cast<const int*>(src + 8);
                auto* arr = static_cast<uint8_t*>(ArenaAlloc(16));
                auto* elems = count > 0 ? static_cast<uint8_t*>(ArenaAlloc(static_cast<size_t>(count) * kSectorTextureSetBytes)) : nullptr;
                if (arr && count >= 0 && (count == 0 || elems))
                {
                    if (count)
                        memcpy(elems, *reinterpret_cast<const void* const*>(src), static_cast<size_t>(count) * kSectorTextureSetBytes);
                    *reinterpret_cast<uint8_t**>(arr) = elems;
                    reinterpret_cast<int*>(arr)[2] = count;
                    reinterpret_cast<int*>(arr)[3] = count;
                    Command& c = BeginCommand(idx);
                    c.regs = *f;
                    c.regs.rdx = reinterpret_cast<uint64_t>(arr);
                    memcpy(c.stack, rbp + 6, sizeof(c.stack));
                    PublishCommand();
                    f->rax = 0;
                    return kHandled;
                }
            }
            break;
        case kPushFogContrib:
            if (auto* color = static_cast<uint8_t*>(ArenaAlloc(16)))
                if (auto* expect = static_cast<uint32_t*>(ArenaAlloc(sizeof(uint32_t))))
                {
                    memcpy(color, reinterpret_cast<const void*>(f->rdx), 16);
                    *expect = g_fogContribs < 0xFFFF ? g_fogContribs++ : 0xFFFF;
                    Command& c = BeginCommand(idx);
                    c.regs = *f;
                    c.regs.rdx = reinterpret_cast<uint64_t>(color);
                    memcpy(c.stack, rbp + 6, sizeof(c.stack));
                    c.payload = expect;
                    PublishCommand();
                    g_fogQueued++;
                    f->rax = *expect;
                    return kHandled;
                }
            break;
        }
    if (idx == kDownloadToVideoMemory && g_fillOn && DeferTextureUpdate(idx, f, rbp))
        return kHandled;
    if (!g_editor && idx == kReadFrameBuffer && D3DLayerPacketsAvailable() && f->rdx)
    {
        auto* const pRGB = reinterpret_cast<uint8_t*>(f->rdx);
        const int nImageX = static_cast<int>(f->r8);
        const int nSizeX = static_cast<int>(f->r9);
        const int nSizeY = static_cast<int>(rbp[6]);
        const int eRBType = static_cast<int>(rbp[7]);
        const bool bRGBA = (rbp[8] & 0xFF) != 0;
        const int nScaledX = static_cast<int>(rbp[9]);
        const int nScaledY = static_cast<int>(rbp[10]);
        const int dstW = nScaledX > 0 ? nScaledX : nSizeX;
        const int dstH = nScaledY > 0 ? nScaledY : nSizeY;
        if (eRBType == 0 && nImageX > 0 && dstW > 0 && dstH > 0 && dstW <= 512 && dstH <= 512 && dstW <= nImageX &&
            D3DLayerReadThumbnail(pRGB, nImageX, dstW, dstH, bRGBA))
        {
            g_saveThumbFastHits++;
            f->rax = 0;
            return kHandled;
        }
    }
    // Queued calls get their proxies replaced on the render thread (ExecuteCommand); snapshot queries ignore
    // their argument. Any other renderer call that gets a proxy runs after a sync point on the real object.
    const bool snapQuery = idx == kEfQuery && (IsSnapQuery(static_cast<uint32_t>(f->rdx)) || (f->rdx & 0xFF) == kQueryRecurseLevel);
    // Direct slots are getters without object arguments: their registers past the real arguments hold whatever the
    // caller left there.
    if (g_fillWindow && g_proxyUsed && g_policy[idx] != kDefer && g_policy[idx] != kDirect && !snapQuery &&
        idx < static_cast<uint32_t>(kAuxBase) &&
        HasProxyArg(&f->rdx, 3, rbp + 6, ProxyStackArgs(idx)))
    {
        if (idx == kEfQuery)
            g_proxyQueryHist[f->rdx & 0xFF]++;
        // Any other renderer call that gets a proxy runs after the render thread caught up, on the real object.
        if (g_async)
            NoteFillSync(-1 - static_cast<int>(idx), ret, f->rdx, f->r8);
        WaitIdle(static_cast<int>(idx));
        TranslateProxies(&f->rdx, 3, const_cast<uint64_t*>(reinterpret_cast<const uint64_t*>(rbp + 6)), ProxyStackArgs(idx));
    }
    const uint8_t policy = idx == kBeginFrame && ModeChangePending() ? static_cast<uint8_t>(kSync) : g_policy[idx];
    if (policy == kDirect)
        return orig;
    if (policy == kSync || (!g_async && (g_frame < g_warmupFrames || (policy == kSpecial && !IsSpecialMutator(idx)))))
    {
        // Run the call here and track the depth, so engine code it calls back into executes inline
        // instead of being queued behind it.
        if (g_async) // also outside the fill window: sync sites of the game update
            NoteFillSync(-1 - static_cast<int>(idx), ret, f->rdx, f->r8);
        WaitIdle(static_cast<int>(idx));
        g_depth++;
        ReplayCall(g_orig[idx], f, rbp + 6);
        g_depth--;
        if (idx == kPushFogContrib && static_cast<uint16_t>(f->rax) != 0xFFFF)
            g_fogContribs = static_cast<uint16_t>(f->rax) + 1u;
        return kHandled;
    }
    if (!g_async)
        RefreshShadows();
    if (policy == kDefer)
    {
        DeferCall(idx, f, rbp);
        f->rax = 0;
        return kHandled;
    }
    return HandleSpecial(idx, f, rbp);
}

namespace
{
int HookGameSpyLookups(uintptr_t cryNetwork); // below, with OnDll
int g_gameSpySlotWrites; // its writes of the hook into CryNetwork's slot (2 = the load-time one was bound over)
using EndEfFn = void*(__fastcall*)(void*, void*, void*, void*);

struct RenderWorker
{
    HANDLE thread = nullptr;
    HANDLE wake = nullptr;
    HANDLE done = nullptr;
    void* args[4] = {};
    void* result = nullptr;
    unsigned int mxcsr = 0;
    unsigned int x87 = 0;
};
RenderWorker g_worker;

DWORD WINAPI RenderWorkerMain(void*)
{
    for (;;)
    {
        WaitForSingleObject(g_worker.wake, INFINITE);
        _mm_setcsr(g_worker.mxcsr);
        _controlfp_s(nullptr, g_worker.x87, _MCW_PC | _MCW_RC | _MCW_EM);
        g_topStart = Now();
        g_frameLastNestedEnd = g_topStart;
        g_worker.result = reinterpret_cast<EndEfFn>(g_orig[kEndEf3DSlot])(g_worker.args[0], g_worker.args[1], g_worker.args[2], g_worker.args[3]);
        g_topTicks += Now() - g_topStart;
        g_lastNestedEndTicks += g_frameLastNestedEnd - g_topStart;
        g_topCount++;
        SetEvent(g_worker.done);
    }
}

void* CallEndEfOnWorker(void* self, void* a, void* b, void* c)
{
    if (!g_worker.thread)
    {
        g_worker.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_worker.done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_worker.thread = CreateThread(nullptr, 16 * 1024 * 1024, RenderWorkerMain, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    }
    g_worker.args[0] = self;
    g_worker.args[1] = a;
    g_worker.args[2] = b;
    g_worker.args[3] = c;
    g_worker.mxcsr = _mm_getcsr();
    _controlfp_s(&g_worker.x87, 0, 0);
    SetEvent(g_worker.wake);
    WaitForSingleObject(g_worker.done, INFINITE);
    return g_worker.result;
}

uint64_t RecKey(uintptr_t caster, uintptr_t frustum)
{
    return static_cast<uint64_t>(caster) * 0x9E3779B97F4A7C15ull ^ frustum;
}

// Shadow caster census (CRYMT_CASTERCENSUS=1): at dispatch, render thread idle, the casters main gathered for each
// shadow frustum of the frame's lights. Per sun cascade: how many, how many whose shadow cannot reach the view (the
// caster's bounding sphere swept 300 m along the sunlight never enters the camera's cone), how many tiny (bounding
// sphere under two texels of that cascade, its size taken from the frustum), and which classes they are (RTTI). For
// culling casters by the light-extruded view and by size (the user's video on KCD2, NOTES).
bool g_casterCensus;
struct CensusCascade
{
    uint64_t frames, casters, outOfView, tiny, both;
};
CensusCascade g_census[8];
uint64_t g_censusFrames, g_censusLocalFrustums, g_censusLocalCasters, g_censusUnique, g_censusMulti;
std::unordered_map<uintptr_t, uint64_t> g_censusClasses[8]; // vtable -> casters
uint8_t g_censusFrustumDump[8][0x180];
bool g_censusDumped;
float g_censusSunDir[3];

const char* RttiName(uintptr_t vtable)
{
    static std::unordered_map<uintptr_t, std::string> names;
    auto it = names.find(vtable);
    if (it != names.end())
        return it->second.c_str();
    std::string name = "?";
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(vtable), &mod) && mod)
    {
        const auto base = reinterpret_cast<uintptr_t>(mod);
        const auto col = reinterpret_cast<const uint32_t*>(reinterpret_cast<const uintptr_t*>(vtable)[-1]);
        if (col && (col[0] == 0 || col[0] == 1))
            name = reinterpret_cast<const char*>(base + col[3] + 16);
    }
    return names.emplace(vtable, name).first->second.c_str();
}

void CasterCensus(uint8_t* renderer)
{
    if (!g_casterCensus || *reinterpret_cast<const int*>(kShadowPrepGlobal) == 0)
        return;
    const uint8_t* list = renderer + kRdLevelLights + 16;
    auto** lights = *reinterpret_cast<uint8_t** const*>(list);
    const int count = *reinterpret_cast<const int*>(list + 8);
    void* sys = *reinterpret_cast<void* const*>(kRenderSystemGlobal);
    if (!lights || !sys)
        return;
    using MatrixFn = const float*(__fastcall*)(void*);
    const float* cam = reinterpret_cast<MatrixFn>((*static_cast<void***>(sys))[0x280 / 8])(sys);
    const float eye[3] = {cam[3], cam[7], cam[11]};
    float fwd[3] = {cam[1], cam[5], cam[9]};
    const float fl = sqrtf(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
    if (fl < 1e-4f)
        return;
    for (float& v : fwd)
        v /= fl;
    // The view cone: vertical FOV 60 degrees (the main camera's, SetCamera census) and the viewport's aspect.
    const int* vp = reinterpret_cast<const int*>(renderer + kViewportOffset);
    const float aspect = vp[3] > 0 ? static_cast<float>(vp[2]) / static_cast<float>(vp[3]) : 16.0f / 9.0f;
    const float tanH = tanf(0.5236f), tanW = tanH * aspect;
    const float cone = atanf(sqrtf(tanH * tanH + tanW * tanW));
    g_censusFrames++;
    std::unordered_map<uintptr_t, int> seen;
    for (int i = 0; i < count; i++)
    {
        uint8_t* light = lights[i];
        if (!light)
            continue;
        const uint32_t flags = *reinterpret_cast<const uint32_t*>(light + kLightFlags);
        if (!(flags & 0x10))
            continue;
        const bool sun = (flags & kLightFlagSun) != 0;
        float dir[3] = {0, 0, -1};
        if (sun)
        {
            const float* o = reinterpret_cast<const float*>(light + kLightOrigin);
            float d[3] = {eye[0] - o[0], eye[1] - o[1], eye[2] - o[2]};
            const float dl = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (dl > 1.0f)
                for (int j = 0; j < 3; j++)
                    dir[j] = d[j] / dl;
            memcpy(g_censusSunDir, dir, sizeof(dir));
        }
        auto** frustums = *reinterpret_cast<uint8_t** const*>(light + kLightFrustums);
        for (int k = 0; frustums && k < 8 && frustums[k]; k++)
        {
            uint8_t* frustum = frustums[k];
            if (sun && !g_censusDumped)
                memcpy(g_censusFrustumDump[k], frustum, sizeof(g_censusFrustumDump[k]));
            const uint8_t* casters = *reinterpret_cast<const uint8_t* const*>(frustum + kFrustumCasters);
            if (!casters)
                continue;
            auto** data = *reinterpret_cast<uint8_t** const*>(casters);
            const int n = *reinterpret_cast<const int*>(casters + 8);
            if (!sun)
            {
                g_censusLocalFrustums++;
                g_censusLocalCasters += n > 0 ? n : 0;
                continue;
            }
            // The cascade's texel: its frustum's radius over the shadow map size, from the census dump once known;
            // until then the Very High layout: e_gsm_range 3 m, x3 a cascade, 1024 texels.
            const float radius = 3.0f * powf(3.0f, static_cast<float>(k));
            const float texel = 2.0f * radius / 1024.0f;
            CensusCascade& cc = g_census[k];
            cc.frames++;
            for (int c = 0; c < n && data; c++)
            {
                uint8_t* caster = data[c];
                if (!caster)
                    continue;
                seen[reinterpret_cast<uintptr_t>(caster)]++;
                g_censusClasses[k][*reinterpret_cast<const uintptr_t*>(caster)]++;
                float box[6] = {};
                using BoxFn = void(__fastcall*)(void*, float*);
                reinterpret_cast<BoxFn>((*reinterpret_cast<void***>(caster))[2])(caster, box);
                const float centre[3] = {(box[0] + box[3]) * 0.5f, (box[1] + box[4]) * 0.5f, (box[2] + box[5]) * 0.5f};
                const float ext[3] = {box[3] - box[0], box[4] - box[1], box[5] - box[2]};
                const float r = 0.5f * sqrtf(ext[0] * ext[0] + ext[1] * ext[1] + ext[2] * ext[2]);
                bool visible = false;
                for (int s = 0; s <= 32 && !visible; s++)
                {
                    const float t = 300.0f * static_cast<float>(s) / 32.0f;
                    const float v[3] = {centre[0] + dir[0] * t - eye[0], centre[1] + dir[1] * t - eye[1], centre[2] + dir[2] * t - eye[2]};
                    const float d = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
                    if (d <= r + 0.5f)
                    {
                        visible = true;
                        break;
                    }
                    const float cosA = (v[0] * fwd[0] + v[1] * fwd[1] + v[2] * fwd[2]) / d;
                    const float angle = acosf(cosA > 1.0f ? 1.0f : cosA < -1.0f ? -1.0f : cosA);
                    visible = angle - asinf(r / d < 1.0f ? r / d : 1.0f) <= cone;
                }
                const bool tiny = 2.0f * r < 2.0f * texel;
                cc.casters++;
                cc.outOfView += visible ? 0 : 1;
                cc.tiny += tiny ? 1 : 0;
                cc.both += (!visible && tiny) ? 1 : 0;
            }
        }
    }
    g_censusDumped = true;
    g_censusUnique += seen.size();
    for (const auto& [caster, times] : seen)
        g_censusMulti += times > 1 ? 1 : 0;
}

void PrintCasterCensus(FILE* f)
{
    if (!g_casterCensus || !g_censusFrames)
        return;
    const double frames = static_cast<double>(g_censusFrames);
    fprintf(f, "shadow caster census over %llu frames (sun dir %.2f %.2f %.2f): unique casters %.1f/frame, in 2+ cascades %.1f/frame; "
               "other lights' frustums %.2f/frame with %.1f casters\n",
            static_cast<unsigned long long>(g_censusFrames), g_censusSunDir[0], g_censusSunDir[1], g_censusSunDir[2], g_censusUnique / frames,
            g_censusMulti / frames, g_censusLocalFrustums / frames, g_censusLocalCasters / frames);
    for (int k = 0; k < 8; k++)
    {
        const CensusCascade& cc = g_census[k];
        if (!cc.frames)
            continue;
        const double n = static_cast<double>(cc.casters);
        fprintf(f, "  cascade %d: %.1f casters/frame, shadow cannot reach the view %.1f%%, tiny %.1f%%, both %.1f%%; classes:", k,
                n / cc.frames, n ? 100.0 * cc.outOfView / n : 0.0, n ? 100.0 * cc.tiny / n : 0.0, n ? 100.0 * cc.both / n : 0.0);
        std::vector<std::pair<uint64_t, uintptr_t>> top;
        for (const auto& [vt, cnt] : g_censusClasses[k])
            top.push_back({cnt, vt});
        std::sort(top.rbegin(), top.rend());
        for (size_t j = 0; j < top.size() && j < 6; j++)
            fprintf(f, " %s %.1f%%", RttiName(top[j].second), n ? 100.0 * top[j].first / n : 0.0);
        fprintf(f, "\n    frustum bytes 0..0x180 (floats / ints):");
        const auto* fl = reinterpret_cast<const float*>(g_censusFrustumDump[k]);
        const auto* in = reinterpret_cast<const int*>(g_censusFrustumDump[k]);
        for (int w = 0; w < 0x180 / 4; w++)
            fprintf(f, "%s%x:%g/%d", w % 8 == 0 ? "\n     " : " ", w * 4, fl[w], in[w]);
        fprintf(f, "\n");
    }
}

// Load overlay (CRYMT_OVERLAY=1; Ctrl+F11 toggles): frame time, work and waits of main and the render thread, CPU use
// of the busiest game threads and of every logical core, refreshed twice a second, drawn with Draw2dLabel.
struct OverlayThread
{
    DWORD tid;
    uint64_t cpu; // 100 ns units, user + kernel
};
void PatchDeviceVtable(void* device);

struct Overlay
{
    bool on;
    bool keyWasDown;
    int64_t lastTick;
    uint64_t lastFrame, lastMainWait, lastBarrierWait, lastRtBusy;
    std::vector<OverlayThread> threads;
    std::vector<uint64_t> coreIdle, coreTotal;
    char lines[7][320];
    int lineCount;
};
Overlay g_overlay;

using NtQuerySystemInformationFn = LONG(WINAPI*)(ULONG, void*, ULONG, ULONG*);
using NtQueryInformationThreadFn = LONG(WINAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);

// The module a thread was started in (its Win32 start address), for a short label.
void ThreadModule(HANDLE h, char* out, size_t size)
{
    static auto query = reinterpret_cast<NtQueryInformationThreadFn>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread"));
    void* start = nullptr;
    HMODULE mod = nullptr;
    char path[MAX_PATH] = "?";
    if (query && query(h, 9, &start, sizeof(start), nullptr) == 0 &&
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(start), &mod))
        GetModuleFileNameA(mod, path, sizeof(path));
    const char* base = strrchr(path, '\\');
    snprintf(out, size, "%s", base ? base + 1 : path);
    if (char* dot = strrchr(out, '.'))
        *dot = 0;
}

void RefreshOverlay()
{
    Overlay& o = g_overlay;
    const int64_t now = Now();
    const double ms = (now - o.lastTick) * g_qpcToMs;
    const uint64_t frames = g_frame - o.lastFrame;
    const uint64_t rtBusy = g_rtBusyTicks.load(std::memory_order_relaxed);
    if (o.lastTick && frames)
    {
        const double f = static_cast<double>(frames);
        snprintf(o.lines[0], sizeof(o.lines[0]), "CryMT  %.0f FPS  frame %.2f ms", f * 1000.0 / ms, ms / f);
        const double barrier = (g_preWaitTicks - o.lastBarrierWait) * g_qpcToMs / f;
        const double syncs = (g_mainWaitTicks - o.lastMainWait) * g_qpcToMs / f;
        snprintf(o.lines[1], sizeof(o.lines[1]), "main    work %.2f ms   waits for render thread %.2f ms (shadow barrier %.2f, syncs %.2f)",
                 ms / f - barrier - syncs, barrier + syncs, barrier, syncs);
        const double busy = (rtBusy - o.lastRtBusy) * g_qpcToMs / f;
        snprintf(o.lines[2], sizeof(o.lines[2]), "render  work %.2f ms   idle %.2f ms", busy, std::max(0.0, ms / f - busy));
    }
    // Threads of this process: CPU in the last interval, as % of one core.
    std::vector<OverlayThread> threads;
    struct Top
    {
        double pct;
        char name[48];
    } top[5] = {};
    double total = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{sizeof(te)};
    for (BOOL ok = snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
    {
        if (te.th32OwnerProcessID != GetCurrentProcessId())
            continue;
        HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!h)
            continue;
        FILETIME c, e, k, u;
        if (GetThreadTimes(h, &c, &e, &k, &u))
        {
            const uint64_t cpu = (static_cast<uint64_t>(k.dwHighDateTime) << 32 | k.dwLowDateTime) +
                                 (static_cast<uint64_t>(u.dwHighDateTime) << 32 | u.dwLowDateTime);
            threads.push_back({te.th32ThreadID, cpu});
            for (const OverlayThread& old : o.threads)
                if (old.tid == te.th32ThreadID && o.lastTick)
                {
                    const double pct = (cpu - old.cpu) / (ms * 100.0); // 100 ns units over ms * 10000, in %
                    total += pct;
                    Top t{pct, {}};
                    if (te.th32ThreadID == g_mainThread)
                        snprintf(t.name, sizeof(t.name), "main");
                    else if (te.th32ThreadID == g_rtTid)
                        snprintf(t.name, sizeof(t.name), "render");
                    else
                        ThreadModule(h, t.name, sizeof(t.name));
                    for (int i = 0; i < 5; i++)
                        if (t.pct > top[i].pct)
                        {
                            std::swap(t, top[i]);
                        }
                    break;
                }
        }
        CloseHandle(h);
    }
    if (snap != INVALID_HANDLE_VALUE)
        CloseHandle(snap);
    o.threads = std::move(threads);
    int n = snprintf(o.lines[3], sizeof(o.lines[3]), "threads %.0f%% of a core in all:", total);
    for (const Top& t : top)
        if (t.pct >= 1.0 && n < static_cast<int>(sizeof(o.lines[3])) - 40)
            n += snprintf(o.lines[3] + n, sizeof(o.lines[3]) - n, "  %s %.0f%%", t.name, t.pct);
    // Logical cores: busy share since the last refresh (SystemProcessorPerformanceInformation).
    struct CorePerf
    {
        LARGE_INTEGER idle, kernel, user, reserved[2];
        ULONG reserved2;
    };
    static auto querySys = reinterpret_cast<NtQuerySystemInformationFn>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation"));
    CorePerf perf[128];
    ULONG got = 0;
    o.lineCount = 4;
    if (querySys && querySys(8, perf, sizeof(perf), &got) == 0)
    {
        const size_t cores = got / sizeof(CorePerf);
        const bool have = o.coreIdle.size() == cores;
        o.coreIdle.resize(cores);
        o.coreTotal.resize(cores);
        int line = 4;
        int len = snprintf(o.lines[line], sizeof(o.lines[line]), "cores %%:");
        for (size_t i = 0; i < cores; i++)
        {
            const uint64_t idle = perf[i].idle.QuadPart;
            const uint64_t tot = perf[i].kernel.QuadPart + perf[i].user.QuadPart; // kernel includes idle
            if (have && tot > o.coreTotal[i])
            {
                const double busy = 100.0 * (1.0 - static_cast<double>(idle - o.coreIdle[i]) / (tot - o.coreTotal[i]));
                if (i == cores / 2 && cores > 16 && line == 4)
                {
                    line = 5;
                    len = snprintf(o.lines[line], sizeof(o.lines[line]), "        ");
                }
                len += snprintf(o.lines[line] + len, sizeof(o.lines[line]) - len, " %3.0f", std::max(0.0, busy));
            }
            o.coreIdle[i] = idle;
            o.coreTotal[i] = tot;
        }
        o.lineCount = line + 1;
    }
    if (g_dlssOn && o.lineCount < 7)
    {
        Dx12AaDiag d{};
        Dx12GetAaDiag(&d);
        snprintf(o.lines[o.lineCount++], sizeof(o.lines[0]),
                 "AA: sc %llu ok %llu | skip nb %llu sz %llu inv %llu ef %llu | fb %llu rst %llu vp %llu | ref %llu/%llu/%llu/%llu/%llu lv %llu rjm %llu fj %llu",
                 static_cast<unsigned long long>(d.scenes), static_cast<unsigned long long>(d.applied),
                 static_cast<unsigned long long>(d.skipNoBind), static_cast<unsigned long long>(d.skipSize),
                 static_cast<unsigned long long>(d.skipInvalid), static_cast<unsigned long long>(d.skipEvalFail),
                 static_cast<unsigned long long>(d.fallbackTarget), static_cast<unsigned long long>(d.targetResets),
                 static_cast<unsigned long long>(d.depthVpFix),
                 static_cast<unsigned long long>(g_aaRefuse[2].load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_aaRefuse[3].load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_aaRefuse[4].load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_aaRefuse[5].load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_aaRefuse[6].load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_aaCamSkipLevel.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_aaRejitterMiss.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_aaFlushJitterFix.load(std::memory_order_relaxed)));
    }
    o.lastTick = now;
    o.lastFrame = g_frame;
    o.lastMainWait = g_mainWaitTicks;
    o.lastBarrierWait = g_preWaitTicks;
    o.lastRtBusy = rtBusy;
}

void DrawOverlay(void* renderer)
{
    Overlay& o = g_overlay;
    const bool down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F11) & 0x8000);
    if (down && !o.keyWasDown)
        o.on = !o.on;
    o.keyWasDown = down;
    if (!o.on)
        return;
    if (g_editor)
    {
        const uint64_t mainVp = g_mainViewport.load(std::memory_order_acquire);
        const int* vp = reinterpret_cast<const int*>(static_cast<const uint8_t*>(renderer) + kViewportOffset);
        if (reinterpret_cast<uintptr_t>(renderer) != g_mainRenderer.load(std::memory_order_acquire) || !mainVp || !ValidViewportRect(vp) ||
            PackViewportRect(vp) != mainVp || vp[2] < 640 || vp[3] < 360)
            return;
    }
    if ((Now() - o.lastTick) * g_qpcToMs >= 500.0 || !o.lastTick)
        RefreshOverlay();
    using Draw2dLabelFn = void (*)(void*, float, float, float, const float*, bool, const char*, ...);
    const auto draw = reinterpret_cast<Draw2dLabelFn>((*static_cast<void***>(renderer))[kDraw2dLabel]);
    static const float kColor[4] = {0.4f, 1.0f, 0.4f, 1.0f};
    for (int i = 0; i < o.lineCount; i++)
        if (o.lines[i][0])
            draw(renderer, 10.0f, 120.0f + 20.0f * i, 1.7f, kColor, false, "%s", o.lines[i]);
}

// Object motion at any preset (CRYMT_OMB_ANYPRESET, 1 the default, with DLSS; 2026-11-13): the engine draws its object
// motion blur pass (moving objects and the first-person view with their previous transforms: CryMT's motion vectors
// take them from it) only at r_MotionBlur 3 or more (Very High; High sets 1), or 5 in editor viewports (0x38065CDD).
// The 3 entry gates (0x380AB268 "> 1", FUN_38065C70 at 0x38065CBC ">= 3", 0x38065CDD "== 5" in editor) read an int
// of ours in a page within 2 GB of the renderer (value 5 when temporal AA is on). At kPostSite (0x38065F1C, right after
// MotionBlurPass finishes and before the visual OMB post effect starts), a trampoline checks whether visual Object
// Motion Blur is actually wanted (in game: r_MotionBlur >= 3; in editor without Ctrl+G: r_MotionBlur == 5) and either
// jumps straight to FUN_38065C70's epilogue (kPostEpilogue) or loads the real cvar and runs the visual blur.
// The camera blur (FUN_38069510) keeps reading r_MotionBlur directly.
void MotionBlurGates()
{
    constexpr uintptr_t kMotionBlurCvar = 0x382E992C; // int r_MotionBlur
    constexpr uintptr_t kPostSite = 0x38065F1C;       // mov eax, [kMotionBlurCvar] (6 bytes) before visual OMB post
    constexpr uintptr_t kPostEpilogue = 0x38067D93;   // FUN_38065C70 epilogue: restores [gRenDev+0xB10], viewport, bit 24
    static bool tried;
    wchar_t v[8] = {};
    const bool wanted = !(GetEnvironmentVariableW(L"CRYMT_OMB_ANYPRESET", v, 8) && _wtoi(v) == 0);
    const bool needOmb = AaTemporal(Dx12AaMode()) || Dx12GtaoConfigured();
    const auto calcVisualBlur = [](int real) -> int {
        void* sys = *reinterpret_cast<void* const*>(kRenderSystemGlobal);
        const bool editing = sys && reinterpret_cast<bool(__fastcall*)(void*)>((*static_cast<void***>(sys))[0xC8 / 8])(sys);
        return (editing ? (real == 5) : (real >= 3)) ? 1 : 0;
    };
    if (!tried && wanted && g_mode == 2 && (g_dlssOn || needOmb))
    {
        tried = true;
        struct Site
        {
            uintptr_t at;
            uint8_t op0, op1;
            int len;
        };
        static const Site kSites[] = {{0x380AB268, 0x83, 0x3D, 7}, {0x38065CBC, 0x83, 0x3D, 7}, {0x38065CDD, 0x83, 0x3D, 7}};
        bool match = true;
        for (const Site& s : kSites)
        {
            const auto* p = reinterpret_cast<const uint8_t*>(s.at);
            int32_t disp = 0;
            memcpy(&disp, p + 2, 4);
            match = match && p[0] == s.op0 && p[1] == s.op1 && s.at + s.len + static_cast<intptr_t>(disp) == kMotionBlurCvar;
        }
        {
            const auto* p = reinterpret_cast<const uint8_t*>(kPostSite);
            int32_t disp = 0;
            memcpy(&disp, p + 2, 4);
            match = match && p[0] == 0x8B && p[1] == 0x05 && kPostSite + 6 + static_cast<intptr_t>(disp) == kMotionBlurCvar;
        }
        uint8_t* page = nullptr;
        const auto inRel32 = [](int64_t d) { return d >= -0x80000000ll && d <= 0x7FFFFFFFll; };
        const auto inDisp32 = [&](uintptr_t cand) {
            for (const Site& s : kSites)
                if (!inRel32(static_cast<int64_t>(cand) - static_cast<int64_t>(s.at + s.len)))
                    return false;
            const uintptr_t stub = cand + 0x40;
            return inRel32(static_cast<int64_t>(stub) - static_cast<int64_t>(kPostSite + 5)) &&
                   inRel32(static_cast<int64_t>(kPostEpilogue) - static_cast<int64_t>(stub + 21)) &&
                   inRel32(static_cast<int64_t>(kMotionBlurCvar) - static_cast<int64_t>(stub + 34)) &&
                   inRel32(static_cast<int64_t>(kPostSite + 6) - static_cast<int64_t>(stub + 39));
        };
        if (match)
        {
            if (g_renderNearPage && inDisp32(reinterpret_cast<uintptr_t>(g_renderNearPage + 0x100)))
                page = g_renderNearPage + 0x100;
            // Scan the full RIP-relative disp32 (+-2 GB) range around kRenderBase via VirtualQuery
            // (hosts like SandboxX.exe fill the low [+2 MB..+1 GB] window right after the renderer).
            const uintptr_t hi = kRenderBase + 0x7FF00000ull;
            for (uintptr_t cur = kRenderBase + kRenderSize; cur < hi && !page;)
            {
                MEMORY_BASIC_INFORMATION mbi{};
                if (!VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)))
                    break;
                const uintptr_t regEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                if (mbi.State == MEM_FREE)
                {
                    uintptr_t cand = (cur + 0xFFFFull) & ~0xFFFFull;
                    while (cand + 4096 <= regEnd && cand < hi && !page)
                    {
                        if (inDisp32(cand))
                            page = static_cast<uint8_t*>(
                                VirtualAlloc(reinterpret_cast<void*>(cand), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
                        cand += 0x10000ull;
                    }
                }
                if (regEnd <= cur)
                    break;
                cur = regEnd;
            }
            const uintptr_t lo = kRenderBase > 0x7FF00000ull ? (kRenderBase - 0x7FF00000ull) : 0x00100000ull;
            for (uintptr_t cur = (kRenderBase - 0x10000ull) & ~0xFFFFull; !page && cur >= lo;)
            {
                MEMORY_BASIC_INFORMATION mbi{};
                if (!VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)))
                    break;
                const uintptr_t regBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                const uintptr_t regEnd = regBase + mbi.RegionSize;
                if (mbi.State == MEM_FREE && regEnd >= regBase + 0x10000ull)
                {
                    const uintptr_t lastAligned = (regEnd - 0x10000ull) & ~0xFFFFull;
                    uintptr_t cand = std::min(cur, lastAligned);
                    while (cand >= regBase && cand >= lo && !page)
                    {
                        if (cand + 4096 <= regEnd && inDisp32(cand))
                            page = static_cast<uint8_t*>(
                                VirtualAlloc(reinterpret_cast<void*>(cand), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
                        if (cand < 0x10000ull)
                            break;
                        cand -= 0x10000ull;
                    }
                }
                if (regBase <= lo + 0x10000ull)
                    break;
                cur = (regBase - 0x10000ull) & ~0xFFFFull;
            }
        }
        if (!match || !page)
        {
            FocusLog("object motion at any preset: not patched (%s)", match ? "no page near the renderer" : "unexpected bytes");
            return;
        }
        memset(page, 0, 64);
        g_mbGate = reinterpret_cast<int*>(page + 0);
        g_mbVisualBlur = reinterpret_cast<int*>(page + 4);
        g_mbVisualSkipped = reinterpret_cast<uint32_t*>(page + 8);
        g_mbVisualRan = reinterpret_cast<uint32_t*>(page + 12);
        const int initReal = *reinterpret_cast<const int*>(kMotionBlurCvar);
        *g_mbGate = needOmb ? 5 : initReal;
        *g_mbVisualBlur = calcVisualBlur(initReal);

        uint8_t* stub = page + 0x40;
        const uintptr_t stubAddr = reinterpret_cast<uintptr_t>(stub);
        const uintptr_t visAddr = reinterpret_cast<uintptr_t>(g_mbVisualBlur);
        const uintptr_t skipAddr = reinterpret_cast<uintptr_t>(g_mbVisualSkipped);
        const uintptr_t ranAddr = reinterpret_cast<uintptr_t>(g_mbVisualRan);
        // 39-byte trampoline: check *g_mbVisualBlur; if 0 count skip and jump to epilogue, else count run, load real r_MotionBlur, resume.
        stub[0] = 0x83;
        stub[1] = 0x3D;
        {
            const int32_t d = static_cast<int32_t>(static_cast<int64_t>(visAddr) - static_cast<int64_t>(stubAddr + 7));
            memcpy(stub + 2, &d, 4);
        }
        stub[6] = 0x00;
        stub[7] = 0x75;
        stub[8] = 0x0C; // jne stub+21
        stub[9] = 0x83;
        stub[10] = 0x05;
        {
            const int32_t d = static_cast<int32_t>(static_cast<int64_t>(skipAddr) - static_cast<int64_t>(stubAddr + 16));
            memcpy(stub + 11, &d, 4);
        }
        stub[15] = 0x01;
        stub[16] = 0xE9;
        {
            const int32_t d = static_cast<int32_t>(static_cast<int64_t>(kPostEpilogue) - static_cast<int64_t>(stubAddr + 21));
            memcpy(stub + 17, &d, 4);
        }
        stub[21] = 0x83;
        stub[22] = 0x05;
        {
            const int32_t d = static_cast<int32_t>(static_cast<int64_t>(ranAddr) - static_cast<int64_t>(stubAddr + 28));
            memcpy(stub + 23, &d, 4);
        }
        stub[27] = 0x01;
        stub[28] = 0x8B;
        stub[29] = 0x05;
        {
            const int32_t d = static_cast<int32_t>(static_cast<int64_t>(kMotionBlurCvar) - static_cast<int64_t>(stubAddr + 34));
            memcpy(stub + 30, &d, 4);
        }
        stub[34] = 0xE9;
        {
            const int32_t d = static_cast<int32_t>(static_cast<int64_t>(kPostSite + 6) - static_cast<int64_t>(stubAddr + 39));
            memcpy(stub + 35, &d, 4);
        }
        FlushInstructionCache(GetCurrentProcess(), stub, 39);

        for (const Site& s : kSites)
        {
            auto* p = reinterpret_cast<uint8_t*>(s.at);
            const int32_t d32 = static_cast<int32_t>(reinterpret_cast<intptr_t>(page) - static_cast<intptr_t>(s.at + s.len));
            DWORD old = 0;
            if (VirtualProtect(p + 2, 4, PAGE_EXECUTE_READWRITE, &old))
            {
                memcpy(p + 2, &d32, 4);
                VirtualProtect(p + 2, 4, old, &old);
                FlushInstructionCache(GetCurrentProcess(), p, s.len);
            }
        }
        {
            auto* p = reinterpret_cast<uint8_t*>(kPostSite);
            uint8_t jmpPost[6] = {0xE9, 0, 0, 0, 0, 0x90};
            const int32_t rel = static_cast<int32_t>(static_cast<int64_t>(stubAddr) - static_cast<int64_t>(kPostSite + 5));
            memcpy(jmpPost + 1, &rel, 4);
            DWORD old = 0;
            if (VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old))
            {
                memcpy(p, jmpPost, 6);
                VirtualProtect(p, 6, old, &old);
                FlushInstructionCache(GetCurrentProcess(), p, 6);
            }
        }
        g_mbGateOn = true;
        // Entities (CRenderProxy, CryEntitySystem +0x74BEA): SRendParams +0x119 (the object's motion blur amount) is 0x80
        // only when r_MotionBlur > 1, so at High the first-person weapon and other entities were never drawn by the pass
        // (characters get theirs through CryAnimation). "cmp eax, 1" -> "cmp eax, -1": always.
        const auto ent = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"CryEntitySystem.dll"));
        auto* cmp = ent ? reinterpret_cast<uint8_t*>(ent + 0x74C10) : nullptr;
        bool entPatched = false;
        DWORD old = 0;
        if (cmp && cmp[0] == 0x83 && cmp[1] == 0xF8 && cmp[2] == 0x01 && cmp[3] == 0x0F && cmp[4] == 0x4F &&
            VirtualProtect(cmp + 2, 1, PAGE_EXECUTE_READWRITE, &old))
        {
            cmp[2] = 0xFF;
            VirtualProtect(cmp + 2, 1, old, &old);
            FlushInstructionCache(GetCurrentProcess(), cmp, 5);
            entPatched = true;
        }
        // Helper: allocate a 4 KB RWX page within +-0x7FF00000 (rel32) of target addresses.
        const auto allocNearAll = [&](uintptr_t anchor, const auto& okCand) -> uint8_t* {
            for (uintptr_t off = 0x10000; off < 0x7FF00000ull; off += 0x10000)
            {
                for (int dir = 0; dir < 2; dir++)
                {
                    const uintptr_t cand = dir == 0 ? (anchor + off) : (anchor > off ? anchor - off : 0);
                    if (!cand || !okCand(cand))
                        continue;
                    auto* p = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(cand), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
                    if (p)
                    {
                        if (okCand(reinterpret_cast<uintptr_t>(p)))
                            return p;
                        VirtualFree(p, 0, MEM_RELEASE);
                    }
                }
            }
            return nullptr;
        };
        // Guard CEntityObject::m_PrevMatrix (+0x38) against overwrites from EnvCubeUpdate (g_rtTid), shadow cascades (0x8),
        // water/scope recursive scenes (mainSceneDepth != 1), and Sandbox X preview windows (mainInWorld == 0).
        if (ent)
        {
            struct PrevMatSite
            {
                uintptr_t siteRva, resumeRva, skipRva;
                const char* tag;
            };
            static const uint8_t kPrevMatExpect[7] = {0x80, 0x8F, 0xA7, 0x00, 0x00, 0x00, 0x02}; // or byte ptr [rdi+0xA7], 2
            static const PrevMatSite kPrevMatSites[] = {
                {0x70EA1u, 0x70EA8u, 0x70EDAu, "6156"},
                {0x71111u, 0x71118u, 0x7114Au, "6729"},
            };
            for (const PrevMatSite& ps : kPrevMatSites)
            {
                auto* site = reinterpret_cast<uint8_t*>(ent + ps.siteRva);
                if (memcmp(site, kPrevMatExpect, sizeof(kPrevMatExpect)) != 0)
                    continue;
                const uintptr_t siteAddr = ent + ps.siteRva;
                const uintptr_t resumeAddr = ent + ps.resumeRva;
                const uintptr_t skipAddr = ent + ps.skipRva;
                uint8_t* ppage = allocNearAll(siteAddr, [&](uintptr_t a) {
                    return inRel32(static_cast<int64_t>(a) - static_cast<int64_t>(siteAddr + 5)) &&
                           inRel32(static_cast<int64_t>(resumeAddr) - static_cast<int64_t>(a + 128)) &&
                           inRel32(static_cast<int64_t>(skipAddr) - static_cast<int64_t>(a + 128));
                });
                if (ppage)
                {
                    uint8_t code[128];
                    size_t n = 0;
                    const auto emit = [&](std::initializer_list<uint8_t> bs) {
                        for (uint8_t b : bs)
                            code[n++] = b;
                    };
                    const auto emitPtr = [&](const void* ptr) {
                        const uintptr_t v = reinterpret_cast<uintptr_t>(ptr);
                        memcpy(code + n, &v, 8);
                        n += 8;
                    };
                    const auto emitJcc32 = [&](uint8_t op1) -> size_t {
                        code[n++] = 0x0F;
                        code[n++] = op1;
                        const size_t pos = n;
                        memset(code + n, 0, 4);
                        n += 4;
                        return pos;
                    };
                    const auto patchRel32 = [&](size_t pos, size_t target) {
                        const int32_t rel = static_cast<int32_t>(static_cast<int64_t>(target) - static_cast<int64_t>(pos + 4));
                        memcpy(code + pos, &rel, 4);
                    };
                    const auto emitJmpAbs = [&](uintptr_t dst) {
                        const uintptr_t cur = reinterpret_cast<uintptr_t>(ppage) + n;
                        code[n++] = 0xE9;
                        const int32_t rel = static_cast<int32_t>(static_cast<int64_t>(dst) - static_cast<int64_t>(cur + 5));
                        memcpy(code + n, &rel, 4);
                        n += 4;
                    };
                    emit({0x50, 0x51});                                           // push rax; push rcx
                    emit({0x48, 0xB9});                                           // movabs rcx, &g_prevPoseGate
                    emitPtr(&g_prevPoseGate);
                    emit({0x65, 0x48, 0x8B, 0x04, 0x25, 0x30, 0x00, 0x00, 0x00}); // mov rax, gs:[0x30]
                    emit({0x8B, 0x40, 0x48});                                     // mov eax, [rax+0x48] (GetCurrentThreadId)
                    emit({0x3B, 0x01});                                           // cmp eax, [rcx+0x00] (mainTid)
                    const size_t jSkip1 = emitJcc32(0x85);                        // jne .skip
                    emit({0x83, 0x79, 0x0C, 0x00});                               // cmp dword [rcx+0x0C], 0 (tracked)
                    const size_t jAllow = emitJcc32(0x84);                        // je .allow
                    emit({0x83, 0x79, 0x04, 0x00});                               // cmp dword [rcx+0x04], 0 (mainInWorld)
                    const size_t jSkip2 = emitJcc32(0x84);                        // je .skip
                    emit({0x83, 0x79, 0x08, 0x01});                               // cmp dword [rcx+0x08], 1 (mainSceneDepth)
                    const size_t jSkip3 = emitJcc32(0x85);                        // jne .skip
                    const size_t lAllow = n;
                    emit({0x59, 0x58});                                           // pop rcx; pop rax
                    memcpy(code + n, kPrevMatExpect, sizeof(kPrevMatExpect));
                    n += sizeof(kPrevMatExpect);
                    emitJmpAbs(resumeAddr);
                    const size_t lSkip = n;
                    emit({0x59, 0x58});                                           // pop rcx; pop rax
                    emitJmpAbs(skipAddr);
                    patchRel32(jAllow, lAllow);
                    patchRel32(jSkip1, lSkip);
                    patchRel32(jSkip2, lSkip);
                    patchRel32(jSkip3, lSkip);
                    memcpy(ppage, code, n);
                    DWORD pold = 0;
                    VirtualProtect(ppage, 4096, PAGE_EXECUTE_READ, &pold);
                    FlushInstructionCache(GetCurrentProcess(), ppage, n);
                    uint8_t jmpSite[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90};
                    const int32_t relStub = static_cast<int32_t>(reinterpret_cast<int64_t>(ppage) - static_cast<int64_t>(siteAddr + 5));
                    memcpy(jmpSite + 1, &relStub, 4);
                    if (VirtualProtect(site, 7, PAGE_EXECUTE_READWRITE, &pold))
                    {
                        memcpy(site, jmpSite, 7);
                        VirtualProtect(site, 7, pold, &pold);
                        FlushInstructionCache(GetCurrentProcess(), site, 7);
                        FocusLog("CryEntitySystem m_PrevMatrix guard patched (%s at %p -> %p, %zu B)", ps.tag, site, ppage, n);
                    }
                }
                break;
            }
        }
        // Skinned characters & attachments (CryAnimation CSkinInstance::Render + CCharInstance::Render):
        // keep m_nMotionBlurAmount = 0x80 and valid m_PrevMatrix even when r_MotionBlur == 0 or root matrix is still.
        const auto anim = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"CryAnimation.dll"));
        int animPatched = 0;
        if (anim)
        {
            struct AnimPatch
            {
                uintptr_t rva;
                uint8_t len;
                uint8_t expect[8];
                uint8_t patch[8];
            };
            static const AnimPatch kAnimSites[] = {
                {0x366Cu, 8, {0x85, 0xC0, 0x0F, 0x84, 0x24, 0x01, 0x00, 0x00}, {0xE9, 0x0E, 0x01, 0x00, 0x00, 0x90, 0x90, 0x90}}, // 6156 CSkinInstance -> +0x377F
                {0xB4B9u, 8, {0x85, 0xC0, 0x0F, 0x84, 0x36, 0x01, 0x00, 0x00}, {0xE9, 0x1E, 0x01, 0x00, 0x00, 0x90, 0x90, 0x90}}, // 6156 CCharInstance -> +0xB5DC
                {0x3668u, 5, {0x83, 0xF8, 0x01, 0x7F, 0x10, 0, 0, 0}, {0xE9, 0x2E, 0x01, 0x00, 0x00, 0, 0, 0}},                   // Wars CSkinInstance -> +0x379B
                {0xB4C9u, 5, {0x83, 0xF8, 0x01, 0x7F, 0x10, 0, 0, 0}, {0xE9, 0x3E, 0x01, 0x00, 0x00, 0, 0, 0}},                   // Wars CCharInstance -> +0xB60C
            };
            for (const AnimPatch& s : kAnimSites)
            {
                auto* p = reinterpret_cast<uint8_t*>(anim + s.rva);
                DWORD aold = 0;
                if (memcmp(p, s.expect, s.len) == 0 && VirtualProtect(p, s.len, PAGE_EXECUTE_READWRITE, &aold))
                {
                    memcpy(p, s.patch, s.len);
                    VirtualProtect(p, s.len, aold, &aold);
                    FlushInstructionCache(GetCurrentProcess(), p, s.len);
                    animPatched++;
                }
            }
            // Guard CAttachment::m_PrevWQuatT (+0x6C..0x84) inside CAttachmentManager::DrawAttachments using the exact
            // same main-world primary-scene predicate (plus SRendParams dwFObjFlags bit 0x8 via [r12+0x54]).
            // Note: skinning_level.inc now always feeds exact 1-frame prevIt->second.quats (fBones = 1.0), so the old
            // m_arrMBSkinQuat clamp trampoline at 0x65E9 / 0x65F9 is no longer needed.
            struct AttPrevSite
            {
                uintptr_t siteRva, resumeRva, skipRva;
                const char* tag;
            };
            static const uint8_t kAttPrevExpect[21] = {
                0x89, 0x47, 0x6C,                                           // mov [rdi+0x6C], eax
                0x8B, 0x41, 0x04,                                           // mov eax, [rcx+0x04]
                0x89, 0x47, 0x70,                                           // mov [rdi+0x70], eax
                0x8B, 0x41, 0x08,                                           // mov eax, [rcx+0x08]
                0xF3, 0x0F, 0x11, 0x84, 0x24, 0xBC, 0x01, 0x00, 0x00,       // movss [rsp+0x1BC], xmm0
            };
            static const AttPrevSite kAttPrevSites[] = {
                {0x15BB5u, 0x15BCAu, 0x15BF2u, "6156"},
                {0x15C25u, 0x15C3Au, 0x15C62u, "6729"},
            };
            for (const AttPrevSite& as : kAttPrevSites)
            {
                auto* site = reinterpret_cast<uint8_t*>(anim + as.siteRva);
                if (memcmp(site, kAttPrevExpect, sizeof(kAttPrevExpect)) != 0)
                    continue;
                const uintptr_t siteAddr = anim + as.siteRva;
                const uintptr_t resumeAddr = anim + as.resumeRva;
                const uintptr_t skipAddr = anim + as.skipRva;
                uint8_t* apage = allocNearAll(siteAddr, [&](uintptr_t a) {
                    return inRel32(static_cast<int64_t>(a) - static_cast<int64_t>(siteAddr + 5)) &&
                           inRel32(static_cast<int64_t>(resumeAddr) - static_cast<int64_t>(a + 144)) &&
                           inRel32(static_cast<int64_t>(skipAddr) - static_cast<int64_t>(a + 144));
                });
                if (apage)
                {
                    uint8_t code[144];
                    size_t n = 0;
                    const auto emit = [&](std::initializer_list<uint8_t> bs) {
                        for (uint8_t b : bs)
                            code[n++] = b;
                    };
                    const auto emitPtr = [&](const void* ptr) {
                        const uintptr_t v = reinterpret_cast<uintptr_t>(ptr);
                        memcpy(code + n, &v, 8);
                        n += 8;
                    };
                    const auto emitJcc32 = [&](uint8_t op1) -> size_t {
                        code[n++] = 0x0F;
                        code[n++] = op1;
                        const size_t pos = n;
                        memset(code + n, 0, 4);
                        n += 4;
                        return pos;
                    };
                    const auto patchRel32 = [&](size_t pos, size_t target) {
                        const int32_t rel = static_cast<int32_t>(static_cast<int64_t>(target) - static_cast<int64_t>(pos + 4));
                        memcpy(code + pos, &rel, 4);
                    };
                    const auto emitJmpAbs = [&](uintptr_t dst) {
                        const uintptr_t cur = reinterpret_cast<uintptr_t>(apage) + n;
                        code[n++] = 0xE9;
                        const int32_t rel = static_cast<int32_t>(static_cast<int64_t>(dst) - static_cast<int64_t>(cur + 5));
                        memcpy(code + n, &rel, 4);
                        n += 4;
                    };
                    // Execute the interleaved local stack store BEFORE touching rsp!
                    memcpy(code + n, kAttPrevExpect + 12, 9);                     // movss [rsp+0x1BC], xmm0
                    n += 9;
                    emit({0x50, 0x52});                                           // push rax; push rdx
                    emit({0x41, 0xF6, 0x44, 0x24, 0x54, 0x08});                   // test byte [r12+0x54], 8
                    const size_t jSkip0 = emitJcc32(0x85);                        // jne .skip
                    emit({0x48, 0xBA});                                           // movabs rdx, &g_prevPoseGate
                    emitPtr(&g_prevPoseGate);
                    emit({0x65, 0x48, 0x8B, 0x04, 0x25, 0x30, 0x00, 0x00, 0x00}); // mov rax, gs:[0x30]
                    emit({0x8B, 0x40, 0x48});                                     // mov eax, [rax+0x48]
                    emit({0x3B, 0x02});                                           // cmp eax, [rdx+0x00] (mainTid)
                    const size_t jSkip1 = emitJcc32(0x85);                        // jne .skip
                    emit({0x83, 0x7A, 0x0C, 0x00});                               // cmp dword [rdx+0x0C], 0 (tracked)
                    const size_t jAllow = emitJcc32(0x84);                        // je .allow
                    emit({0x83, 0x7A, 0x04, 0x00});                               // cmp dword [rdx+0x04], 0 (mainInWorld)
                    const size_t jSkip2 = emitJcc32(0x84);                        // je .skip
                    emit({0x83, 0x7A, 0x08, 0x01});                               // cmp dword [rdx+0x08], 1 (mainSceneDepth)
                    const size_t jSkip3 = emitJcc32(0x85);                        // jne .skip
                    const size_t lAllow = n;
                    emit({0x5A, 0x58});                                           // pop rdx; pop rax
                    memcpy(code + n, kAttPrevExpect, 12);                         // mov [rdi+0x6C],eax; ...; mov eax,[rcx+8]
                    n += 12;
                    emitJmpAbs(resumeAddr);
                    const size_t lSkip = n;
                    emit({0x5A, 0x58});                                           // pop rdx; pop rax
                    emitJmpAbs(skipAddr);
                    patchRel32(jAllow, lAllow);
                    patchRel32(jSkip0, lSkip);
                    patchRel32(jSkip1, lSkip);
                    patchRel32(jSkip2, lSkip);
                    patchRel32(jSkip3, lSkip);
                    memcpy(apage, code, n);
                    DWORD aold = 0;
                    VirtualProtect(apage, 4096, PAGE_EXECUTE_READ, &aold);
                    FlushInstructionCache(GetCurrentProcess(), apage, n);
                    uint8_t jmpSite[6] = {0xE9, 0, 0, 0, 0, 0x90};
                    const int32_t relStub = static_cast<int32_t>(reinterpret_cast<int64_t>(apage) - static_cast<int64_t>(siteAddr + 5));
                    memcpy(jmpSite + 1, &relStub, 4);
                    if (VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &aold))
                    {
                        memcpy(site, jmpSite, 6);
                        VirtualProtect(site, 6, aold, &aold);
                        FlushInstructionCache(GetCurrentProcess(), site, 6);
                        FocusLog("CryAnimation attachment PrevWQuatT guard patched (%s at %p -> %p, %zu B)", as.tag, site, apage, n);
                    }
                }
                break;
            }
        }
        // Static CGF attachments (Cry3DEngine CStatObj::RenderObjectInternal): bypass the 0.001f matrix delta threshold
        // when FOB_CAMERA_SPACE (0x400) is set, so 1P weapon attachments always copy pPrevMatrix -> obj+0x54 and set obj+0x89=0x80.
        const auto eng = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"Cry3DEngine.dll"));
        bool statObj1PPatched = false;
        if (eng)
        {
            struct EngSite
            {
                uintptr_t siteRva, targetRva, resumeRva, epsRva;
                uint8_t expect[13];
            };
            static const EngSite kEngSites[] = {
                {0x30338u, 0x3049Fu, 0x30345u, 0x1CB984u, {0xF3, 0x0F, 0x10, 0x43, 0x14, 0xF3, 0x0F, 0x10, 0x1D, 0x3F, 0xB6, 0x19, 0x00}}, // Crysis 6156
                {0x2F8D8u, 0x2FA3Fu, 0x2F8E5u, 0x1CB994u, {0xF3, 0x0F, 0x10, 0x43, 0x14, 0xF3, 0x0F, 0x10, 0x1D, 0xAF, 0xC0, 0x19, 0x00}}, // Wars 6729
            };
            for (const EngSite& es : kEngSites)
            {
                auto* site = reinterpret_cast<uint8_t*>(eng + es.siteRva);
                if (memcmp(site, es.expect, 13) != 0)
                    continue;
                const uintptr_t siteAddr = eng + es.siteRva;
                const uintptr_t targetAddr = eng + es.targetRva;
                const uintptr_t resumeAddr = eng + es.resumeRva;
                const uintptr_t epsAddr = eng + es.epsRva;
                uint8_t* epage = nullptr;
                for (uintptr_t off = 0x10000; off < 0x40000000 && !epage; off += 0x10000)
                {
                    for (int dir = 0; dir < 2 && !epage; dir++)
                    {
                        const uintptr_t cand = dir == 0 ? (siteAddr + off) : (siteAddr > off ? siteAddr - off : 0);
                        if (!cand)
                            continue;
                        if (!inRel32(static_cast<int64_t>(cand) - static_cast<int64_t>(siteAddr + 5)) ||
                            !inRel32(static_cast<int64_t>(targetAddr) - static_cast<int64_t>(cand + 13)) ||
                            !inRel32(static_cast<int64_t>(epsAddr) - static_cast<int64_t>(cand + 26)) ||
                            !inRel32(static_cast<int64_t>(resumeAddr) - static_cast<int64_t>(cand + 31)))
                            continue;
                        epage = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(cand), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
                        if (epage)
                        {
                            const uintptr_t ea = reinterpret_cast<uintptr_t>(epage);
                            if (!inRel32(static_cast<int64_t>(ea) - static_cast<int64_t>(siteAddr + 5)) ||
                                !inRel32(static_cast<int64_t>(targetAddr) - static_cast<int64_t>(ea + 13)) ||
                                !inRel32(static_cast<int64_t>(epsAddr) - static_cast<int64_t>(ea + 26)) ||
                                !inRel32(static_cast<int64_t>(resumeAddr) - static_cast<int64_t>(ea + 31)))
                            {
                                VirtualFree(epage, 0, MEM_RELEASE);
                                epage = nullptr;
                            }
                        }
                    }
                }
                if (epage)
                {
                    const uintptr_t ea = reinterpret_cast<uintptr_t>(epage);
                    // test dword ptr [rbx + 0x10], 0x400 (7 bytes)
                    static const uint8_t kTest[7] = {0xF7, 0x43, 0x10, 0x00, 0x04, 0x00, 0x00};
                    memcpy(epage, kTest, 7);
                    // jnz target (6 bytes, end ea+13)
                    epage[7] = 0x0F;
                    epage[8] = 0x85;
                    const int32_t relTgt = static_cast<int32_t>(static_cast<int64_t>(targetAddr) - static_cast<int64_t>(ea + 13));
                    memcpy(epage + 9, &relTgt, 4);
                    // movss xmm0, dword ptr [rbx + 0x14] (5 bytes, ea+13..18)
                    static const uint8_t kMov0[5] = {0xF3, 0x0F, 0x10, 0x43, 0x14};
                    memcpy(epage + 13, kMov0, 5);
                    // movss xmm3, dword ptr [rip + rel32] (8 bytes, ea+18..26 -> epsAddr)
                    static const uint8_t kMov3[4] = {0xF3, 0x0F, 0x10, 0x1D};
                    memcpy(epage + 18, kMov3, 4);
                    const int32_t relEps = static_cast<int32_t>(static_cast<int64_t>(epsAddr) - static_cast<int64_t>(ea + 26));
                    memcpy(epage + 22, &relEps, 4);
                    // jmp resume (5 bytes, ea+26..31 -> resumeAddr)
                    epage[26] = 0xE9;
                    const int32_t relRes = static_cast<int32_t>(static_cast<int64_t>(resumeAddr) - static_cast<int64_t>(ea + 31));
                    memcpy(epage + 27, &relRes, 4);
                    DWORD eold = 0;
                    VirtualProtect(epage, 4096, PAGE_EXECUTE_READ, &eold);
                    FlushInstructionCache(GetCurrentProcess(), epage, 31);
                    uint8_t jmpSite[13];
                    memset(jmpSite, 0x90, sizeof(jmpSite));
                    jmpSite[0] = 0xE9;
                    const int32_t relStub = static_cast<int32_t>(static_cast<int64_t>(ea) - static_cast<int64_t>(siteAddr + 5));
                    memcpy(jmpSite + 1, &relStub, 4);
                    if (VirtualProtect(site, 13, PAGE_EXECUTE_READWRITE, &eold))
                    {
                        memcpy(site, jmpSite, 13);
                        VirtualProtect(site, 13, eold, &eold);
                        FlushInstructionCache(GetCurrentProcess(), site, 13);
                        statObj1PPatched = true;
                    }
                }
                break;
            }
        }
        FocusLog("object motion at any preset: the motion blur pass's tests read CryMT's value (value 5 when temporal AA is on) (page %p); "
                 "visual blur gated at %p -> epilogue %p; entities flagged at any value: %s; characters flagged at any value: %s (%d/2); "
                 "statObj 1P motion blur patched: %s",
                 page, reinterpret_cast<void*>(kPostSite), reinterpret_cast<void*>(kPostEpilogue),
                 entPatched ? "yes" : "no (unexpected bytes)", animPatched == 2 ? "yes" : "partial/no", animPatched,
                 statObj1PPatched ? "yes" : "no");
    }
    if (!g_mbGateOn)
        return;
    const int real = *reinterpret_cast<const int*>(kMotionBlurCvar);
    *g_mbVisualBlur = calcVisualBlur(real);
    if (needOmb)
    {
        if (real < 3)
            g_mbGateForced++;
        *g_mbGate = 5;
    }
    else
        *g_mbGate = real;
}

void* __fastcall HookEndEf3D(void* self, void* a, void* b, void* c)
{
    g_endEfCalls++;
    g_lastEndEfRet = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    if (g_mainThread && GetCurrentThreadId() == g_mainThread)
        MotionBlurGates();
    // EF_EndEf3D renders some passes (water reflections) by calling back into RenderScene, so the
    // render thread reaches this hook from the same call site; only the main thread starts a frame.
    if (g_mainThread && GetCurrentThreadId() != g_mainThread)
    {
        if (g_mode == 2)
        {
            if (g_lastEndEfRet == kRenderSceneRet && g_preDoneSeq.load(std::memory_order_relaxed) == g_rtFrameSeq)
                g_lateCallbacks++;
            const bool shadowDraw = g_lastEndEfRet - kPrepareDepthMapFn < kPrepareDepthMapSize;
            const int64_t start = shadowDraw ? Now() : 0;
            g_rtDepth++;
            void* r = reinterpret_cast<EndEfFn>(g_orig[kEndEf3DSlot])(self, a, b, c);
            g_rtDepth--;
            if (shadowDraw)
            {
                g_shadowDrawTicks += Now() - start;
                g_shadowDraws++;
            }
            return r;
        }
        if (g_mode != 1)
            return reinterpret_cast<EndEfFn>(g_orig[kEndEf3DSlot])(self, a, b, c);
        void* frames[kNestedDepth + 1];
        const int depth = RtlCaptureStackBackTrace(1, kNestedDepth, frames, nullptr);
        const int64_t start = Now();
        void* r = reinterpret_cast<EndEfFn>(g_orig[kEndEf3DSlot])(self, a, b, c);
        const int64_t end = Now();
        g_frameLastNestedEnd = end;
        int i = 0;
        while (i < g_nestedCount && (g_nested[i].depth != depth || memcmp(g_nested[i].frames, frames, depth * sizeof(void*)) != 0))
            i++;
        if (i == g_nestedCount && g_nestedCount < kMaxNested)
        {
            memcpy(g_nested[i].frames, frames, depth * sizeof(void*));
            g_nested[i].depth = depth;
            g_nestedCount++;
        }
        if (i < g_nestedCount)
        {
            g_nested[i].count++;
            g_nested[i].startTicks += start - g_topStart;
            g_nested[i].durTicks += end - start;
        }
        return r;
    }
    const bool top = reinterpret_cast<uintptr_t>(__builtin_return_address(0)) == kRenderSceneRet && g_depth == 0;
    if (!top)
    {
        if (g_depth == 0 && g_mainThread)
        {
            g_otherEndEf++;
            if (reinterpret_cast<uintptr_t>(self) == g_renderer)
            {
                g_snapInvalid = true;
                g_snapMatrixInvalid = true;
            }
            if (g_mode == 2)
                WaitIdle(kEndEf3DSlot);
            // CRYMT_JITTERCHECK (diagnosis 2026-11-21): the editor's other top-level renders (previews?) with their caller,
            // viewport and thread, to set against the GI's pulses in Sandbox X's game mode (none in the game).
            if (g_jitterCheck && g_jcLines++ < 4000)
            {
                const int* vp = reinterpret_cast<const int*>(static_cast<const uint8_t*>(self) + kViewportOffset);
                FocusLog("jittercheck frame %llu: other EndEf3D from %llx, renderer %s, viewport %d,%d %dx%d, thread %s",
                         static_cast<unsigned long long>(g_frame), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(__builtin_return_address(0))),
                         reinterpret_cast<uintptr_t>(self) == g_renderer ? "main" : "other", vp[0], vp[1], vp[2], vp[3],
                         GetCurrentThreadId() == g_mainThread ? "main" : "other");
            }
        }
        g_depth++;
        void* r = reinterpret_cast<EndEfFn>(g_orig[kEndEf3DSlot])(self, a, b, c);
        g_depth--;
        return r;
    }

    g_endEfTop++;
    CensusEnd();
    g_fillWindow = false;
    if (!g_mainThread)
    {
        g_mainThread = GetCurrentThreadId();
        g_prevPoseGate.mainTid = g_mainThread;
        CryMTCorePinConfirmMainThread(g_mainThread);
        // CryNetwork's GameSpy lookups: its import slot again, should the load-time patch have been bound over.
        if (const int hooked = HookGameSpyLookups(reinterpret_cast<uintptr_t>(GetModuleHandleW(L"CryNetwork.dll"))))
            FocusLog("frame %llu: GameSpy name lookups: %d slot hooked, %d writes so far (2: the load-time patch was bound over)",
                     static_cast<unsigned long long>(g_frame), hooked, g_gameSpySlotWrites);
    }
    if (GetCurrentThreadId() == g_mainThread)
    {
        void RegisterCryMTConsoleCommands();
        RegisterCryMTConsoleCommands();
    }
    g_renderer = reinterpret_cast<uintptr_t>(self);
    if (g_editor) // the main viewport for DlssCamera (GetMainViewport.patch)
    {
        uintptr_t mainRenderer = *reinterpret_cast<const uintptr_t*>(kRendererGlobal);
        if (!mainRenderer)
            mainRenderer = reinterpret_cast<uintptr_t>(self);
        g_mainRenderer.store(mainRenderer, std::memory_order_release);
        // In fill mode the render thread may still run the frame before here, setting its post-processing viewports
        // (bloom 1136x612, luminance 64x64 .. 1x1 for a 2272x1228 viewport): the real renderer's viewport was read
        // mid-flush now and then, and the next frame's camera and hand-over failed the main-viewport test (Sandbox X,
        // 2026-11-21: frames drawn without CryMT's GI / anti-aliasing, the flicker). The fake holds main's own view.
        const uint8_t* source = g_fakeOwned && mainRenderer == reinterpret_cast<uintptr_t>(self) ? g_fake : reinterpret_cast<const uint8_t*>(mainRenderer);
        const int* vp = reinterpret_cast<const int*>(source + kViewportOffset);
        g_mainViewport.store(ValidViewportRect(vp) ? PackViewportRect(vp) : 0, std::memory_order_release);
    }
    const int64_t start = Now();
    if (g_inWindow)
        g_windowSum += start - g_windowStart;
    g_inWindow = false;
    if (g_mode != 2 && g_frame == g_traceFrame)
        WriteTrace();

    void* r = nullptr;
    if (g_mode == 2)
    {
        StartRenderThread();
        DrawOverlay(self);
        D3DLayerFrame(*reinterpret_cast<void**>(static_cast<uint8_t*>(self) + kDeviceOffset));
        // CRYMT_DEVGATE: count device calls made by main while the render thread runs, and by other threads.
        static const bool devGate = GetEnvironmentVariableW(L"CRYMT_DEVGATE", nullptr, 0) != 0;
        if (devGate && !g_devSlotCount)
            if (void* device = *reinterpret_cast<void**>(static_cast<uint8_t*>(self) + kDeviceOffset))
                PatchDeviceVtable(device);
        const uint64_t waitBeforeEnd = g_mainWaitTicks;
        WaitIdle(295);
        CryMTPostParamIdleSelfTest();
        FrameDetail* detail = g_frame < kMaxDetail ? &g_detail[g_frame] : nullptr;
        if (detail)
        {
            detail->waitEnd = static_cast<float>((g_mainWaitTicks - waitBeforeEnd) * g_qpcToMs);
            detail->waitOther = static_cast<float>((waitBeforeEnd - g_waitAtFrameStart) * g_qpcToMs);
            const ReasonWait* top = nullptr;
            for (int i = 0; i < g_frameWaitCount; i++)
                if (!top || g_frameWaits[i].ticks > top->ticks)
                    top = &g_frameWaits[i];
            detail->topReason = top ? top->reason : 0;
            detail->topWait = top ? static_cast<float>(top->ticks * g_qpcToMs) : 0.0f;
        }
        g_frameWaitCount = 0;
        if (g_terrainOwn)
        {
            // The render thread is idle here: the frame's meshes become its own, and the element pool is refilled.
            g_mainMeshes.clear();
            using CreateREFn = void*(__fastcall*)(void*, int);
            while (g_rePool.size() < kRePoolSize)
            {
                void* re = reinterpret_cast<CreateREFn>(g_orig[kCreateRE])(self, kRETypeMesh);
                if (!re)
                    break;
                g_rePool.push_back(re);
            }
        }
        RunPendingMaterialDeletes(); // the previous flush is done (WaitIdle 295)
        SnapshotTimer();
        UpdateMainWaterSnapshot(reinterpret_cast<uintptr_t>(self));
        if (g_fillOn)
        {
            CopyRendererToFake(static_cast<const uint8_t*>(self));
            RunPendingGc();
            TrackEngineLocks();
        }
        CasterCensus(static_cast<uint8_t*>(self));
        if (g_frame >= g_warmupFrames)
            PrepareSkinning(reinterpret_cast<uintptr_t>(self));
        else
            g_frameObjects.clear();
        Command& cmd = BeginCommand(kEndEf3DSlot);
        cmd.regs = {};
        cmd.regs.rcx = reinterpret_cast<uint64_t>(self);
        cmd.regs.rdx = reinterpret_cast<uint64_t>(a);
        cmd.regs.r8 = reinterpret_cast<uint64_t>(b);
        cmd.regs.r9 = reinterpret_cast<uint64_t>(c);
        memset(cmd.stack, 0, sizeof(cmd.stack));
        cmd.count = static_cast<uint32_t>(++g_frameSeq);
        g_flushCmdIndex = g_write.load(std::memory_order_relaxed);
        PublishCommand();
        // Hold main until the flush has finished its engine callbacks (or the whole flush, if the
        // preprocess call was skipped this frame).
        const int64_t waitStart = Now();
        for (uint32_t spin = 0;; spin++)
        {
            if (g_preDoneSeq.load(std::memory_order_acquire) == g_frameSeq)
                break;
            if (g_read.load(std::memory_order_acquire) > g_flushCmdIndex)
            {
                g_preFallbacks++;
                break;
            }
            _mm_pause();
            if ((spin & 0xFFF) == 0xFFF)
                PumpSentMessages();
        }
        // Diagnostic (CRYMT_EARLYFENCE=1 with CRYMT_EARLYBARRIER): the early signal, but main waits for shadow prep right
        // here as with the barrier, so nothing of main runs alongside it (does a crash come from main or the signal?).
        EarlyFenceWait(1);
        g_preWaitTicks += Now() - waitStart;
        // The engine callbacks of this flush are done: the engine cube (and the water reflection) moved the renderer's id
        // that counts recursive renders; main's next frame continues above it (EnvCubeOwnFrame).
        if (EnvCubeOwnFrame() && g_renderer)
        {
            const int all = *reinterpret_cast<const volatile int*>(g_renderer + kFrameIdAllOffset);
            if (all - g_shadowFrameIdAll > 0)
            {
                g_shadowFrameIdAll = all;
                g_frameIdCaughtUp++;
            }
        }
        if (detail)
        {
            detail->waitBarrier = static_cast<float>((Now() - waitStart) * g_qpcToMs);
            detail->seq = static_cast<uint32_t>(g_frameSeq);
        }
        g_snapInvalid = false;
        g_snapMatrixInvalid = false;
        g_matrixDepth = 0;
        g_shadowLevel--;
        if (g_frame < g_warmupFrames || g_levelChange || g_frame < g_syncUntilFrame)
            WaitIdle(296);
        g_firstSyncSeen = false;
        g_dispatchTime = start;
    }
    else
    {
        g_depth = 1;
        r = g_mode == 1 ? CallEndEfOnWorker(self, a, b, c) : reinterpret_cast<EndEfFn>(g_orig[kEndEf3DSlot])(self, a, b, c);
        g_depth = 0;
    }
    const int64_t end = Now();
    g_renderSum += end - start;
    if (g_frame < kMaxFrameLog)
        g_frameLog[g_frame] = start;
    g_frame++;
    void ApplyRainMaxViewDist();
    ApplyRainMaxViewDist();
    g_windowStart = end;
    g_inWindow = true;
    if (g_frame % 500 == 0 || g_frame == 1 || g_frame == 30 || g_frame == 100)
        WriteStats();
    // The logs are rewritten whole, which takes long once a session has many frames: only on request.
    if (g_frameLogOn && g_frame % 3000 == 0)
    {
        WriteFrameLog();
        if (g_mode == 2)
        {
            WriteDetailLog();
            WriteGpuLog();
        }
    }
    g_waitAtFrameStart = g_mainWaitTicks;
    if (GetCurrentThreadId() == g_mainThread)
    {
        EarlyFenceWait(2);
        if (g_depth == 0)
        {
            void RegisterCryMTConsoleCommands();
            RegisterCryMTConsoleCommands();
            GiHotkeysFallback();
        }
    }
    return r;
}

void SetPolicies()
{
    if (g_level < 1)
        return;
    for (int s : {2, 7, 9, 58, 59, 98, 122, 123, 134, 135, 174, 199, 201})
        g_policy[s] = kDirect;
    if (g_level < 2)
        return;
    for (int s : {kRenderDebug, kEndFrame, kSetViewport, kSetTexture, kDraw2dImage, kFontSetTexture, kFontSetState,
                  kFontSetBlending, kFontRestoreState, kSetClearColor, kDeleteRenderMesh, kSetStateWrap, kSetCullMode,
                  kSetColorOp, kEnableTMU, kSelectTMU, kResetToDefault, kSetMaterialColor, kFlushTextMessages,
                  kSet2DMode, kSetState})
        g_policy[s] = kDefer;
    for (int s : {kBeginFrame, kGetDynVBPtr, kDrawDynVB, kEfQuery, kGetFrameID, kSwapFogFlag, kDraw2dLabel, kGetViewport,
                  kGetCamera, kProjectToScreen, kUnProjectFromScreen, kGetModelView, kGetProjection})
        g_policy[s] = kSpecial;
    // The HUD's Flash draws (QueueSfDraw); CRYMT_SFQUEUE=0 keeps them sync points (A/B).
    if (g_sfQueue)
    {
        for (int s : {kSfDrawTriList, kSfDrawLineStrip, kSfDrawGlyphClear, kClearBuffer})
            g_policy[s] = kSpecial;
        for (int s : {kSfConfigMask, kSfFlush})
            g_policy[s] = kDefer;
    }
    g_policy[kGetIRenderAuxGeom] = kDirect;
    for (int s = 0; s < kAuxSlots; s++)
        if (kAuxSpecs[s].copy || s == kAuxGetFlags || s == kAuxNoOp || s == kAuxFlush)
            g_policy[kAuxBase + s] = kSpecial;
}

} // namespace
