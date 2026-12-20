// CryMT engine layer: stack unwinding, crash dumps, vectored exception filter and watchdog (included by CryMT.cpp).

namespace
{

bool RedirectCall(uintptr_t site, uintptr_t expectedTarget, const void* hook);

// Redirects the rel32 call at kPreprocessCall through a thunk placed within 2 GB of the renderer.
void PatchPreprocessCall()
{
    auto* site = reinterpret_cast<uint8_t*>(kPreprocessCall);
    int32_t rel = 0;
    memcpy(&rel, site + 1, 4);
    if (site[0] != 0xE8 || kPreprocessCall + 5 + rel != kPreprocessFn)
    {
        SetupLog("preprocess call site mismatch, not patched");
        return;
    }
    uint8_t* cave = nullptr;
    for (uintptr_t hint = kRenderBase + kRenderSize + 0x100000; hint < kRenderBase + 0x40000000 && !cave; hint += 0x10000)
        cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!cave)
    {
        SetupLog("no code cave near renderer, preprocess not patched");
        return;
    }
    g_preTls = TlsAlloc();
    const auto target = reinterpret_cast<uint64_t>(&PreThunk);
    cave[0] = 0x48; cave[1] = 0xB8; // movabs rax, PreThunk
    memcpy(cave + 2, &target, 8);
    cave[10] = 0xFF; cave[11] = 0xE0; // jmp rax
    DWORD old;
    VirtualProtect(cave, 4096, PAGE_EXECUTE_READ, &old);
    const int32_t newRel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cave) - static_cast<intptr_t>(kPreprocessCall + 5));
    VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old);
    memcpy(site + 1, &newRel, 4);
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    SetupLog("preprocess call patched");
    if (!g_renderNearPage)
        g_renderNearPage = AllocNearRendererPage();
    {
        char nearMsg[64];
        snprintf(nearMsg, sizeof(nearMsg), "near-renderer patch page: %p", static_cast<void*>(g_renderNearPage));
        SetupLog(nearMsg);
    }
    g_shadowTls = TlsAlloc();
    SetupLog(RedirectCall(kShadowPrepCall, kShadowPrepFn, reinterpret_cast<const void*>(&ShadowThunk))
                 ? "shadow prep call patched"
                 : "shadow prep call site mismatch, not patched");
}

// Records every render object main takes, also through nested and renderer-internal calls the gate lets
// pass, so PrepareSkinning sees all characters the flush will skin. EF_GetObject has no direct callers.
using GetObjectFn = void*(__fastcall*)(void*, uint64_t, uint64_t, uint64_t);
void* g_efGetObject;

void* __fastcall RecordGetObject(void* self, uint64_t temp, uint64_t num, uint64_t r9)
{
    void* obj = reinterpret_cast<GetObjectFn>(g_efGetObject)(self, temp, num, r9);
    if (!obj || g_mode != 2)
        return obj;
    if (!(temp & 0xFF) && static_cast<int32_t>(num) < 0)
    {
        const uint16_t id = *reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(obj) + kObjId);
        if (id < kPermObjectMax)
            g_permObjects[id].store(obj, std::memory_order_relaxed);
    }
    const DWORD tid = GetCurrentThreadId();
    if (tid == g_mainThread)
        g_frameObjects.push_back(reinterpret_cast<uintptr_t>(obj));
    else if (tid == g_rtTid && g_async && g_preDoneSeq.load(std::memory_order_acquire) != g_rtFrameSeq)
        g_rtFrameObjects.push_back(reinterpret_cast<uintptr_t>(obj));
    return obj;
}

void InstallGate(uintptr_t vtableAddr, int count)
{
    auto* stubs = static_cast<uint8_t*>(VirtualAlloc(nullptr, count * kStubSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    auto** vtable = reinterpret_cast<void**>(vtableAddr);
    const auto common = reinterpret_cast<uint64_t>(&GateCommon);
    for (int i = 0; i < count; i++)
    {
        uint8_t* s = stubs + i * kStubSize;
        const uint32_t idx = static_cast<uint32_t>(i);
        s[0] = 0xB8; // mov eax, idx
        memcpy(s + 1, &idx, 4);
        s[5] = 0x49; s[6] = 0xBB; // movabs r11, GateCommon
        memcpy(s + 7, &common, 8);
        s[15] = 0x41; s[16] = 0xFF; s[17] = 0xE3; // jmp r11
        g_orig[i] = vtable[i];
    }
    g_efGetObject = g_orig[kEfGetObject];
    g_realGetObject = reinterpret_cast<uintptr_t>(g_efGetObject);
    g_orig[kEfGetObject] = reinterpret_cast<void*>(&RecordGetObject);
    DWORD old;
    VirtualProtect(stubs, count * kStubSize, PAGE_EXECUTE_READ, &old);
    VirtualProtect(vtable, count * sizeof(void*), PAGE_READWRITE, &old);
    for (int i = 0; i < count; i++)
        vtable[i] = stubs + i * kStubSize;
    vtable[kEndEf3DSlot] = reinterpret_cast<void*>(&HookEndEf3D);
    VirtualProtect(vtable, count * sizeof(void*), old, &old);
    g_slotCount = count;
}

void InstallAuxGate()
{
    auto** vtable = reinterpret_cast<void**>(kAuxVtable);
    if (reinterpret_cast<uintptr_t>(vtable[0]) != kAuxFirstFn)
    {
        SetupLog("aux vtable mismatch, aux gate not installed");
        return;
    }
    auto* stubs = static_cast<uint8_t*>(VirtualAlloc(nullptr, kAuxSlots * kStubSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    const auto common = reinterpret_cast<uint64_t>(&GateCommon);
    for (int i = 0; i < kAuxSlots; i++)
    {
        uint8_t* s = stubs + i * kStubSize;
        const uint32_t idx = static_cast<uint32_t>(kAuxBase + i);
        s[0] = 0xB8;
        memcpy(s + 1, &idx, 4);
        s[5] = 0x49; s[6] = 0xBB;
        memcpy(s + 7, &common, 8);
        s[15] = 0x41; s[16] = 0xFF; s[17] = 0xE3;
        g_orig[kAuxBase + i] = vtable[i];
    }
    DWORD old;
    VirtualProtect(stubs, kAuxSlots * kStubSize, PAGE_EXECUTE_READ, &old);
    VirtualProtect(vtable, kAuxSlots * sizeof(void*), PAGE_READWRITE, &old);
    for (int i = 0; i < kAuxSlots; i++)
        vtable[i] = stubs + i * kStubSize;
    VirtualProtect(vtable, kAuxSlots * sizeof(void*), old, &old);
    SetupLog("aux gate installed");
}

const char* RttiName(uintptr_t base, uintptr_t vtableAddr)
{
    const auto col = *reinterpret_cast<uintptr_t*>(vtableAddr - 8);
    if (col < base || col >= base + kRenderSize)
        return "?";
    const uint32_t typeRva = *reinterpret_cast<uint32_t*>(col + 12);
    return reinterpret_cast<const char*>(base + typeRva + 16);
}

void PatchDeviceVtable(void* device)
{
    auto** vtable = *reinterpret_cast<void***>(device);
    MEMORY_BASIC_INFORMATION mbi{};
    VirtualQuery(vtable[0], &mbi, sizeof(mbi));
    const auto modBase = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(modBase + reinterpret_cast<IMAGE_DOS_HEADER*>(modBase)->e_lfanew);
    const uintptr_t modEnd = modBase + nt->OptionalHeader.SizeOfImage;
    int count = 0;
    while (count < kMaxDevSlots)
    {
        const auto v = reinterpret_cast<uintptr_t>(vtable[count]);
        if (v < modBase || v >= modEnd)
            break;
        count++;
    }
    auto* stubs = static_cast<uint8_t*>(VirtualAlloc(nullptr, count * kStubSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    const auto common = reinterpret_cast<uint64_t>(&DevGateCommon);
    for (int i = 0; i < count; i++)
    {
        uint8_t* s = stubs + i * kStubSize;
        const uint32_t idx = static_cast<uint32_t>(i);
        s[0] = 0xB8;
        memcpy(s + 1, &idx, 4);
        s[5] = 0x49; s[6] = 0xBB;
        memcpy(s + 7, &common, 8);
        s[15] = 0x41; s[16] = 0xFF; s[17] = 0xE3;
        g_devOrig[i] = vtable[i];
    }
    DWORD old;
    VirtualProtect(stubs, count * kStubSize, PAGE_EXECUTE_READ, &old);
    VirtualProtect(vtable, count * sizeof(void*), PAGE_READWRITE, &old);
    for (int i = 3; i < count; i++)
        vtable[i] = stubs + i * kStubSize;
    VirtualProtect(vtable, count * sizeof(void*), old, &old);
    g_devSlotCount = count;
    char line[128];
    sprintf_s(line, "device vtable %p slots=%d", static_cast<void*>(vtable), count);
    SetupLog(line);
}

// The renderer's D3D10CreateDevice is intercepted only through d3d10.dll's export table (D3DLayer.cpp). An older hook on
// the renderer's GetProcAddress import (strip SINGLETHREADED, multithread protection, device vtable gate) was set in the
// DLL notification, before the loader writes the import table, so it never ran in the game or Editor.exe; under Sandbox X
// (2026-11-19) it survived, took the flag off the final device and kept D3D12 off. Removed.

void TryPatchRenderer(uintptr_t base)
{
    if (base != kRenderBase)
    {
        SetupLog("renderer not at preferred base, hooks disabled");
        return;
    }
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    uintptr_t textBegin = 0, textEnd = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)
        {
            textBegin = base + sec[i].VirtualAddress;
            textEnd = textBegin + sec[i].Misc.VirtualSize;
            break;
        }

    uintptr_t best = 0;
    int bestCount = 0;
    char line[256];
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        if (sec[i].Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_WRITE))
            continue;
        const uintptr_t from = base + sec[i].VirtualAddress;
        const uintptr_t to = from + (sec[i].Misc.VirtualSize & ~size_t{7});
        for (uintptr_t p = from; p < to; p += 8)
        {
            if (*reinterpret_cast<uintptr_t*>(p) != kEndEf3D)
                continue;
            const uintptr_t vt = p - kEndEf3DSlot * 8;
            if (vt < from)
                continue;
            int count = 0;
            while (count < kMaxSlots)
            {
                const auto v = *reinterpret_cast<uintptr_t*>(vt + count * 8);
                if (v < textBegin || v >= textEnd)
                    break;
                count++;
            }
            sprintf_s(line, "vtable candidate %llx slots=%d class=%s", static_cast<unsigned long long>(vt), count, RttiName(base, vt));
            SetupLog(line);
            if (count > bestCount)
            {
                best = vt;
                bestCount = count;
            }
        }
    }
    if (!best || bestCount <= kSetState)
    {
        SetupLog("IRenderer vtable not found, hooks disabled");
        return;
    }
    InstallGate(best, bestCount);
    SetupLog("gate installed");
    if (g_mode == 2)
        InstallAuxGate();
    if (g_mode == 2)
        PatchPreprocessCall();
}

LONG g_faults;

// Stacks of suspended threads. A suspended thread may hold the heap's or the loader's lock, so nothing between
// SuspendThread and ResumeThread may allocate, print or look modules up through the loader: the module list is taken
// before (EnumProcessModules reads the process's list without the loader lock), the unwind entries come from the modules'
// own exception directories (RtlLookupFunctionEntry can take the function tables' lock), the frames go to a fixed array
// and are printed once the thread runs again.
struct StackModule
{
    uintptr_t base;
    uint32_t size;
    uintptr_t functions; // RUNTIME_FUNCTION array, sorted by address
    uint32_t functionCount;
    char name[64];
};

struct StackFrames
{
    uintptr_t rip[28];
    int count;
};

template <typename T> bool ReadOwn(uintptr_t at, T* out)
{
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(at), out, sizeof(T), &got) && got == sizeof(T);
}

std::vector<StackModule> CollectStackModules()
{
    std::vector<StackModule> out;
    std::vector<HMODULE> handles(1024);
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), handles.data(), static_cast<DWORD>(handles.size() * sizeof(HMODULE)), &needed))
        return out;
    handles.resize((std::min)(handles.size(), static_cast<size_t>(needed / sizeof(HMODULE))));
    for (HMODULE h : handles)
    {
        StackModule m{};
        m.base = reinterpret_cast<uintptr_t>(h);
        IMAGE_DOS_HEADER dos{};
        IMAGE_NT_HEADERS64 nt{};
        if (!ReadOwn(m.base, &dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || !ReadOwn(m.base + dos.e_lfanew, &nt) || nt.Signature != IMAGE_NT_SIGNATURE)
            continue;
        m.size = nt.OptionalHeader.SizeOfImage;
        const IMAGE_DATA_DIRECTORY& dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        m.functions = dir.VirtualAddress ? m.base + dir.VirtualAddress : 0;
        m.functionCount = dir.VirtualAddress ? dir.Size / sizeof(RUNTIME_FUNCTION) : 0;
        if (!K32GetModuleBaseNameA(GetCurrentProcess(), h, m.name, sizeof(m.name)))
            strcpy_s(m.name, "?");
        out.push_back(m);
    }
    return out;
}

const StackModule* StackModuleAt(const std::vector<StackModule>& modules, uintptr_t rip)
{
    for (const StackModule& m : modules)
        if (rip >= m.base && rip < m.base + m.size)
            return &m;
    return nullptr;
}

// No allocation, no lock: called while the thread of ctx is suspended.
void UnwindFrames(const std::vector<StackModule>& modules, CONTEXT ctx, StackFrames* out)
{
    out->count = 0;
    while (out->count < static_cast<int>(_countof(out->rip)) && ctx.Rip)
    {
        out->rip[out->count++] = ctx.Rip;
        const StackModule* m = StackModuleAt(modules, ctx.Rip);
        RUNTIME_FUNCTION fn{};
        bool found = false;
        if (m)
        {
            const auto rva = static_cast<uint32_t>(ctx.Rip - m->base);
            for (uint32_t lo = 0, hi = m->functionCount; lo < hi && !found;)
            {
                const uint32_t mid = (lo + hi) / 2;
                if (!ReadOwn(m->functions + mid * sizeof(fn), &fn))
                    break;
                if (rva < fn.BeginAddress)
                    hi = mid;
                else if (rva >= fn.EndAddress)
                    lo = mid + 1;
                else
                    found = true;
            }
        }
        if (!found)
        {
            DWORD64 ret = 0; // a leaf, or code without unwind entries
            if (!ReadOwn(static_cast<uintptr_t>(ctx.Rsp), &ret))
                break;
            ctx.Rip = ret;
            ctx.Rsp += 8;
            continue;
        }
        uint64_t top = 0;
        if (!ReadOwn(static_cast<uintptr_t>(ctx.Rsp), &top))
            break; // not a stack any more
        void* handlerData = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, m->base, ctx.Rip, &fn, &ctx, &handlerData, &establisher, nullptr);
    }
}

bool CollectThreadFrames(const std::vector<StackModule>& modules, DWORD tid, StackFrames* out)
{
    out->count = 0;
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h)
        return false;
    bool got = false;
    if (SuspendThread(h) != static_cast<DWORD>(-1))
    {
        CONTEXT c{};
        c.ContextFlags = CONTEXT_FULL;
        got = GetThreadContext(h, &c) != 0;
        if (got)
            UnwindFrames(modules, c, out);
        ResumeThread(h);
    }
    CloseHandle(h);
    return got;
}

void PrintFrames(FILE* f, const std::vector<StackModule>& modules, const StackFrames& frames)
{
    for (int i = 0; i < frames.count; i++)
    {
        const StackModule* m = StackModuleAt(modules, frames.rip[i]);
        fprintf(f, "  %s+0x%llx\n", m ? m->name : "?", static_cast<unsigned long long>(frames.rip[i] - (m ? m->base : 0)));
    }
}

void PrintUnwound(FILE* f, const CONTEXT& ctx)
{
    const std::vector<StackModule> modules = CollectStackModules();
    StackFrames frames{};
    UnwindFrames(modules, ctx, &frames);
    PrintFrames(f, modules, frames);
}

// The crash minidump (GetMainViewport.patch): written once by the unhandled-exception filter, through dbghelp's
// MiniDumpWriteDump (Bin64\dbghelp.dll, CryMT's loader, forwards it to the system's), with the modules' data, the
// memory the stacks point at, threads and handles; crymt_dump.txt says whether it worked. Then the filter before ours.
void WriteDumpStatus(const char* text)
{
    if (g_dumpStatusPath.empty())
        return;
    HANDLE file = CreateFileW(g_dumpStatusPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    WriteFile(file, text, static_cast<DWORD>(strlen(text)), &written, nullptr);
    CloseHandle(file);
}

bool WriteCrashDump(EXCEPTION_POINTERS* info)
{
    if (!info || g_dumpPath.empty())
    {
        WriteDumpStatus("MiniDumpWriteDump unavailable: no exception context or output path\n");
        return false;
    }
    HANDLE file = CreateFileW(g_dumpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        WriteDumpStatus("MiniDumpWriteDump failed: could not create dump file\n");
        return false;
    }
    HMODULE dbghelp = GetModuleHandleW(L"dbghelp.dll");
    if (!dbghelp)
        dbghelp = LoadLibraryW(L"dbghelp.dll");
    using WriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, const MINIDUMP_EXCEPTION_INFORMATION*,
                                      const MINIDUMP_USER_STREAM_INFORMATION*, const MINIDUMP_CALLBACK_INFORMATION*);
    const auto writeDump = dbghelp ? reinterpret_cast<WriteDumpFn>(GetProcAddress(dbghelp, "MiniDumpWriteDump")) : nullptr;
    if (!writeDump)
    {
        CloseHandle(file);
        DeleteFileW(g_dumpPath.c_str());
        WriteDumpStatus("MiniDumpWriteDump failed: DbgHelp export is unavailable\n");
        return false;
    }
    MINIDUMP_EXCEPTION_INFORMATION exception{};
    exception.ThreadId = GetCurrentThreadId();
    exception.ExceptionPointers = info;
    exception.ClientPointers = FALSE;
    const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(MiniDumpWithDataSegs | MiniDumpWithHandleData | MiniDumpWithUnloadedModules |
                                                          MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo |
                                                          MiniDumpWithFullMemoryInfo);
    const BOOL ok = writeDump(GetCurrentProcess(), GetCurrentProcessId(), file, type, &exception, nullptr, nullptr);
    if (ok)
        FlushFileBuffers(file);
    CloseHandle(file);
    if (!ok)
    {
        DeleteFileW(g_dumpPath.c_str());
        WriteDumpStatus("MiniDumpWriteDump failed while writing the dump\n");
        return false;
    }
    WriteDumpStatus("MiniDumpWriteDump succeeded\n");
    return true;
}

LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* info)
{
    if (InterlockedCompareExchange(&g_dumpWriting, 1, 0) == 0)
        WriteCrashDump(info);
    // How many times this thread is inside CryMT's filter now: the n-th entry calls the n-th foreign filter.
    static thread_local int depth = 0;
    const int index = depth;
    if (index >= g_foreignFilterCount.load(std::memory_order_acquire))
        return EXCEPTION_CONTINUE_SEARCH;
    const LPTOP_LEVEL_EXCEPTION_FILTER next = g_foreignFilters[index].load(std::memory_order_acquire);
    if (!next || next == OnUnhandledException)
        return EXCEPTION_CONTINUE_SEARCH;
    depth = index + 1;
    const LONG result = next(info);
    depth = index;
    return result;
}

void EnsureUnhandledExceptionFilter()
{
    static std::mutex lock;
    std::lock_guard<std::mutex> guard(lock);
    const LPTOP_LEVEL_EXCEPTION_FILTER previous = SetUnhandledExceptionFilter(OnUnhandledException);
    if (!previous || previous == OnUnhandledException)
        return;
    // Newest first: a filter already known moves to the front; a new one goes in front (when full, the one before the last
    // drops out, the first-install one stays).
    int count = g_foreignFilterCount.load(std::memory_order_relaxed);
    int at = 0;
    while (at < count && g_foreignFilters[at].load(std::memory_order_relaxed) != previous)
        at++;
    const bool known = at < count;
    if (known && at == 0)
        return;
    const int last = known ? at : (count < kMaxForeignFilters ? count : kMaxForeignFilters - 2);
    for (int i = last; i > 0; i--)
        g_foreignFilters[i].store(g_foreignFilters[i - 1].load(std::memory_order_relaxed), std::memory_order_release);
    g_foreignFilters[0].store(previous, std::memory_order_release);
    if (!known && count < kMaxForeignFilters)
        g_foreignFilterCount.store(count + 1, std::memory_order_release);
}

// Where the vectored handler looks at an exception at all: the engine's code (the game's Cry*.dll and their CRT
// MSVCR80 / MSVCP80), CryMT and the executable, recorded as they load (OnDll, CryMT's start) - never by asking the loader
// inside the handler. A first-chance exception anywhere else (ntdll, system DLLs, a shell extension in a file dialog, an
// overlay) is usually handled where it happens and may come while its thread holds the loader's lock: Sandbox X's
// Save As froze for good (2026-11-19) when OldNewExplorer64 faulted inside LoadResource and the handler wrote a minidump
// there (dbgcore suspended the other threads, then waited for the loader lock this thread held).
struct CodeRange
{
    std::atomic<uintptr_t> begin{0}, end{0};
};
CodeRange g_codeRanges[64];
std::atomic<int> g_codeRangeCount{0};
std::mutex g_codeRangeLock;

void AddCodeRange(uintptr_t base, size_t size)
{
    if (!base || !size)
        return;
    std::lock_guard<std::mutex> guard(g_codeRangeLock);
    const int n = g_codeRangeCount.load(std::memory_order_relaxed);
    for (int i = 0; i < n; i++)
        if (g_codeRanges[i].begin.load(std::memory_order_relaxed) == base)
            return;
    if (n >= 64)
        return;
    g_codeRanges[n].begin.store(base, std::memory_order_relaxed);
    g_codeRanges[n].end.store(base + size, std::memory_order_relaxed);
    g_codeRangeCount.store(n + 1, std::memory_order_release);
}

// A module's image size from its header (CryMT's start: the modules loaded before it).
void AddModuleCodeRange(HMODULE module)
{
    if (!module)
        return;
    const auto base = reinterpret_cast<uintptr_t>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    AddCodeRange(base, nt->OptionalHeader.SizeOfImage);
}

bool InEngineCode(const void* address)
{
    const auto a = reinterpret_cast<uintptr_t>(address);
    const int n = g_codeRangeCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++)
        if (a >= g_codeRanges[i].begin.load(std::memory_order_relaxed) && a < g_codeRanges[i].end.load(std::memory_order_relaxed))
            return true;
    return false;
}

// Logs the thread and unwound stack of the first faults, then lets the normal handlers run.
LONG CALLBACK OnException(EXCEPTION_POINTERS* info)
{
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    // c1-launcher raises 0xE0C1C100..103 for abort, pure call, invalid parameter and engine errors (CryFatalError, the
    // message in ExceptionInformation[0]); the engine often ends before Game.log has it, so it is kept here.
    const bool launcher = (code & 0xFFFFFFFC) == 0xE0C1C100;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_ILLEGAL_INSTRUCTION && !launcher)
        return EXCEPTION_CONTINUE_SEARCH;
    // Not the engine's code (the launcher's codes come through KERNELBASE's RaiseException): left alone, first chance.
    if (!launcher && !InEngineCode(info->ExceptionRecord->ExceptionAddress))
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_faults) > 3)
        return EXCEPTION_CONTINUE_SEARCH;
    // The editor catches its crashes itself (the 2026-11-14 20:55 crash: the fault logged here, no minidump from the
    // unhandled-exception filter): there the first access violation on main or the render thread writes it (once).
    if (g_editor && code == EXCEPTION_ACCESS_VIOLATION && (GetCurrentThreadId() == g_mainThread || GetCurrentThreadId() == g_rtTid) &&
        InterlockedCompareExchange(&g_dumpWriting, 1, 0) == 0)
        WriteCrashDump(info);
    FILE* f = nullptr;
    if (fopen_s(&f, g_faultPath.c_str(), "a") != 0 || !f)
        return EXCEPTION_CONTINUE_SEARCH;
    const DWORD tid = GetCurrentThreadId();
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(f, "%04u-%02u-%02u %02u:%02u:%02u build %s %s\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
            __DATE__, __TIME__);
    fprintf(f, "fault 0x%lx at %p thread=%lu (%s) frame=%llu read=%llu write=%llu async=%d\n", code,
            info->ExceptionRecord->ExceptionAddress, tid,
            tid == g_mainThread ? "main" : tid == g_rtTid ? "render" : "other", static_cast<unsigned long long>(g_frame),
            static_cast<unsigned long long>(g_read.load()), static_cast<unsigned long long>(g_write.load()), g_async ? 1 : 0);
    if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2)
        fprintf(f, "  %s address %llx\n", info->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[1]));
    if (code == 0xE0C1C103 && info->ExceptionRecord->NumberParameters >= 1 && info->ExceptionRecord->ExceptionInformation[0])
        fprintf(f, "  engine error: %.400s\n", reinterpret_cast<const char*>(info->ExceptionRecord->ExceptionInformation[0]));
    const CONTEXT& c = *info->ContextRecord;
    fprintf(f, "  rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx\n  r8=%llx r9=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",
            c.Rax, c.Rbx, c.Rcx, c.Rdx, c.Rsi, c.Rdi, c.R8, c.R9, c.R12, c.R13, c.R14, c.R15);
    // fleet's render-thread crash (2026-11-14, frame 1272 every run with the engine cube): FUN_381118F0 walks a render
    // object's shadow frustums (r11 = [rsp + 0x50], its +0xE8 list = r14: data, count) and one is null.
    if (c.Rip == 0x38111E37)
    {
        const auto* list = reinterpret_cast<const uint8_t*>(c.R14);
        const auto* object = *reinterpret_cast<const uint8_t* const*>(c.Rsp + 0x50);
        const auto* data = list ? *reinterpret_cast<const uint64_t* const*>(list) : nullptr;
        const int count = list ? *reinterpret_cast<const int*>(list + 8) : -1;
        fprintf(f, "  shadow frustum list %p (data %p, count %d, capacity %d) of render object %p (flags %x, +0xE8 %p), rbp %llx, cube rendering %d, "
                   "cube faces %llu, lists put back %llu\n    items:",
                static_cast<const void*>(list), static_cast<const void*>(data), count, list ? *reinterpret_cast<const int*>(list + 12) : -1,
                static_cast<const void*>(object), object ? *reinterpret_cast<const uint32_t*>(object + 0x10) : 0,
                object ? *reinterpret_cast<void* const*>(object + 0xE8) : nullptr, static_cast<unsigned long long>(c.Rbp), g_cubeRendering ? 1 : 0,
                static_cast<unsigned long long>(g_envCubeFaces), static_cast<unsigned long long>(g_cubeShadowListsKept));
        for (int i = 0; data && i < count && i < 24; i++)
            fprintf(f, " %llx", static_cast<unsigned long long>(data[i]));
        fprintf(f, "\n");
    }
    // The camera-index crash (the frustum test at 0x30019FF0 given a light's camera, rcx = the 3D engine's light cameras
    // + 0x218 x the light's +0x200, 0x30102440): the cameras' and lights' arrays now, the camera's index, the cube's state.
    if (c.Rip >= 0x30019FF0 && c.Rip < 0x3001A100)
    {
        const EngineLightState s = ReadEngineLights();
        const int64_t off = s.cams ? static_cast<int64_t>(c.Rcx - s.cams) : 0;
        fprintf(f, "  light camera test: cameras %llx %d/%d, this camera's index %lld (offset %% 0x218 = %lld), lights %llx %d/%d (+%d, %d), "
                   "cube rendering %d, cube faces %llu, cube changed lights %llu / cameras %llu, camera indices put back %llu, projectors %llu\n",
                static_cast<unsigned long long>(s.cams), s.camCount, s.camCapacity, static_cast<long long>(off / 0x218),
                static_cast<long long>(off % 0x218), static_cast<unsigned long long>(s.list), s.count, s.capacity, s.added, s.total,
                g_cubeRendering ? 1 : 0, static_cast<unsigned long long>(g_envCubeFaces), static_cast<unsigned long long>(g_cubeLightsCounted),
                static_cast<unsigned long long>(g_cubeCamsMoved), static_cast<unsigned long long>(g_cubeCamIndicesRestored),
                static_cast<unsigned long long>(g_cubeProjectorsSeen));
    }
    PrintUnwound(f, *info->ContextRecord);
    if (tid == g_rtTid && g_mainThread)
    {
        const std::vector<StackModule> modules = CollectStackModules();
        StackFrames frames{};
        if (CollectThreadFrames(modules, g_mainThread, &frames))
        {
            fprintf(f, "main thread at the same moment:\n");
            PrintFrames(f, modules, frames);
            fprintf(f, "main's last syncs (oldest first: reason/frame/shadow prep done):");
            for (uint32_t k = g_mainSyncCount > 16 ? g_mainSyncCount - 16 : 0; k < g_mainSyncCount; k++)
                fprintf(f, " %d/%u/%d", g_mainSyncs[k % 16].reason, g_mainSyncs[k % 16].frame, g_mainSyncs[k % 16].shadowDone ? 1 : 0);
            fprintf(f, "\n");
        }
    }
    fclose(f);
    return EXCEPTION_CONTINUE_SEARCH;
}

// Watchdog: when the frame counter stays still for 10 s after the game has rendered, the stacks of main and
// the render thread go to logs\mt\crymt_hang.txt, once per stall.
void DumpThreadStack(FILE* f, const std::vector<StackModule>& modules, DWORD tid, const char* name)
{
    StackFrames frames{};
    if (!CollectThreadFrames(modules, tid, &frames))
        return;
    fprintf(f, "%s thread %lu:\n", name, tid);
    PrintFrames(f, modules, frames);
}

// Whether the main thread still takes its window messages (IsHungAppWindow: not for 5 s): an editor without frames is no
// hang then. Idling in GetMessage, a modal dialog (a friend's editor report of 2026-11-15), or looping without drawing a
// viewport (2026-11-21 .. 24: 20 of Sandbox X's 37 "stalls" had main in our frame limiter, the render queue empty).
// Main pumps no messages while it waits for the render thread, so a real hang is still written.
bool MainTakesMessages()
{
    HWND window = nullptr;
    EnumThreadWindows(g_mainThread, [](HWND w, LPARAM out) -> BOOL {
        if (!IsWindowVisible(w))
            return TRUE;
        *reinterpret_cast<HWND*>(out) = w;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&window));
    return window && !IsHungAppWindow(window);
}

DWORD WINAPI WatchdogMain(void*)
{
    uint64_t last = 0;
    int still = 0;
    int dumped = 0; // this stall: 1 noted (the editor takes messages), 2 all stacks written
    for (;;)
    {
        Sleep(1000);
        const uint64_t now = g_frame;
        still = now == last && now > 100 ? still + 1 : 0;
        dumped = still > 0 ? dumped : 0;
        last = now;
        if (still < 10 || dumped == 2)
            continue;
        // An editor that takes its messages but draws no frames: no hang while it is in the background; in the foreground
        // a short note once (2026-11-25: a stopped picture at a game mode start left no trace).
        const bool idle = g_editor && MainTakesMessages();
        if (idle)
        {
            DWORD foreground = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
            if (dumped || foreground != GetCurrentProcessId())
                continue;
        }
        dumped = idle ? 1 : 2;
        FILE* f = nullptr;
        if (fopen_s(&f, g_hangPath.c_str(), "a") != 0 || !f)
            continue;
        SYSTEMTIME st;
        GetLocalTime(&st);
        fprintf(f, "%02u:%02u:%02u %s at frame %llu read=%llu write=%llu async=%d fill window=%d build %s %s\n", st.wHour, st.wMinute,
                st.wSecond, idle ? "no frames (the editor takes messages, in the foreground)" : "stall", static_cast<unsigned long long>(now), static_cast<unsigned long long>(g_read.load()),
                static_cast<unsigned long long>(g_write.load()), g_async ? 1 : 0, g_fillWindow ? 1 : 0, __DATE__, __TIME__);
        const std::vector<StackModule> modules = CollectStackModules();
        DumpThreadStack(f, modules, g_mainThread, "main");
        DumpThreadStack(f, modules, g_rtTid, "render");
        // Every other thread of the game too (a stall in CryPhysics' spin locks on 2026-11-11 had a third party: the
        // physics thread shares the "not main" caller slot with the render thread).
        if (HANDLE snap = idle ? INVALID_HANDLE_VALUE : CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); snap != INVALID_HANDLE_VALUE)
        {
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            const DWORD self = GetCurrentThreadId();
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                if (te.th32OwnerProcessID == GetCurrentProcessId() && te.th32ThreadID != self && te.th32ThreadID != g_mainThread &&
                    te.th32ThreadID != g_rtTid)
                    DumpThreadStack(f, modules, te.th32ThreadID, "other");
            CloseHandle(snap);
        }
        fclose(f);
    }
}

} // namespace
