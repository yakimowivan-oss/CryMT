// CryMT engine layer: frame pacing, PBR texture registration, RT pose capture and level/PreThunk hooks (included by CryMT.cpp).

// Frame limiter (CRYMT_FPSLIMIT=<fps> or "auto"; the launcher's "Ограничение FPS"). It holds the main thread at the
// start of its frame, before the engine's timer reads the time: the frame's input, game update and time step then
// follow the cap (a limiter at Present would let input age a frame in the queue; the game's own dt here is the capped
// one, so the simulation stays even). Nothing of the engine's is changed (no cvar the multiplayer server could see or
// refuse). Absolute deadlines on QPC (no drift): a high-resolution waitable timer for the bulk, a spin for the last
// 0.3 ms; a frame late by more than a frame re-bases the schedule (no burst to catch up). "auto": for a variable
// refresh display, a little under its refresh (refresh - refresh^2 / 3600: 60 -> 59, 144 -> 138, 240 -> 224), taken
// from the monitor the game's window is on at the first paced frame.
double g_fpsLimit;    // frames a second, 0 off
bool g_fpsLimitAuto;  // "auto": from the monitor's refresh
void PaceFrame()
{
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    static int64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    static int64_t next;
    if (g_fpsLimitAuto)
    {
        g_fpsLimitAuto = false;
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        HMONITOR mon = MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
        const bool known = GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1;
        const double hz = known ? static_cast<double>(dm.dmDisplayFrequency) : 60.0;
        g_fpsLimit = hz - hz * hz / 3600.0;
        FocusLog("frame limiter: auto, the display at %.0f Hz -> %.1f FPS", hz, g_fpsLimit);
    }
    if (!(g_fpsLimit > 0))
        return;
    const int64_t interval = static_cast<int64_t>(static_cast<double>(freq) / g_fpsLimit);
    int64_t now = Now();
    if (next > now)
    {
        const int64_t spin = freq * 3 / 10000; // 0.3 ms
        if (timer && next - now > spin)
        {
            LARGE_INTEGER due;
            due.QuadPart = -((next - now - spin) * 10000000 / freq); // relative, 100 ns units
            if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0))
                WaitForSingleObject(timer, INFINITE);
        }
        while ((now = Now()) < next)
            YieldProcessor();
    }
    next = next == 0 || now - next > interval ? now + interval : next + interval;
}

// The .pbr companions (Pbr.cpp): albedo maps already loaded by the renderer are looked up on the main thread
// (CTexture::ForName's lookup without its create-and-load path), while ALL disk I/O (.pbr scan and DDS reads) runs on
// low-priority background workers with bounded memory backpressure. The main thread only creates D3D12 Texture2D+SRV
// objects and binds them within a strict per-frame time/upload budget so loading thousands of PBR textures never stalls
// the editor or triggers hang watchdogs.
ID3D10ShaderResourceView* Dx12PbrCreateConstRA(float rough, float ao);
bool Dx12PbrRegister(ID3D10Resource* diffuse, ID3D10ShaderResourceView* view, uint8_t shaderKind, float stockBrightness);
bool Dx12PbrRegisterHq(ID3D10Resource* baseTex, ID3D10ShaderResourceView* hqView);
bool Dx12PbrRegisterEmissive(ID3D10Resource* diffuse, ID3D10ShaderResourceView* emisTex, const float color[3], float intensity, bool hasMap, float stockBrightness);
void Dx12PbrStats(uint64_t* binds, int* materials);
namespace
{
const uint8_t* EngineEnv(); // below: gEnv where its module is at its own base

using PbrRegKey = std::pair<std::string, uint8_t>; // (PbrTextureKey(albedo), shaderKind)

struct PbrRegistration
{
    uintptr_t texture = 0;                        // the CTexture (one reference held for the run)
    ID3D10Resource* deviceTexture = nullptr;      // what was registered
    ID3D10ShaderResourceView* view = nullptr;     // the _ra.dds view currently registered on deviceTexture
    ID3D10ShaderResourceView* emisView = nullptr; // _emis.dds (sRGB) view currently registered, or null for scalar
    float emisColor[3] = {};
    float emisIntensity = 0.0f;
    float stockBrightness = 0.5f;
    bool emisHasMap = false;
    bool raRegistered = false;
    bool emisRegistered = false;
    uint8_t shaderKind = 0; // 0=Illum, 1=HumanSkin, 2=Glass
    bool isSkin = false;
    bool hqAlbedoDone = false;
    bool hqSpecDone = false;
    bool inBindQueue = false;
    int lastSerial = -1;
    int logs = 0;
    uint64_t retryAt = 0; // a failed registration is tried again from this tick frame
};

struct PbrIoKey
{
    std::string gamePath;
    bool srgb = false;

    bool operator<(const PbrIoKey& o) const
    {
        if (srgb != o.srgb)
            return srgb < o.srgb;
        return gamePath < o.gamePath;
    }
    bool operator==(const PbrIoKey& o) const
    {
        return srgb == o.srgb && gamePath == o.gamePath;
    }
};

struct PbrIoJob
{
    PbrIoKey key;
    uint64_t knownStamp = 0;
    uint64_t generation = 0;
    int serial = 0;
};

struct PbrIoResult
{
    PbrIoKey key;
    uint64_t generation = 0;
    int serial = 0;
    std::wstring resolvedPath;
    uint64_t stamp = 0;
    bool ok = false;
    bool unchanged = false;
    PbrDdsData data;
};

struct PbrAssetEntry
{
    std::wstring resolvedPath;
    uint64_t stamp = 0;
    ID3D10ShaderResourceView* view = nullptr;
    int checkedSerial = -1;
    bool failed = false;
    bool notFound = false;
};

constexpr size_t kMaxPbrIoReadyBytes = 48u << 20;     // backpressure cap for decoded DDS bytes waiting for main
constexpr double kPbrTickBudgetMs = 4.0;               // main-thread wall-clock budget per frame
constexpr size_t kPbrTickMaxUploadBytes = 24u << 20;   // < 1/5 of g_initRing (128 MB) to avoid WaitFence on main

struct PbrIoState
{
    SRWLOCK lock = SRWLOCK_INIT;
    CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
    std::deque<PbrIoJob> pending;
    std::set<PbrIoKey> inflight;
    std::deque<PbrIoResult> ready;
    size_t readyBytes = 0;
    size_t activeWorkers = 0;
    uint64_t generation = 1;
    bool workersStarted = false;
};

PbrIoState& PbrIo()
{
    // Heap-allocated so process exit / DLL_PROCESS_DETACH never destroys locks while workers are alive.
    static PbrIoState* s = new PbrIoState();
    return *s;
}

// Main-thread-only PBR registration state.
std::map<PbrRegKey, PbrRegistration> g_pbrRegs; // only textures found loaded (LoadedTextureByName != 0)
std::vector<PbrRegKey> g_pbrLoadedKeys;         // flat list of keys in g_pbrRegs for O(1) round-robin checks
std::map<std::tuple<std::wstring, uint64_t, bool>, ID3D10ShaderResourceView*> g_pbrViewByKey; // (path, mtime, srgb)
std::map<int, ID3D10ShaderResourceView*> g_pbrConstRaViews; // constant roughness -> 4x4 RGBA8 view
std::map<PbrIoKey, PbrAssetEntry> g_pbrAssets;
std::set<PbrIoKey> g_pbrPendingIo; // main-thread dedup: kept until DrainPbrIoReady processes the result
std::map<PbrIoKey, std::vector<PbrRegKey>> g_pbrWaiters;
std::deque<PbrRegKey> g_pbrReadyBindQueue;
uint64_t g_pbrBatchLoaded = 0, g_pbrBatchUnchanged = 0, g_pbrBatchFailed = 0;
bool g_pbrBatchActive = false;
int g_pbrDoneSerial = -1;
size_t g_pbrCursor = 0;
size_t g_pbrWholePassCursor = 0;
size_t g_pbrLoadedCursor = 0;
bool g_pbrInWholePass = false;

uint64_t FileWriteTicks(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
        return 0;
    return (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
}

DWORD WINAPI PbrIoWorkerMain(void*)
{
    PbrIoState& io = PbrIo();
    for (;;)
    {
        PbrIoJob job;
        AcquireSRWLockExclusive(&io.lock);
        while (io.pending.empty() || io.readyBytes >= kMaxPbrIoReadyBytes)
            SleepConditionVariableSRW(&io.cv, &io.lock, INFINITE, 0);
        job = std::move(io.pending.front());
        io.pending.pop_front();
        io.activeWorkers++;
        ReleaseSRWLockExclusive(&io.lock);

        PbrIoResult res;
        res.key = job.key;
        res.generation = job.generation;
        res.serial = job.serial;
        res.resolvedPath = PbrFilePath(job.key.gamePath);
        if (!res.resolvedPath.empty())
        {
            res.stamp = FileWriteTicks(res.resolvedPath);
            if (res.stamp != 0 && job.knownStamp != 0 && res.stamp == job.knownStamp)
            {
                res.ok = true;
                res.unchanged = true;
            }
            else
            {
                res.ok = Dx12PbrReadDdsFile(res.resolvedPath.c_str(), job.key.srgb, res.data);
            }
        }

        AcquireSRWLockExclusive(&io.lock);
        if (job.generation == io.generation)
        {
            io.readyBytes += res.data.bytes.size();
            io.ready.push_back(std::move(res));
            io.inflight.erase(job.key);
        }
        io.activeWorkers--;
        ReleaseSRWLockExclusive(&io.lock);
    }
}

void EnsurePbrIoWorkers()
{
    PbrIoState& io = PbrIo();
    AcquireSRWLockExclusive(&io.lock);
    if (!io.workersStarted)
    {
        io.workersStarted = true;
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        const int nWorkers = si.dwNumberOfProcessors <= 4 ? 1 : 2;
        for (int i = 0; i < nWorkers; i++)
        {
            if (HANDLE h = CreateThread(nullptr, 256 * 1024, PbrIoWorkerMain, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr))
                SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
        }
    }
    ReleaseSRWLockExclusive(&io.lock);
}

bool EnqueuePbrIoJob(const PbrIoKey& key, uint64_t knownStamp, int serial)
{
    EnsurePbrIoWorkers();
    PbrIoState& io = PbrIo();
    bool queued = false;
    AcquireSRWLockExclusive(&io.lock);
    if (io.inflight.find(key) == io.inflight.end())
    {
        io.inflight.insert(key);
        io.pending.push_back({key, knownStamp, io.generation, serial});
        queued = true;
    }
    ReleaseSRWLockExclusive(&io.lock);
    if (queued)
        WakeConditionVariable(&io.cv);
    return queued;
}

bool PbrIoBusy()
{
    PbrIoState& io = PbrIo();
    AcquireSRWLockShared(&io.lock);
    const bool busy = !io.pending.empty() || !io.ready.empty() || io.activeWorkers > 0;
    ReleaseSRWLockShared(&io.lock);
    return busy;
}

void QueuePbrBind(const PbrRegKey& regKey, PbrRegistration& reg)
{
    if (!reg.inBindQueue)
    {
        reg.inBindQueue = true;
        g_pbrReadyBindQueue.push_back(regKey);
    }
}

void AddPbrWaiter(const PbrIoKey& ioKey, const PbrRegKey& regKey)
{
    auto& waiters = g_pbrWaiters[ioKey];
    for (const auto& existing : waiters)
        if (existing == regKey)
            return;
    waiters.push_back(regKey);
}

// Requests a DDS asset without blocking. Returns true if the asset state is already resolved for `serial`
// (either a valid cached view is ready or loading failed / file was not found).
bool RequestPbrAsset(const std::string& gamePath, bool srgb, int serial, const PbrRegKey& regKey, PbrAssetEntry*& outEntry)
{
    const PbrIoKey ioKey{gamePath, srgb};
    PbrAssetEntry& asset = g_pbrAssets[ioKey];
    outEntry = &asset;
    if (asset.checkedSerial == serial)
        return true;
    // If we already have a cached view from an earlier scan, register as a waiter for the stamp re-check
    // and enqueue an async stamp check (0 bytes ReadFile when unchanged).
    // Main-thread g_pbrPendingIo prevents re-reading the same DDS while its result is still queued in io.ready.
    AddPbrWaiter(ioKey, regKey);
    if (g_pbrPendingIo.insert(ioKey).second)
        EnqueuePbrIoJob(ioKey, asset.view ? asset.stamp : 0, serial);
    return false;
}

// The engine's texture of this name only when something has loaded it already: CTexture::ForName's own lookup (0x3813E590,
// reached by EF_LoadTexture 0x380FD5B0) without its create-and-load path. EF_LoadTexture used to be called here for every
// .pbr material, which LOADED the albedo of every import in the mod (on miami 950 of nuketown's, 1.2 GB) into any level.
// GenName 0x3813E000 (hidden CCryName return, name, flags, amount1, amount2) makes the resource name: the path plus "(%x)"
// of flags & 0xF3000603 (flags 0 as the old call; the amounts only while the int at 0x382E9AD4 is set), .tif read as .dds
// as EF_LoadTexture does. CBaseResource::GetResource 0x380EFA20 (class name, name, bAddRef false) looks among the
// "CTexture" resources (0x382E7548, the class's CCryName) and returns the base at CTexture + 8. A found texture gets one
// reference (CTexture slot 0 AddRef, as ForName does): its device texture stays valid while registered. The temporary
// name is let go as ForName does: its count at -0xC, at zero the name table's (0x382D2640) slot 2.
uintptr_t LoadedTextureByName(const char* name)
{
    char path[520];
    if (strlen(name) >= sizeof(path) - 4)
        return 0;
    strcpy_s(path, name);
    if (char* dot = strrchr(path, '.'); dot && _stricmp(dot, ".tif") == 0)
        strcpy_s(dot, path + sizeof(path) - dot, ".dds");
    if (!*reinterpret_cast<char* const*>(0x382E7548))
        return 0;
    using GenNameFn = void*(__fastcall*)(char**, const char*, uint32_t, float, float);
    using GetResourceFn = uintptr_t(__fastcall*)(const void*, char* const*, bool);
    char* resName = nullptr;
    reinterpret_cast<GenNameFn>(0x3813E000)(&resName, path, 0, -1.0f, -1.0f);
    const uintptr_t base = resName ? reinterpret_cast<GetResourceFn>(0x380EFA20)(reinterpret_cast<const void*>(0x382E7548), &resName, false) : 0;
    if (resName)
    {
        int* count = reinterpret_cast<int*>(resName - 0xC);
        if (--*count <= 0)
            if (void* table = *reinterpret_cast<void* const*>(0x382D2640))
                (*reinterpret_cast<void(__fastcall* const* const*)(void*, void*)>(table))[2](table, count);
    }
    g_pbrLookups++;
    if (!base)
        return 0;
    const uintptr_t texture = base - 8;
    (*reinterpret_cast<void(__fastcall* const* const*)(uintptr_t)>(texture))[0](texture); // AddRef
    g_pbrFound++;
    return texture;
}

double PbrElapsedMs(int64_t t0)
{
    return static_cast<double>(Now() - t0) * g_qpcToMs;
}

// Binds ready PBR views (or queues missing DDS files for background I/O). Never performs disk I/O on the main thread.
void TryBindPbrMaterial(const PbrMaterial& m, const PbrRegKey& regKey, PbrRegistration& reg, int serial, uint64_t frames)
{
    auto* device = *reinterpret_cast<ID3D10Resource* const*>(reg.texture + 0x28);
    if (!device || frames < reg.retryAt)
        return;
    const bool wantRa = PbrHasSurface(m);
    const bool wantEmis = PbrHasEmissive(m);
    const bool devChanged = device != reg.deviceTexture;
    const bool sbChanged = m.stockBrightness != reg.stockBrightness;
    const bool serialChanged = serial != reg.lastSerial;
    const bool checkRa = wantRa && (devChanged || !reg.raRegistered || serialChanged || sbChanged);
    const bool checkEmis = wantEmis && (devChanged || !reg.emisRegistered || serialChanged || sbChanged ||
                                        reg.emisIntensity != m.intensity ||
                                        memcmp(reg.emisColor, m.emissive, sizeof(reg.emisColor)) != 0 ||
                                        reg.emisHasMap != (!m.emissiveMap.empty()));
    const bool checkHqAlbedo = (!reg.hqAlbedoDone || devChanged || serialChanged) && !m.hqAlbedo.empty();
    const bool checkHqSpec = (!reg.hqSpecDone || devChanged || serialChanged) && !m.hqSpecular.empty() && !m.f0Map.empty();
    if (!checkRa && !checkEmis && !checkHqAlbedo && !checkHqSpec)
        return;

    bool anyFailed = false;
    bool pendingAny = false;

    if (checkRa)
    {
        ID3D10ShaderResourceView* view = nullptr;
        bool raReady = true;
        bool raNotFound = false;
        if (PbrHasRA(m))
        {
            const std::string& raPath = m.roughnessMap.empty() ? m.aoMap : m.roughnessMap;
            PbrAssetEntry* asset = nullptr;
            if (!RequestPbrAsset(raPath, false, serial, regKey, asset))
            {
                raReady = false;
                pendingAny = true;
            }
            else
            {
                view = asset->view;
                raNotFound = asset->notFound;
            }
        }
        else if (m.roughness >= 0.0f)
        {
            const int rKey = std::min(std::max(static_cast<int>(lroundf(m.roughness * 255.0f)), 0), 255);
            ID3D10ShaderResourceView*& cached = g_pbrConstRaViews[rKey];
            if (!cached)
                cached = Dx12PbrCreateConstRA(m.roughness, 1.0f);
            view = cached;
        }
        if (raReady)
        {
            if (!devChanged && !sbChanged && view && view == reg.view && reg.raRegistered)
            {
                // unchanged _ra.dds on the same device texture
            }
            else
            {
                const bool ok = view && Dx12PbrRegister(device, view, m.shaderKind, m.stockBrightness);
                if (ok)
                {
                    if (!reg.raRegistered || devChanged)
                        g_pbrRegistered++;
                    reg.view = view;
                    reg.raRegistered = true;
                }
                else
                    anyFailed = true;
                if ((!ok && reg.logs < 3) || (ok && (g_pbrRegistered <= 20 || (m.isGlass && g_pbrRegistered <= 200))))
                {
                    reg.logs++;
                    FocusLog("frame %llu: pbr%s %s: %s (texture %p, device %p, view %p)", static_cast<unsigned long long>(g_frame),
                             m.shaderKind == 1 ? " [skin]" : (m.shaderKind == 2 ? " [glass]" : ""), m.albedo.c_str(),
                             ok ? "registered" : raNotFound ? "its _ra.dds not found" : view ? "the device texture is not the back end's" : "_ra.dds not loaded",
                             reinterpret_cast<void*>(reg.texture), static_cast<void*>(device), static_cast<void*>(view));
                }
            }
        }
    }

    if (checkEmis)
    {
        const bool hasMap = !m.emissiveMap.empty();
        ID3D10ShaderResourceView* emisView = nullptr;
        bool emisReady = true;
        bool emisNotFound = false;
        bool mapOk = true;
        if (hasMap)
        {
            PbrAssetEntry* asset = nullptr;
            if (!RequestPbrAsset(m.emissiveMap, true, serial, regKey, asset))
            {
                emisReady = false;
                pendingAny = true;
            }
            else
            {
                emisView = asset->view;
                emisNotFound = asset->notFound;
                mapOk = emisView != nullptr;
            }
        }
        if (emisReady)
        {
            if (!devChanged && !sbChanged && reg.emisRegistered && reg.emisView == emisView && reg.emisHasMap == hasMap &&
                reg.emisIntensity == m.intensity && memcmp(reg.emisColor, m.emissive, sizeof(reg.emisColor)) == 0)
            {
                // unchanged emissive on the same device texture
            }
            else
            {
                const bool ok = mapOk && Dx12PbrRegisterEmissive(device, emisView, m.emissive, m.intensity, hasMap, m.stockBrightness);
                if (ok)
                {
                    if (!reg.emisRegistered || devChanged)
                        g_pbrEmisRegistered++;
                    reg.emisView = emisView;
                    memcpy(reg.emisColor, m.emissive, sizeof(reg.emisColor));
                    reg.emisIntensity = m.intensity;
                    reg.emisHasMap = hasMap;
                    reg.emisRegistered = true;
                }
                else
                    anyFailed = true;
                if ((!ok && reg.logs < 3) || (ok && g_pbrEmisRegistered <= 20))
                {
                    reg.logs++;
                    FocusLog("frame %llu: pbr emissive %s: %s (hasMap %d, nits %.1f, device %p, view %p)",
                             static_cast<unsigned long long>(g_frame), m.albedo.c_str(),
                             ok ? "registered"
                                : (hasMap && emisNotFound) ? "_emis.dds not found"
                                : (hasMap && !emisView) ? "_emis.dds not loaded"
                                : "the device texture is not the back end's",
                             hasMap ? 1 : 0, m.intensity, static_cast<void*>(device), static_cast<void*>(emisView));
                }
            }
        }
    }

    if (checkHqAlbedo)
    {
        PbrAssetEntry* asset = nullptr;
        if (!RequestPbrAsset(m.hqAlbedo, true, serial, regKey, asset))
            pendingAny = true;
        else
        {
            reg.hqAlbedoDone = true;
            if (asset->view)
                Dx12PbrRegisterHq(device, asset->view);
        }
    }

    if (checkHqSpec)
    {
        PbrAssetEntry* asset = nullptr;
        if (!RequestPbrAsset(m.hqSpecular, true, serial, regKey, asset))
            pendingAny = true;
        else
        {
            reg.hqSpecDone = true;
            if (asset->view)
            {
                const uintptr_t specTex = LoadedTextureByName(m.f0Map.c_str());
                if (specTex)
                {
                    auto* specDev = *reinterpret_cast<ID3D10Resource* const*>(specTex + 0x28);
                    if (specDev)
                        Dx12PbrRegisterHq(specDev, asset->view);
                    (*reinterpret_cast<void(__fastcall* const* const*)(uintptr_t)>(specTex))[1](specTex); // Release
                }
            }
        }
    }

    if (reg.raRegistered || reg.emisRegistered)
    {
        reg.deviceTexture = device;
        reg.stockBrightness = m.stockBrightness;
    }
    if (!pendingAny)
    {
        reg.lastSerial = serial;
        if (anyFailed)
            reg.retryAt = frames + 64;
    }
}

void DrainPbrIoReady(int64_t t0)
{
    PbrIoState& io = PbrIo();
    size_t uploadedBytes = 0;
    size_t processed = 0;
    bool freedReady = false;
    for (;;)
    {
        if (processed > 0 && (PbrElapsedMs(t0) >= kPbrTickBudgetMs || uploadedBytes >= kPbrTickMaxUploadBytes))
            break;
        PbrIoResult res;
        bool hasItem = false;
        uint64_t curGen = 0;
        AcquireSRWLockExclusive(&io.lock);
        curGen = io.generation;
        if (!io.ready.empty())
        {
            res = std::move(io.ready.front());
            io.ready.pop_front();
            const size_t bytes = res.data.bytes.size();
            io.readyBytes = io.readyBytes >= bytes ? io.readyBytes - bytes : 0;
            freedReady = freedReady || bytes > 0;
            hasItem = true;
        }
        ReleaseSRWLockExclusive(&io.lock);
        if (!hasItem)
            break;
        if (res.generation != curGen)
            continue;
        processed++;

        PbrAssetEntry& asset = g_pbrAssets[res.key];
        g_pbrPendingIo.erase(res.key);
        if (!res.ok)
        {
            asset.checkedSerial = res.serial;
            asset.failed = true;
            asset.notFound = res.resolvedPath.empty();
            g_pbrIoFailed++;
            g_pbrBatchFailed++;
        }
        else if (res.unchanged)
        {
            asset.checkedSerial = res.serial;
            asset.failed = false;
            asset.notFound = false;
            g_pbrIoUnchanged++;
            g_pbrBatchUnchanged++;
        }
        else
        {
            const auto viewKey = std::make_tuple(res.resolvedPath, res.stamp, res.key.srgb);
            ID3D10ShaderResourceView*& cached = g_pbrViewByKey[viewKey];
            if (!cached)
            {
                uploadedBytes += res.data.bytes.size();
                cached = Dx12PbrCreateDdsFromData(res.data);
            }
            if (cached)
            {
                asset.resolvedPath = std::move(res.resolvedPath);
                asset.stamp = res.stamp;
                asset.view = cached;
                asset.checkedSerial = res.serial;
                asset.failed = false;
                asset.notFound = false;
                g_pbrIoLoaded++;
                g_pbrBatchLoaded++;
            }
            else
            {
                asset.checkedSerial = res.serial;
                asset.failed = true;
                asset.notFound = false;
                g_pbrIoFailed++;
                g_pbrBatchFailed++;
            }
        }

        const auto wit = g_pbrWaiters.find(res.key);
        if (wit != g_pbrWaiters.end())
        {
            for (const PbrRegKey& regKey : wit->second)
            {
                const auto rit = g_pbrRegs.find(regKey);
                if (rit != g_pbrRegs.end())
                    QueuePbrBind(regKey, rit->second);
            }
            g_pbrWaiters.erase(wit);
        }
    }
    if (freedReady)
        WakeAllConditionVariable(&io.cv);
}

void ReleasePbrLevelCache()
{
    if (GetCurrentThreadId() != g_mainThread)
        return;
    {
        PbrIoState& io = PbrIo();
        AcquireSRWLockExclusive(&io.lock);
        io.generation++;
        io.pending.clear();
        io.inflight.clear();
        io.ready.clear();
        io.readyBytes = 0;
        ReleaseSRWLockExclusive(&io.lock);
        WakeAllConditionVariable(&io.cv);
    }
    auto resetCursors = [] {
        g_pbrDoneSerial = -1;
        g_pbrCursor = 0;
        g_pbrWholePassCursor = 0;
        g_pbrLoadedCursor = 0;
        g_pbrInWholePass = false;
        g_pbrBatchActive = false;
        g_pbrBatchLoaded = g_pbrBatchUnchanged = g_pbrBatchFailed = 0;
    };
    if (g_pbrRegs.empty() && g_pbrViewByKey.empty() && g_pbrConstRaViews.empty() && g_pbrAssets.empty() &&
        g_pbrWaiters.empty() && g_pbrPendingIo.empty() && g_pbrReadyBindQueue.empty())
    {
        resetCursors();
        return;
    }
    std::vector<ID3D10ShaderResourceView*> viewsToRelease;
    viewsToRelease.reserve(g_pbrViewByKey.size() + g_pbrConstRaViews.size());
    for (auto& kv : g_pbrViewByKey)
        if (kv.second)
            viewsToRelease.push_back(kv.second);
    g_pbrViewByKey.clear();
    for (auto& kv : g_pbrConstRaViews)
        if (kv.second)
            viewsToRelease.push_back(kv.second);
    g_pbrConstRaViews.clear();

    Dx12PbrClearAll(viewsToRelease.data(), viewsToRelease.size());

    size_t releasedTextures = 0;
    for (auto& kv : g_pbrRegs)
    {
        if (kv.second.texture)
        {
            (*reinterpret_cast<void(__fastcall* const* const*)(uintptr_t)>(kv.second.texture))[1](kv.second.texture); // Release
            kv.second.texture = 0;
            releasedTextures++;
        }
    }
    g_pbrRegs.clear();
    g_pbrLoadedKeys.clear();
    g_pbrAssets.clear();
    g_pbrPendingIo.clear();
    g_pbrWaiters.clear();
    g_pbrReadyBindQueue.clear();
    resetCursors();
    FocusLog("frame %llu: pbr level unload: released %zu engine textures, %zu cached views",
             static_cast<unsigned long long>(g_frame), releasedTextures, viewsToRelease.size());
}

// Main-thread PBR tick: runs every frame while a scan, whole-pass sweep, or background DDS batch is active, and every
// 8th frame when idle. Never reads files on the main thread and obeys kPbrTickBudgetMs / kPbrTickMaxUploadBytes.
void PbrRegisterTick()
{
    static uint64_t frames;
    frames++;
    if (g_levelChange)
        return;

    const bool ioBusyBefore = PbrIoBusy();
    const bool scanBusyBefore = PbrScanBusy();
    const bool activeWork = g_pbrInWholePass || ioBusyBefore || !g_pbrReadyBindQueue.empty() || scanBusyBefore;
    if (!activeWork && (frames & 7) != 0)
        return;

    const int64_t t0 = Now();
    const PbrSnapshot snap = PbrGetSnapshot();
    const int serial = snap.serial;
    const auto& list = snap.list;
    if (list.empty() || !EngineEnv() || !*reinterpret_cast<const uintptr_t*>(EngineEnv() + 0x18)) // gEnv->pRenderer
        return;

    if (activeWork || g_pbrBatchLoaded + g_pbrBatchUnchanged + g_pbrBatchFailed > 0)
        g_pbrBatchActive = true;

    // Phase A: drain completed background DDS reads and create D3D12 SRVs within budget.
    DrainPbrIoReady(t0);

    // Phase B: bind ready textures whose I/O finished.
    while (!g_pbrReadyBindQueue.empty() && PbrElapsedMs(t0) < kPbrTickBudgetMs)
    {
        const PbrRegKey regKey = g_pbrReadyBindQueue.front();
        g_pbrReadyBindQueue.pop_front();
        const auto rit = g_pbrRegs.find(regKey);
        if (rit == g_pbrRegs.end())
            continue;
        rit->second.inBindQueue = false;
        const PbrMaterial* m = snap.Find(regKey.first.c_str(), regKey.second);
        if (m)
            TryBindPbrMaterial(*m, regKey, rit->second, serial, frames);
    }

    // Phase C: when a new .pbr scan finished, unregister removed entries (in-memory only) and start a budgeted sweep.
    if (serial != g_pbrDoneSerial)
    {
        g_pbrDoneSerial = serial;
        g_pbrWholePassCursor = 0;
        g_pbrInWholePass = true;
        g_pbrBatchActive = true;
        for (auto& kv : g_pbrRegs)
        {
            if (!kv.second.deviceTexture)
                continue;
            const PbrMaterial* cur = snap.Find(kv.first.first.c_str(), kv.first.second);
            if ((!cur || !PbrHasSurface(*cur)) && kv.second.raRegistered)
            {
                Dx12PbrRegister(kv.second.deviceTexture, nullptr, kv.first.second, 0.5f);
                kv.second.view = nullptr;
                kv.second.raRegistered = false;
            }
            if ((!cur || !PbrHasEmissive(*cur)) && kv.second.emisRegistered)
            {
                Dx12PbrRegisterEmissive(kv.second.deviceTexture, nullptr, nullptr, 0.0f, false, 0.5f);
                kv.second.emisView = nullptr;
                kv.second.emisIntensity = 0.0f;
                kv.second.emisHasMap = false;
                kv.second.emisRegistered = false;
            }
            if (!kv.second.raRegistered && !kv.second.emisRegistered)
                kv.second.deviceTexture = nullptr;
        }
    }

    // Phase D: budgeted sweep over .pbr materials (full pass after scan, or round-robin when idle).
    if (g_pbrInWholePass)
    {
        size_t steps = 0;
        while (g_pbrWholePassCursor < list.size())
        {
            if ((steps & 15) == 0 && steps > 0 && PbrElapsedMs(t0) >= kPbrTickBudgetMs)
                break;
            steps++;
            const PbrMaterial* m = list[g_pbrWholePassCursor++];
            if ((!PbrHasSurface(*m) && !PbrHasEmissive(*m)) || m->albedo.empty())
                continue;
            const PbrRegKey regKey{m->albedoKey.empty() ? PbrTextureKey(m->albedo.c_str()) : m->albedoKey, m->shaderKind};
            auto it = g_pbrRegs.find(regKey);
            if (it == g_pbrRegs.end())
            {
                const uintptr_t tex = LoadedTextureByName(m->albedo.c_str());
                if (!tex)
                    continue;
                PbrRegistration reg;
                reg.texture = tex;
                reg.isSkin = m->isSkin;
                reg.shaderKind = m->shaderKind;
                it = g_pbrRegs.emplace(regKey, reg).first;
                g_pbrLoadedKeys.push_back(regKey);
            }
            else
            {
                it->second.isSkin = m->isSkin;
                it->second.shaderKind = m->shaderKind;
            }
            TryBindPbrMaterial(*m, regKey, it->second, serial, frames);
        }
        if (g_pbrWholePassCursor >= list.size())
            g_pbrInWholePass = false;
    }
    else
    {
        // Fast check of already-loaded textures for streaming deviceTexture swaps or retry deadlines.
        const size_t loadedCount = g_pbrLoadedKeys.size();
        const size_t maxLoadedChecks = std::min<size_t>(loadedCount, 256);
        for (size_t i = 0; i < maxLoadedChecks; i++)
        {
            if ((i & 31) == 0 && i > 0 && PbrElapsedMs(t0) >= kPbrTickBudgetMs)
                break;
            const PbrRegKey& regKey = g_pbrLoadedKeys[g_pbrLoadedCursor % loadedCount];
            g_pbrLoadedCursor = (g_pbrLoadedCursor + 1) % loadedCount;
            auto it = g_pbrRegs.find(regKey);
            if (it == g_pbrRegs.end() || !it->second.texture)
                continue;
            auto* device = *reinterpret_cast<ID3D10Resource* const*>(it->second.texture + 0x28);
            if (!device || (device == it->second.deviceTexture && it->second.lastSerial == serial && frames < it->second.retryAt))
                continue;
            const PbrMaterial* m = snap.Find(regKey.first.c_str(), regKey.second);
            if (m)
                TryBindPbrMaterial(*m, regKey, it->second, serial, frames);
        }

        // Round-robin lookup of up to 64 not-yet-loaded .pbr albedo textures.
        int lookups = 0;
        for (size_t n = 0; n < list.size() && lookups < 64; n++)
        {
            if ((n & 15) == 0 && n > 0 && PbrElapsedMs(t0) >= kPbrTickBudgetMs)
            {
                g_pbrCursor = (g_pbrCursor + n) % list.size();
                break;
            }
            const size_t idx = (g_pbrCursor + n) % list.size();
            const PbrMaterial* m = list[idx];
            if ((!PbrHasSurface(*m) && !PbrHasEmissive(*m)) || m->albedo.empty())
                continue;
            const PbrRegKey regKey{m->albedoKey.empty() ? PbrTextureKey(m->albedo.c_str()) : m->albedoKey, m->shaderKind};
            if (g_pbrRegs.find(regKey) != g_pbrRegs.end())
                continue;
            lookups++;
            const uintptr_t tex = LoadedTextureByName(m->albedo.c_str());
            if (!tex)
                continue;
            PbrRegistration reg;
            reg.texture = tex;
            reg.isSkin = m->isSkin;
            reg.shaderKind = m->shaderKind;
            auto it = g_pbrRegs.emplace(regKey, reg).first;
            g_pbrLoadedKeys.push_back(regKey);
            TryBindPbrMaterial(*m, regKey, it->second, serial, frames);
            if (n + 1 == list.size() || lookups >= 64)
                g_pbrCursor = (idx + 1) % list.size();
        }
    }

    const double elapsedMs = PbrElapsedMs(t0);
    const uint64_t elapsedUs = elapsedMs > 0.0 ? static_cast<uint64_t>(elapsedMs * 1000.0) : 0;
    if (elapsedUs > g_pbrTickMaxUs)
        g_pbrTickMaxUs = elapsedUs;

    const bool stillBusy = g_pbrInWholePass || PbrIoBusy() || !g_pbrReadyBindQueue.empty() || PbrScanBusy();
    if (g_pbrBatchActive && !stillBusy)
    {
        if (g_pbrBatchLoaded + g_pbrBatchUnchanged + g_pbrBatchFailed > 0)
        {
            FocusLog("frame %llu: pbr async batch done (loaded %llu, unchanged %llu, failed %llu, max tick %.2f ms, registered %llu)",
                     static_cast<unsigned long long>(g_frame),
                     static_cast<unsigned long long>(g_pbrBatchLoaded),
                     static_cast<unsigned long long>(g_pbrBatchUnchanged),
                     static_cast<unsigned long long>(g_pbrBatchFailed),
                     static_cast<double>(g_pbrTickMaxUs) / 1000.0,
                     static_cast<unsigned long long>(g_pbrRegistered));
        }
        g_pbrBatchLoaded = g_pbrBatchUnchanged = g_pbrBatchFailed = 0;
        g_pbrBatchActive = false;
    }
}
} // namespace

extern "C" void __fastcall TimerUpdateOnFrameStart(void* t)
{
    g_timer = t;
    if (GetCurrentThreadId() == g_mainThread)
        PbrRegisterTick();
    if ((g_fpsLimit > 0 || g_fpsLimitAuto) && GetCurrentThreadId() == g_mainThread)
        PaceFrame();
    reinterpret_cast<void(__fastcall*)(void*)>(g_timerOrig[1])(t);
}
extern "C" float __fastcall TimerGetCurrTime(void* t, int which)
{
    if (g_timerSnap && GetCurrentThreadId() == g_rtTid && (which == 0 || which == 1))
        return g_tCurr[which];
    return reinterpret_cast<float(__fastcall*)(void*, int)>(g_timerOrig[2])(t, which);
}
extern "C" int64_t* __fastcall TimerGetFrameStartTime(void* t, int64_t* out, int which)
{
    if (g_timerSnap && GetCurrentThreadId() == g_rtTid && (which == 0 || which == 1))
    {
        *out = g_tStart[which];
        return out;
    }
    return reinterpret_cast<int64_t*(__fastcall*)(void*, int64_t*, int)>(g_timerOrig[3])(t, out, which);
}
extern "C" float __fastcall TimerGetFrameTime(void* t, int which)
{
    if (g_timerSnap && GetCurrentThreadId() == g_rtTid && (which == 0 || which == 1))
        return g_tFrame[which];
    return reinterpret_cast<float(__fastcall*)(void*, int)>(g_timerOrig[6])(t, which);
}
extern "C" float __fastcall TimerGetRealFrameTime(void* t)
{
    if (g_timerSnap && GetCurrentThreadId() == g_rtTid)
        return g_tReal;
    return reinterpret_cast<float(__fastcall*)(void*)>(g_timerOrig[7])(t);
}
extern "C" float __fastcall TimerGetTimeScale(void* t)
{
    if (g_timerSnap && GetCurrentThreadId() == g_rtTid)
        return g_tScale;
    return reinterpret_cast<float(__fastcall*)(void*)>(g_timerOrig[8])(t);
}
extern "C" float __fastcall TimerGetFrameRate(void* t)
{
    if (g_timerSnap && GetCurrentThreadId() == g_rtTid)
        return g_tRate;
    return reinterpret_cast<float(__fastcall*)(void*)>(g_timerOrig[12])(t);
}

// Main thread, render thread idle: capture the time of the frame being queued.
void SnapshotTimer()
{
    if (!g_timer)
        return;
    for (int w = 0; w < 2; w++)
    {
        g_tCurr[w] = reinterpret_cast<float(__fastcall*)(void*, int)>(g_timerOrig[2])(g_timer, w);
        reinterpret_cast<int64_t*(__fastcall*)(void*, int64_t*, int)>(g_timerOrig[3])(g_timer, &g_tStart[w], w);
        g_tFrame[w] = reinterpret_cast<float(__fastcall*)(void*, int)>(g_timerOrig[6])(g_timer, w);
    }
    g_tReal = reinterpret_cast<float(__fastcall*)(void*)>(g_timerOrig[7])(g_timer);
    g_tScale = reinterpret_cast<float(__fastcall*)(void*)>(g_timerOrig[8])(g_timer);
    g_tRate = reinterpret_cast<float(__fastcall*)(void*)>(g_timerOrig[12])(g_timer);
    g_timerSnap = true;
}

// Skinning prepared on main before the flush is queued (what CryEngine 3 did with its skinning data):
// GetSkeletonPose (vtable slot 2) is called for every character of the frame and its bone arrays are
// copied into frame memory; the render thread then gets the copy instead of reading live characters.
constexpr int kSkeletonPoseSlot = 2;
constexpr size_t kQuatTSSize = 32;
constexpr size_t kShapeDeformBytes = 128;
using GetPoseFn = uint32_t(__fastcall*)(void*, int, const void*, void**, void**, void**, void**, float*, uint32_t*, void**);
uintptr_t g_charGetPose;
uintptr_t g_skinGetPose;
struct PoseEntry
{
    void* skin;
    int lod;
    const void* matrix;
    uint32_t bones;
    uint32_t arrayBones;
    uint32_t morph;
    void* quats[4];
    void* remap;
    float shape[32];
    bool hit;
};
struct PrevPoseData
{
    uint32_t arrayBones = 0;
    int lod = 99;
    uint64_t frame = 0;
    std::vector<uint8_t> quats[2]; // previous frame's quats[0] (l) and quats[1] (s)
};
std::unordered_map<void*, PrevPoseData> g_prevPoseMap;
uint64_t g_poseFrame = 1;
std::vector<PoseEntry> g_poseCache;

void ForgetPrevPose(void* skin)
{
    g_prevPoseMap.erase(skin);
}
void ClearPrevPoses()
{
    g_prevPoseMap.clear();
}
std::vector<uintptr_t> g_frameObjects;
std::vector<uintptr_t> g_rtFrameObjects;
uint64_t g_poseHits;
uint64_t g_poseMisses;
uint64_t g_poseMissesLate;
uint64_t g_poseMissesLatePost;
uint64_t g_posePrepared;
uint64_t g_prevPoseHits, g_prevPoseMisses, g_prevPoseDiff;
uint64_t g_skinChunkCalls, g_skinChunkGe75;
uint32_t g_skinChunkMaxBones;
LateMiss g_lateMiss[kLateMissLog];

// The input flags ask for the motion-blur bones (4) only inside the object motion blur pass
// (FUN_38065C70 sets bit 24 of +0xAF8 for its duration), which runs later inside the flush. Poses are
// always taken with them, so that pass gets a copy instead of a null array (r_MotionBlur 3+, Very High).
constexpr uint32_t kPoseWantsMotionBlur = 4;
constexpr uint32_t kPoseWantsSkinning = 2;

// Copies of poses taken on the render thread; reset by main with the render thread idle.
constexpr size_t kRtPoseBytes = 8u << 20;
uint8_t* g_rtPoseMem;
size_t g_rtPoseUsed;

void* RtPoseAlloc(size_t bytes)
{
    bytes = (bytes + 15) & ~size_t{15};
    if (!g_rtPoseMem)
        g_rtPoseMem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kRtPoseBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!g_rtPoseMem || g_rtPoseUsed + bytes > kRtPoseBytes)
        return nullptr;
    void* p = g_rtPoseMem + g_rtPoseUsed;
    g_rtPoseUsed += bytes;
    return p;
}

// Copies of poses taken on main before queuing the frame: isolated from g_arena so mid-frame WaitIdle()
// (in Sandbox X or sync slots) cannot reset and overwrite live g_poseCache pointers before next PrepareSkinning().
constexpr size_t kMainPoseBytes = 16u << 20;
uint8_t* g_mainPoseMem;
size_t g_mainPoseUsed;

void* MainPoseAlloc(size_t bytes)
{
    bytes = (bytes + 15) & ~size_t{15};
    if (!g_mainPoseMem)
        g_mainPoseMem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMainPoseBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!g_mainPoseMem || g_mainPoseUsed + bytes > kMainPoseBytes)
        return nullptr;
    void* p = g_mainPoseMem + g_mainPoseUsed;
    g_mainPoseUsed += bytes;
    return p;
}

GetPoseFn OriginalGetPose(void* skin)
{
    const auto vt = *static_cast<uintptr_t*>(skin);
    if (vt == kCharInstanceVtable)
        return reinterpret_cast<GetPoseFn>(g_charGetPose);
    if (vt == kSkinInstanceVtable)
        return reinterpret_cast<GetPoseFn>(g_skinGetPose);
    return reinterpret_cast<GetPoseFn>(reinterpret_cast<uintptr_t*>(vt)[kSkeletonPoseSlot]);
}

// Runs the original GetSkeletonPose for e.skin/e.lod/e.matrix and copies the bone arrays with alloc.
// Only while main cannot touch the character: main with the render thread idle, or the render thread
// while main is held at the preprocess barrier.
bool CapturePose(PoseEntry& e, void* (*alloc)(size_t))
{
    e.morph = kPoseWantsSkinning | kPoseWantsMotionBlur;
    void* live[4] = {};
    e.bones = OriginalGetPose(e.skin)(e.skin, e.lod, e.matrix, &live[0], &live[1], &live[2], &live[3], e.shape, &e.morph, &e.remap);
    // A skin attachment (CSkinInstance) returns the length of its remap table, but the arrays are the
    // master skeleton's and the renderer reads quats[remap[i]] (0x38027180), so copy up to the highest
    // remapped bone. Copying only e.bones left e.g. the first-person right hand reading garbage.
    uint32_t arrayBones = e.bones;
    if (e.remap)
        for (uint32_t i = 0; i < e.bones; i++)
            arrayBones = std::max<uint32_t>(arrayBones, static_cast<const uint8_t*>(e.remap)[i] + 1u);
    e.arrayBones = arrayBones;
    const size_t bytes = static_cast<size_t>(arrayBones) * kQuatTSSize;
    for (int k = 0; k < 2; k++)
    {
        if (!live[k] || !e.bones)
        {
            e.quats[k] = live[k];
            continue;
        }
        e.quats[k] = alloc(bytes);
        if (!e.quats[k])
            return false;
        memcpy(e.quats[k], live[k], bytes);
    }
    const auto prevIt = g_prevPoseMap.find(e.skin);
    const bool havePrev = prevIt != g_prevPoseMap.end() && prevIt->second.frame + 1 == g_poseFrame &&
                          prevIt->second.arrayBones >= arrayBones &&
                          (prevIt->second.lod == e.lod || prevIt->second.arrayBones == arrayBones);
    const bool hasPrevBytes = havePrev && prevIt->second.quats[0].size() >= bytes;
    const bool diffPrev = hasPrevBytes && e.bones > 0 && e.quats[0] && memcmp(e.quats[0], prevIt->second.quats[0].data(), bytes) != 0;
    if (e.bones > 0 && e.quats[0])
    {
        if (hasPrevBytes)
        {
            g_prevPoseHits++;
            if (diffPrev)
                g_prevPoseDiff++;
        }
        else
            g_prevPoseMisses++;
    }
    static int poseDiagLogs = 0;
    static const bool ombLog = GetEnvironmentVariableW(L"CRYMT_OMBLOG", nullptr, 0) != 0;
    if (ombLog && g_poseFrame > 10 && e.bones > 0 && (e.quats[0] || e.quats[1]))
    {
        float maxDx = 0.0f, maxDy = 0.0f, maxDz = 0.0f, maxDq = 0.0f;
        int diagK = -1;
        if (havePrev)
        {
            if (e.quats[0] && prevIt->second.quats[0].size() >= bytes)
                diagK = 0;
            else if (e.quats[1] && prevIt->second.quats[1].size() >= bytes)
                diagK = 1;
        }
        if (diagK >= 0)
        {
            const auto* cur = static_cast<const float*>(e.quats[diagK]);
            const auto* prev = reinterpret_cast<const float*>(prevIt->second.quats[diagK].data());
            for (uint32_t b = 0; b < arrayBones; b++)
            {
                const size_t base = static_cast<size_t>(b) * 8;
                for (int q = 0; q < 4; q++)
                    maxDq = std::max(maxDq, fabsf(cur[base + q] - prev[base + q]));
                maxDx = std::max(maxDx, fabsf(cur[base + 4] - prev[base + 4]));
                maxDy = std::max(maxDy, fabsf(cur[base + 5] - prev[base + 5]));
                maxDz = std::max(maxDz, fabsf(cur[base + 6] - prev[base + 6]));
            }
        }
        const bool anomaly = (maxDz > 0.05f || maxDx > 0.15f || maxDy > 0.15f);
        if (poseDiagLogs < 40 || (anomaly && poseDiagLogs < 60))
        {
            poseDiagLogs++;
            FocusLog("pose diag #%d f=%llu skin=%p lod=%d bones=%u arr=%u k=%d havePrev=%d live2!=0=%d live3!=0=%d "
                     "maxDx=%.4f maxDy=%.4f maxDz=%.4f maxDq=%.4f",
                     poseDiagLogs, static_cast<unsigned long long>(g_poseFrame), e.skin, e.lod, e.bones, arrayBones, diagK,
                     havePrev ? 1 : 0, live[2] ? 1 : 0, live[3] ? 1 : 0, maxDx, maxDy, maxDz, maxDq);
        }
    }
    for (int k = 2; k < 4; k++)
    {
        if (!e.bones)
        {
            e.quats[k] = live[k];
            continue;
        }
        const void* src = (havePrev && prevIt->second.quats[k - 2].size() >= bytes)
                              ? prevIt->second.quats[k - 2].data()
                              : (live[k - 2] ? live[k - 2] : live[k]);
        if (!src)
        {
            e.quats[k] = nullptr;
            continue;
        }
        e.quats[k] = alloc(bytes);
        if (!e.quats[k])
            return false;
        memcpy(e.quats[k], src, bytes);
    }
    return true;
}

uint32_t ReturnPose(const PoseEntry& e, void** l, void** s, void** mbl, void** mbs, float* shape, uint32_t* morph, void** remap)
{
    *l = e.quats[0];
    *s = e.quats[1];
    *mbl = e.quats[2];
    *mbs = e.quats[3];
    memcpy(shape, e.shape, kShapeDeformBytes);
    *morph = e.morph;
    *remap = e.remap;
    return e.bones;
}

uint32_t __fastcall HookGetPose(void* skin, int lod, const void* matrix, void** l, void** s, void** mbl, void** mbs, float* shape,
                                uint32_t* morph, void** remap)
{
    if (GetCurrentThreadId() != g_rtTid)
        return OriginalGetPose(skin)(skin, lod, matrix, l, s, mbl, mbs, shape, morph, remap);
    if (const uintptr_t r = *reinterpret_cast<const uintptr_t*>(kRendererGlobal))
        if (const uintptr_t re = *reinterpret_cast<const uintptr_t*>(r + kRdRendElement))
            if (const uintptr_t chunk = *reinterpret_cast<const uintptr_t*>(re + 0x40))
            {
                const uint32_t cb = *reinterpret_cast<const uint32_t*>(chunk + 0x40);
                if (cb > 0 && cb <= 1024)
                {
                    g_skinChunkCalls++;
                    if (cb > g_skinChunkMaxBones)
                        g_skinChunkMaxBones = cb;
                    if (cb >= 75)
                        g_skinChunkGe75++;
                }
            }
    for (PoseEntry& e : g_poseCache)
        if (e.skin == skin && e.lod == lod && e.matrix == matrix)
        {
            e.hit = true;
            g_poseHits++;
            return ReturnPose(e, l, s, mbl, mbs, shape, morph, remap);
        }
    g_poseMisses++;
    // Characters first drawn by the flush itself (shadow casters, reflections) while main is still held:
    // take the pose now and keep it for the passes that draw them after main is released.
    if (g_async && g_preDoneSeq.load(std::memory_order_acquire) != g_rtFrameSeq)
    {
        PoseEntry e{};
        e.skin = skin;
        e.lod = lod;
        e.matrix = matrix;
        if (CapturePose(e, RtPoseAlloc))
        {
            e.hit = true;
            g_poseCache.push_back(e);
            return ReturnPose(e, l, s, mbl, mbs, shape, morph, remap);
        }
    }
    else
    {
        // Main is running: another render object of a character already taken this frame gets the same
        // bone arrays (they belong to the skeleton; lod and matrix only steer CPU-side deformation).
        for (PoseEntry& e : g_poseCache)
            if (e.skin == skin)
            {
                e.hit = true;
                g_poseHits++;
                return ReturnPose(e, l, s, mbl, mbs, shape, morph, remap);
            }
        const bool postWarmup = g_frame >= g_warmupFrames;
        if (postWarmup)
        {
            if (g_poseMissesLatePost < kLateMissLog)
                g_lateMiss[g_poseMissesLatePost] = {*static_cast<uintptr_t*>(skin), reinterpret_cast<uintptr_t>(__builtin_return_address(0)),
                                                    reinterpret_cast<uintptr_t>(matrix) - 0x14, g_frame, lod};
            g_poseMissesLatePost++;
        }
        else if (g_poseMissesLate < kLateMissLog)
            g_lateMiss[g_poseMissesLate] = {*static_cast<uintptr_t*>(skin), reinterpret_cast<uintptr_t>(__builtin_return_address(0)),
                                            reinterpret_cast<uintptr_t>(matrix) - 0x14, g_frame, lod};
        g_poseMissesLate++;
        if (g_rtEarly && g_async) // main is running its frame: no live pose (CaptureCasterCharacters took the casters' ones)
        {
            bool listed = false; // main takes it from the next frame on (CaptureShadowSkins)
            for (const ShadowSkin& k : g_rtShadowSkins)
                listed = listed || k.skin == skin;
            if (!listed)
                g_rtShadowSkins.push_back({skin, lod, g_frame});
            g_shadowSkinSkips++;
            if (g_rtFrameSeq != g_missLastSeq)
            {
                g_missLastSeq = g_rtFrameSeq;
                g_missFrames++;
            }
            g_recentMisses[g_recentMissCount++ % 16] = {g_frame, *static_cast<const uintptr_t*>(skin), lod};
            *l = *s = *mbl = *mbs = nullptr;
            memset(shape, 0, kShapeDeformBytes);
            *morph = 0;
            *remap = nullptr;
            return 0;
        }
    }
    return OriginalGetPose(skin)(skin, lod, matrix, l, s, mbl, mbs, shape, morph, remap);
}

// Takes the poses of the characters (and their attached child characters / skin attachments) on the given render
// objects that are not cached yet.
void CaptureCharacterTree(void* ci, const float* matrix, int depth, void* (*alloc)(size_t) = MainPoseAlloc, int lod = 0, bool fromCaster = false);

bool IsReadableMemory(const void* ptr, size_t bytes)
{
    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    if (!addr || (addr & 7u) != 0)
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT)
        return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))
        return false;
    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & kReadable))
        return false;
    const auto base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    return addr + bytes >= addr && addr + bytes <= base + mbi.RegionSize;
}

void CaptureObjectPoses(std::vector<uintptr_t>& objects, void* (*alloc)(size_t))
{
    for (uintptr_t obj : objects)
    {
        if (IsProxy(obj)) // fill mode: the real object the flush draws (render thread idle here)
            obj = reinterpret_cast<uintptr_t>(reinterpret_cast<ProxyObj*>(obj)->real);
        if (!obj)
            continue;
        void* skin = *reinterpret_cast<void**>(obj + kObjCharInstance);
        if (!skin)
            continue;
        const int lod = *reinterpret_cast<uint8_t*>(obj + kObjLod);
        const float* matrix = reinterpret_cast<const float*>(obj + kObjMatrix);
        CaptureCharacterTree(skin, matrix, 0, alloc, lod);
    }
    objects.clear();
}

// Main, render thread idle: the shadow-only characters the last flushes listed, unless the main view has them.
void CaptureShadowSkins()
{
    // Never hold raw character pointers across frames unless early barrier and destructor hooks are both active.
    if (!g_rtEarly || !g_charDeletingDtor || !g_skinDeletingDtor)
    {
        g_rtShadowSkins.clear();
        g_shadowSkins.clear();
        return;
    }
    for (const ShadowSkin& s : g_rtShadowSkins)
    {
        bool known = false;
        for (ShadowSkin& k : g_shadowSkins)
            if (k.skin == s.skin)
            {
                k = s;
                known = true;
            }
        if (!known)
            g_shadowSkins.push_back(s);
    }
    g_rtShadowSkins.clear();
    static const float identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    for (size_t i = 0; i < g_shadowSkins.size();)
    {
        const ShadowSkin& s = g_shadowSkins[i];
        if (g_frame > s.seen + 2) // short TTL: drop quickly without dereferencing s.skin
        {
            g_shadowSkins[i] = g_shadowSkins.back();
            g_shadowSkins.pop_back();
            continue;
        }
        bool cached = false;
        for (const PoseEntry& e : g_poseCache)
            cached = cached || e.skin == s.skin;
        if (cached)
        {
            i++;
            continue;
        }
        if (!IsReadableMemory(s.skin, 0xF0))
        {
            g_shadowSkins[i] = g_shadowSkins.back();
            g_shadowSkins.pop_back();
            g_shadowSkinForgotten++;
            continue;
        }
        const auto vt = *static_cast<const uintptr_t*>(s.skin);
        if (vt != kCharInstanceVtable && vt != kSkinInstanceVtable)
        {
            g_shadowSkins[i] = g_shadowSkins.back();
            g_shadowSkins.pop_back();
            g_shadowSkinForgotten++;
            continue;
        }
        i++;
        if (vt == kSkinInstanceVtable && !*reinterpret_cast<void* const*>(static_cast<uint8_t*>(s.skin) + 0xE8))
            continue; // detached skin attachment
        PoseEntry e{};
        e.skin = s.skin;
        e.lod = s.lod;
        e.matrix = identity;
        if (!CapturePose(e, MainPoseAlloc))
            break;
        g_poseCache.push_back(e);
        g_shadowSkinCaptures++;
    }
}

// Early barrier: the characters shadow prep will skin, taken on main before the flush is queued (render thread idle).
// Shadow prep runs after main is released and draws casters the main view may not have drawn; their poses cannot be read
// live then. The sun's and lamps' frustums list their casters (main gathered them): entity casters are CRenderProxy's
// IRenderNode (vtable 0x320BBAA8, object at -8), whose slots (vector at +0x48) hold characters (CEntityObject +0x78; the
// node's slot 3 returns one with the slot's world matrix). A character's attachments (manager embedded in
// CCharInstance, its offset found once by the manager's vtable; attachments vector at manager +8; an attachment's object
// at +0x110; CCHRAttachment objects hold a character at +8) are taken too: skin attachments (CSkinInstance: attachment
// at +0xE8, null when detached) and attached characters (weapons). HookGetPose's same-skin fallback then serves the
// flush; what is still missing gets no bones (no shadow that frame) rather than a live read.
// CRenderProxy's IRenderNode vtable: CryEntitySystem +0xBBAA8 (the module may not sit at its preferred 0x32000000).
constexpr uintptr_t kAttachmentManagerVtable = 0x31669D58, kChrAttachmentVtable = 0x31668FF8;
uintptr_t RenderProxyNodeVtable()
{
    static const uintptr_t vt = [] {
        const auto mod = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"CryEntitySystem.dll"));
        return mod ? mod + 0xBBAA8 : 0;
    }();
    return vt;
}
uint64_t g_casterCharPoses, g_casterCharSeen, g_casterAttachments, g_casterNodes;
ptrdiff_t g_charManagerOffset = -1; // CCharInstance -> its embedded CAttachmentManager

void CaptureCharacter(void* ci, const float* matrix, void* (*alloc)(size_t) = MainPoseAlloc, int lod = 0, bool fromCaster = false)
{
    const auto vt = *static_cast<const uintptr_t*>(ci);
    if (vt != kCharInstanceVtable && vt != kSkinInstanceVtable)
        return;
    if (vt == kSkinInstanceVtable && !*reinterpret_cast<void* const*>(static_cast<uint8_t*>(ci) + 0xE8))
        return; // a detached skin attachment: nothing to draw
    g_casterCharSeen++;
    for (const PoseEntry& e : g_poseCache)
        if (e.skin == ci && (alloc == RtPoseAlloc || fromCaster ||
                             (e.lod == lod && (e.matrix == matrix || (e.matrix && matrix && memcmp(e.matrix, matrix, 48) == 0)))))
            return;
    PoseEntry e{};
    e.skin = ci;
    e.lod = lod;
    e.matrix = matrix;
    if (CapturePose(e, alloc))
    {
        if (fromCaster)
            e.matrix = nullptr; // caster matrix lives on caller stack; HookGetPose matches casters via e.skin fallback
        g_poseCache.push_back(e);
        g_casterCharPoses++;
        g_posePrepared++;
    }
}

void CaptureCharacterTree(void* ci, const float* matrix, int depth, void* (*alloc)(size_t), int lod, bool fromCaster)
{
    CaptureCharacter(ci, matrix, alloc, lod, fromCaster);
    if (depth > 3 || *static_cast<const uintptr_t*>(ci) != kCharInstanceVtable)
        return;
    auto* base = static_cast<uint8_t*>(ci);
    if (g_charManagerOffset < 0)
        for (ptrdiff_t o : {0x180, 0x938, 0x40, 0x88, 0x12D8})
            if (*reinterpret_cast<const uintptr_t*>(base + o) == kAttachmentManagerVtable)
                g_charManagerOffset = o;
    if (g_charManagerOffset < 0)
        return;
    uint8_t* manager = base + g_charManagerOffset;
    if (*reinterpret_cast<const uintptr_t*>(manager) != kAttachmentManagerVtable)
        return;
    auto** begin = *reinterpret_cast<uint8_t** const*>(manager + 8);
    auto** end = *reinterpret_cast<uint8_t** const*>(manager + 0x10);
    for (auto** a = begin; begin && a < end && a - begin < 256; a++)
    {
        uint8_t* att = *a;
        if (!att)
            continue;
        uint8_t* obj = *reinterpret_cast<uint8_t* const*>(att + 0x110);
        if (!obj || *reinterpret_cast<const uintptr_t*>(obj) != kChrAttachmentVtable)
            continue;
        void* child = *reinterpret_cast<void* const*>(obj + 8);
        if (child)
        {
            g_casterAttachments++;
            CaptureCharacterTree(child, matrix, depth + 1, alloc, 0, fromCaster);
        }
    }
}

void CaptureCasterCharacters(uint8_t* renderer)
{
    if (*reinterpret_cast<const int*>(kShadowPrepGlobal) == 0)
        return;
    const uint8_t* list = renderer + kRdLevelLights + 16;
    auto** lights = *reinterpret_cast<uint8_t** const*>(list);
    const int count = *reinterpret_cast<const int*>(list + 8);
    if (!lights)
        return;
    std::vector<uintptr_t> done;
    for (int i = 0; i < count; i++)
    {
        uint8_t* light = lights[i];
        if (!light || !(*reinterpret_cast<const uint32_t*>(light + kLightFlags) & 0x10))
            continue;
        auto** frustums = *reinterpret_cast<uint8_t** const*>(light + kLightFrustums);
        for (int k = 0; frustums && k < 8 && frustums[k]; k++)
        {
            const uint8_t* casters = *reinterpret_cast<const uint8_t* const*>(frustums[k] + kFrustumCasters);
            if (!casters)
                continue;
            auto** data = *reinterpret_cast<uint8_t** const*>(casters);
            const int n = *reinterpret_cast<const int*>(casters + 8);
            for (int c = 0; c < n && data; c++)
            {
                uint8_t* node = data[c];
                if (!node || *reinterpret_cast<const uintptr_t*>(node) != RenderProxyNodeVtable())
                    continue;
                if (std::find(done.begin(), done.end(), reinterpret_cast<uintptr_t>(node)) != done.end())
                    continue;
                done.push_back(reinterpret_cast<uintptr_t>(node));
                g_casterNodes++;
                const uint8_t* proxy = node - 8;
                auto** slotsBegin = *reinterpret_cast<uint8_t** const*>(proxy + 0x48);
                auto** slotsEnd = *reinterpret_cast<uint8_t** const*>(proxy + 0x50);
                for (int s = 0; slotsBegin && slotsBegin + s < slotsEnd && s < 64; s++)
                {
                    if (!slotsBegin[s] || !*reinterpret_cast<void* const*>(slotsBegin[s] + 0x78))
                        continue;
                    // IRenderNode slot 3 (GetEntityCharacter): the character and the slot's world matrix.
                    float m[12] = {};
                    using GetCharFn = void*(__fastcall*)(void*, int, float*, bool);
                    void* ch = reinterpret_cast<GetCharFn>((*reinterpret_cast<void***>(node))[3])(node, s, m, false);
                    if (ch)
                        CaptureCharacterTree(ch, m, 0, MainPoseAlloc, 0, true);
                }
            }
        }
    }
}

// Called on main with the render thread idle, right before the frame is queued.
void PrepareSkinning(uintptr_t renderer)
{
    if (g_poseCache.empty() && g_frameObjects.empty())
        return;
    for (const PoseEntry& e : g_poseCache)
    {
        if (e.hit)
            for (ShadowSkin& s : g_shadowSkins)
                if (s.skin == e.skin)
                    s.seen = g_frame;
        if (!e.skin || !e.bones || e.arrayBones == 0)
            continue;
        const size_t bytes = static_cast<size_t>(e.arrayBones) * kQuatTSSize;
        PrevPoseData& dst = g_prevPoseMap[e.skin];
        if (dst.frame != g_poseFrame || e.lod < dst.lod || (e.lod == dst.lod && e.arrayBones > dst.arrayBones))
        {
            dst.frame = g_poseFrame;
            dst.lod = e.lod;
            dst.arrayBones = e.arrayBones;
            for (int k = 0; k < 2; k++)
            {
                if (e.quats[k])
                {
                    dst.quats[k].resize(bytes);
                    memcpy(dst.quats[k].data(), e.quats[k], bytes);
                }
                else
                    dst.quats[k].clear();
            }
        }
    }
    for (auto it = g_prevPoseMap.begin(); it != g_prevPoseMap.end();)
    {
        if (g_poseFrame - it->second.frame > 60)
            it = g_prevPoseMap.erase(it);
        else
            ++it;
    }
    g_poseFrame++;
    g_poseCache.clear();
    g_rtPoseUsed = 0;
    g_mainPoseUsed = 0;
    CaptureObjectPoses(g_frameObjects, MainPoseAlloc);
    if (!g_shadowBarrier)
    {
        CaptureCasterCharacters(reinterpret_cast<uint8_t*>(renderer));
        CaptureShadowSkins();
    }
}

// Render thread, main still held: characters the flush itself put on render objects (shadow casters
// gathered by shadow prep) are skinned only after main is released, so take their poses now.
void CaptureRtPoses()
{
    if (g_async)
        CaptureObjectPoses(g_rtFrameObjects, RtPoseAlloc);
    else
        g_rtFrameObjects.clear();
}

extern "C" void __fastcall DeferredCharClearModel(void* self)
{
    if (DeferCharacterOpsNow())
    {
        g_pendingReleases.push_back({g_charClearModel, self, 0});
        g_releaseDeferred++;
        return;
    }
    ForgetShadowSkin(self);
    reinterpret_cast<void(__fastcall*)(void*)>(g_charClearModel)(self);
}

extern "C" void __fastcall DeferredSkinClearModel(void* self)
{
    if (DeferCharacterOpsNow())
    {
        g_pendingReleases.push_back({g_skinClearModel, self, 0});
        g_releaseDeferred++;
        return;
    }
    ForgetShadowSkin(self);
    reinterpret_cast<void(__fastcall*)(void*)>(g_skinClearModel)(self);
}

// Level change: unloading frees meshes, materials and the terrain the in-flight flush may still draw, and its leak
// check walked the material list while the render thread deleted a material (null vtable, 0x300E8F9C). Before
// UnloadLevel and LoadLevel the render thread goes idle and the deferred calls run against the old level; frames stay
// synchronous until 30 frames after PostLoadLevel. C3DEngine vtable 0x301D37E8: IProcess slots 0-5, then
// SetLevelPath 6, LoadLevel 7, InitLevelForEditor 8, UnloadLevel 9, PostLoadLevel 10 (Mod SDK order, checked against
// the known Update/RenderWorld/OnFrameStart entries).
using UnloadLevelFn = void(__fastcall*)(void*, bool);
using LoadLevelFn = bool(__fastcall*)(void*, const char*, const char*);
using PostLoadLevelFn = void(__fastcall*)(void*);
UnloadLevelFn g_origUnloadLevel;
LoadLevelFn g_origLoadLevel;
LoadLevelFn g_origInitLevelForEditor;
PostLoadLevelFn g_origPostLoadLevel;
uint64_t g_levelChanges;
bool g_cloudHiddenSavedValid = false;
int g_cloudHiddenSavedVal = 0;
int* g_cloudHiddenPtr = nullptr;

void BeginLevelChange()
{
    if (g_mode != 2 || GetCurrentThreadId() != g_mainThread)
        return;
    WaitIdlePublic(297);
    RunPendingGc();
    RunPendingMaterialDeletes();
    ClearPrevPoses();
    g_shadowSkins.clear();
    g_rtShadowSkins.clear();
    g_poseCache.clear();
    g_rtPoseUsed = 0;
    g_mainPoseUsed = 0;
    g_levelChange = true;
}

void __fastcall HookUnloadLevel(void* engine, bool force)
{
    BeginLevelChange();
    ReleasePbrLevelCache();
    g_levelChanges++;
    Dx12SetCloudLevel("");
    g_origUnloadLevel(engine, force);
}

bool __fastcall HookLoadLevel(void* engine, const char* folder, const char* mission)
{
    BeginLevelChange();
    ReleasePbrLevelCache();
    Dx12PipelinesForLevel(folder);
    Dx12SetCloudLevel(folder);
    PbrScanAsync(); // the .pbr companions (Pbr.cpp): new imports since the last level (non-blocking)
    return g_origLoadLevel(engine, folder, mission);
}

bool __fastcall HookInitLevelForEditor(void* engine, const char* folder, const char* mission)
{
    BeginLevelChange();
    ReleasePbrLevelCache();
    Dx12PipelinesForLevel(folder);
    Dx12SetCloudLevel(folder);
    PbrScanAsync();
    return g_origInitLevelForEditor(engine, folder, mission);
}

// The level-loading profiler (e_profile_level_loading, default 1): C3DEngine slot 173 opens a section (pushes it
// on one global stack, count 0x3022B944, entries 0x3022B950) and slot 174 closes it (pops, charges the parent).
// Nothing else touches that stack, and both are reached only through the vtable. The renderer opens sections around
// texture loads (CryRenderD3D10+0xFD5B0), which with CryMT run on the render thread while main opens its own: the
// stack has no lock, and main's top entry was read as null (crash at Cry3DEngine+0xFC180 / +0xF501B, frame 144,
// reports crash_20261107_225147 and crash_20261110_034114). Only the thread that loaded Cry3DEngine (main) keeps
// profiling; other threads get the profiler's own "off" answer (start returns 0, end does nothing).
using LoadSectionStartFn = uintptr_t(__fastcall*)(void*, void*, const char*);
using LoadSectionEndFn = void(__fastcall*)(void*, void*);
LoadSectionStartFn g_origLoadSectionStart;
LoadSectionEndFn g_origLoadSectionEnd;
DWORD g_loadProfileThread;

uintptr_t __fastcall HookLoadSectionStart(void* engine, void* section, const char* name)
{
    if (GetCurrentThreadId() != g_loadProfileThread)
    {
        g_loadSectionsSkipped++;
        return 0;
    }
    return g_origLoadSectionStart(engine, section, name);
}

void __fastcall HookLoadSectionEnd(void* engine, void* section)
{
    if (GetCurrentThreadId() == g_loadProfileThread)
        g_origLoadSectionEnd(engine, section);
}

void __fastcall HookPostLoadLevel(void* engine)
{
    g_origPostLoadLevel(engine);
    if (g_mode == 2 && GetCurrentThreadId() == g_mainThread)
        WaitIdlePublic(298);
    g_levelChange = false;
    g_syncUntilFrame = g_frame + 30;
}

void RunPendingGc()
{
    for (const PendingOp& op : g_pendingReleases)
    {
        if (op.fn == g_charDeletingDtor || op.fn == g_skinDeletingDtor || op.fn == g_charClearModel || op.fn == g_skinClearModel)
            ForgetShadowSkin(op.self);
        reinterpret_cast<void(__fastcall*)(void*, uint64_t)>(op.fn)(op.self, op.arg);
    }
    g_pendingReleases.clear();
    if (g_pendingTerrain)
    {
        // After a level change the recorded terrain is gone (crashed in its node loop, 0x300A7DC4): only the current one.
        if (g_pendingTerrain == *reinterpret_cast<void* const*>(kTerrainGlobal))
            reinterpret_cast<void(__fastcall*)(void*)>(kTerrainUnloadFn)(g_pendingTerrain);
        else
            g_gcDropped++;
        g_pendingTerrain = nullptr;
    }
    if (g_pendingTmpPool)
    {
        reinterpret_cast<void(__fastcall*)(void*, char)>(kTmpPoolFn)(g_pendingTmpPool, g_pendingTmpPoolAll ? 1 : 0);
        g_pendingTmpPool = nullptr;
        g_pendingTmpPoolAll = false;
    }
}

extern "C" void __fastcall DeferTerrainUnload(void* terrain)
{
    if (g_mode == 2 && g_async && GetCurrentThreadId() == g_mainThread)
    {
        g_pendingTerrain = terrain;
        g_gcDeferred++;
        return;
    }
    reinterpret_cast<void(__fastcall*)(void*)>(kTerrainUnloadFn)(terrain);
}

extern "C" void __fastcall DeferTmpPool(void* engine, char all)
{
    if (g_mode == 2 && g_async && GetCurrentThreadId() == g_mainThread)
    {
        g_pendingTmpPool = engine;
        g_pendingTmpPoolAll = g_pendingTmpPoolAll || all;
        g_gcDeferred++;
        return;
    }
    reinterpret_cast<void(__fastcall*)(void*, char)>(kTmpPoolFn)(engine, all);
}

extern "C" void ScenePush(uintptr_t ret)
{
    auto* s = static_cast<PreStack*>(TlsGetValue(g_sceneTls));
    if (!s)
    {
        s = static_cast<PreStack*>(calloc(1, sizeof(PreStack)));
        TlsSetValue(g_sceneTls, s);
    }
    // RenderScene starts with UpdateLightSources (0x3010E8BE) and CTerrain::UpdateNodesIncrementaly
    // (0x3010E9E1), which recycle lights and terrain nodes the previous flush still uses: fence here.
    // In fill mode EF_StartEf (slot 112, called at 0x3010E8B5 before both) is the sync point, and the
    // pending releases run at dispatch instead.
    if (s->depth == 0 && GetCurrentThreadId() == g_mainThread && !g_fillOn)
    {
        WaitIdlePublic(297);
        RunPendingGc();
    }
    // Diagnosis (the editor crash): main's scene starts with the 3D engine's lights as the engine cube left them?
    if (s->depth == 0 && GetCurrentThreadId() == g_mainThread && g_cubeLightsAfterSet.exchange(false, std::memory_order_acq_rel))
    {
        const EngineLightState now = ReadEngineLights();
        if (memcmp(&now, &g_cubeLightsAfter, sizeof(now)) != 0 && ++g_sceneAfterCubeDiff <= 12)
            FocusLog("frame %llu: main's scene, 3D engine lights %llx %d/%d (+%d, %d) cams %llx %d/%d (the cube left %llx %d/%d (+%d, %d) cams %llx %d/%d)",
                     static_cast<unsigned long long>(g_frame), static_cast<unsigned long long>(now.list), now.count, now.capacity, now.added,
                     now.total, static_cast<unsigned long long>(now.cams), now.camCount, now.camCapacity,
                     static_cast<unsigned long long>(g_cubeLightsAfter.list), g_cubeLightsAfter.count, g_cubeLightsAfter.capacity,
                     g_cubeLightsAfter.added, g_cubeLightsAfter.total, static_cast<unsigned long long>(g_cubeLightsAfter.cams),
                     g_cubeLightsAfter.camCount, g_cubeLightsAfter.camCapacity);
    }
    if (s->depth == 0 && GetCurrentThreadId() == g_mainThread && !g_cloudHiddenSavedValid && Dx12ShouldHideVanillaClouds())
    {
        if (const auto cvars3d = *reinterpret_cast<const uintptr_t*>(k3DCVarsGlobal))
        {
            auto* eClouds = reinterpret_cast<int*>(cvars3d + 0x23C); // e_clouds (6156 & Wars 6729)
            g_cloudHiddenPtr = eClouds;
            g_cloudHiddenSavedVal = *eClouds;
            g_cloudHiddenSavedValid = true;
            *eClouds = 0;
        }
    }
    s->ret[s->depth++] = ret;
    if (GetCurrentThreadId() == g_mainThread)
    {
        g_prevPoseGate.mainTid = g_mainThread;
        g_prevPoseGate.mainSceneDepth = static_cast<uint32_t>(s->depth);
    }
}

extern "C" uintptr_t ScenePop()
{
    auto* s = static_cast<PreStack*>(TlsGetValue(g_sceneTls));
    const uintptr_t ret = s->ret[--s->depth];
    if (GetCurrentThreadId() == g_mainThread)
        g_prevPoseGate.mainSceneDepth = static_cast<uint32_t>(s->depth);
    if (s->depth == 0 && GetCurrentThreadId() == g_mainThread && g_cloudHiddenSavedValid)
    {
        if (g_cloudHiddenPtr)
            *g_cloudHiddenPtr = g_cloudHiddenSavedVal;
        g_cloudHiddenPtr = nullptr;
        g_cloudHiddenSavedValid = false;
    }
    if (g_sceneSync && GetCurrentThreadId() == g_mainThread)
        WaitIdlePublic(299);
    if (s->depth == 0 && GetCurrentThreadId() == g_mainThread)
    {
        EarlyFenceWait(3);
        if (g_levelWatch)
            LevelWatchArm(true);
    }
    return ret;
}

// C3DEngine::RenderWorld (0x30110E10): with CRYMT_WORLDSYNC main waits when it returns.
DWORD g_worldTls = TLS_OUT_OF_INDEXES;
bool g_worldSync;

void CensusBegin();

// Main, before its RenderWorld with the early barrier: until the last dispatched flush's shadow prep is done (or the
// whole flush command has run).
void WaitShadowPrep(int site = 0)
{
    if (g_shadowBarrier || g_mode != 2 || !g_async)
        return;
    g_shadowFenceChecks[site]++;
    if (g_shadowDoneSeq.load(std::memory_order_acquire) == g_frameSeq || g_read.load(std::memory_order_acquire) > g_flushCmdIndex)
        return;
    const int64_t start = Now();
    for (uint32_t spin = 0;; spin++)
    {
        if (g_shadowDoneSeq.load(std::memory_order_acquire) == g_frameSeq || g_read.load(std::memory_order_acquire) > g_flushCmdIndex)
            break;
        _mm_pause();
        if ((spin & 0xFFF) == 0xFFF)
            PumpSentMessages();
    }
    g_shadowFenceWaits[site]++;
    g_shadowFenceTicks[site] += Now() - start;
}

extern "C" void WorldPush(uintptr_t ret)
{
    auto* s = static_cast<PreStack*>(TlsGetValue(g_worldTls));
    if (!s)
    {
        s = static_cast<PreStack*>(calloc(1, sizeof(PreStack)));
        TlsSetValue(g_worldTls, s);
    }
    if (s->depth == 0 && GetCurrentThreadId() == g_mainThread)
    {
        g_mainInWorld.store(true, std::memory_order_release);
        g_prevPoseGate.mainTid = g_mainThread;
        g_prevPoseGate.mainInWorld = 1u;
        if (g_levelWatch && !g_threadLevel)
            LevelWatchArm(false);
        WaitShadowPrep();
        CheckRenderLevels();
        CensusBegin();
        if (g_fillOn && g_mode == 2)
        {
            g_fillWindow = true;
            // The other half's proxies belong to the previous frame, whose commands ran before its dispatch.
            g_proxyHalf ^= 1;
            g_proxyUsed = 0;
        }
    }
    s->ret[s->depth++] = ret;
}

extern "C" uintptr_t WorldPop()
{
    auto* s = static_cast<PreStack*>(TlsGetValue(g_worldTls));
    const uintptr_t ret = s->ret[--s->depth];
    if (s->depth == 0 && GetCurrentThreadId() == g_mainThread)
    {
        g_mainInWorld.store(false, std::memory_order_release);
        g_prevPoseGate.mainInWorld = 0u;
    }
    if (g_worldSync && GetCurrentThreadId() == g_mainThread)
        WaitIdlePublic(298);
    return ret;
}

extern "C" void WorldThunk();
asm(R"(
.intel_syntax noprefix
.text
.globl WorldThunk
WorldThunk:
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
    call WorldPush
    movups xmm0, [rsp+0x20]
    movups xmm1, [rsp+0x30]
    movups xmm2, [rsp+0x40]
    movups xmm3, [rsp+0x50]
    add rsp, 0x68
    pop r9
    pop r8
    pop rdx
    pop rcx
    lea rax, [rip+WorldPost]
    mov [rsp], rax
    movabs rax, 0x30110E10
    jmp rax
WorldPost:
    sub rsp, 0x40
    mov [rsp+0x20], rax
    movups [rsp+0x28], xmm0
    call WorldPop
    mov r11, rax
    mov rax, [rsp+0x20]
    movups xmm0, [rsp+0x28]
    add rsp, 0x40
    jmp r11
.att_syntax prefix
)");

extern "C" void SceneThunk();
asm(R"(
.intel_syntax noprefix
.text
.globl SceneThunk
SceneThunk:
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
    call ScenePush
    movups xmm0, [rsp+0x20]
    movups xmm1, [rsp+0x30]
    movups xmm2, [rsp+0x40]
    movups xmm3, [rsp+0x50]
    add rsp, 0x68
    pop r9
    pop r8
    pop rdx
    pop rcx
    lea rax, [rip+ScenePost]
    mov [rsp], rax
    movabs rax, 0x3010E590
    jmp rax
ScenePost:
    sub rsp, 0x40
    mov [rsp+0x20], rax
    movups [rsp+0x28], xmm0
    call ScenePop
    mov r11, rax
    mov rax, [rsp+0x20]
    movups xmm0, [rsp+0x28]
    add rsp, 0x40
    jmp r11
.att_syntax prefix
)");

extern "C" void PreThunk();
asm(R"(
.intel_syntax noprefix
.text
.globl PreThunk
PreThunk:
    push rcx
    push rdx
    push r8
    push r9
    sub rsp, 0x28
    mov rcx, [rsp+0x48]
    call PrePush
    add rsp, 0x28
    pop r9
    pop r8
    pop rdx
    pop rcx
    lea rax, [rip+PrePost]
    mov [rsp], rax
    movabs rax, 0x380A6D20
    jmp rax
PrePost:
    sub rsp, 0x40
    mov [rsp+0x20], rax
    movups [rsp+0x28], xmm0
    mov rcx, r13
    call PrePop
    mov r11, rax
    mov rax, [rsp+0x20]
    movups xmm0, [rsp+0x28]
    add rsp, 0x40
    jmp r11
.att_syntax prefix
)");
