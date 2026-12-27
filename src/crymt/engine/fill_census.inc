// CryMT engine layer: renderer class census, fill-window sync tracking and GPU pass markers (included by CryMT.cpp).

// Builds the class list once from the table compiled in (RendererClasses6156.h); methods are numbered in table
// order, CD3D9Renderer (gated) left out.
bool LoadRendererClasses()
{
    if (!g_rendererClasses.empty())
        return true;
    for (const RendererClassInfo& info : kRendererClassList)
    {
        const int n = static_cast<int>(info.count);
        if (info.vtable == kRendererVtable || g_rendererMethods + n > kRendererMethodMax)
            continue;
        RendererClass c{};
        c.vtable = info.vtable;
        c.first = g_rendererMethods;
        c.count = n;
        strcpy_s(c.name, info.name);
        for (int s = 0; s < n; s++)
            g_methodOrig[c.first + s] = reinterpret_cast<const uint64_t*>(c.vtable)[s];
        g_rendererMethods += n;
        g_rendererClasses.push_back(c);
    }
    return !g_rendererClasses.empty();
}

const char* RendererMethodName(int method)
{
    static char buf[96];
    for (const RendererClass& c : g_rendererClasses)
        if (method >= c.first && method < c.first + c.count)
        {
            sprintf_s(buf, "%s slot %d (%llx)", c.name, method - c.first,
                      static_cast<unsigned long long>(g_methodOrig[method] - kRenderBase));
            return buf;
        }
    return "?";
}

// Replaces vtable entry `method` with `stub`.
void PatchRendererMethod(int method, const void* stub)
{
    for (const RendererClass& c : g_rendererClasses)
        if (method >= c.first && method < c.first + c.count)
        {
            auto* entry = reinterpret_cast<uint64_t*>(c.vtable) + (method - c.first);
            DWORD old;
            VirtualProtect(entry, 8, PAGE_READWRITE, &old);
            *entry = reinterpret_cast<uint64_t>(stub);
            VirtualProtect(entry, 8, old, &old);
            return;
        }
}

void InstallCensus()
{
    if (!LoadRendererClasses())
        return;
    auto* mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kRendererMethodMax * kCensusStubSize + sizeof(CensusData),
                                                   MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!mem)
        return;
    g_census = reinterpret_cast<CensusData*>(mem + kRendererMethodMax * kCensusStubSize);
    const auto rel = [](const uint8_t* next, const void* target) {
        return static_cast<int32_t>(reinterpret_cast<intptr_t>(target) - reinterpret_cast<intptr_t>(next));
    };
    for (int idx = 0; idx < g_rendererMethods; idx++)
    {
        uint8_t* stub = mem + idx * kCensusStubSize;
        g_census->orig[idx] = g_methodOrig[idx];
        const int32_t countRel = rel(stub + 8, &g_census->count[idx]);
        const int32_t origRel = rel(stub + 14, &g_census->orig[idx]);
        stub[0] = 0xF0; stub[1] = 0x48; stub[2] = 0xFF; stub[3] = 0x05; // lock inc qword ptr [rip+count]
        memcpy(stub + 4, &countRel, 4);
        stub[8] = 0xFF; stub[9] = 0x25; // jmp qword ptr [rip+orig]
        memcpy(stub + 10, &origRel, 4);
        PatchRendererMethod(idx, stub);
    }
    FlushInstructionCache(GetCurrentProcess(), mem, kRendererMethodMax * kCensusStubSize);
    char line[96];
    sprintf_s(line, "census: %d classes, %d methods", static_cast<int>(g_rendererClasses.size()), g_rendererMethods);
    SetupLog(line);
}

void CensusBegin()
{
    if (!g_census)
        return;
    memcpy(g_censusStart, g_census->count, sizeof(uint64_t) * g_rendererMethods);
    g_censusInR = true;
}

void CensusEnd()
{
    if (!g_census || !g_censusInR)
        return;
    for (int i = 0; i < g_rendererMethods; i++)
        g_censusSum[i] += g_census->count[i] - g_censusStart[i];
    g_censusFrames++;
    g_censusInR = false;
}

void WriteCensus(FILE* f)
{
    if (!g_census || !g_censusFrames)
        return;
    fprintf(f, "census over %llu frames: renderer methods main calls during RenderWorld (calls/frame, method)\n",
            static_cast<unsigned long long>(g_censusFrames));
    std::vector<std::pair<uint64_t, int>> order;
    for (int i = 0; i < g_rendererMethods; i++)
        if (g_censusSum[i])
            order.push_back({g_censusSum[i], i});
    std::sort(order.rbegin(), order.rend());
    for (const auto& [sum, i] : order)
        fprintf(f, "  %10.2f  %s\n", static_cast<double>(sum) / g_censusFrames, RendererMethodName(i));
}

// Fill window (CRYMT_FILL, mode 2): from RenderWorld entry to the top-level EF_EndEf3D main builds the next
// frame while the render thread may still draw the previous one. Every method of every other renderer class is
// wrapped: inside the window on main, a call not known to be safe first waits for the render thread (a sync
// point). Overlap is then always safe, and it grows as calls are converted to deferred or read-only ones;
// the sync slot table shows which method stops main first and when.
bool g_fillOn;
bool g_fillWindow;

// Read-only getters of mesh, shader and resource fields (decompiled: they only load fields).
struct PassMethod
{
    const char* cls;
    int slot;
};
constexpr PassMethod kPassMethods[] = {
    // 0x380905E0: the largest visible sample count over the GPUs (RE +0x50), written when the render thread reads the
    // queries; the ocean (3D+0xC615B) takes the last result, which is a frame old anyway.
    {".?AVCREOcclusionQuery@@", 25},
    // 0x3812A930: the ocean's FFT displacement grid (64 x 64, 16 bytes each, allocated once) that the render thread
    // updates in place; COcean::GetWaterLevel (3D+0xC3F40) samples heights from it for buoyancy and effects.
    {".?AVCREWaterOcean@@", 24},
    {".?AVCShader@@", 5},
    {".?AVCShader@@", 6},      {".?AVCShader@@", 7},      {".?AVCShader@@", 10},     {".?AVCShader@@", 15},
    {".?AVCShader@@", 16},     {".?AUSRenderShaderResources@@", 12}, {".?AUSRenderShaderResources@@", 19},
};

// FUN_3809DDF0 (view-projection update, reached from SetCamera) ends with a tail jump to FUN_3803A390, which
// sets bits 0x202000 at +0xAF8 of the global renderer, not of `this`. A mirrored call on the fake skips it; the
// queued real call sets them on the render thread.

extern "C" void MatricesDirtyHook()
{
    if (g_mirroring && GetCurrentThreadId() == g_mainThread)
        return;
    reinterpret_cast<void (*)()>(kMatricesDirtyFn)();
}

// Callers of the sync points made by wrapped methods, to find the engine code behind them.
struct FillSyncSite
{
    int method; // wrapped method, or -1 - slot for a renderer call
    uintptr_t ret;
    uint64_t count;
    uint64_t arg1, arg2; // of the last call
};
FillSyncSite g_fillSyncSites[32];

void NoteFillSync(int method, uintptr_t ret, uint64_t arg1, uint64_t arg2)
{
    for (FillSyncSite& s : g_fillSyncSites)
        if (!s.count || (s.method == method && s.ret == ret))
        {
            s = {method, ret, s.count + 1, arg1, arg2};
            break;
        }
}

// CRenderMesh slots 9 and 11 (0x381580D0, 0x381581E0) return stream pointers; with the fourth argument false
// they only read the system copy (the occlusion culler, 3D+0x138012), with true they lock and mark the stream.
int g_meshFirstMethod = -1; // CRenderMesh slot 0 in the method numbering
bool IsMeshMethod(int method, MeshSlot slot)
{
    return g_meshFirstMethod >= 0 && method == g_meshFirstMethod + slot;
}

// CRenderMesh methods that only read fields (decompiled): 8 GetIndices (+0xE8, count +0xF0), 18 the chunk array
// (+0x108), 22 the index count, 7/17/19/45 other fields, 59/60 triangle areas and a random point from the system
// copies (geometry particle emitters call them holding the 3D engine lock the flush needs, 3D+0x319B0), and the
// rest of the old pass list. They run without a sync unless the mesh has queued edits.
constexpr int kMeshReaders[] = {7, 8, 17, 18, 19, 22, 35, 37, 39, 41, 45, 46, 59, 60}; // 46: vertex format (+0xFC)

bool IsMeshReader(int method)
{
    for (int slot : kMeshReaders)
        if (method == g_meshFirstMethod + slot)
            return true;
    return false;
}

// CREOcclusionQuery slot 23 (0x380912A0, mfReadResult_Try: GetData on the D3D query, stores the samples at +0x50,
// returns whether the result was there). The ocean (3D+0xC624C) issues a new query when it returns true. Queued; main
// gets what the render thread's last call for that element returned, so results arrive a frame later.
int g_occlusionReadMethod = -1;
struct QueryReady
{
    uintptr_t re;
    std::atomic<uint8_t> ready;
};
QueryReady g_queryReady[64];
int g_queryReadyCount;

// Meshes with queued edits the render thread has not run yet (cleared by WaitIdle).
constexpr size_t kPendingMeshMax = 256;
uintptr_t g_pendingMeshes[kPendingMeshMax];
size_t g_pendingMeshCount;

bool MeshEditPending(uintptr_t mesh)
{
    for (size_t i = 0; i < g_pendingMeshCount; i++)
        if (g_pendingMeshes[i] == mesh)
            return true;
    return false;
}

bool QueueMeshEdit(int method, const uint64_t* frame);
int QueueOcclusionRead(int method, const uint64_t* frame);
void QueueResourceAddRef(int method, const uint64_t* frame);

// frame: the thunk's saved r9, r8, rdx, rcx, then the return address, the home area and the stack arguments.
// Returns nonzero when the call was queued: the thunk then returns that value minus one without calling the method.
extern "C" int __cdecl FillMethodHook(int method, uintptr_t ret, uint64_t* frame)
{
    if (GetCurrentThreadId() != g_mainThread)
        return 0;
    if (g_mirroring)
    {
        g_mirrorMethodCalls++;
        return 0;
    }
    if (method == g_occlusionReadMethod && g_async)
        if (const int r = QueueOcclusionRead(method, frame))
            return r;
    // Resource AddRef (shaders, textures): C3DEngine::AddDynamicLightSource (3D+0xFD634/0xFD645) takes a reference to each
    // dynamic light's shader and projected texture; on harbor that was ~0.7 syncs a frame of ~9 ms each. The count is
    // not atomic and the render thread releases these resources, so the increment is queued in order with its work.
    // Release, GetRefCounter and every other method of the resource still sync, so they see the queued increment;
    // only AddDynamicLightSource's own releases are queued too (it ignores the result, while the renderer's
    // release-until-zero loop 0x38178D20 relies on it).
    const uint64_t target = g_methodOrig[method];
    if (target == kResourceAddRefFn && g_async)
    {
        QueueResourceAddRef(method, frame);
        return 2; // the thunk returns 1; callers ignore the old count
    }
    if ((target == kShaderReleaseFn || target == kTextureReleaseFn) && g_async && ret - kAddDynamicLightFn < kAddDynamicLightSize)
    {
        QueueResourceAddRef(method, frame);
        g_resourceReleasesQueued++;
        return 2;
    }
    // Texture flags (+0xB8): the light code tests bit 9 of each projected texture, ~96 times a frame on harbor.
    if (target == kTextureGetFlagsFn)
        return 0;
    if (FillSyncOptOn())
    {
        if (const int r = CryMTPostParamFillHook(method, ret, frame))
            return r;
        if (CryMTFillSyncIsFastGetter(method))
        {
            CryMTFillSyncNoteGetterFast();
            return 0;
        }
    }
    const bool meshMethod = g_meshFirstMethod >= 0 && method >= g_meshFirstMethod && method < g_meshFirstMethod + kRenderMeshSlots;
    // Meshes main created in this fill window (the render thread has not seen them) and the one being created.
    if (meshMethod && (g_inMeshCreate || (!IsMeshMethod(method, kMeshRelease) && !g_mainMeshes.empty() && IsMainMesh(frame[3]))))
    {
        g_mainMeshCalls++;
        return 0;
    }
    // Mesh edits (SetIndices with the indices copied, SetChunk) are queued. Until the render thread has run them,
    // every other method of that mesh syncs: the shortcuts below read the fields they change.
    // SetMaterial (by value, the material AddRef'd by the callee) joins them on a mesh that already has queued edits;
    // SetBBox with a new box (the ocean every frame) is queued with the two vectors copied.
    const bool sameBox = IsMeshMethod(method, kMeshSetBBox) &&
                         memcmp(reinterpret_cast<const void*>(frame[3] + kMeshBBoxMin), reinterpret_cast<const void*>(frame[2]), 12) == 0 &&
                         memcmp(reinterpret_cast<const void*>(frame[3] + kMeshBBoxMax), reinterpret_cast<const void*>(frame[1]), 12) == 0;
    if ((IsMeshMethod(method, kMeshSetIndices) || IsMeshMethod(method, kMeshSetChunk) || IsMeshMethod(method, kMeshSetVertexContainer) ||
         IsMeshMethod(method, kMeshSetB0) || (IsMeshMethod(method, kMeshSetMaterial) && MeshEditPending(frame[3])) ||
         (IsMeshMethod(method, kMeshSetBBox) && !sameBox)) &&
        g_async && QueueMeshEdit(method, frame))
        return 1;
    if (meshMethod && MeshEditPending(frame[3]))
    {
        if (g_async)
            NoteFillSync(method, ret, frame[2], frame[1]);
        WaitIdlePublic(kMethodReasonBase + method);
        return 0;
    }
    if (meshMethod && IsMeshReader(method))
        return 0;
    if (FillSyncOptOn() && CryMTFillSyncMeshSlot57() && IsMeshMethod(method, kMeshGet128))
    {
        CryMTFillSyncNoteGetterFast();
        return 0;
    }
    if ((IsMeshMethod(method, kMeshStreamPtr) || IsMeshMethod(method, kMeshStreamPtr2)) && (frame[0] & 0xFF) == 0)
        return 0;
    if (FillSyncOptOn() &&
        (IsMeshMethod(method, kMeshStreamPtr10) || IsMeshMethod(method, kMeshStreamPtr12) || IsMeshMethod(method, kMeshStreamPtr13) ||
         IsMeshMethod(method, kMeshStreamPtr14) || IsMeshMethod(method, kMeshStreamPtr15)) &&
        (frame[0] & 0xFF) == 0)
    {
        const uintptr_t vc = *reinterpret_cast<const uintptr_t*>(frame[3] + 0x80);
        if (!vc || !MeshEditPending(vc))
        {
            CryMTFillSyncNoteMeshStreamFast();
            return 0;
        }
    }
    // Slot 36 (SetBBox(min, max), six floats at +0x130) with the box the mesh has (terrain sets it every frame).
    if (sameBox)
        return 0;
    // CRenderMesh slot 34 (0x38157DF0: material at +0x30 with AddRef/Release, chunk values when the third argument
    // is nonzero) setting the material the mesh already has changes nothing.
    // Slot 25 (0x38157E80) sets every chunk's render element +0x10. Chunks: TArray at mesh+0x108, 0x48 bytes each,
    // render element at +0x20, value at +0x18.
    const auto chunksAll = [&](size_t fieldInChunk, size_t fieldInRe, uint64_t value, bool viaRe) {
        const auto* arr = *reinterpret_cast<const uint8_t* const*>(frame[3] + kMeshChunks);
        if (!arr)
            return true;
        const uint8_t* data = *reinterpret_cast<const uint8_t* const*>(arr);
        const int n = *reinterpret_cast<const int*>(arr + 8);
        for (int k = 0; k < n; k++)
        {
            const uint8_t* chunk = data + k * kMeshChunkBytes;
            if (viaRe)
            {
                const uint8_t* re = *reinterpret_cast<const uint8_t* const*>(chunk + 0x20);
                if (re && *reinterpret_cast<const uint64_t*>(re + fieldInRe) != value)
                    return false;
            }
            else if (*reinterpret_cast<const uint8_t* const*>(chunk + 0x20) &&
                     *reinterpret_cast<const uint32_t*>(*reinterpret_cast<const uint8_t* const*>(chunk + 0x20) + fieldInChunk) != static_cast<uint32_t>(value))
                return false;
        }
        return true;
    };
    // With the material the mesh has, SetMaterial only stores the chunk value into the chunks' render elements (+0x18).
    // The terrain (3D+0xBF050) then writes the same fields directly; when its ids change, TerrainTexturesHook queues
    // both, so what reaches here sets the values the elements have.
    if (IsMeshMethod(method, kMeshSetMaterial) && frame[2] == *reinterpret_cast<const uint64_t*>(frame[3] + kMeshMaterial))
        return 0;
    if (IsMeshMethod(method, kMeshSetChunkRe) && chunksAll(0, 0x10, frame[2], true))
        return 0;
    if (g_async)
        NoteFillSync(method, ret, frame[2], frame[1]);
    WaitIdlePublic(kMethodReasonBase + method);
    // Registers only: the stack slots past a method's own arguments are its caller's locals. The methods that
    // take objects on the stack (CRenderMesh::Render, AddRenderElements) have their own hooks (InstallProxyHooks).
    if (g_translateProxies)
        g_translateProxies(frame, 4, frame + 9, 0);
    return 0;
}

void WriteFillSyncSites(FILE* f)
{
    for (const FillSyncSite& s : g_fillSyncSites)
    {
        if (!s.count)
            break;
        HMODULE mod = nullptr;
        char name[MAX_PATH] = "?";
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(s.ret), &mod);
        if (mod)
            GetModuleFileNameA(mod, name, sizeof(name));
        const char* base = strrchr(name, '\\');
        char slot[32];
        snprintf(slot, sizeof(slot), "renderer slot %d", -1 - s.method);
        fprintf(f, "  fill sync x%-8llu %s from %s+0x%llx (last args %llx %llx)\n", static_cast<unsigned long long>(s.count),
                s.method < 0 ? slot : RendererMethodName(s.method), base ? base + 1 : name,
                static_cast<unsigned long long>(s.ret - reinterpret_cast<uintptr_t>(mod)), static_cast<unsigned long long>(s.arg1),
                static_cast<unsigned long long>(s.arg2));
    }
}

// "if ((g_fillWindow || g_async) && (r = FillMethodHook(method))) return r - 1; jmp original" with the argument registers kept.
uint8_t* EmitFillThunk(uint8_t* c, uint64_t original, int method)
{
    auto put = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t b : bytes)
            *c++ = b;
    };
    auto put64 = [&](uint64_t v) {
        memcpy(c, &v, 8);
        c += 8;
    };
    put({0x48, 0xB8});                               // movabs rax, &g_fillWindow
    put64(reinterpret_cast<uint64_t>(&g_fillWindow));
    put({0x80, 0x38, 0x00});                         // cmp byte ptr [rax], 0
    put({0x75, 0x1B});                               // jne slow (skip g_async check + jmp original = 10+3+2+10+2 = 27)
    put({0x48, 0xB8});                               // movabs rax, &g_async
    put64(reinterpret_cast<uint64_t>(&g_async));
    put({0x80, 0x38, 0x00});                         // cmp byte ptr [rax], 0
    put({0x75, 0x0C});                               // jne slow (skip jmp original = 10+2 = 12)
    put({0x48, 0xB8});                               // movabs rax, original
    put64(original);
    put({0xFF, 0xE0});                               // jmp rax
    put({0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x48, 0x83, 0xEC, 0x68});  // slow: push rcx,rdx,r8,r9; sub rsp,0x68
    put({0x0F, 0x11, 0x44, 0x24, 0x20, 0x0F, 0x11, 0x4C, 0x24, 0x30}); // movups [rsp+0x20],xmm0; [rsp+0x30],xmm1
    put({0x0F, 0x11, 0x54, 0x24, 0x40, 0x0F, 0x11, 0x5C, 0x24, 0x50}); // movups [rsp+0x40],xmm2; [rsp+0x50],xmm3
    put({0xB9});                                     // mov ecx, method
    memcpy(c, &method, 4);
    c += 4;
    put({0x48, 0x8B, 0x94, 0x24, 0x88, 0x00, 0x00, 0x00}); // mov rdx, [rsp+0x88]: the method's return address
    put({0x4C, 0x8D, 0x44, 0x24, 0x68});                   // lea r8, [rsp+0x68]: saved r9, r8, rdx, rcx, ret, home, stack args
    put({0x48, 0xB8});                               // movabs rax, FillMethodHook
    put64(reinterpret_cast<uint64_t>(&FillMethodHook));
    put({0xFF, 0xD0});                               // call rax
    put({0x0F, 0x10, 0x44, 0x24, 0x20, 0x0F, 0x10, 0x4C, 0x24, 0x30});
    put({0x0F, 0x10, 0x54, 0x24, 0x40, 0x0F, 0x10, 0x5C, 0x24, 0x50});
    put({0x48, 0x83, 0xC4, 0x68, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59}); // add rsp,0x68; pop r9,r8,rdx,rcx
    put({0x85, 0xC0, 0x74, 0x03, 0xFF, 0xC8, 0xC3}); // test eax,eax; jz +3; dec eax; ret (queued: returns hook value - 1)
    put({0x48, 0xB8});                               // movabs rax, original
    put64(original);
    put({0xFF, 0xE0});                               // jmp rax
    return c;
}

void InstallMeshListHooks();

// CREWaterOcean::GetDisplacementData (slot 24; kPassMethods: main reads it without a sync): [[this + 0x50]] is the water
// simulation's grid, null for the moment between the render thread's making the simulation object and its filling it
// (main's COcean::GetWaterLevel crashed there once, 2026-11-25, village's first seconds while shaders compiled). Nothing
// then, as where there is no simulation yet. In place of the engine's when it is the code this repeats.
const void* __fastcall OceanGrid(const uint8_t* self)
{
    const auto* sim = *reinterpret_cast<const uint8_t* const volatile*>(self + 0x50);
    const auto* grid = sim ? *reinterpret_cast<const uint8_t* const volatile*>(sim) : nullptr;
    if (!grid)
        return nullptr;
    const void* first = *reinterpret_cast<const void* const volatile*>(grid + 0x68);
    return first == *reinterpret_cast<const void* const volatile*>(grid + 0x70) ? nullptr : first;
}

void PatchOceanGrid(int method)
{
    const auto* fn = reinterpret_cast<const uint8_t*>(g_methodOrig[method]);
    constexpr uint8_t kHead[] = {0x48, 0x8B, 0x49, 0x50, 0x48, 0x85, 0xC9, 0x74, 0x05, 0xE9};                   // mov rcx,[rcx+50] ... jmp
    constexpr uint8_t kBody[] = {0x48, 0x8B, 0x11, 0x48, 0x8B, 0x42, 0x70, 0x48, 0x39, 0x42, 0x68, 0x74, 0x05}; // [[rcx]+68] == [+70]
    const auto* body = memcmp(fn, kHead, sizeof(kHead)) == 0 ? fn + 14 + *reinterpret_cast<const int32_t*>(fn + 10) : nullptr;
    const bool known = body && memcmp(body, kBody, sizeof(kBody)) == 0;
    if (known)
        PatchRendererMethod(method, reinterpret_cast<uint8_t*>(&OceanGrid));
    SetupLog(known ? "ocean grid: read with a check for its simulation" : "ocean grid: unknown code, as the engine's");
}

void InstallFillHooks()
{
    if (!LoadRendererClasses())
        return;
    InstallMeshListHooks();
    constexpr size_t kThunkMax = 192; // EmitFillThunk writes 151 bytes
    auto* mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, g_rendererMethods * kThunkMax, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!mem)
        return;
    int wrapped = 0;
    for (const RendererClass& cls : g_rendererClasses)
    {
        if (strcmp(cls.name, ".?AUCRenderMesh@@") == 0)
            g_meshFirstMethod = cls.first;
        if (strcmp(cls.name, ".?AVCREOcclusionQuery@@") == 0)
            g_occlusionReadMethod = cls.first + 23;
    }
    for (const RendererClass& cls : g_rendererClasses)
        for (int s = 0; s < cls.count && cls.vtable != kAuxVtable && cls.vtable != kRenderSysEventVtable; s++)
        {
            bool pass = false;
            for (const PassMethod& p : kPassMethods)
                pass = pass || (p.slot == s && strcmp(p.cls, cls.name) == 0);
            if (pass && s == 24 && strcmp(cls.name, ".?AVCREWaterOcean@@") == 0)
                PatchOceanGrid(cls.first + s);
            if (pass)
                continue;
            const int method = cls.first + s;
            uint8_t* thunk = mem + method * kThunkMax;
            EmitFillThunk(thunk, g_methodOrig[method], method);
            PatchRendererMethod(method, thunk);
            wrapped++;
        }
    CryMTFillSyncInitClasses();
    DWORD old;
    VirtualProtect(mem, g_rendererMethods * kThunkMax, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), mem, g_rendererMethods * kThunkMax);
    char line[96];
    sprintf_s(line, "fill window: %d renderer methods wrapped", wrapped);
    SetupLog(line);
}

// GPU time per pass (CRYMT_GPUPROF): D3D10 timestamp queries on the render thread around every batch list
// of the flush (FX_ProcessBatchesList, FUN_380A4480), so the gaps between lists hold shadow maps and post
// effects; then the 2D/HUD commands after the flush and EndFrame. Results are read back frames later.
constexpr uint8_t kBatchListPrologue[] = {0x44, 0x89, 0x4C, 0x24, 0x20, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55};
constexpr uintptr_t kBatchListOffset = 0xF04; // list id stored by FX_ProcessRenderList (FUN_380A5390)
constexpr int kGpuInFlight = 8;
constexpr int kGpuMarks = 160;
constexpr int kGpuLabels = 64;
constexpr uint32_t kGpuFrames = 8192;
enum GpuKind : uint32_t
{
    kGpuList = 1,
    kGpuAfterList = 2,
    kGpuFlushStart = 3,
    kGpuAfterFlush = 4,
    kGpuEndFrame = 5,
    kGpuDone = 6,
    kGpuInner = 7,
};

// Marks inside EndFrame, placed in front of its direct calls, split its GPU time.
struct GpuInnerSite
{
    uintptr_t site, target;
    const char* name;
};
constexpr GpuInnerSite kGpuInnerSites[] = {
    {0x380E5C0E, 0x3813A900, "ef.texMgr"},  {0x380E6546, 0x3808D290, "ef.8D290"},   {0x380E6869, 0x38035CB0, "ef.debugMrt"},
    {0x380E68A9, 0x380DB850, "ef.capture"}, {0x380E68BC, 0x381BE740, "ef.1BE740"},  {0x380E68FC, 0x381BE590, "ef.1BE590a"},
    {0x380E6922, 0x381C21E0, "ef.1C21E0"},  {0x380E6950, 0x381C4BE0, "ef.1C4BE0"},  {0x380E6A03, 0x381BE590, "ef.1BE590b"},
    {0x380E6A9B, 0x380CF390, "ef.CF390"},   {0x380E6B37, 0x3807BA60, "ef.7BA60a"},  {0x380E6B89, 0x3807BA60, "ef.7BA60b"},
};

struct GpuFrame
{
    ID3D10Query* disjoint;
    ID3D10Query* ts[kGpuMarks];
    int64_t cpu[kGpuMarks];
    uint8_t label[kGpuMarks];
    int marks;
    uint32_t seq;
    bool pending;
};
bool g_gpuProf;
ID3D10Device* g_gpuDev;
GpuFrame g_gpu[kGpuInFlight];
GpuFrame* g_gpuCur;
uint32_t g_gpuLabelKey[kGpuLabels];
int g_gpuLabelCount;
float g_gpuMs[kGpuFrames][kGpuLabels];
float g_cpuMs[kGpuFrames][kGpuLabels]; // render-thread time between the same marks
uint32_t g_gpuSeq[kGpuFrames];
uint64_t g_gpuDropped;
using BatchListFn = void(__fastcall*)(uintptr_t, int, int, uint32_t);
BatchListFn g_batchList;

int GpuLabel(uint32_t key)
{
    for (int i = 0; i < g_gpuLabelCount; i++)
        if (g_gpuLabelKey[i] == key)
            return i;
    if (g_gpuLabelCount == kGpuLabels)
        return -1;
    g_gpuLabelKey[g_gpuLabelCount] = key;
    return g_gpuLabelCount++;
}

void GpuMark(uint32_t key)
{
    GpuFrame* f = g_gpuCur;
    if (!f || f->marks == kGpuMarks)
        return;
    if (!f->ts[f->marks])
    {
        const D3D10_QUERY_DESC desc{D3D10_QUERY_TIMESTAMP, 0};
        if (FAILED(g_gpuDev->CreateQuery(&desc, &f->ts[f->marks])))
            return;
    }
    const int label = GpuLabel(key);
    if (label < 0)
        return;
    f->ts[f->marks]->End();
    f->cpu[f->marks] = Now();
    f->label[f->marks++] = static_cast<uint8_t>(label);
}

// Each interval between two marks is charged to the label of the first one.
void GpuCollect()
{
    for (GpuFrame& f : g_gpu)
    {
        if (!f.pending)
            continue;
        D3D10_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        if (f.disjoint->GetData(&dj, sizeof(dj), D3D10_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            continue;
        uint64_t t[kGpuMarks];
        bool ok = !dj.Disjoint && dj.Frequency != 0;
        for (int i = 0; i < f.marks && ok; i++)
            ok = f.ts[i]->GetData(&t[i], sizeof(t[i]), D3D10_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (!ok)
        {
            g_gpuDropped++;
            f.pending = false;
            continue;
        }
        float* row = g_gpuMs[f.seq % kGpuFrames];
        float* cpuRow = g_cpuMs[f.seq % kGpuFrames];
        memset(row, 0, sizeof(g_gpuMs[0]));
        memset(cpuRow, 0, sizeof(g_cpuMs[0]));
        for (int i = 0; i + 1 < f.marks; i++)
        {
            row[f.label[i]] += static_cast<float>((t[i + 1] - t[i]) * 1000.0 / dj.Frequency);
            cpuRow[f.label[i]] += static_cast<float>((f.cpu[i + 1] - f.cpu[i]) * g_qpcToMs);
        }
        g_gpuSeq[f.seq % kGpuFrames] = f.seq;
        f.pending = false;
    }
}

void GpuFrameEnd()
{
    GpuFrame* f = g_gpuCur;
    if (!f)
        return;
    GpuMark(kGpuDone << 28);
    f->disjoint->End();
    f->pending = true;
    g_gpuCur = nullptr;
}


void LogSwapChain(uintptr_t renderer)
{
    auto* unk = *reinterpret_cast<IUnknown**>(renderer + kSwapChainOffset);
    IDXGISwapChain* sc = nullptr;
    if (!unk || FAILED(unk->QueryInterface(__uuidof(IDXGISwapChain), reinterpret_cast<void**>(&sc))))
    {
        SetupLog("swap chain: not found");
        return;
    }
    DXGI_SWAP_CHAIN_DESC d{};
    sc->GetDesc(&d);
    UINT latency = 0;
    IDXGIDevice1* dxgiDev = nullptr;
    if (SUCCEEDED(g_gpuDev->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgiDev))))
    {
        dxgiDev->GetMaximumFrameLatency(&latency);
        dxgiDev->Release();
    }
    char line[200];
    sprintf_s(line, "swap chain: %ux%u fmt=%d buffers=%u effect=%d windowed=%d flags=%x refresh=%u/%u msaa=%u latency=%u",
              d.BufferDesc.Width, d.BufferDesc.Height, d.BufferDesc.Format, d.BufferCount, d.SwapEffect, d.Windowed, d.Flags,
              d.BufferDesc.RefreshRate.Numerator, d.BufferDesc.RefreshRate.Denominator, d.SampleDesc.Count, latency);
    SetupLog(line);
    sc->Release();
    // D3D10 runs on the D3D11 runtime (d3d11.dll); a D3D11 view of the device would let D3D11 libraries (upscalers)
    // work on the game's resources.
    ID3D11Device* d11 = nullptr;
    const HRESULT hr = g_gpuDev->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d11));
    sprintf_s(line, "D3D11 interface of the D3D10 device: hr=%08lx feature level=%x", static_cast<unsigned long>(hr),
              d11 ? static_cast<unsigned>(d11->GetFeatureLevel()) : 0u);
    SetupLog(line);
    if (d11)
        d11->Release();
}

void GpuFrameBegin(uintptr_t renderer, uint32_t seq)
{
    if (!g_gpuProf)
        return;
    if (!g_gpuDev)
    {
        auto* dev = *reinterpret_cast<IUnknown**>(renderer + kDeviceOffset);
        if (!dev || FAILED(dev->QueryInterface(__uuidof(ID3D10Device), reinterpret_cast<void**>(&g_gpuDev))))
        {
            g_gpuProf = false;
            return;
        }
        LogSwapChain(renderer);
    }
    GpuFrameEnd();
    GpuCollect();
    for (GpuFrame& f : g_gpu)
        if (!f.pending)
        {
            if (!f.disjoint)
            {
                const D3D10_QUERY_DESC desc{D3D10_QUERY_TIMESTAMP_DISJOINT, 0};
                if (FAILED(g_gpuDev->CreateQuery(&desc, &f.disjoint)))
                    return;
            }
            f.marks = 0;
            f.seq = seq;
            f.disjoint->Begin();
            g_gpuCur = &f;
            GpuMark(kGpuFlushStart << 28);
            return;
        }
    g_gpuDropped++;
}

extern "C" void __cdecl GpuInnerHook(int site)
{
    if (g_gpuCur && GetCurrentThreadId() == g_rtTid)
        GpuMark(kGpuInner << 28 | static_cast<uint32_t>(site));
}
