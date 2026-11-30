// CryMT: renderer call gate and render thread for Crysis 1.2.1 (build 6156, Bin64, DX10).
// Replaces the IRenderer vtable of CryRenderD3D10.dll in memory. Mode 0 records what the main
// thread calls on the renderer, mode 1 runs EF_EndEf3D on a worker while main waits, mode 2 runs
// renderer work on a render thread from a command queue and waits only when main needs renderer state.
#include <windows.h>
#include <d3d10.h>
#include <d3d11.h>
#include <tlhelp32.h>
#include <dbghelp.h>
#include <psapi.h>
#include <winternl.h>
#include <xmmintrin.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <map>
#include <unordered_map>
#include <vector>

#include "Crysis6156.h"
#include "Dlss.h"
#include "DlssScene.h"
#include "GiControl.h"
#include "MemoryFix.h"
#include "Paths.h"
#include "Pbr.h"
#include "RenderDocCapture.h"
#include "RenderLevelSites.h"
#include "RendererClasses6156.h"
#include "Window.h"
#include "ZPass.h"
using namespace ce2;

// D3DLayer.cpp: the D3D10 layer, the command stream and the D3D12 back end.
void Dx12PbrStats(uint64_t* binds, int* materials); // D3D12Backend.cpp: the .pbr companions bound
void D3DLayerOnDll(const wchar_t* name, size_t chars, uintptr_t base);
void D3DLayerFrame(void* device);
void D3DLayerWriteStats();
void D3DLayerResetStats();
void D3DLayerSetHoldKeep(int v);
bool D3DLayerPacketsAvailable(); // the renderer's device is on the D3D12 back end
void D3DLayerSceneDone(const DlssSceneInfo* info);
void D3DLayerCamera(const DlssSceneInfo* info);
void D3DLayerPassName(const char* text); // a pass name for frame debuggers, in stream order (null ends it)
bool D3DLayerDlssScreen(uint32_t* width, uint32_t* height);
void Dx12CaptureNow(int frames, int flags); // D3D12Backend.cpp: the capture key
void Dx12SetObjectMotion(bool on);           // D3D12Backend.cpp: object velocities in DLSS's motion vectors
bool Dx12DlssActive();                       // D3D12Backend.cpp: DLSS runs (Streamline started on an RTX card)
bool Dx12GtaoConfigured();                    // D3D12Backend.cpp: the GI on with GTAO in place of the engine's SSAO
int Dx12AaMode();                            // D3D12Backend.cpp: the anti-aliasing mode now (GiControl.h kAa*)
bool D3DLayerScreen(uint32_t* width, uint32_t* height);
extern uint64_t g_gcDeferred;
extern uint64_t g_releaseDeferred;
void RunDeferredFrees();
extern uint64_t g_freesDeferred;
extern uint64_t g_posePrepared;
extern uint64_t g_poseHits;
extern uint64_t g_poseMisses;
extern uint64_t g_poseMissesLate;
struct LateMiss
{
    uintptr_t vtable, ret, obj;
    int lod;
};
constexpr uint64_t kLateMissLog = 16;
extern LateMiss g_lateMiss[kLateMissLog];
void PrintShadowSkins(FILE* f);
namespace
{
void NoteSyncUnderLock(int reason);
void TrackEngineLocks();
bool ReleaseEngineLockForWait();
void RetakeEngineLock();
int g_mainEngineLocks;           // engine critical sections held by main (TrackEngineLocks)
uint64_t g_engineLockWaits;       // main or the render thread waited for the other on the engine lock
uint64_t g_syncUnderLock;         // main waits for the render thread while holding one
int g_syncUnderLockReason[8];
uint64_t g_syncUnderLockCount[8];
} // namespace
void WriteCensus(FILE* f);
void WriteFillSyncSites(FILE* f);
void ProbeCompare();
void ProbeFlushStart();
void WriteProbe(FILE* f);
void FlushLightsBegin();
void CarryBack(bool frustumsOnly);
void WriteCarryStats(FILE* f);
extern bool g_carryMainWins;
void FrustumLogWrite(int phase);
extern bool g_frustumLogOn;
bool g_frustumTest; // CRYMT_FRUSTUMTEST, see ProbeSnapshot
void (*g_translateProxies)(uint64_t* regs, int nregs, uint64_t* stack, int nstack); // set by InstallProxyHooks
uint64_t g_flushLightsCopied; // fill mode light copies (FlushLightsBegin)
int g_flushOceanFlags = -1;   // the 3D engine's ocean render flags as the flush found them at its start (OceanFlagsHook)
uint64_t g_oceanFlagReads, g_oceanFlagRaced;
uint64_t g_lightIdChecks;     // EF_ADDDlight ids emulated by main and checked on the render thread
uint64_t g_lightIdMismatch;
const char* RendererMethodName(int method);
void WaitIdlePublic(int reason);
uint64_t g_particleDeferred;      // particle emitter/container destructions queued (PatchParticleDelete)
uint32_t g_innerFlagValue[8];     // flags of RenderWorld's inner render passes (RenderInnerHook)
uint64_t g_innerFlagCount[8];
extern std::vector<uintptr_t> g_frameObjects;
extern std::vector<uintptr_t> g_rtFrameObjects;
void PrepareSkinning(uintptr_t renderer);
void RunPendingGc();
void RunPendingMaterialDeletes();
void SnapshotTimer();

namespace
{
constexpr int kMaxSlots = 512;
// Methods of the other renderer classes (logs\mt\census_vtables.txt), numbered in file order; their sync
// points are reported as reason kMethodReasonBase + method number.
constexpr int kRendererMethodMax = 8192;
constexpr int kMethodReasonBase = 1024;
constexpr int kMaxSyncReasons = kMethodReasonBase + kRendererMethodMax;
constexpr size_t kStubSize = 32;
// Stack arguments carried by queued and replayed calls (ReplayCall copies this many); slot 126, the render
// mesh constructor at 0x381042E0, takes 17 arguments.
constexpr int kStackArgs = 24;
// Paths of the fault and hang reports, made before anything can fault (no allocation in the handlers).
std::string g_faultPath, g_hangPath;
// A minidump of an unhandled crash (a contributor's patch, GetMainViewport.patch, 2026-11-14): logs\mt\crymt_crash.dmp and
// how its writing went (crymt_dump.txt); the filter is set again every second, as the engine sets its own.
std::wstring g_dumpPath, g_dumpStatusPath;
// The filters that took the top from CryMT's, newest first (the one found at the first install stays last). A filter that
// displaces CryMT's usually chains back to it (a C runtime's remembers the one it replaced): remembering only the newest
// made a loop (Sandbox X, 2026-11-19: XINPUT1_3's CRT filter and CryMT's called each other forever, 100 % CPU). Each entry
// into CryMT's filter on a thread passes the crash to the next one in this list, so every filter runs once.
constexpr int kMaxForeignFilters = 8;
std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> g_foreignFilters[kMaxForeignFilters];
std::atomic<int> g_foreignFilterCount{0};
volatile LONG g_dumpWriting;
void EnsureUnhandledExceptionFilter();
// The Sandbox Editor (Editor.exe / EditorLauncher.exe, or CRYMT_EDITOR=1): its previews and wireframe views share the
// device and the renderer with the level's viewport (DlssCamera takes only the main one there).
bool g_editor;


// Renderer fields read by the shadowed getters.

enum Policy : uint8_t
{
    kSync = 0, // main waits for the render thread, then calls the renderer itself
    kDirect,   // reads state that queued work does not change
    kDefer,    // void call with arguments passed by value, replayed on the render thread
    kSpecial,
};

struct alignas(16) CallFrame
{
    uint64_t rcx, rdx, r8, r9;
    uint8_t xmm[4][16];
    uint64_t rax;
};
static_assert(offsetof(CallFrame, xmm) == 0x20 && offsetof(CallFrame, rax) == 0x60, "layout used by asm");

enum class Kind : uint32_t
{
    Call,
    DrawDynVB,
    ProxyGet,  // payload ProxyObj*: create the real temp object
    ProxyCall, // payload ProxySnap*: write the image into the real object, pass it in the given register
};

struct Command
{
    Kind kind;
    uint32_t slot;
    uint32_t mxcsr;
    uint32_t count;
    void* target;
    const void* payload;
    CallFrame regs;
    uint64_t stack[kStackArgs];
};

struct SlotStats
{
    uint64_t calls;
    uint64_t framesSeen;
    uint64_t firstSum;
    uint64_t stamp;
};

struct SyncStats
{
    uint64_t waits;
    uint64_t waitTicks;
    uint64_t first;
    uint64_t firstTicks;
};

void* g_orig[kMaxSlots];
uint8_t g_policy[kMaxSlots];
SlotStats g_slots[kMaxSlots];
SyncStats g_sync[kMaxSyncReasons];
int g_slotCount;
DWORD g_mainThread;
uint64_t g_loadSectionsSkipped; // level-loading profiler sections opened off the loading thread (HookLoadSectionStart)
int g_depth;
int g_mode;
bool g_inWindow;
uint64_t g_frame;
int64_t g_windowStart;
uint64_t g_renderSum;
uint64_t g_windowSum;
uint64_t g_otherEndEf;
double g_qpcToMs;
char g_setupLog[8192]; // 2048 was full in long editor sessions (the .pbr scan's line was lost, 2026-11-26)
uint64_t g_pbrLookups, g_pbrFound, g_pbrRegistered; // PbrRegisterTick: albedo lookups, found loaded, _ra registrations

struct TraceEntry
{
    uint32_t slot;
    uintptr_t ret;
    uint64_t arg;
    int64_t time;
};
constexpr int kMaxTrace = 20000;
TraceEntry g_trace[kMaxTrace];
int g_traceCount;
uint64_t g_traceFrame = 3000;
uint64_t g_queryHist[256];

// Render thread state (mode 2). The ring is written by main and read by the render thread.
constexpr uint64_t kRingSize = 8192;
constexpr size_t kArenaSize = 32 * 1024 * 1024;
Command g_ring[kRingSize];
std::atomic<uint64_t> g_read{0};
std::atomic<uint64_t> g_write{0};
std::atomic<int> g_rtSleeping{0};
HANDLE g_rtWake;
HANDLE g_rtThread;
bool g_async;
uint8_t* g_arena;
size_t g_arenaUsed;
const void* g_dynPtr;
uint32_t g_dynVerts;
uintptr_t g_renderer;
// The editor's main viewport (GetMainViewport.patch): gRenDev and its viewport rectangle as the root EndEf3D found them;
// a camera on another renderer or viewport (a preview) is not the scene's.
std::atomic<uintptr_t> g_mainRenderer{};
std::atomic<uint64_t> g_mainViewport{};
bool ValidViewportRect(const int* vp)
{
    return vp[0] >= -32768 && vp[0] <= 32767 && vp[1] >= -32768 && vp[1] <= 32767 && vp[2] > 0 && vp[2] <= 65535 && vp[3] > 0 &&
           vp[3] <= 65535;
}
uint64_t PackViewportRect(const int* vp)
{
    return static_cast<uint64_t>(static_cast<uint16_t>(vp[0])) | static_cast<uint64_t>(static_cast<uint16_t>(vp[1])) << 16 |
           static_cast<uint64_t>(static_cast<uint16_t>(vp[2])) << 32 | static_cast<uint64_t>(static_cast<uint16_t>(vp[3])) << 48;
}
uint8_t g_shadowFog;
int g_shadowFrameId;
int g_shadowFrameIdAll;
int g_shadowLevel;
bool g_firstSyncSeen;
int64_t g_dispatchTime;
uint64_t g_mainWaitTicks;
std::atomic<uint64_t> g_rtBusyTicks{0};
std::atomic<uint64_t> g_rtEndEfTicks{0};
uint64_t g_commands;
uint64_t g_ringFullWaits;
uint64_t g_arenaFullWaits;
int g_level = 2;

// ID3D10Device calls made by the main thread while the render thread may be running.
constexpr int kMaxDevSlots = 128;
constexpr int kMaxDevSites = 256;
void* g_devOrig[kMaxDevSlots];
int g_devSlotCount;
uint64_t g_devCallsOther; // device calls from threads other than main and the render thread (CRYMT_DEVGATE)
struct DevSite
{
    uint32_t method;
    uintptr_t ret;
    uint64_t count;
};
DevSite g_devSites[kMaxDevSites];
int g_devSiteCount;
uint64_t g_devCallsAsync;
DWORD g_rtTid;

// The physics turn (CRYMT_PHYSTURN: main's entity update and the render thread's particles taking turns at CryPhysics)
// was removed 2026-11-15: the level start stalled 24 s or hung; the particle rays below replaced it. Kept at git tag
// experiments-2026-11-15.

// Particles' object collisions from the render thread. CryPhysics has two caller slots (static blocks at 0x353DD510,
// 0x313B8 each, a lock at +0x313B4); the 3D engine's particle ray (FUN_30074040) passes slot 1 explicitly, the slot
// of the physics thread, and deadlocked against main's physics calls (main spinning on the world lock +0x2938, the
// render thread on slot 1's lock; 2026-11-11, and twice in the user's play on 2026-11-12). On the render thread its
// object flags (0x20 static, 0x40 dynamic) are dropped: terrain collisions stay (the 3D engine's own terrain ray, no
// CryPhysics), particles may pass through objects. CRYMT_PARTICLERAYS=1 keeps them (the old behaviour).
constexpr uintptr_t kParticleRayFn = 0x30074040;
constexpr uintptr_t kParticleRaySites[] = {0x300460C7, 0x3004689D};
bool g_particleObjectRays;
uint64_t g_particleRaysTrimmed;

bool ParticleRayHook(uint64_t a, float* hit, const float* from, const float* to, float length, uint64_t flags)
{
    using Fn = bool (*)(uint64_t, float*, const float*, const float*, float, uint64_t);
    if (!g_particleObjectRays && (flags & 0x60) && GetCurrentThreadId() == g_rtTid)
    {
        flags &= ~uint64_t{0x60};
        g_particleRaysTrimmed++;
    }
    return reinterpret_cast<Fn>(kParticleRayFn)(a, hit, from, to, length, flags);
}
// The flush calls back into Cry3DEngine (water reflections, FUN_300eefe0) only from the preprocess
// stage, FUN_380a6d20 called at 0x380AA61F. Main may run ahead once that call has returned.
int g_rtDepth;
uint64_t g_rtFrameSeq;
std::atomic<uint64_t> g_preDoneSeq{0};
// CRYMT_EARLYBARRIER: main is released after preprocess; shadow prep (its callbacks into Cry3DEngine: terrain sectors,
// casters) runs on while main finishes the frame and runs the next one's game update. Main's next RenderWorld (the
// engine's pass state: camera, recursion level, terrain LOD) waits for this sequence (WaitShadowPrep).
std::atomic<uint64_t> g_shadowDoneSeq{0};
uint64_t g_shadowFenceWaits[4], g_shadowFenceTicks[4], g_shadowFenceChecks[4]; // RenderWorld, entity update, terrain, AI update
bool g_shadowBarrier = true; // main waits until shadow prep is done unless CRYMT_EARLYBARRIER is set
// The early release for the flush the render thread runs (set when it starts): not in the warm-up frames, where main
// does not take the frame's poses in advance (PrepareSkinning), so the barrier holds main while shadow prep skins.
bool g_rtEarly;
int64_t g_preDoneTime;
uint64_t g_frameSeq;
uint64_t g_flushCmdIndex;
uint64_t g_preWaitTicks;
// Diagnostic CRYMT_EARLYFENCE=<point> with the early barrier: main waits for shadow prep at that point (1 right after
// the release in HookEndEf3D, 2 at the end of HookEndEf3D, 3 when RenderScene returns on main), to find which of
// main's steps after the release clashes with shadow prep.
int EarlyFencePoint()
{
    static const int point = [] {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"CRYMT_EARLYFENCE", v, 8) ? _wtoi(v) : 0;
    }();
    return point;
}

void EarlyFenceWait(int point)
{
    if (g_shadowBarrier || EarlyFencePoint() != point)
        return;
    while (g_shadowDoneSeq.load(std::memory_order_acquire) != g_frameSeq && g_read.load(std::memory_order_acquire) <= g_flushCmdIndex)
        _mm_pause();
}

// Cry3DEngine keeps one global render recursion level (0x302008E0: -1 outside rendering, 0 in the main pass, +1 per
// nested pass), accessed at 100 sites (RenderLevelSites.h, from tools\prof\level_sites.py). The flush's callbacks into
// the engine on the render thread change it too (terrain shadow sectors: level+1 / level-1), so with the early barrier
// main's pop, main's own reads (RenderInner's tail, RegisterEntity) and the render thread's +1/-1 race; deferring
// main's pop was not enough (NOTES "Early barrier, option (b) tried"). Per-thread levels (CRYMT_THREADLEVEL, always with
// the early barrier): every site jumps to a copy of its instruction that uses the thread's TEB TlsSlots entry
// (gs:[0x1480 + 8 * index]) and jumps back. Threads start at -1; the render thread is at 0 while it runs a top-level
// flush, as the single-threaded engine is inside main's RenderScene.
volatile int* const kRenderLevel = reinterpret_cast<volatile int*>(0x302008E0);
DWORD g_levelTls = TLS_OUT_OF_INDEXES;
DWORD g_levelTlsReserved = TLS_OUT_OF_INDEXES; // taken in DllMain, before the engine and the drivers fill the 64 TEB slots
bool g_threadLevel;
char g_threadLevelWhy[96];
uint64_t g_levelChecks, g_levelSharedChanged, g_levelMainWrong, g_levelSharedFirst, g_levelMainFirst;

void SetThreadRenderLevel(int level)
{
    TlsSetValue(g_levelTls, reinterpret_cast<void*>(static_cast<uintptr_t>(static_cast<uint32_t>(level))));
}

int ThreadRenderLevel()
{
    return static_cast<int>(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(TlsGetValue(g_levelTls))));
}

// Main at its top-level RenderWorld: its own level is -1, and the shared one was never touched (no site missed).
void CheckRenderLevels()
{
    if (!g_threadLevel)
        return;
    g_levelChecks++;
    if (*kRenderLevel != -1 && g_levelSharedChanged++ == 0)
        g_levelSharedFirst = g_frame;
    if (ThreadRenderLevel() != -1 && g_levelMainWrong++ == 0)
        g_levelMainFirst = g_frame;
}

// Sets the slot of every thread the process has now (threads made later get -1 in DllMain).
void InitThreadLevels(DWORD index, int value)
{
    using QueryFn = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
    const auto query = reinterpret_cast<QueryFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (!query || snap == INVALID_HANDLE_VALUE)
        return;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
    {
        if (te.th32OwnerProcessID != GetCurrentProcessId())
            continue;
        HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!h)
            continue;
        struct
        {
            LONG exitStatus;
            void* teb;
            void* process;
            void* thread;
            ULONG_PTR affinity;
            LONG priority, basePriority;
        } info{};
        if (query(h, 0, &info, sizeof(info), nullptr) >= 0 && info.teb) // ThreadBasicInformation
            *reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(info.teb) + 0x1480 + 8 * index) = static_cast<uint32_t>(value);
        CloseHandle(h);
    }
    CloseHandle(snap);
}

// At Cry3DEngine's load, before its code runs.
bool InstallThreadLevel()
{
    for (const RenderLevelSite& s : kRenderLevelSites)
        if (memcmp(reinterpret_cast<const void*>(static_cast<uintptr_t>(s.va)), s.orig, s.len) != 0)
        {
            sprintf_s(g_threadLevelWhy, "site %X differs", s.va);
            return false;
        }
    const DWORD index = g_levelTlsReserved;
    if (index >= 64) // only the first 64 slots live in the TEB itself
    {
        sprintf_s(g_threadLevelWhy, "no TLS slot below 64 (got %lu)", index);
        return false;
    }
    size_t bytes = 0;
    for (const RenderLevelSite& s : kRenderLevelSites)
        bytes += s.newLen + 5;
    bytes = (bytes + 0xFFF) & ~size_t{0xFFF};
    uint8_t* cave = nullptr; // within rel32 reach of the sites (0x3002EAE0..0x301A9B3B)
    for (uintptr_t hint = 0x34000000; hint < 0x50000000 && !cave; hint += 0x10000)
        cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!cave)
    {
        sprintf_s(g_threadLevelWhy, "no memory near Cry3DEngine");
        return false;
    }
    const uint32_t disp = 0x1480 + 8 * index;
    uint8_t* stubs[std::size(kRenderLevelSites)];
    uint8_t* p = cave;
    for (size_t i = 0; i < std::size(kRenderLevelSites); i++)
    {
        const RenderLevelSite& s = kRenderLevelSites[i];
        stubs[i] = p;
        memcpy(p, s.code, s.newLen);
        memcpy(p + s.dispAt, &disp, 4);
        p += s.newLen;
        const int32_t back = static_cast<int32_t>(static_cast<intptr_t>(s.va) + s.len - reinterpret_cast<intptr_t>(p + 5));
        p[0] = 0xE9; // jmp back to the instruction after the site
        memcpy(p + 1, &back, 4);
        p += 5;
    }
    DWORD old;
    VirtualProtect(cave, bytes, PAGE_EXECUTE_READ, &old);
    g_levelTls = index; // from here DllMain gives new threads -1
    InitThreadLevels(index, *kRenderLevel);
    for (size_t i = 0; i < std::size(kRenderLevelSites); i++)
    {
        const RenderLevelSite& s = kRenderLevelSites[i];
        auto* site = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(s.va));
        VirtualProtect(site, s.len, PAGE_EXECUTE_READWRITE, &old);
        const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(stubs[i]) - reinterpret_cast<intptr_t>(site + 5));
        site[0] = 0xE9;
        memcpy(site + 1, &rel, 4);
        memset(site + 5, 0x90, s.len - 5);
        VirtualProtect(site, s.len, old, &old);
    }
    FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    return true;
}

extern bool g_levelWatch;
void LevelWatchArm(bool on);
extern DWORD g_rtTid;

// Render thread, when shadow prep of flush `seq` is done (or skipped).
void MarkShadowDone(uint64_t seq)
{
    g_shadowDoneSeq.store(seq, std::memory_order_release);
    if (g_levelWatch && GetCurrentThreadId() == g_rtTid)
        LevelWatchArm(true);
}

// Diagnostic CRYMT_LEVELWATCH=1: a hardware data breakpoint on the render recursion level, on main only, from
// RenderScene's return to the next top-level RenderWorld: which code reads or writes the level between frames.
bool g_levelWatch;
struct LevelHit
{
    uintptr_t at; // the instruction after the access (data breakpoints trap after it)
    uint64_t count;
    int level;
    bool rt;
    uint64_t frame;
    uintptr_t callers[5];
};
std::atomic<DWORD> g_levelHitOwner; // the thread inside OnLevelWatch: its own read of the level traps again
LevelHit g_levelHits[48];
int g_levelHitKinds;
uint64_t g_levelHitsTotal, g_levelHitsLost;

void LevelWatchArm(bool on)
{
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (on)
    {
        c.Dr0 = reinterpret_cast<DWORD64>(kRenderLevel);
        c.Dr7 = 1 | (3 << 16) | (3 << 18); // L0, read or write, 4 bytes
    }
    SetThreadContext(GetCurrentThread(), &c);
}

LONG CALLBACK OnLevelWatch(EXCEPTION_POINTERS* info)
{
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(info->ContextRecord->Dr6 & 1))
        return EXCEPTION_CONTINUE_SEARCH;
    info->ContextRecord->Dr6 = 0;
    const DWORD tid = GetCurrentThreadId();
    if (g_levelHitOwner.load(std::memory_order_relaxed) == tid)
        return EXCEPTION_CONTINUE_EXECUTION;
    const bool rt = tid == g_rtTid;
    for (DWORD none = 0; !g_levelHitOwner.compare_exchange_weak(none, tid, std::memory_order_acquire); none = 0)
        _mm_pause();
    struct Unlock
    {
        ~Unlock() { g_levelHitOwner.store(0, std::memory_order_release); }
    } unlock;
    g_levelHitsTotal++;
    const uintptr_t at = info->ContextRecord->Rip;
    for (int i = 0; i < g_levelHitKinds; i++)
        if (g_levelHits[i].at == at && g_levelHits[i].rt == rt)
        {
            g_levelHits[i].count++;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    if (g_levelHitKinds == static_cast<int>(std::size(g_levelHits)))
    {
        g_levelHitsLost++;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    LevelHit& h = g_levelHits[g_levelHitKinds++];
    h.at = at;
    h.count = 1;
    h.rt = rt;
    h.frame = g_frame;
    h.level = *kRenderLevel;
    CONTEXT ctx = *info->ContextRecord;
    for (int k = 0; k < 5 && ctx.Rip; k++)
    {
        DWORD64 imageBase = 0;
        RUNTIME_FUNCTION* fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
        if (!fn)
        {
            ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
            ctx.Rsp += 8;
        }
        else
        {
            void* handlerData = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx, &handlerData, &establisher, nullptr);
        }
        h.callers[k] = ctx.Rip;
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

void PrintModuleOffset(FILE* f, uintptr_t a)
{
    HMODULE mod = nullptr;
    char name[MAX_PATH] = "?";
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(a), &mod);
    if (mod)
        GetModuleFileNameA(mod, name, sizeof(name));
    const char* base = strrchr(name, '\\');
    fprintf(f, " %s+0x%llx", base ? base + 1 : name, static_cast<unsigned long long>(a - reinterpret_cast<uintptr_t>(mod)));
}
// Top-level flush phases on the render thread: start to the preprocess call, preprocess, shadow prep.
int64_t g_flushStartTick, g_phaseMark;
uint64_t g_phaseTicks[3], g_phaseFrames;
uint64_t g_shadowDrawTicks, g_shadowDraws; // nested flushes of PrepareDepthMap (the shadow map draws)
uint64_t g_preSignals;
uint64_t g_envCubeFaces, g_envCubeFull, g_envCubeTicks, g_envCubeSkips, g_envCubeSwaps, g_envDepthFreed; // EnvCubeUpdate
double g_envCubeFaceMs;   // a face's render-thread time, smoothed (the automatic rate)
int g_envCubeAutoRate = 1; // the automatic rate in use; how many flushes it chose each rate in (crymt_stats)
uint64_t g_envCubeAutoFlushes[9];
uint64_t g_envBoxChanges, g_envBoxFacesIn, g_envBoxFacesOut; // EnvBoxUpdate: room changes; faces handed a box / none
uint64_t g_envCubeRoomFaces; // EnvCubeUpdate: faces drawn in a room with CryMT's objects' view distance (EnvCubeViewDistSet)
// Main inside its top-level C3DEngine::RenderWorld (WorldPush / WorldPop): the flush is the scene's. The editor's previews
// (Material Editor, the asset browser's previews and thumbnails: Sandbox X, 2026-11-19) flush objects of their own outside
// it; the engine cube must not follow their cameras (EnvCubeUpdate, editor only). Flushes passed over: g_envCubeOffScene.
std::atomic<bool> g_mainInWorld{false};
uint64_t g_envCubeOffScene;
uint64_t g_envCubeLightLists[4]; // EnvCubeUpdate: renders that changed the renderer's level 0..3 light list
uint64_t g_cubePlayerHidden[4], g_cubePlayerMissed; // EnvCubeHidePlayer: faces by render nodes hidden (body, item, vehicle); no player found
// Diagnosis (the editor crash, reproduced by tools\prof\editor_toggle.ps1: fleet, game mode toggled, ~80 s; none with the
// cube off): what the cube render does to C3DEngine's dynamic light list (+0x760 pointer, +0x768 count, +0x76C capacity,
// +0x778 added, +0x780) and the lights' camera array (+0x7A8 pointer, +0x7B0 count, +0x7B4 capacity), which main's octree
// pass indexes by a light's +0x200 (FUN_301020B0 -> camera test at 0x30019FF0, the faulting read).
struct EngineLightState
{
    uint64_t list, cams;
    int count, capacity, added, total, camCount, camCapacity;
};
EngineLightState ReadEngineLights()
{
    EngineLightState s = {};
    const auto* e = *reinterpret_cast<const uint8_t* const*>(k3DEngineGlobal);
    if (!e)
        return s;
    s.list = *reinterpret_cast<const uint64_t*>(e + 0x760);
    s.count = *reinterpret_cast<const int*>(e + 0x768);
    s.capacity = *reinterpret_cast<const int*>(e + 0x76C);
    s.added = *reinterpret_cast<const int*>(e + 0x778);
    s.total = *reinterpret_cast<const int*>(e + 0x780);
    s.cams = *reinterpret_cast<const uint64_t*>(e + 0x7A8);
    s.camCount = *reinterpret_cast<const int*>(e + 0x7B0);
    s.camCapacity = *reinterpret_cast<const int*>(e + 0x7B4);
    return s;
}
uint64_t g_cubeLightsMoved, g_cubeLightsCounted, g_cubeCamsMoved, g_sceneAfterCubeDiff;
// ROOT CAUSE of the 0x1B crashes (game 06:26 and 06:46, editor 03:02 / 04:15): the cube render's RenderWorld calls the
// real EF_ADDDlight on the render thread, which writes the light's id in the cube's level-2 list (+0 of the CDLight)
// into lights main's octree nodes still list. Main's next pass resets ids only for the lights it processes, so an
// object's shadow-frustum mask got bit "light 1" (log 06:46: main's level-1 list and the 3D engine's list held only the
// sun, the cube's level-2 list 2 lights) and GetShadowFrustumsList read +0x90 of EF_Query 0x1B's null. The gate now
// records each light's id before the cube's EF_ADDDlight, and EnvCubeUpdate puts them back once the face is drawn.
struct CubeLightId
{
    int* light;
    int id;
};
CubeLightId g_cubeLightIds[64];
int g_cubeLightIdCount;
// The cube's own frame id (CRYMT_ENVCUBE_OWNFRAME=1; 2026-11-13 after the camera-index crash of 06:56 in
// the game). The cube did not move the renderer's id that counts recursive renders (GetFrameID(true), +0x28F68), so its
// RenderWorld ran under the id main's frame had just used: the octree nodes' light lists (FUN_3019C5D0 / FUN_3019D180
// rebuild them when node +0xE0 differs from the id at 0x3022B930) were main's, and the cube appended its registrations
// to them, and FUN_301020B0 added main's lights to the cube's level-2 list on the fly (0x30102592). Now the id moves by
// one before each face, so the cube builds its own lists; main's copy (g_shadowFrameIdAll) catches up after the flush's
// engine callbacks (HookEndEf3D), so main's next frame is above it.
// OFF by default since 2026-11-13 ~21:00: with it main's frame lost every lamp inside VisAreas (mine, CamPos 2387 2356:
// 3 lamps 3-11 m away in the frame's list with 0, none with 1; spot_run -Map mine, CRYMT_LIGHTLOG / CRYMT_VISDUMP).
// Mechanism not found; the camera-index crash it was meant for never reproduced with either value.
int EnvCubeOwnFrame()
{
    static const int on = [] {
        char v[8] = {};
        return GetEnvironmentVariableA("CRYMT_ENVCUBE_OWNFRAME", v, sizeof(v)) ? atoi(v) : 0;
    }();
    return on;
}
uint64_t g_frameIdCaughtUp;
int* g_mbGate;            // MotionBlurGates: the int the motion blur pass's tests read
bool g_mbGateOn;
uint64_t g_mbGateForced; // frames the pass was let run below r_MotionBlur 3
bool g_cubeRendering; // render thread, inside the cube's render call
uint64_t g_cubeIdsRestored, g_cubeIdsOutside, g_cubeIdsOverflow;
uint64_t g_cubeCamIndicesRestored, g_cubeProjectorsSeen; // EnvCubeUpdate: lights' camera indices (+0x200) the cube changed, put back; projector lights around its faces
// LightCamTestHook: projector frustum tests whose camera was outside the 3D engine's light cameras (the camera-index
// crash), all tests, and the first lights that had one.
struct BadLightCam
{
    const uint8_t* light;
    int index, listIndex, listRem, listCount, entity, camCount;
    uint32_t flags, rndFlags;
    float x, y, z, radius;
    uint64_t frame;
    bool render, cube;
};
uint64_t g_lightCamBad, g_lightCamTests;
BadLightCam g_badLightCams[8];
int g_badLightCamN;
// CRYMT_CUBEDIFF: faces drawn per face index, and per 4-byte word of the 3D engine / the VisArea manager how many of
// them changed it.
uint32_t g_cubeDiffFaces[6], g_cubeDiffEngine[0x400][6], g_cubeDiffVam[0x100][6];
uint32_t g_cubeDiffEngineVal[0x400][6][2], g_cubeDiffVamVal[0x100][6][2]; // the last change per face: before, after
uint64_t g_cubeVisKept; // EnvCubeUpdate: the VisArea manager's words put back after a face
bool g_cubeCloudsOff;       // EnvCubeUpdate: no clouds in this face (CloudRecursiveHook)
uint64_t g_cubeShadowListsKept, g_cubeShadowListsLost; // EnvCubeUpdate: shadow frustum lists put back after a face / not (too small)
uint64_t g_particleSoundSkipped; // ParticleSoundHook: particle sound updates left to main
uint64_t g_cubeIdsAllRestored;   // EnvCubeUpdate: light ids (+0) put back after a face beyond its EF_ADDDlight ones
uint64_t g_renderSysEventSyncs;  // RenderSysEventHook: renderer system events on main with the render thread made idle
uint64_t g_flashlightLamps;      // frames x projectors near the camera (the player's flashlight) given to the GI's lamps
uint64_t g_renderSysEvents[32];  // ... all of them on main, by event (31: 31 and above)
uint64_t g_cubeGsmChanged;       // EnvCubeUpdate: light entities' shadow frustum pointers a face changed
const volatile uint64_t* g_nullFrustumsSkipped; // PatchNoNullFrustums: the cave's counter of null cascades left out
const volatile uint64_t* g_nullShadowLights;    // PatchNullShadowLights: lights past the frame's list left out of masks
uint64_t g_cubeCloudsSkipped; // CloudRecursiveHook: cloud draws left out of the cube's faces
EngineLightState g_cubeLightsAfter;
std::atomic<bool> g_cubeLightsAfterSet;
uint64_t g_lateCallbacks;
uint64_t g_preFallbacks;
uint64_t g_warmupFrames = 60;
// Level change (C3DEngine UnloadLevel/LoadLevel .. PostLoadLevel + 30 frames): every frame waits for its flush.
bool g_levelChange;
uint64_t g_syncUntilFrame;

// Snapshot of the view state taken by the render thread when a flush starts. Getters that only read
// this state run the original renderer code against g_fake, a zeroed copy holding these fields.
constexpr size_t kFakeSize = 0x2E000;
// CD3D9Renderer is allocated with 0x2D8D4 bytes (0x380E7CB8) and placed 16-aligned at +0x14.
// CD3DRenderAuxGeom vtable (29 slots). Its methods are gated as indices kAuxBase + slot. Overloads
// appear in reverse declaration order (checked by decompiling every slot).
constexpr int kAuxBase = 300;

// Argument numbers count this as 0: 1..3 are rdx, r8, r9, 4.. are stack arguments.
struct ArgCopy
{
    int8_t arg;
    int8_t countArg; // -1: one element
    uint16_t elem;
};
struct AuxSpec
{
    bool copy;
    ArgCopy args[6];
};
constexpr uint16_t kVec3 = 12, kColor = 4, kIndex = 2;
const AuxSpec kAuxSpecs[kAuxSlots] = {
    {true, {{1, -1, 4}}},                                                     // 0 SetRenderFlags
    {false, {}},                                                              // 1 GetRenderFlags (sret)
    {true, {{1, -1, kVec3}, {2, -1, kColor}}},                                // 2 DrawPoint
    {true, {{1, 2, kVec3}, {3, 2, kColor}}},                                  // 3 DrawPoints, color per point
    {true, {{1, 2, kVec3}, {3, -1, kColor}}},                                 // 4 DrawPoints
    {true, {{1, -1, kVec3}, {2, -1, kColor}, {3, -1, kVec3}, {4, -1, kColor}}}, // 5 DrawLine
    {true, {{1, 2, kVec3}, {3, 4, kIndex}, {5, 2, kColor}}},                  // 6 DrawLines indexed, colors
    {true, {{1, 2, kVec3}, {3, 4, kIndex}, {5, -1, kColor}}},                 // 7 DrawLines indexed
    {true, {{1, 2, kVec3}, {3, 2, kColor}}},                                  // 8 DrawLines, colors
    {true, {{1, 2, kVec3}, {3, -1, kColor}}},                                 // 9 DrawLines
    {true, {{1, 2, kVec3}, {4, 2, kColor}}},                                  // 10 DrawPolyline, colors
    {true, {{1, 2, kVec3}, {4, -1, kColor}}},                                 // 11 DrawPolyline
    {true, {{1, -1, kVec3}, {2, -1, kColor}, {3, -1, kVec3}, {4, -1, kColor}, {5, -1, kVec3}, {6, -1, kColor}}}, // 12 DrawTriangle
    {true, {{1, 2, kVec3}, {3, 4, kIndex}, {5, 2, kColor}}},                  // 13 DrawTriangles indexed, colors
    {true, {{1, 2, kVec3}, {3, 4, kIndex}, {5, -1, kColor}}},                 // 14 DrawTriangles indexed
    {true, {{1, 2, kVec3}, {3, 2, kColor}}},                                  // 15 DrawTriangles, colors
    {true, {{1, 2, kVec3}, {3, -1, kColor}}},                                 // 16 DrawTriangles
    {true, {{1, -1, 24}, {2, -1, 48}, {4, -1, kColor}, {5, -1, 4}}},          // 17 DrawAABB with Matrix34
    {true, {{1, -1, 24}, {3, -1, kColor}, {4, -1, 4}}},                       // 18 DrawAABB
    {true, {{1, -1, 60}, {2, -1, 48}, {4, -1, kColor}, {5, -1, 4}}},          // 19 DrawOBB with Matrix34
    {true, {{1, -1, 60}, {2, -1, kVec3}, {4, -1, kColor}, {5, -1, 4}}},       // 20 DrawOBB with position
    {true, {{1, -1, kVec3}, {3, -1, kColor}}},                                // 21 DrawSphere
    {true, {{1, -1, kVec3}, {2, -1, kVec3}, {5, -1, kColor}}},                // 22 DrawCone
    {true, {{1, -1, kVec3}, {2, -1, kVec3}, {5, -1, kColor}}},                // 23 DrawCylinder
    {false, {}},                                                              // 24 DrawBone(Matrix34), empty
    {true, {{1, -1, 28}, {2, -1, 28}}},                                       // 25 DrawBone(QuatT)
    {false, {}},                                                              // 26 Flush
    {false, {}},                                                              // 27 GetMemoryUsage
    {false, {}},                                                              // 28 flush counter getter
};
// EF_Query ids that only read flags and settings; answered from values computed when the flush starts.
constexpr uint32_t kSnapQueries[] = {0x20, 0x23, 0x25, 0x26};
bool IsSnapQuery(uint32_t id)
{
    for (uint32_t q : kSnapQueries)
        if ((id & 0xFF) == q)
            return true;
    return false;
}
uint64_t g_querySnap[4];
uint64_t g_queryMismatch;
uint64_t g_queryHits;
uintptr_t g_auxObject;
uint32_t g_shadowAuxFlags;
uint64_t g_auxDeferred;

uint8_t* g_fake;
uint8_t* g_fakeMvStack;
uint8_t* g_fakeProjStack;
alignas(16) float g_snapMv[16];
bool g_bfIdentity = true; // CRYMT_BFIDENTITY=0: BeginFrame invalidates the fake's matrices again (A/B, see TrackViewState)
bool g_fillLightQueue = true; // CRYMT_FILLLIGHTQ=0: EF_ADDFillLight a sync point again
bool g_query17 = true;        // CRYMT_Q17=0: EF_Query 0x17 a sync point again
// The HUD's Scaleform draws queued (QueueSfDraw); CRYMT_SFQUEUE=0 keeps them sync points. On by default again since
// 2026-11-12 night (v17 test): it was off from 15:20 for GPU hangs that were the save thumbnail's (D3DX10 recording on
// main into the stream thread's command list, and an invalid staging-to-staging copy), not the queue's; the particle
// physics deadlock is avoided by trimming the particles' object rays. The user checked the HUD, menus, map, binoculars.
bool g_sfQueue = true;
alignas(16) float g_snapProj[16];
std::atomic<uint64_t> g_snapSeq{0};
bool g_snapInvalid;
bool g_snapMatrixInvalid;
int g_matrixDepth;
uint64_t g_snapHits;
uint64_t g_snapMismatch;
uint64_t g_snapChecks;
int g_invalidReason;
uint64_t g_bfChanged[4];

// Fill window view state: at dispatch, with the render thread idle, the whole renderer object is copied into
// the fake together with its two matrix stacks (header: top, base, depth, capacity, flags; the base array is
// allocated once by FUN_380F0840 and never grown). In the window, view setters run on the fake for main and are
// queued for the render thread ("mirrored"), so main's getters see the state it set.
struct MatrixStack
{
    float* top;
    float* base;
    int depth;
    int capacity;
    int flags;
    int pad;
};
MatrixStack g_fakeStacks[2];
std::vector<float> g_fakeStackData[2];
bool g_mirroring;
bool g_fakeOwned; // fill mode: the fake holds main's view of the renderer from one dispatch to the next
uint64_t g_mirrorCalls;
uint64_t g_mirrorChecks;
uint64_t g_mirrorMismatch;
uint64_t g_mirrorMethodCalls; // a mirrored setter reached another renderer object (not expected)

void CopyRendererToFake(const uint8_t* renderer)
{
    memcpy(g_fake, renderer, kRendererObjectSize);
    const uintptr_t offsets[2] = {kModelViewStackOffset, kProjStackOffset};
    for (int k = 0; k < 2; k++)
    {
        const auto* real = *reinterpret_cast<const MatrixStack* const*>(renderer + offsets[k]);
        MatrixStack& fake = g_fakeStacks[k];
        fake = *real;
        g_fakeStackData[k].resize(static_cast<size_t>(real->capacity) * 16);
        memcpy(g_fakeStackData[k].data(), real->base, static_cast<size_t>(real->capacity) * 64);
        fake.base = g_fakeStackData[k].data();
        fake.top = fake.base + static_cast<size_t>(real->depth) * 16;
        *reinterpret_cast<MatrixStack**>(g_fake + offsets[k]) = &fake;
    }
    g_snapInvalid = false;
    g_fakeOwned = true;
}

// What a mirrored setter left in the fake, checked by the render thread after the real call.
struct MirrorExpect
{
    uint8_t camera[0x80];
    float mv[16];
    float proj[16];
    int viewport[4];
};

void MirrorCapture(const uint8_t* renderer, MirrorExpect& e)
{
    const auto top = [&](uintptr_t off) { return (*reinterpret_cast<const MatrixStack* const*>(renderer + off))->top; };
    memcpy(e.camera, renderer + kCameraOffset, sizeof(e.camera));
    memcpy(e.mv, top(kModelViewStackOffset), 64);
    memcpy(e.proj, top(kProjStackOffset), 64);
    memcpy(e.viewport, renderer + kViewportOffset, sizeof(e.viewport));
}

// Render object proxies (fill window). EF_GetObject(temp) hands main a proxy from its own pool, initialized like
// a temp object; the render thread creates the real object when the command reaches it. CRenderObject slot 0
// (two 0x14-byte shader parameter entries in the frame array 0x382E9B88, index at +0xD2) and slot 1 (GetObjData,
// 0x20 bytes, TArray at +0x18) give a proxy its own copies. CRenderMesh::Render and EF_AddEf on a proxy are queued
// with an image of the proxy taken at the call; the render thread writes it into the real object (ids at
// +0x8..+0xF and the entry index +0xD2 stay the renderer's) before the original call.
struct alignas(16) ProxyObj
{
    uint8_t obj[kRenderObjectBytes];
    uint8_t entries[kObjEntryBytes];
    uint8_t objData[kObjDataBytes];
    uint8_t* real;
    bool hasEntries;
    bool hasObjData;
};
struct ProxySnap
{
    ProxyObj* proxy;
    int objReg; // argument holding the object: 2 = r8 (CRenderMesh::Render), 3 = r9 (EF_AddEf), 4+ = stack
    bool hasEntries;
    bool hasObjData;
    uint8_t obj[kRenderObjectBytes];
    uint8_t entries[kObjEntryBytes];
    uint8_t objData[kObjDataBytes];
};
constexpr size_t kProxyMax = 8192;
ProxyObj* g_proxies; // two halves, alternating per frame
int g_proxyHalf;
size_t g_proxyUsed;
uint64_t g_proxyCount;
// Stack arguments of a renderer call that can hold a render object. Past a call's real arguments the stack slots
// are the caller's locals (often proxies), which must neither trigger a sync nor be rewritten. Of the IRenderer
// methods only EF_AddPolygonToScene (92: object is argument 5) takes one on the stack; aux geometry takes none.
inline int ProxyStackArgs(uint32_t idx)
{
    return idx == kAddPolygon ? 6 : 0;
}
uint64_t g_polysQueued;
uint64_t g_meshIndicesQueued; // CRenderMesh::SetIndices calls queued in the fill window
uint64_t g_meshChunksQueued;  // CRenderMesh::SetChunk calls
uint64_t g_resourceAddRefsQueued; // CShader/CTexture AddRef and AddDynamicLightSource's releases from the fill window
uint64_t g_resourceReleasesQueued;
std::atomic<HANDLE> g_saveWriter; // save file being written (InstallAsyncSave)
std::atomic<uint64_t> g_saveWrites, g_saveWriteFailures, g_saveWriteTicks, g_saveWaits;
bool g_saveWriterOn;
uint64_t g_texUpdatesQueued, g_texUpdateChecks, g_texUpdateMismatch; // DownLoadToVideoMemory with an existing id
uint64_t g_occlusionReadsQueued; // CREOcclusionQuery::mfReadResult_Try
// Shadow caster recording (CRYMT_SHADOWREC: main rendered every shadow caster at dispatch, the render thread replayed
// the recordings) was removed 2026-11-15: slower than the callbacks it saved (720p 130 vs 155 FPS), wrong fog
// contribution indices. Kept at git tag experiments-2026-11-15.
void PrintCasterCensus(FILE* f); // CRYMT_CASTERCENSUS
// Terrain mesh ownership (CRYMT_TERRAINOWN, fill mode). A terrain sector update that would edit the mesh the render
// thread may still draw recreates it instead (TerrainReuseHook). Main creates meshes without a sync (the global mesh
// list is guarded by g_meshListCs in the constructor and destructor hooks) and edits the meshes it created in this
// fill window directly, until a queued command uses them (HandOffMesh) or the frame is dispatched. Their chunks'
// render elements come from a pool made at dispatch, when the render thread is idle (CRendElement constructors link
// every element into a global list).
bool g_terrainOwn;
bool g_meshListHooked;
bool g_inMeshCreate;
std::vector<uintptr_t> g_mainMeshes;
std::vector<void*> g_rePool;
constexpr size_t kRePoolSize = 256; // island benchmark: about 13 a frame, peaks above 96
uint64_t g_mainMeshesCreated, g_mainMeshCalls, g_mainMeshHandoffs, g_terrainRebuilds, g_rePoolUsed, g_rePoolEmpty;
bool g_terrainTexQueue;     // TerrainTexturesHook
uint64_t g_terrainTexQueued;
uint64_t g_surfacesRecreated;

bool IsMainMesh(uintptr_t mesh)
{
    for (uintptr_t m : g_mainMeshes)
        if (m == mesh)
            return true;
    return false;
}

void HandOffMesh(uintptr_t mesh)
{
    for (size_t i = 0; i < g_mainMeshes.size(); i++)
        if (g_mainMeshes[i] == mesh)
        {
            g_mainMeshes[i] = g_mainMeshes.back();
            g_mainMeshes.pop_back();
            g_mainMeshHandoffs++;
            return;
        }
}
// Permanent render objects by id (EF_GetObject(false, -1) results, id at +8). An id keeps its object: freed ones
// (flag 0x2000) are reused in place. Main answers EF_GetObject(false, id) in the fill window from here.
std::atomic<void*> g_permObjects[kPermObjectMax]; // also written by the render thread (EF_ADDDlight light objects)
uint64_t g_permQueued;
uint64_t g_levelLightQueries;
uint32_t g_fogContribs; // main's count of the renderer's fog volume contributions this frame
uint64_t g_fogQueued, g_fogChecks, g_fogMismatch;
uint64_t g_fillLightsQueued; // EF_ADDFillLight calls queued with a copy (kAddFillLight)
uint64_t g_sfQueued, g_sfBytes, g_sfFallbacks, g_sfClears; // QueueSfDraw, ClearBuffer queued
struct ParticleGs // EF_AddParticlesToScene's canUseGS in the fill window
{
    uint8_t value;  // what the render thread passes and gets back
    uint8_t expect; // main's answer
};
uint64_t g_particlesQueued, g_particleGsChecks, g_particleGsMismatch;
uint64_t g_proxyApplied;
uint64_t g_proxyTranslated;
uint64_t g_proxyDataArrays; // proxies whose objdata TArray main filled (not carried)
using ObjSlot0Fn = void(__fastcall*)(void*, uint8_t**);
using ObjSlot1Fn = uint8_t*(__fastcall*)(void*, char);
using GetObjectRealFn = uint8_t*(__fastcall*)(void*, uint64_t, uint64_t, uint64_t);
uintptr_t g_objSlot0;
uintptr_t g_objSlot1;
uintptr_t g_realGetObject; // EF_GetObject itself (set by InstallGate)
uint64_t g_proxyQueryHist[256]; // EF_Query ids called with a proxy argument

// Pointers into the proxy pool: the object itself, or its entries / object data handed out by slots 0 and 1.
bool InProxyPool(uint64_t p)
{
    return g_proxies && p >= reinterpret_cast<uint64_t>(g_proxies) && p < reinterpret_cast<uint64_t>(g_proxies + 2 * kProxyMax);
}

bool IsProxy(uint64_t p)
{
    return InProxyPool(p) && (p - reinterpret_cast<uint64_t>(g_proxies)) % sizeof(ProxyObj) == 0;
}

ProxyObj* ProxyContaining(uint64_t p)
{
    return g_proxies + (p - reinterpret_cast<uint64_t>(g_proxies)) / sizeof(ProxyObj);
}

// The real object's two shader parameter entries. Slot 0 allocates them when +0xD2 is 0; its reuse branch
// (+0xD2 set) reads the index from an uninitialized stack slot ([rsp+0x30] at 0x38100892), so it is called
// once and the entries are found from the index (array 0x382E9B88, entries idx and idx + 1).
uint8_t* RealEntries(uint8_t* real)
{
    if (*reinterpret_cast<int16_t*>(real + 0xD2) == 0)
    {
        uint8_t* out[2] = {};
        reinterpret_cast<ObjSlot0Fn>(g_objSlot0)(real, out);
    }
    const int idx = *reinterpret_cast<int16_t*>(real + 0xD2);
    auto* base = *reinterpret_cast<uint8_t**>(kObjEntryArray);
    return idx > 0 && base ? base + static_cast<size_t>(idx) * 0x14 : nullptr;
}

// The real temp object behind a proxy, created at its first use by whoever runs the renderer at that moment (the
// render thread, or main after a sync point).
uint8_t* RealOf(ProxyObj* p)
{
    if (!p->real && g_realGetObject)
        p->real = reinterpret_cast<GetObjectRealFn>(g_realGetObject)(reinterpret_cast<void*>(g_renderer), 1, 0xFFFFFFFFu, 0);
    return p->real;
}

// Render thread (or main with the render thread idle): write a proxy image into the real object.
void ApplyProxyImage(ProxyObj* p, const uint8_t* obj, bool hasEntries, const uint8_t* entries, bool hasObjData, const uint8_t* objData)
{
    uint8_t* real = RealOf(p);
    if (!real)
        return;
    memcpy(real + 0x10, obj + 0x10, 0xD2 - 0x10);
    memcpy(real + 0xD4, obj + 0xD4, kRenderObjectBytes - 0xD4);
    if (hasEntries)
        if (uint8_t* e = RealEntries(real))
            memcpy(e, entries, kObjEntryBytes);
    if (hasObjData)
        if (uint8_t* od = reinterpret_cast<ObjSlot1Fn>(g_objSlot1)(real, 1))
            memcpy(od, objData, 0x18);
    g_proxyApplied++;
}

void ApplyProxyLive(ProxyObj* p)
{
    ApplyProxyImage(p, p->obj, p->hasEntries, p->entries, p->hasObjData, p->objData);
}

uint64_t g_proxyQueuedTranslated;

// Render thread, queued call: pointers into proxies become pointers into the real objects (created by the
// earlier ProxyGet command); the object contents arrive with the Render/AddEf images.
void TranslateQueued(uint64_t* regs, int nregs, uint64_t* stack, int nstack)
{
    for (int i = 0; i < nregs + nstack; i++)
    {
        uint64_t& v = i < nregs ? regs[i] : stack[i - nregs];
        if (!InProxyPool(v))
            continue;
        ProxyObj* p = ProxyContaining(v);
        const uint64_t off = v - reinterpret_cast<uint64_t>(p);
        if (!RealOf(p))
            continue;
        if (off < kRenderObjectBytes)
            v = reinterpret_cast<uint64_t>(p->real + off);
        else if (off < offsetof(ProxyObj, entries) + kObjEntryBytes)
        {
            uint8_t* e = RealEntries(p->real);
            if (!e)
                continue;
            v = reinterpret_cast<uint64_t>(e + (off - offsetof(ProxyObj, entries)));
        }
        else if (off < offsetof(ProxyObj, objData) + kObjDataBytes)
        {
            uint8_t* od = reinterpret_cast<ObjSlot1Fn>(g_objSlot1)(p->real, 1);
            if (!od)
                continue;
            v = reinterpret_cast<uint64_t>(od + (off - offsetof(ProxyObj, objData)));
        }
        else
            continue;
        g_proxyQueuedTranslated++;
    }
}

// SetViewport defines the viewport only; the matrices may differ until the next SetCamera (BeginFrame).
bool MirrorMatches(const uint8_t* renderer, const MirrorExpect& e, bool viewportOnly)
{
    MirrorExpect now;
    MirrorCapture(renderer, now);
    if (viewportOnly)
        return memcmp(now.viewport, e.viewport, sizeof(now.viewport)) == 0;
    return memcmp(&now, &e, sizeof(now)) == 0;
}
int64_t g_missReason[16][2];
uint64_t g_boundaryChecks;
uint64_t g_boundaryMismatch;
uint64_t g_endFrameMismatch;

// Nested EF_EndEf3D calls made from inside the top-level flush (mode 1 measurement).
constexpr int kNestedDepth = 14;
constexpr int kMaxNested = 64;
struct NestedSite
{
    void* frames[kNestedDepth];
    int depth;
    uint64_t count;
    uint64_t startTicks;
    uint64_t durTicks;
};
NestedSite g_nested[kMaxNested];
int g_nestedCount;
int64_t g_topStart;
uint64_t g_topTicks;
uint64_t g_topCount;
uint64_t g_lastNestedEndTicks;
int64_t g_frameLastNestedEnd;
uint64_t g_endEfCalls;
uint64_t g_endEfTop;
int g_lastSyncSlot = -1;
uintptr_t g_lastEndEfRet;

int64_t Now()
{
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

void SetupLog(const char* text)
{
    strncat_s(g_setupLog, text, _TRUNCATE);
    strncat_s(g_setupLog, "\n", _TRUNCATE);
}

// The build CryMT is made for (Crysis 1.2.1 64-bit, 6156): the modules it patches, by PE time stamp, image size and
// load address. Any other build, the DX9 renderer or a Crysis.exe without c1-launcher v8's memory exports turns
// CryMT off before it patches anything.
struct KnownModule
{
    const wchar_t* name;
    DWORD stamp, size;
    uintptr_t base;
};
constexpr KnownModule kKnownModules[] = {
    {L"CrySystem.dll", 0x47D6E0A0, 0x2FC000, 0x36500000},
    {L"CryRenderD3D10.dll", 0x47D6DBAA, 0xA9E000, 0x38000000},
    {L"Cry3DEngine.dll", 0x47D6E566, 0x25C000, 0x30000000},
    {L"CryAnimation.dll", 0x47D6E4D7, 0x1BC000, 0x31500000},
};
bool g_off;
char g_offReason[160];

void TurnOff(const char* reason)
{
    if (g_off)
        return;
    g_off = true;
    strcpy_s(g_offReason, reason);
    SetupLog(reason);
    FILE* f = nullptr;
    if (fopen_s(&f, CryMTLog("crymt_off.txt").c_str(), "w") == 0 && f)
    {
        fprintf(f, "%s\n", reason);
        fclose(f);
    }
}

bool NameIs(const UNICODE_STRING* n, const wchar_t* name)
{
    const size_t len = wcslen(name);
    return n->Length == len * 2 && _wcsnicmp(n->Buffer, name, len) == 0;
}

// False (and CryMT off) when `n` is one of the patched modules but not the 6156 build at its usual address.
bool ModuleMatches(const UNICODE_STRING* n, uintptr_t base)
{
    for (const KnownModule& m : kKnownModules)
    {
        if (!NameIs(n, m.name))
            continue;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        if (base == m.base && nt->FileHeader.TimeDateStamp == m.stamp && nt->OptionalHeader.SizeOfImage == m.size)
            return true;
        char reason[160];
        sprintf_s(reason, "CryMT off: %ls is not the Crysis 1.2.1 64-bit build 6156 module", m.name);
        TurnOff(reason);
        return false;
    }
    return true;
}

// Replaces a string literal in a module with one of the same length, when it still holds the expected text.
void PatchText(uintptr_t at, const char* expect, const char* text)
{
    const size_t n = strlen(expect) + 1;
    if (strlen(text) + 1 != n || memcmp(reinterpret_cast<const void*>(at), expect, n) != 0)
        return;
    DWORD old;
    VirtualProtect(reinterpret_cast<void*>(at), n, PAGE_READWRITE, &old);
    memcpy(reinterpret_cast<void*>(at), text, n);
    VirtualProtect(reinterpret_cast<void*>(at), n, old, &old);
}

constexpr wchar_t kVersion[] = L"v16";

// What CryMT runs, for the window title (" | CryMT v15: D3D12 + DLAA, render thread"), or why it is off.
std::wstring ModeText()
{
    wchar_t text[224];
    if (g_off)
        swprintf_s(text, L" | %hs", g_offReason);
    else if (g_mode != 2)
        return {};
    else
    {
        const bool d3d12 = D3DLayerPacketsAvailable();
        const wchar_t* aa = !d3d12 || !GetEnvironmentVariableW(L"CRYMT_DLSS", nullptr, 0) ? L""
                            : dlss::Active()                                       ? L" + DLAA"
                                                                                   : L" (DLAA unavailable)";
        swprintf_s(text, L" | CryMT %ls: %ls%ls, render thread", kVersion, d3d12 ? L"D3D12" : L"D3D10", aa);
    }
    return text;
}

BOOL CALLBACK FindGameWindow(HWND w, LPARAM out)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w) || GetWindow(w, GW_OWNER))
        return TRUE;
    *reinterpret_cast<HWND*>(out) = w;
    return FALSE;
}

// Keeps the mode in the game window's title. The engine sets the title when it creates the window, so the suffix is
// put back whenever it is missing or out of date; InternalGetWindowText reads it without a message to main.
// The crash reporter (CryMTReport.exe next to CryMT.dll, report\Report.cpp) waits for the game outside the process and
// reports an abnormal exit.
void StartReporter()
{
    const std::wstring dir = CryMTDirW();
    const std::wstring exe = dir + L"CryMTReport.exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES)
        return;
    // The game's folder: the one holding CryMT's (<game>\CryMT\), not the executable's (an editor host runs from its own).
    std::wstring root = dir.substr(0, dir.find_last_of(L'\\', dir.size() - 2) + 1);
    // Directories end with a backslash, doubled before the closing quote so it does not escape it.
    std::wstring cmd = L"\"" + exe + L"\" " + std::to_wstring(GetCurrentProcessId()) + L" \"" + dir + L"\\\" \"" + root + L"\\\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, dir.c_str(), &si, &pi))
    {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

DWORD WINAPI TitleMain(void*)
{
    StartReporter();
    for (int tick = 0;; tick++)
    {
        if ((tick & 3) == 0)
            EnsureUnhandledExceptionFilter();
        Sleep(250);
        BorderlessApply();
        if (tick % 4)
            continue;
        HWND w = nullptr;
        EnumWindows(&FindGameWindow, reinterpret_cast<LPARAM>(&w));
        const std::wstring suffix = ModeText();
        if (!w || suffix.empty())
            continue;
        wchar_t title[512] = {};
        InternalGetWindowText(w, title, 512);
        std::wstring t = title;
        const size_t at = t.find(L" | CryMT");
        if (at != std::wstring::npos)
        {
            if (t.compare(at, std::wstring::npos, suffix) == 0)
                continue;
            t.resize(at);
        }
        t += suffix;
        SendMessageTimeoutW(w, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(t.c_str()), SMTO_ABORTIFHUNG, 2000, nullptr);
    }
}

void DlssWriteStats(FILE* f);
void ReportNvidiaQuery(); // below: once, what the driver changed in the renderer's NVIDIA query

void WriteStats()
{
    ReportNvidiaQuery();
    D3DLayerWriteStats();
    zpass::WriteStats();
    FILE* f = nullptr;
    if (fopen_s(&f, CryMTLog("crymt_stats.txt").c_str(), "w") != 0 || !f)
        return;
    const double frames = g_frame ? static_cast<double>(g_frame) : 1.0;
    fprintf(f, "%s", g_setupLog);
    memfix::WriteStats(f);
    DlssWriteStats(f);
    fprintf(f, "frames=%llu avgRenderMs=%.3f avgWindowMs=%.3f otherEndEfCalls=%llu slots=%d\n",
            static_cast<unsigned long long>(g_frame), g_renderSum * g_qpcToMs / frames,
            g_windowSum * g_qpcToMs / frames, static_cast<unsigned long long>(g_otherEndEf), g_slotCount);
    fprintf(f, "rtThread=%lu\n", g_rtTid);
    if (g_topCount)
    {
        fprintf(f, "worker flush avgMs=%.3f, last nested pass ends at avgMs=%.3f\n", g_topTicks * g_qpcToMs / g_topCount,
                g_lastNestedEndTicks * g_qpcToMs / g_topCount);
        for (int i = 0; i < g_nestedCount; i++)
        {
            const NestedSite& n = g_nested[i];
            fprintf(f, "nested x%.2f/frame startMs=%.3f durMs=%.3f stack:", static_cast<double>(n.count) / g_topCount,
                    n.startTicks * g_qpcToMs / n.count, n.durTicks * g_qpcToMs / n.count);
            for (int k = 0; k < n.depth; k++)
            {
                HMODULE mod = nullptr;
                char name[MAX_PATH] = "?";
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   static_cast<LPCSTR>(n.frames[k]), &mod);
                if (mod)
                    GetModuleFileNameA(mod, name, sizeof(name));
                const char* base = strrchr(name, '\\');
                fprintf(f, " %s+0x%llx", base ? base + 1 : name,
                        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(n.frames[k]) - reinterpret_cast<uintptr_t>(mod)));
            }
            fprintf(f, "\n");
        }
    }
    fprintf(f, "endEfCalls=%llu top=%llu lastRet=%llx mainThread=%lu depth=%d async=%d read=%llu write=%llu lastSync=%d\n",
            static_cast<unsigned long long>(g_endEfCalls), static_cast<unsigned long long>(g_endEfTop),
            static_cast<unsigned long long>(g_lastEndEfRet), g_mainThread, g_depth, g_async ? 1 : 0,
            static_cast<unsigned long long>(g_read.load()), static_cast<unsigned long long>(g_write.load()), g_lastSyncSlot);
    if (g_mode == 2)
    {
        fprintf(f, "preprocessWaitMs/frame=%.3f preprocessSignals=%llu fallbacks=%llu lateEngineCallbacks=%llu gcDeferred=%llu\n",
                g_preWaitTicks * g_qpcToMs / frames, static_cast<unsigned long long>(g_preSignals),
                static_cast<unsigned long long>(g_preFallbacks), static_cast<unsigned long long>(g_lateCallbacks),
                static_cast<unsigned long long>(g_gcDeferred));
        if (PbrMaterialCount())
        {
            uint64_t binds = 0;
            int registered = 0;
            Dx12PbrStats(&binds, &registered);
            fprintf(f, "pbr companions: %zu materials in .pbr files, %d diffuse textures registered, %llu draws took a _ra.dds; albedo lookups %llu, "
                       "loaded by the game %llu (only those get their _ra.dds), registrations %llu\n",
                    PbrMaterialCount(), registered, static_cast<unsigned long long>(binds), static_cast<unsigned long long>(g_pbrLookups),
                    static_cast<unsigned long long>(g_pbrFound), static_cast<unsigned long long>(g_pbrRegistered));
        }
        {
            uint64_t autoAll = 0;
            for (const uint64_t n : g_envCubeAutoFlushes)
                autoAll += n;
            if (autoAll)
                fprintf(f, "engine env cube, automatic rate: flushes at a face every 1..8 frames %llu %llu %llu %llu %llu %llu %llu %llu; a face %.2f ms (smoothed)\n",
                        static_cast<unsigned long long>(g_envCubeAutoFlushes[1]), static_cast<unsigned long long>(g_envCubeAutoFlushes[2]),
                        static_cast<unsigned long long>(g_envCubeAutoFlushes[3]), static_cast<unsigned long long>(g_envCubeAutoFlushes[4]),
                        static_cast<unsigned long long>(g_envCubeAutoFlushes[5]), static_cast<unsigned long long>(g_envCubeAutoFlushes[6]),
                        static_cast<unsigned long long>(g_envCubeAutoFlushes[7]), static_cast<unsigned long long>(g_envCubeAutoFlushes[8]), g_envCubeFaceMs);
        }
        if (g_envCubeFaces || g_envCubeSkips || g_envCubeOffScene)
            fprintf(f, "engine env cube: %llu renders (%llu with all faces), %.3f ms a render, %.3f ms/frame; %llu flushes without the pool; "
                       "its texture changed %llu times; depth surfaces freed %llu; editor flushes outside the scene passed over %llu\n",
                    static_cast<unsigned long long>(g_envCubeFaces), static_cast<unsigned long long>(g_envCubeFull),
                    g_envCubeFaces ? g_envCubeTicks * g_qpcToMs / g_envCubeFaces : 0.0, g_envCubeTicks * g_qpcToMs / frames,
                    static_cast<unsigned long long>(g_envCubeSkips), static_cast<unsigned long long>(g_envCubeSwaps),
                    static_cast<unsigned long long>(g_envDepthFreed), static_cast<unsigned long long>(g_envCubeOffScene));
        if (g_envCubeFaces)
            fprintf(f, "engine env cube: renders that changed the renderer's light list, level 0 %llu, 1 %llu, 2 %llu, 3 %llu\n",
                    static_cast<unsigned long long>(g_envCubeLightLists[0]), static_cast<unsigned long long>(g_envCubeLightLists[1]),
                    static_cast<unsigned long long>(g_envCubeLightLists[2]), static_cast<unsigned long long>(g_envCubeLightLists[3]));
        if (g_envCubeFaces)
            fprintf(f, "engine env cube: the player left out of the faces (EnvCubeHidePlayer): faces with 0 %llu, 1 %llu, 2 %llu, 3 %llu render nodes "
                       "hidden (body, item in the hands, vehicle); no player %llu\n",
                    static_cast<unsigned long long>(g_cubePlayerHidden[0]), static_cast<unsigned long long>(g_cubePlayerHidden[1]),
                    static_cast<unsigned long long>(g_cubePlayerHidden[2]), static_cast<unsigned long long>(g_cubePlayerHidden[3]),
                    static_cast<unsigned long long>(g_cubePlayerMissed));
        {
            char bend[512];
            zpass::BendBeforeStats(bend, sizeof(bend));
            fprintf(f, "vegetation motion (CRYMT_BENDBEFORE): the previous main bending %s\n", bend);
            zpass::MotionBlurStats(bend, sizeof(bend));
            fprintf(f, "exact object motion (CRYMT_OMB_EXACT): %s; at any preset (CRYMT_OMB_ANYPRESET) %s, frames let run below r_MotionBlur 3: %llu\n",
                    bend, g_mbGateOn ? "on" : "off", static_cast<unsigned long long>(g_mbGateForced));
        }
        fprintf(f, "engine cube: own frame id %d, main's frame id caught up %llu times\n", EnvCubeOwnFrame(),
                static_cast<unsigned long long>(g_frameIdCaughtUp));
        fprintf(f, "engine cube: box projection: flushes with a room %llu, without %llu, room changes %llu; faces drawn with the room's view distance %llu\n",
                static_cast<unsigned long long>(g_envBoxFacesIn), static_cast<unsigned long long>(g_envBoxFacesOut),
                static_cast<unsigned long long>(g_envBoxChanges), static_cast<unsigned long long>(g_envCubeRoomFaces));
        fprintf(f, "engine cube: light ids put back after its EF_ADDDlight %llu (lights outside the 3D engine's list %llu, overflow %llu)\n",
                static_cast<unsigned long long>(g_cubeIdsRestored), static_cast<unsigned long long>(g_cubeIdsOutside),
                static_cast<unsigned long long>(g_cubeIdsOverflow));
        fprintf(f, "engine cube: lights' camera indices (+0x200) put back %llu (projector lights in the level at its faces %llu)\n",
                static_cast<unsigned long long>(g_cubeCamIndicesRestored), static_cast<unsigned long long>(g_cubeProjectorsSeen));
        fprintf(f, "engine cube: the VisArea manager's words put back after a face %llu times; recursive cloud draws left out of its faces %llu\n",
                static_cast<unsigned long long>(g_cubeVisKept), static_cast<unsigned long long>(g_cubeCloudsSkipped));
        fprintf(f, "engine cube: shadow frustum lists put back after a face %llu (could not, smaller now %llu)\n",
                static_cast<unsigned long long>(g_cubeShadowListsKept), static_cast<unsigned long long>(g_cubeShadowListsLost));
        fprintf(f, "particle sound updates skipped on the render thread (left to main) %llu\n", static_cast<unsigned long long>(g_particleSoundSkipped));
        fprintf(f, "engine cube: light ids (+0) put back after a face beyond its own EF_ADDDlight's %llu\n", static_cast<unsigned long long>(g_cubeIdsAllRestored));
        fprintf(f, "GI lamps: the player's flashlight (projectors within 1.5 m of the camera) %llu frames\n",
                static_cast<unsigned long long>(g_flashlightLamps));
        fprintf(f, "renderer system events on main with the render thread made idle first %llu; all on main by event:",
                static_cast<unsigned long long>(g_renderSysEventSyncs));
        for (int k = 0; k < 32; k++)
            if (g_renderSysEvents[k])
                fprintf(f, " %d%s %llu", k, k == 31 ? "+" : "", static_cast<unsigned long long>(g_renderSysEvents[k]));
        fprintf(f, "\n");
        fprintf(f, "engine cube: light entities' shadow frustum pointers changed by its faces %llu\n", static_cast<unsigned long long>(g_cubeGsmChanged));
        fprintf(f, "shadow frustum lists: lights past the frame's list left out %llu\n",
                static_cast<unsigned long long>(g_nullShadowLights ? *g_nullShadowLights : 0));
        fprintf(f, "shadow frustum lists: null cascades left out %llu\n",
                static_cast<unsigned long long>(g_nullFrustumsSkipped ? *g_nullFrustumsSkipped : 0));
        fprintf(f, "projector lights' frustum tests %llu, with a camera outside the 3D engine's light cameras %llu (taken as inside, the camera-index crash)\n",
                static_cast<unsigned long long>(g_lightCamTests), static_cast<unsigned long long>(g_lightCamBad));
        if (g_cubeDiffFaces[0] + g_cubeDiffFaces[1] + g_cubeDiffFaces[2] + g_cubeDiffFaces[3] + g_cubeDiffFaces[4] + g_cubeDiffFaces[5])
        {
            fprintf(f, "engine cube faces drawn per face 0-5: %u %u %u %u %u %u; words changed by a face (offset: per face):\n", g_cubeDiffFaces[0],
                    g_cubeDiffFaces[1], g_cubeDiffFaces[2], g_cubeDiffFaces[3], g_cubeDiffFaces[4], g_cubeDiffFaces[5]);
            for (int pass = 0; pass < 2; pass++)
                for (int i = 0; i < (pass ? 0x100 : 0x400); i++)
                {
                    const uint32_t* c = pass ? g_cubeDiffVam[i] : g_cubeDiffEngine[i];
                    const uint32_t(*v)[2] = pass ? g_cubeDiffVamVal[i] : g_cubeDiffEngineVal[i];
                    if (c[0] + c[1] + c[2] + c[3] + c[4] + c[5])
                        fprintf(f, "  %s+0x%03x: %u %u %u %u %u %u  last %x>%x %x>%x %x>%x %x>%x %x>%x %x>%x\n", pass ? "visareas" : "3d engine", i * 4, c[0],
                                c[1], c[2], c[3], c[4], c[5], v[0][0], v[0][1], v[1][0], v[1][1], v[2][0], v[2][1], v[3][0], v[3][1], v[4][0], v[4][1],
                                v[5][0], v[5][1]);
                }
        }
        for (int i = 0; i < g_badLightCamN && i < 8; i++)
        {
            const BadLightCam& b = g_badLightCams[i];
            fprintf(f, "  light %p: camera index %d (cameras %d), in the frame's list at %d (+%d bytes, count %d), light entity %d (render node flags %x), "
                       "flags %x, at %.1f %.1f %.1f radius %.1f, frame %llu, %s thread, cube rendering %d\n",
                    static_cast<const void*>(b.light), b.index, b.camCount, b.listIndex, b.listRem, b.listCount, b.entity, b.rndFlags, b.flags,
                    b.x, b.y, b.z, b.radius, static_cast<unsigned long long>(b.frame), b.render ? "render" : "main", b.cube ? 1 : 0);
        }
        fprintf(f, "engine cube and the 3D engine's lights: list moved %llu, counts changed %llu, light cameras moved %llu; main's scene found them changed since %llu\n",
                static_cast<unsigned long long>(g_cubeLightsMoved), static_cast<unsigned long long>(g_cubeLightsCounted),
                static_cast<unsigned long long>(g_cubeCamsMoved), static_cast<unsigned long long>(g_sceneAfterCubeDiff));
        fprintf(f, "early barrier: %s; main waited for shadow prep (times of checks, ms/frame):", g_shadowBarrier ? "off" : "on");
        for (int k = 0; k < 4; k++)
            fprintf(f, " %s %llu of %llu, %.3f;", k == 0 ? "RenderWorld" : k == 1 ? "entity update" : k == 2 ? "terrain" : "AI update",
                    static_cast<unsigned long long>(g_shadowFenceWaits[k]), static_cast<unsigned long long>(g_shadowFenceChecks[k]),
                    g_shadowFenceTicks[k] * g_qpcToMs / frames);
        fprintf(f, "\n");
        if (g_threadLevel)
            fprintf(f, "render level per thread: %llu checks at RenderWorld; shared level changed %llu (first frame %llu), main not at -1 %llu (first frame %llu)\n",
                    static_cast<unsigned long long>(g_levelChecks), static_cast<unsigned long long>(g_levelSharedChanged),
                    static_cast<unsigned long long>(g_levelSharedFirst), static_cast<unsigned long long>(g_levelMainWrong),
                    static_cast<unsigned long long>(g_levelMainFirst));
        if (g_levelWatch)
        {
            fprintf(f, "level watch (main: RenderScene end to next RenderWorld; render: shadow prep done to next flush): %llu accesses, %d sites, %llu lost\n",
                    static_cast<unsigned long long>(g_levelHitsTotal), g_levelHitKinds, static_cast<unsigned long long>(g_levelHitsLost));
            for (int i = 0; i < g_levelHitKinds; i++)
            {
                const LevelHit& h = g_levelHits[i];
                fprintf(f, "  %s %llu x, first at frame %llu level %d, after", h.rt ? "render" : "main", static_cast<unsigned long long>(h.count),
                        static_cast<unsigned long long>(h.frame), h.level);
                PrintModuleOffset(f, h.at);
                fprintf(f, " <-");
                for (uintptr_t a : h.callers)
                    if (a)
                        PrintModuleOffset(f, a);
                fprintf(f, "\n");
            }
        }
        PrintCasterCensus(f);
        if (g_phaseFrames)
            fprintf(f, "flush phases ms/frame: start to preprocess %.3f, preprocess %.3f, shadow prep %.3f (shadow map draws %.3f, %.2f per frame)\n",
                    g_phaseTicks[0] * g_qpcToMs / g_phaseFrames, g_phaseTicks[1] * g_qpcToMs / g_phaseFrames,
                    g_phaseTicks[2] * g_qpcToMs / g_phaseFrames, g_shadowDrawTicks * g_qpcToMs / g_phaseFrames,
                    static_cast<double>(g_shadowDraws) / g_phaseFrames);
        fprintf(f, "viewSnapshot hits=%llu checks=%llu mismatches=%llu auxDeferred=%llu\n", static_cast<unsigned long long>(g_snapHits),
                static_cast<unsigned long long>(g_snapChecks), static_cast<unsigned long long>(g_snapMismatch),
                static_cast<unsigned long long>(g_auxDeferred));
        fprintf(f, "fill mirror: view setters mirrored=%llu checked=%llu mismatches=%llu other renderer objects reached=%llu\n",
                static_cast<unsigned long long>(g_mirrorCalls), static_cast<unsigned long long>(g_mirrorChecks),
                static_cast<unsigned long long>(g_mirrorMismatch), static_cast<unsigned long long>(g_mirrorMethodCalls));
        fprintf(f, "fill lights: flushes with copies=%llu light ids checked=%llu mismatches=%llu\n",
                static_cast<unsigned long long>(g_flushLightsCopied), static_cast<unsigned long long>(g_lightIdChecks),
                static_cast<unsigned long long>(g_lightIdMismatch));
        WriteCarryStats(f);
        fprintf(f, "fill proxies: created=%llu images applied=%llu translated at sync points=%llu objdata arrays not carried=%llu\n",
                static_cast<unsigned long long>(g_proxyCount), static_cast<unsigned long long>(g_proxyApplied),
                static_cast<unsigned long long>(g_proxyTranslated), static_cast<unsigned long long>(g_proxyDataArrays));
        fprintf(f, "fill polygons queued=%llu, permanent objects queued=%llu, level light queries answered=%llu\n",
                static_cast<unsigned long long>(g_polysQueued), static_cast<unsigned long long>(g_permQueued),
                static_cast<unsigned long long>(g_levelLightQueries));
        fprintf(f, "caustics: ocean flag reads=%llu, main had changed it=%llu\n", static_cast<unsigned long long>(g_oceanFlagReads),
                static_cast<unsigned long long>(g_oceanFlagRaced));
        fprintf(f, "fill fog contributions queued=%llu checked=%llu mismatches=%llu; fill lights queued=%llu\n", static_cast<unsigned long long>(g_fogQueued),
                static_cast<unsigned long long>(g_fogChecks), static_cast<unsigned long long>(g_fogMismatch),
                static_cast<unsigned long long>(g_fillLightsQueued));
        fprintf(f, "scaleform draws queued=%llu (%.1f KB a frame) fallbacks=%llu, ClearBuffer queued=%llu\n", static_cast<unsigned long long>(g_sfQueued),
                g_sfBytes / 1024.0 / frames, static_cast<unsigned long long>(g_sfFallbacks), static_cast<unsigned long long>(g_sfClears));
        fprintf(f, "particle object rays trimmed on the render thread: %.2f/frame\n", g_particleRaysTrimmed / frames);
        fprintf(f, "fill mesh SetIndices queued=%llu SetChunk queued=%llu, resource AddRef/Release queued=%llu (releases %llu)\n",
                static_cast<unsigned long long>(g_meshIndicesQueued), static_cast<unsigned long long>(g_meshChunksQueued),
                static_cast<unsigned long long>(g_resourceAddRefsQueued), static_cast<unsigned long long>(g_resourceReleasesQueued));
        if (g_saveWrites)
            fprintf(f, "async save: writes %llu (failed %llu), %.1f ms each on the worker, waited for %llu times\n",
                    static_cast<unsigned long long>(g_saveWrites.load()), static_cast<unsigned long long>(g_saveWriteFailures.load()),
                    g_saveWriteTicks.load() * g_qpcToMs / g_saveWrites.load(), static_cast<unsigned long long>(g_saveWaits.load()));
        fprintf(f, "texture updates queued=%llu checked=%llu mismatches=%llu, occlusion reads queued=%llu\n",
                static_cast<unsigned long long>(g_texUpdatesQueued), static_cast<unsigned long long>(g_texUpdateChecks),
                static_cast<unsigned long long>(g_texUpdateMismatch), static_cast<unsigned long long>(g_occlusionReadsQueued));
        fprintf(f, "level-loading profiler sections skipped off the loading thread=%llu\n", static_cast<unsigned long long>(g_loadSectionsSkipped));
        if (g_terrainOwn)
            fprintf(f, "terrain ownership: rebuilds=%llu surfaces=%llu meshes created on main=%llu direct calls=%llu handoffs=%llu pooled REs used=%llu pool empty=%llu\n",
                    static_cast<unsigned long long>(g_terrainRebuilds), static_cast<unsigned long long>(g_surfacesRecreated),
                    static_cast<unsigned long long>(g_mainMeshesCreated),
                    static_cast<unsigned long long>(g_mainMeshCalls), static_cast<unsigned long long>(g_mainMeshHandoffs),
                    static_cast<unsigned long long>(g_rePoolUsed), static_cast<unsigned long long>(g_rePoolEmpty));
        fprintf(f, "terrain texture ids queued=%llu\n", static_cast<unsigned long long>(g_terrainTexQueued));
        fprintf(f, "fill particles queued=%llu canUseGS checked=%llu mismatches=%llu\n", static_cast<unsigned long long>(g_particlesQueued),
                static_cast<unsigned long long>(g_particleGsChecks), static_cast<unsigned long long>(g_particleGsMismatch));
        fprintf(f, "EF_Query ids with a proxy argument:");
        for (int q = 0; q < 256; q++)
            if (g_proxyQueryHist[q])
                fprintf(f, " %x x%llu", q, static_cast<unsigned long long>(g_proxyQueryHist[q]));
        fprintf(f, "\n");
        fprintf(f, "engine lock waits=%llu, syncs while main holds an engine lock=%llu, reasons:",
                static_cast<unsigned long long>(g_engineLockWaits), static_cast<unsigned long long>(g_syncUnderLock));
        for (int i = 0; i < 8 && g_syncUnderLockCount[i]; i++)
            fprintf(f, " %d x%llu", g_syncUnderLockReason[i], static_cast<unsigned long long>(g_syncUnderLockCount[i]));
        fprintf(f, "\n");
        fprintf(f, "particle destructions deferred=%llu, inner render flags:", static_cast<unsigned long long>(g_particleDeferred));
        for (int i = 0; i < 8 && g_innerFlagCount[i]; i++)
            fprintf(f, " %x x%llu", g_innerFlagValue[i], static_cast<unsigned long long>(g_innerFlagCount[i]));
        fprintf(f, "\n");
        fprintf(f, "freesDeferred=%llu posesPrepared=%llu poseHits=%llu poseMisses=%llu (after main released %llu)\n",
                static_cast<unsigned long long>(g_freesDeferred), static_cast<unsigned long long>(g_posePrepared),
                static_cast<unsigned long long>(g_poseHits), static_cast<unsigned long long>(g_poseMisses),
                static_cast<unsigned long long>(g_poseMissesLate));
        if (!g_shadowBarrier)
            PrintShadowSkins(f);
        for (uint64_t i = 0; i < std::min(g_poseMissesLate, kLateMissLog); i++)
            fprintf(f, "  late pose miss: skin vtable %llx caller %llx object %llx lod %d\n",
                    static_cast<unsigned long long>(g_lateMiss[i].vtable), static_cast<unsigned long long>(g_lateMiss[i].ret),
                    static_cast<unsigned long long>(g_lateMiss[i].obj), g_lateMiss[i].lod);
        fprintf(f, "after BeginFrame changed: viewport=%llu camera=%llu modelview=%llu projection=%llu\n",
                static_cast<unsigned long long>(g_bfChanged[0]), static_cast<unsigned long long>(g_bfChanged[1]),
                static_cast<unsigned long long>(g_bfChanged[2]), static_cast<unsigned long long>(g_bfChanged[3]));
        fprintf(f, "snapshot misses by reason (slot, 1000+sync slot, 2000+matrix depth):");
        for (int k = 0; k < 16 && g_missReason[k][1]; k++)
            fprintf(f, " %lld=%lld", static_cast<long long>(g_missReason[k][0]), static_cast<long long>(g_missReason[k][1]));
        fprintf(f, "\n");
        fprintf(f, "querySnapshot hits=%llu mismatches=%llu releasesDeferred=%llu frameBoundaryChecks=%llu mismatches=%llu (after EndFrame %llu)\n",
                static_cast<unsigned long long>(g_queryHits), static_cast<unsigned long long>(g_queryMismatch),
                static_cast<unsigned long long>(g_releaseDeferred), static_cast<unsigned long long>(g_boundaryChecks),
                static_cast<unsigned long long>(g_boundaryMismatch), static_cast<unsigned long long>(g_endFrameMismatch));
        fprintf(f, "mainWaitMs/frame=%.3f rtBusyMs/frame=%.3f rtEndEf3DMs/frame=%.3f commands/frame=%.1f ringFull=%llu arenaFull=%llu\n",
                g_mainWaitTicks * g_qpcToMs / frames, g_rtBusyTicks.load() * g_qpcToMs / frames,
                g_rtEndEfTicks.load() * g_qpcToMs / frames, g_commands / frames,
                static_cast<unsigned long long>(g_ringFullWaits), static_cast<unsigned long long>(g_arenaFullWaits));
        fprintf(f, "main-thread D3D calls while async: %llu, from other threads: %llu, sites:\n",
                static_cast<unsigned long long>(g_devCallsAsync), static_cast<unsigned long long>(g_devCallsOther));
        for (int i = 0; i < g_devSiteCount; i++)
        {
            const DevSite& d = g_devSites[i];
            HMODULE mod = nullptr;
            char name[MAX_PATH] = "?";
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(d.ret), &mod);
            if (mod)
                GetModuleFileNameA(mod, name, sizeof(name));
            const char* base = strrchr(name, '\\');
            fprintf(f, "  dev method %3u x%-8llu %s+0x%llx\n", d.method, static_cast<unsigned long long>(d.count),
                    base ? base + 1 : name, static_cast<unsigned long long>(d.ret - reinterpret_cast<uintptr_t>(mod)));
        }
        fprintf(f, "sync slot  firstSync/frame  avgFirstMs  waits/frame  avgWaitMs\n");
        for (int i = 0; i < kMaxSyncReasons; i++)
        {
            const SyncStats& s = g_sync[i];
            if (!s.waits && !s.first)
                continue;
            fprintf(f, "%9d  %15.3f  %10.3f  %11.2f  %9.3f  %s\n", i, s.first / frames,
                    s.first ? s.firstTicks * g_qpcToMs / s.first : 0.0, s.waits / frames,
                    s.waits ? s.waitTicks * g_qpcToMs / s.waits : 0.0,
                    i >= kMethodReasonBase ? RendererMethodName(i - kMethodReasonBase) : "");
        }
    }
    fprintf(f, "query ids:");
    for (int i = 0; i < 256; i++)
        if (g_queryHist[i])
            fprintf(f, " %d=%.1f", i, g_queryHist[i] / frames);
    fprintf(f, "\nslot  frames%%  callsPerFrame  avgFirstCallMs\n");
    std::vector<int> order;
    for (int i = 0; i < g_slotCount; i++)
        if (g_slots[i].framesSeen)
            order.push_back(i);
    std::sort(order.begin(), order.end(), [](int a, int b) {
        return g_slots[a].firstSum * g_slots[b].framesSeen < g_slots[b].firstSum * g_slots[a].framesSeen;
    });
    for (int i : order)
    {
        const SlotStats& s = g_slots[i];
        fprintf(f, "%4d  %6.1f  %13.1f  %14.3f\n", i, 100.0 * s.framesSeen / frames, s.calls / frames,
                s.firstSum * g_qpcToMs / s.framesSeen);
    }
    WriteCensus(f);
    WriteFillSyncSites(f);
    WriteProbe(f);
    fclose(f);
}

// QPC time at which each top-level frame was dispatched, for matching slow frames with samples (CRYMT_FRAMELOG).
bool g_frameLogOn;
constexpr uint64_t kMaxFrameLog = 400000;
int64_t g_frameLog[kMaxFrameLog];

// Per-frame split of where main waits and what the render thread spends, for the first frames of a run.
// Main fields are indexed by the main frame, render-thread fields by the flush sequence number.
constexpr uint64_t kMaxDetail = 65536;
struct FrameDetail
{
    float waitEnd;     // WaitIdle(295): previous flush still running when main queues the frame
    float waitBarrier; // main held until preprocess and shadow prep are done
    float waitOther;   // other WaitIdle during the frame (fences, sync slots)
    uint32_t seq;
    int topReason;     // the WaitIdle reason main waited longest for in this frame
    float topWait;
};
FrameDetail g_detail[kMaxDetail];
float g_rtPre[kMaxDetail];   // flush start to engine callbacks done
float g_rtFlush[kMaxDetail]; // whole flush
float g_rtPhase[4][kMaxDetail]; // flush start to preprocess, preprocess, shadow prep, shadow map draws inside it
uint64_t g_waitAtFrameStart;
struct ReasonWait
{
    int reason;
    int64_t ticks;
};
ReasonWait g_frameWaits[8]; // this frame's WaitIdle time per reason (first 8 reasons)
int g_frameWaitCount;

void NoteFrameWait(int reason, int64_t ticks)
{
    for (int i = 0; i < g_frameWaitCount; i++)
        if (g_frameWaits[i].reason == reason)
        {
            g_frameWaits[i].ticks += ticks;
            return;
        }
    if (g_frameWaitCount < 8)
        g_frameWaits[g_frameWaitCount++] = {reason, ticks};
}

void WriteDetailLog()
{
    FILE* f = nullptr;
    if (fopen_s(&f, CryMTLog("crymt_detail.txt").c_str(), "w") != 0 || !f)
        return;
    fprintf(f, "frame waitEnd waitBarrier waitOther rtPre rtFlush seq topReason topWait rtStart rtPreproc rtShadow rtShadowDraw\n");
    const uint64_t n = std::min(g_frame, kMaxDetail);
    for (uint64_t i = 0; i < n; i++)
    {
        const FrameDetail& d = g_detail[i];
        const uint32_t s = d.seq % kMaxDetail;
        fprintf(f, "%llu %.3f %.3f %.3f %.3f %.3f %u %d %.3f %.3f %.3f %.3f %.3f\n", static_cast<unsigned long long>(i), d.waitEnd,
                d.waitBarrier, d.waitOther, g_rtPre[s], g_rtFlush[s], d.seq, d.topReason, d.topWait, g_rtPhase[0][s], g_rtPhase[1][s],
                g_rtPhase[2][s], g_rtPhase[3][s]);
    }
    fclose(f);
}

void WriteFrameLog()
{
    FILE* f = nullptr;
    if (fopen_s(&f, CryMTLog("crymt_frames.txt").c_str(), "w") != 0 || !f)
        return;
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    fprintf(f, "qpcfreq %lld\n", static_cast<long long>(freq.QuadPart));
    const uint64_t n = g_frame < kMaxFrameLog ? g_frame : kMaxFrameLog;
    for (uint64_t i = 0; i < n; i++)
        fprintf(f, "%lld\n", static_cast<long long>(g_frameLog[i]));
    fclose(f);
}

void WriteTrace()
{
    FILE* f = nullptr;
    if (fopen_s(&f, CryMTLog("crymt_trace.txt").c_str(), "w") != 0 || !f)
        return;
    fprintf(f, "frame=%llu calls=%d\n", static_cast<unsigned long long>(g_traceFrame), g_traceCount);
    for (int i = 0; i < g_traceCount; i++)
    {
        const TraceEntry& e = g_trace[i];
        HMODULE mod = nullptr;
        char name[MAX_PATH] = "?";
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(e.ret), &mod);
        if (mod)
            GetModuleFileNameA(mod, name, sizeof(name));
        const char* base = strrchr(name, '\\');
        fprintf(f, "%8.3f %4u %016llx %s+0x%llx\n", e.time * g_qpcToMs, e.slot, static_cast<unsigned long long>(e.arg),
                base ? base + 1 : name, static_cast<unsigned long long>(e.ret - reinterpret_cast<uintptr_t>(mod)));
    }
    fclose(f);
}
} // namespace

// The world frame counter (EndEf3D dispatches since start; the same frame of a timedemo in every run), for capture.
uint64_t CryMTWorldFrame() { return g_frame; }
// Top-level flushes the render thread began (the D3D12 back end's GI log tags its voxel draws with it).
uint32_t g_topFlushSerial;
uint32_t CryMTTopFlush() { return g_topFlushSerial; }

// The 3D engine's render recursion level as the calling thread sees it (its own with per-thread levels).
int CryMTRenderLevel() { return g_threadLevel ? ThreadRenderLevel() : *kRenderLevel; }

// Shader file investigation (CRYMT_PAKLOG=1): ICryPak::FOpen through the renderer's gEnv (0x382E74D0, pCryPak at
// +0x80), vtable slot 17 FOpen(name, mode, flags) (the renderer calls *0x88 so) and slot 16 FOpen(name, mode, game path,
// length) (Mod SDK order, overloads reversed). Every open of a shader script, shader cache or the GI texture goes to
// logs\mt\crymt_paklog.txt with its result.
namespace
{
using PakOpenFlagsFn = FILE* (*)(void*, const char*, const char*, unsigned);
using PakOpenPathFn = FILE* (*)(void*, const char*, const char*, char*, int);
PakOpenFlagsFn g_pakOpenFlags;
PakOpenPathFn g_pakOpenPath;
FILE* g_pakLog;
CRITICAL_SECTION g_pakLogCs;
void* g_pak;

// Size of an open CryPak file (FSeek slot 22, FTell slot 23): tells which pak's copy it is.
long PakSize(FILE* f)
{
    void** vt = *reinterpret_cast<void***>(g_pak);
    const auto seek = reinterpret_cast<size_t (*)(void*, FILE*, long, int)>(vt[22]);
    const auto tell = reinterpret_cast<long (*)(void*, FILE*)>(vt[23]);
    seek(g_pak, f, 0, SEEK_END);
    const long size = tell(g_pak, f);
    seek(g_pak, f, 0, SEEK_SET);
    return size;
}

void PakLog(const char* how, const char* name, const char* mode, FILE* result)
{
    if (!name)
        return;
    char lower[260];
    size_t n = 0;
    for (; name[n] && n + 1 < sizeof(lower); n++)
        lower[n] = static_cast<char>(tolower(static_cast<unsigned char>(name[n])));
    lower[n] = 0;
    if (!strstr(lower, "shaders") && !strstr(lower, "crymt") && !strstr(lower, ".cfi") && !strstr(lower, ".cfx"))
        return;
    EnterCriticalSection(&g_pakLogCs);
    fprintf(g_pakLog, "%s %s [%s] -> %s %ld\n", how, name, mode ? mode : "", result ? "open" : "none", -1L);
    fflush(g_pakLog);
    LeaveCriticalSection(&g_pakLogCs);
}

FILE* PakOpenFlagsHook(void* pak, const char* name, const char* mode, unsigned flags)
{
    FILE* f = g_pakOpenFlags(pak, name, mode, flags);
    PakLog("open", name, mode, f);
    return f;
}

FILE* PakOpenPathHook(void* pak, const char* name, const char* mode, char* path, int length)
{
    FILE* f = g_pakOpenPath(pak, name, mode, path, length);
    PakLog("open-path", name, mode, f);
    return f;
}
} // namespace

// MSAA (the game's anti-aliasing quality, r_FSAA) is not supported by the D3D12 back end yet: with multisampled targets
// DLAA and GI do not start and shadows went missing and flickered (island GPU demo, MSAA 4x, 2026-11-07). The MT mode
// (the game's own D3D10 renderer, no CRYMT_D3D12) keeps it since 2026-11-20: the game's anti-aliasing is all it has
// there (the user). The renderer's cvars
// (registered at CryRenderD3D10 0x3810DE81: r_FSAA -> 0x382E9B40, r_FSAA_samples -> 0x382E9B3C, build 6156) are put
// to 0 when the renderer creates its device (the configs are read by then, its targets not made yet) and every frame
// (the options menu may set them again; a resolution change re-creates the targets).
constexpr uintptr_t kCvFsaa = 0x382E9B40;
constexpr uintptr_t kCvFsaaSamples = 0x382E9B3C;

void CryMTForceNoMsaa()
{
    static const bool d3d12 = [] {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"CRYMT_D3D12", v, 8) && wcscmp(v, L"0") != 0;
    }();
    if (g_off || !d3d12 || !GetModuleHandleW(L"CryRenderD3D10.dll"))
        return;
    auto* fsaa = reinterpret_cast<volatile int*>(kCvFsaa);
    if (*fsaa == 0)
        return;
    char line[112];
    sprintf_s(line, "MSAA forced off: r_FSAA %d, samples %d (not supported by the D3D12 back end yet)", *fsaa,
              *reinterpret_cast<volatile int*>(kCvFsaaSamples));
    SetupLog(line);
    *fsaa = 0;
}

void CryMTInstallPakLog()
{
    static bool done;
    if (done || !GetEnvironmentVariableW(L"CRYMT_PAKLOG", nullptr, 0))
        return;
    const auto* env = *reinterpret_cast<uint8_t* const*>(0x382E74D0);
    void* pak = env ? *reinterpret_cast<void* const*>(env + 0x80) : nullptr;
    if (!pak)
        return;
    done = true;
    g_pak = pak;
    InitializeCriticalSection(&g_pakLogCs);
    fopen_s(&g_pakLog, CryMTLog("crymt_paklog.txt").c_str(), "w");
    if (!g_pakLog)
        return;
    void** vt = *reinterpret_cast<void***>(pak);
    DWORD old;
    VirtualProtect(vt + 16, 2 * sizeof(void*), PAGE_READWRITE, &old);
    g_pakOpenPath = reinterpret_cast<PakOpenPathFn>(vt[16]);
    g_pakOpenFlags = reinterpret_cast<PakOpenFlagsFn>(vt[17]);
    vt[16] = reinterpret_cast<void*>(&PakOpenPathHook);
    vt[17] = reinterpret_cast<void*>(&PakOpenFlagsHook);
    VirtualProtect(vt + 16, 2 * sizeof(void*), old, &old);
    fprintf(g_pakLog, "CryPak %p vtable %p hooked\n", pak, static_cast<void*>(vt));
}

extern "C" void* DevGateC(uint32_t idx, uintptr_t ret)
{
    const DWORD tid = GetCurrentThreadId();
    if (tid != g_mainThread && tid != g_rtTid)
    {
        InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&g_devCallsOther));
        return g_devOrig[idx];
    }
    if (g_async && tid == g_mainThread)
    {
        g_devCallsAsync++;
        int i = 0;
        while (i < g_devSiteCount && (g_devSites[i].method != idx || g_devSites[i].ret != ret))
            i++;
        if (i < g_devSiteCount)
            g_devSites[i].count++;
        else if (g_devSiteCount < kMaxDevSites)
            g_devSites[g_devSiteCount++] = {idx, ret, 1};
    }
    return g_devOrig[idx];
}

extern "C" void GateCommon();
extern "C" void DevGateCommon();
extern "C" uint64_t ReplayCall(void* target, CallFrame* regs, const uint64_t* stack);
asm(R"(
.intel_syntax noprefix
.text
.globl DevGateCommon
DevGateCommon:
    push rcx
    push rdx
    push r8
    push r9
    sub rsp, 0x68
    movups [rsp+0x20], xmm0
    movups [rsp+0x30], xmm1
    movups [rsp+0x40], xmm2
    movups [rsp+0x50], xmm3
    mov ecx, eax
    mov rdx, [rsp+0x88]
    call DevGateC
    movups xmm0, [rsp+0x20]
    movups xmm1, [rsp+0x30]
    movups xmm2, [rsp+0x40]
    movups xmm3, [rsp+0x50]
    add rsp, 0x68
    pop r9
    pop r8
    pop rdx
    pop rcx
    jmp rax

.globl GateCommon
GateCommon:
    push rbp
    mov rbp, rsp
    sub rsp, 0xA0
    mov [rsp+0x20], rcx
    mov [rsp+0x28], rdx
    mov [rsp+0x30], r8
    mov [rsp+0x38], r9
    movups [rsp+0x40], xmm0
    movups [rsp+0x50], xmm1
    movups [rsp+0x60], xmm2
    movups [rsp+0x70], xmm3
    mov ecx, eax
    lea rdx, [rsp+0x20]
    mov r8, rbp
    call GateC
    cmp rax, 1
    je 1f
    mov rcx, [rsp+0x20]
    mov rdx, [rsp+0x28]
    mov r8, [rsp+0x30]
    mov r9, [rsp+0x38]
    movups xmm0, [rsp+0x40]
    movups xmm1, [rsp+0x50]
    movups xmm2, [rsp+0x60]
    movups xmm3, [rsp+0x70]
    mov rsp, rbp
    pop rbp
    jmp rax
1:
    movups xmm0, [rsp+0x40]
    mov rax, [rsp+0x80]
    mov rsp, rbp
    pop rbp
    ret

.globl ReplayCall
ReplayCall:
    push rbp
    mov rbp, rsp
    push rbx
    push rsi
    sub rsp, 0xE0
    mov rbx, rcx
    mov rsi, rdx
    xor eax, eax
2:
    mov r10, [r8+rax*8]
    mov [rsp+0x20+rax*8], r10
    inc eax
    cmp eax, 24
    jb 2b
    mov rcx, [rsi]
    mov rdx, [rsi+0x08]
    mov r8, [rsi+0x10]
    mov r9, [rsi+0x18]
    movups xmm0, [rsi+0x20]
    movups xmm1, [rsi+0x30]
    movups xmm2, [rsi+0x40]
    movups xmm3, [rsi+0x50]
    call rbx
    mov [rsi+0x60], rax
    movups [rsi+0x20], xmm0
    add rsp, 0xE0
    pop rsi
    pop rbx
    pop rbp
    ret
.att_syntax prefix
)");

// Renderer interface census (CRYMT_CENSUS, with CRYMT_MODE=0): every method of every renderer class listed in
// logs\mt\census_vtables.txt (tools\prof\all_vtables.py) gets a stub that counts its calls, and the counts made
// between RenderWorld entry and the top-level EF_EndEf3D are summed: what main does to the renderer while it
// builds a frame. Stubs reach their counter and original through rip-relative operands in one allocation.
constexpr size_t kCensusStubSize = 16;
struct CensusData
{
    uint64_t count[kRendererMethodMax];
    uint64_t orig[kRendererMethodMax];
};
struct RendererClass
{
    uintptr_t vtable;
    int first, count;
    char name[72];
};
std::vector<RendererClass> g_rendererClasses;
int g_rendererMethods;
uint64_t g_methodOrig[kRendererMethodMax];
bool g_censusOn;
bool g_censusInR;
CensusData* g_census;
uint64_t g_censusStart[kRendererMethodMax];
uint64_t g_censusSum[kRendererMethodMax];
uint64_t g_censusFrames;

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
    if ((IsMeshMethod(method, kMeshStreamPtr) || IsMeshMethod(method, kMeshStreamPtr2)) && (frame[0] & 0xFF) == 0)
        return 0;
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

// "if (g_fillWindow && (r = FillMethodHook(method))) return r - 1; jmp original" with the argument registers kept.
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
    put({0x75, 0x0C});                               // jne slow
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
    constexpr size_t kThunkMax = 160; // EmitFillThunk writes 136 bytes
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
        for (int s = 0; s < cls.count && cls.vtable != kAuxVtable; s++)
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

// ---------------------------------------------------------------------------------------------------------------------
extern float g_tCurr[2], g_tFrame[2]; // the timer's snapshot of the frame being drawn (below: TimerGetCurrTime)
extern bool g_timerSnap;
// ---------------------------------------------------------------------------------------------------------------------
// DLSS (CRYMT_DLSS=1 with the D3D12 back end): sub-pixel camera jitter in SetCamera, and the scene handed to the back
// end before HDR post-processing, so tone mapping, bloom, motion blur and the HUD work on the anti-aliased image.
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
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
uint64_t g_rejitteredLists;                          // batch lists whose projection lost the jitter, given it back
bool g_jitterSuspended; // after the scene is handed over, until the next frame's first camera (or top-level flush)
uint64_t g_flushUnsuspends; // flushes that ended the suspension themselves (the frame's level-0 camera not seen)
bool g_topJittered;     // the projection on top of the stack carries this frame's jitter
uint32_t g_topJitterWidth, g_topJitterHeight; // the size that jitter was made for (undone with the same)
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
    static const bool off = [] {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"CRYMT_CAMTRACE", v, 8) && wcscmp(v, L"0") == 0;
    }();
    DWORD expected = 0;
    if (g_editor && !off)
        g_camTraceAt.compare_exchange_strong(expected, GetTickCount() + 3000);
}
const float* CamTraceProj(uintptr_t renderer)
{
    return **reinterpret_cast<float* const* const*>(renderer + kProjStackOffset);
}

void DlssCamera(uintptr_t renderer, const uint8_t* camera, int level)
{
    uint32_t width, height;
    // The main camera goes to the back end for DLSS and for GI; the jitter only with DLSS.
    const bool dlss = D3DLayerDlssScreen(&width, &height);
    if (!dlss && !D3DLayerScreen(&width, &height))
        return;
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
            std::fabs(vpAspect - static_cast<float>(vp[2]) / static_cast<float>(vp[3])) > 0.02f || level > 1)
            return;
        width = static_cast<uint32_t>(vp[2]);
        height = static_cast<uint32_t>(vp[3]);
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
        (fov < 0.2f && std::fabs(fov - frameFov) > 0.002f))
        return;
    float* proj = **reinterpret_cast<float***>(renderer + kProjStackOffset);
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
        g_dlssScene.shiftU = dlss ? g_jitterX / static_cast<float>(width) : 0.0f;
        g_dlssScene.shiftV = dlss ? g_jitterY / static_cast<float>(height) : 0.0f;
        if (level <= 1) // not a reflection's camera
        {
            FillFPlusLamps(renderer, width, height);
            D3DLayerCamera(&g_dlssScene);
        }
    }
    if (!dlss)
        return;
    const bool mainCamera = nearZ >= 0.1f;
    if (mainCamera)
        memcpy(g_mainProjPlain, proj, sizeof(g_mainProjPlain));
    ApplyJitter(proj, width, height, 1.0f);
    if (mainCamera)
    {
        memcpy(g_mainProjJittered, proj, sizeof(g_mainProjJittered));
        g_mainProjFrame = g_dlssFrame;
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
    if (g_giControl.aaDebug == 5 || g_jitterSuspended || g_mainProjFrame != g_dlssFrame || (g_jitterX == 0.0f && g_jitterY == 0.0f) ||
        *reinterpret_cast<const int*>(kRecurseLevel) != 1)
        return;
    float* p = **reinterpret_cast<float***>(renderer + kProjStackOffset);
    if (memcmp(p, g_mainProjPlain, sizeof(g_mainProjPlain)) != 0)
        return;
    p[8] = g_mainProjJittered[8];
    p[9] = g_mainProjJittered[9];
    reinterpret_cast<void (*)(uintptr_t)>(kViewProjUpdateFn)(renderer);
    g_rejitteredLists++;
}

// CRYMT_JITTERCHECK=1 (diagnosis 2026-11-21, Sandbox X's game mode: in ~3 % of frames most of the scene went pale for one
// frame with a temporal anti-aliasing): every top-scene batch list of the main renderer, after RejitterList, against this
// frame's jitter; a frame with lists off it gets one focus line at its scene hand-over (g_frame matches the frame stream's
// ids): per batch filter, lists without jitter / with another one.
bool g_jitterCheck;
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
        g_jcRefuse = 1;
        return;
    }
    if (g_editor)
    {
        // The editor: only the main renderer's post-processing on the main viewport, with this frame's camera seen
        // (GetMainViewport.patch); a preview's does not hand its picture over as the scene.
        const uint64_t mainViewport = g_mainViewport.load(std::memory_order_acquire);
        const int* vp = reinterpret_cast<const int*>(renderer + kViewportOffset);
        const int refuse = renderer != g_mainRenderer.load(std::memory_order_acquire) ? 2
                           : !g_dlssScene.valid                                     ? 3
                           : !mainViewport                                          ? 4
                           : !ValidViewportRect(vp)                                 ? 5
                           : PackViewportRect(vp) != mainViewport                   ? 6
                                                                                    : 0;
        if (refuse)
        {
            g_jcRefuse = refuse;
            memcpy(g_jcVp, vp, sizeof(g_jcVp));
            g_jcMainVp = mainViewport;
            return;
        }
    }
    g_jcHanded = true;
    g_dlssSceneFrame = g_dlssFrame;
    g_dlssScenes++;
    // CRYMT_SUNDUMP=1 (diagnostics): the level-1 lights at this point, once at frame 600: id, origin, flags and the first
    // 0x80 bytes as floats, with the camera, to logs\mt\crymt_sun.txt (finding the sun light's fields).
    static const bool sunDump = GetEnvironmentVariableW(L"CRYMT_SUNDUMP", nullptr, 0) != 0;
    if (sunDump && g_frame == 600)
    {
        const auto* r = reinterpret_cast<const uint8_t*>(renderer);
        const uint8_t* list = r + kRdLevelLights + 16;
        auto** lights = *reinterpret_cast<uint8_t** const*>(list);
        const int count = *reinterpret_cast<const int*>(list + 8);
        FILE* f = nullptr;
        if (fopen_s(&f, CryMTLog("crymt_sun.txt").c_str(), "w") == 0 && f)
        {
            const float* cam = reinterpret_cast<const float*>(r + kCameraOffset);
            fprintf(f, "camera bytes (floats):");
            for (int i = 0; i < 24; i++)
                fprintf(f, " %.3f", cam[i]);
            fprintf(f, "\nlevel-1 lights: %d\n", count);
            for (int i = 0; lights && i < count && i < 16; i++)
            {
                const uint8_t* l = lights[i];
                fprintf(f, "light %d id %d flags %08x origin %.1f %.1f %.1f\n  floats:", i, *reinterpret_cast<const int*>(l + kLightId),
                        *reinterpret_cast<const uint32_t*>(l + kLightFlags), *reinterpret_cast<const float*>(l + 4), *reinterpret_cast<const float*>(l + 8),
                        *reinterpret_cast<const float*>(l + 12));
                for (int k = 0; k < 0x80 / 4; k++)
                    fprintf(f, " %.3f", reinterpret_cast<const float*>(l)[k]);
                fprintf(f, "\n");
            }
            fclose(f);
        }
    }
    // CRYMT_VISDUMP=1 (diagnostics): at frames 600 and 1500 the VisAreas and portals (CVisAreaManager) and every light
    // entity of the level (C3DEngine + 0x788) with its flags and whether the frame's list has it, to logs\mt\crymt_vis.txt.
    static const bool visDump = GetEnvironmentVariableW(L"CRYMT_VISDUMP", nullptr, 0) != 0;
    if (visDump && (g_frame == 600 || g_frame == 1500))
    {
        FILE* f = nullptr;
        if (fopen_s(&f, CryMTLog("crymt_vis.txt").c_str(), g_frame == 600 ? "w" : "a") == 0 && f)
        {
            const auto* mgr = *reinterpret_cast<const uint8_t* const*>(kVisAreaManagerGlobal);
            fprintf(f, "frame %llu, VisAreaManager %p\n", static_cast<unsigned long long>(g_frame), static_cast<const void*>(mgr));
            for (int list = 0; mgr && list < 2; list++)
            {
                const uint8_t* const* areas = *reinterpret_cast<const uint8_t* const* const*>(mgr + (list ? kVamPortals : kVamVisAreas));
                const int count = *reinterpret_cast<const int*>(mgr + (list ? kVamPortals : kVamVisAreas) + 8);
                fprintf(f, "%s: %d\n", list ? "portals" : "visareas", count);
                for (int i = 0; areas && i < count && i < 400; i++)
                {
                    const uint8_t* a = areas[i];
                    const float* box = reinterpret_cast<const float*>(a + kVisAreaBox);
                    const float* amb = reinterpret_cast<const float*>(a + kVisAreaAmbient);
                    const float* pts = *reinterpret_cast<const float* const*>(a + kVisAreaPoints);
                    const int np = *reinterpret_cast<const int*>(a + kVisAreaPoints + 8);
                    fprintf(f, "  %3d '%.32s' box %.1f %.1f %.1f - %.1f %.1f %.1f height %.2f amb %.3f %.3f %.3f b110 %d b118 %d b119 %d f11c %.2f b120 %d b121 %d b17c %d portal %d nosky %d points %d:",
                            i, reinterpret_cast<const char*>(a + kVisAreaName), box[0], box[1], box[2], box[3], box[4], box[5],
                            *reinterpret_cast<const float*>(a + kVisAreaHeight), amb[0], amb[1], amb[2], a[0x110], a[0x118], a[0x119],
                            *reinterpret_cast<const float*>(a + 0x11C), a[0x120], a[0x121], a[0x17C], a[0x17D], a[0x17E], np);
                    for (int k = 0; pts && k < np && k < 6; k++)
                        fprintf(f, " (%.1f %.1f %.1f)", pts[k * 3], pts[k * 3 + 1], pts[k * 3 + 2]);
                    fprintf(f, "\n");
                }
            }
            const auto* engine = *reinterpret_cast<const uint8_t* const*>(k3DEngineGlobal);
            const auto* const* ents = engine ? *reinterpret_cast<const uint8_t* const* const*>(engine + kEngineLightEntities) : nullptr;
            const int nents = engine ? *reinterpret_cast<const int*>(engine + kEngineLightEntities + 8) : 0;
            const auto* r = reinterpret_cast<const uint8_t*>(renderer);
            const uint8_t* list = r + kRdLevelLights + 16;
            auto** frameLights = *reinterpret_cast<uint8_t** const*>(list);
            const int frameCount = *reinterpret_cast<const int*>(list + 8);
            fprintf(f, "light entities: %d (sun entity %p), frame's lights %d\n", nents, engine ? *reinterpret_cast<void* const*>(engine + kEngineSunEntity) : nullptr, frameCount);
            for (int i = 0; ents && i < nents && i < 400; i++)
            {
                const uint8_t* e = ents[i];
                const uint8_t* l = e + kLightEntityLight;
                const float* o = reinterpret_cast<const float*>(l + kLightOrigin);
                const float* c = reinterpret_cast<const float*>(l + kLightColour);
                bool inFrame = false;
                for (int k = 0; frameLights && k < frameCount && k < 32; k++)
                {
                    const float* fo = reinterpret_cast<const float*>(frameLights[k] + kLightOrigin);
                    inFrame = inFrame || (fabsf(fo[0] - o[0]) < 0.01f && fabsf(fo[1] - o[1]) < 0.01f && fabsf(fo[2] - o[2]) < 0.01f);
                }
                fprintf(f, "  %3d %p rnd %08x light flags %08x origin %.2f %.2f %.2f radius %.2f colour %.2f %.2f %.2f%s\n", i, static_cast<const void*>(e),
                        *reinterpret_cast<const uint32_t*>(e + kRenderNodeFlags), *reinterpret_cast<const uint32_t*>(l + kLightFlags), o[0], o[1], o[2],
                        *reinterpret_cast<const float*>(l + kLightRadius), c[0], c[1], c[2], inFrame ? " IN FRAME" : "");
            }
            fclose(f);
        }
    }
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
    // CRYMT_LIGHTDUMP=1 (diagnostics): every 1000 frames from 400 to 40000 the level-1 lights, all of CDLight as floats
    // and as hex, to logs\mt\crymt_lights.txt (finding the radius and type fields for the GI's voxel lamps).
    static const bool lightDump = GetEnvironmentVariableW(L"CRYMT_LIGHTDUMP", nullptr, 0) != 0;
    if (lightDump && g_frame >= 400 && g_frame <= 40000 && g_frame % 1000 == 400)
    {
        const auto* r = reinterpret_cast<const uint8_t*>(renderer);
        const uint8_t* list = r + kRdLevelLights + 16;
        auto** lights = *reinterpret_cast<uint8_t** const*>(list);
        const int count = *reinterpret_cast<const int*>(list + 8);
        FILE* f = nullptr;
        if (fopen_s(&f, CryMTLog("crymt_lights.txt").c_str(), g_frame == 400 ? "w" : "a") == 0 && f)
        {
            const float* cam = reinterpret_cast<const float*>(r + kCameraOffset);
            fprintf(f, "frame %llu camera %.2f %.2f %.2f, level-1 lights %d\n", static_cast<unsigned long long>(g_frame), cam[3], cam[7], cam[11], count);
            for (int i = 0; lights && i < count && i < 32; i++)
            {
                const uint8_t* l = lights[i];
                fprintf(f, "light %d id %d flags %08x origin %.2f %.2f %.2f\n", i, *reinterpret_cast<const int*>(l + kLightId),
                        *reinterpret_cast<const uint32_t*>(l + kLightFlags), *reinterpret_cast<const float*>(l + 4), *reinterpret_cast<const float*>(l + 8),
                        *reinterpret_cast<const float*>(l + 12));
                for (size_t k = 0; k < kLightBytes / 4; k++)
                {
                    const uint32_t u = reinterpret_cast<const uint32_t*>(l)[k];
                    float x;
                    memcpy(&x, &u, 4);
                    fprintf(f, "%s%03zx:%g/%08x", k % 8 ? " " : "\n  ", k * 4, x, u);
                }
                fprintf(f, "\n");
            }
            fclose(f);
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
    D3DLayerSceneDone(&g_dlssScene);
    g_dlssScene.valid = 0;
    // Post-processing and the HUD see the camera without jitter: undo it on the current projection.
    // With the size the jitter was made for (the editor's viewport is not the screen's: GetMainViewport.patch).
    uint32_t width, height;
    if (g_topJittered && D3DLayerScreen(&width, &height) && g_topJitterWidth && g_topJitterHeight)
    {
        width = g_topJitterWidth;
        height = g_topJitterHeight;
        ApplyJitter(**reinterpret_cast<float***>(renderer + kProjStackOffset), width, height, -1.0f);
        reinterpret_cast<void (*)(uintptr_t)>(kViewProjUpdateFn)(renderer);
        g_topJittered = false;
    }
    g_jitterSuspended = true;
    g_dlssFrame++;
    NextJitter();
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
    fprintf(f, "dlss: batch lists given the jitter back (their projection had lost it) %llu\n", static_cast<unsigned long long>(g_rejitteredLists));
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
        ProbeFlushStart();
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
        if (g_threadLevel && GetCurrentThreadId() == g_rtTid)
            SetThreadRenderLevel(-1);
        GpuMark(kGpuAfterFlush << 28);
        if (g_frustumTest)
            ProbeCompare();
        FrustumLogWrite(1);
        CarryBack(true);
        JitterCheckFlushEnd();
    }
    else if (c.slot == kEndFrame)
        GpuFrameEnd();
    const int64_t end = Now();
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
    case kResetToDefault:
        g_snapInvalid = true;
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
bool IsMirrored(uint32_t idx)
{
    return g_fakeOwned && (idx == kSetCamera || idx == kSetViewport);
}

uintptr_t MirrorCall(uint32_t idx, CallFrame* f, const uintptr_t* rbp)
{
    const size_t argBytes = idx == kSetCamera ? kCameraArgBytes : 0;
    auto* arg = argBytes ? static_cast<uint8_t*>(ArenaAlloc(argBytes)) : nullptr;
    auto* expect = static_cast<MirrorExpect*>(ArenaAlloc(sizeof(MirrorExpect)));
    if ((argBytes && !arg) || !expect)
    {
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

    if (IsMirrored(idx))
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
    char lines[6][320];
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
// take them from it) only at r_MotionBlur 3 or more (Very High; High sets 1). The pass's own tests (the pipeline at
// 0x380AB268 "> 1", FUN_38065C70 at 0x38065CBC ">= 3" and 0x38065F1C "3 or 5", begin and end of the pass) are pointed
// at an int of ours in a page within 2 GB of the renderer: r_MotionBlur, at least 3. The blur itself (FUN_38069510, the
// post effect) keeps reading r_MotionBlur, so the picture's blur stays as the preset has it. CryAnimation keeps the
// characters' previous bones at any r_MotionBlur but 0.
void MotionBlurGates()
{
    constexpr uintptr_t kMotionBlurCvar = 0x382E992C; // int r_MotionBlur
    static bool tried;
    if (!tried)
    {
        tried = true;
        wchar_t v[8] = {};
        const bool wanted = !(GetEnvironmentVariableW(L"CRYMT_OMB_ANYPRESET", v, 8) && _wtoi(v) == 0);
        const bool dlss = GetEnvironmentVariableW(L"CRYMT_DLSS", v, 8) != 0 && wcscmp(v, L"0") != 0;
        if (!wanted || !dlss || g_mode != 2)
            return;
        struct Site
        {
            uintptr_t at;
            uint8_t op0, op1;
            int len;
        };
        static const Site kSites[] = {{0x380AB268, 0x83, 0x3D, 7}, {0x38065CBC, 0x83, 0x3D, 7}, {0x38065F1C, 0x8B, 0x05, 6}};
        bool match = true;
        for (const Site& s : kSites)
        {
            const auto* p = reinterpret_cast<const uint8_t*>(s.at);
            int32_t disp = 0;
            memcpy(&disp, p + 2, 4);
            match = match && p[0] == s.op0 && p[1] == s.op1 && s.at + s.len + static_cast<intptr_t>(disp) == kMotionBlurCvar;
        }
        uint8_t* page = nullptr;
        for (uintptr_t hint = kRenderBase + kRenderSize + 0x200000; match && hint < kRenderBase + 0x40000000 && !page; hint += 0x10000)
            page = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!match || !page)
        {
            FocusLog("object motion at any preset: not patched (%s)", match ? "no page near the renderer" : "unexpected bytes");
            return;
        }
        g_mbGate = reinterpret_cast<int*>(page);
        *g_mbGate = *reinterpret_cast<const int*>(kMotionBlurCvar);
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
        FocusLog("object motion at any preset: the motion blur pass's tests read CryMT's value (r_MotionBlur, at least 3); "
                 "entities flagged at any value: %s", entPatched ? "yes" : "no (unexpected bytes)");
    }
    if (!g_mbGateOn)
        return;
    const int real = *reinterpret_cast<const int*>(kMotionBlurCvar);
    if (real < 3)
        g_mbGateForced++;
    *g_mbGate = real < 3 ? 3 : real;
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
        // CryNetwork's GameSpy lookups: its import slot again, should the load-time patch have been bound over.
        if (const int hooked = HookGameSpyLookups(reinterpret_cast<uintptr_t>(GetModuleHandleW(L"CryNetwork.dll"))))
            FocusLog("frame %llu: GameSpy name lookups: %d slot hooked, %d writes so far (2: the load-time patch was bound over)",
                     static_cast<unsigned long long>(g_frame), hooked, g_gameSpySlotWrites);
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
        EarlyFenceWait(2);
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
float g_envBoxRing[kEnvBoxRing][24];
std::atomic<uint32_t> g_envBoxRingSeq[kEnvBoxRing];
uint32_t g_envBoxSeq;

// The back end at the "CryMT env box <n>" mark: entry n of the ring (24 floats), false when it was written over.
bool CryMTEnvBox(uint32_t seq, float* out)
{
    std::atomic<uint32_t>& slot = g_envBoxRingSeq[seq % kEnvBoxRing];
    if (slot.load(std::memory_order_acquire) != seq)
        return false;
    memcpy(out, g_envBoxRing[seq % kEnvBoxRing], sizeof(g_envBoxRing[0]));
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

// The VisArea the point stands in (in its outline and height range; the smallest when several hold it) as a box.
bool EnvBoxRoom(const float p[3], EnvBoxShape& out)
{
    bool found = false;
    float bestVolume = 1e30f;
    AcquireSRWLockShared(&g_lampLock);
    for (int i = 0; i < g_visSnapCount; i++)
    {
        const float* a = g_visSnap[i];
        if (p[0] < a[0] || p[0] > a[2] || p[1] < a[1] || p[1] > a[3] || p[2] < a[4] || p[2] > a[5])
            continue;
        const int np = std::min(static_cast<int>(a[6]), 16);
        bool inside = false;
        for (int k = 0, j = np - 1; k < np; j = k++)
        {
            const float xk = a[8 + 2 * k], yk = a[9 + 2 * k], xj = a[8 + 2 * j], yj = a[9 + 2 * j];
            if ((yk > p[1]) != (yj > p[1]) && p[0] < (xj - xk) * (p[1] - yk) / (yj - yk) + xk)
                inside = !inside;
        }
        const float volume = (a[2] - a[0]) * (a[3] - a[1]) * (a[5] - a[4]);
        if (!inside || volume >= bestVolume)
            continue;
        // The outline's smallest enclosing rectangle: one of its sides lies along an edge of the outline's hull; the
        // outline's own edges are tried (exact for rectangles and convex outlines, a fair box for the rest).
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
            continue;
        box.c[2] = 0.5f * (a[4] + a[5]);
        box.h[2] = 0.5f * (a[5] - a[4]);
        EnvBoxCanon(box);
        out = box;
        bestVolume = volume;
        found = true;
    }
    ReleaseSRWLockShared(&g_lampLock);
    return found;
}

// Each flush (EnvCubeUpdate on the render thread, main held): the box against this frame's camera (the cube's centre; the
// materials' points are camera-relative too, so half floats hold it to a centimetre) and its mark. The data (8 floats):
// the strength (0 none), the yaw (radians), the half extents x y z, the box centre minus the camera x y z.
// Returns whether the camera stands in a room (a VisArea), with the switch on or off (the cube's view distance there).
bool EnvBoxUpdate(const float cam[3])
{
    static const int base = EnvCubeSetting("CRYMT_ENVBOX", 1) != 0 ? 1 : 0;
    const int setting = g_giControl.envBox.load();
    const bool on = (setting >= 0 ? setting : base) != 0;
    static EnvBoxShape cur, from, to, target; // target: the room as found (canonical), to: its form nearest the morph's start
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
    EnvBoxShape room{};
    const bool inRoom = EnvBoxRoom(cam, room);
    if (!on)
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
                cur = from = room; // nothing shown yet: no morph, only the fade in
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
    float d[24] = {};
    if (have && strength > 0.001f)
    {
        d[0] = std::min(strength, 1.0f);
        d[1] = cur.yaw;
        for (int k = 0; k < 3; k++)
        {
            d[2 + k] = cur.h[k];
            d[5 + k] = cur.c[k] - cam[k];
        }
        g_envBoxFacesIn++;
    }
    else
        g_envBoxFacesOut++;
    const uint32_t seq = ++g_envBoxSeq;
    std::atomic<uint32_t>& slot = g_envBoxRingSeq[seq % kEnvBoxRing];
    slot.store(~0u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    memcpy(g_envBoxRing[seq % kEnvBoxRing], d, sizeof(d));
    slot.store(seq, std::memory_order_release);
    char mark[32];
    snprintf(mark, sizeof(mark), "CryMT env box %u", seq);
    D3DLayerPassName(mark);
    static uint64_t logged;
    if (have && logged < 8 && g_envBoxChanges > logged)
    {
        logged = g_envBoxChanges;
        FocusLog("frame %llu: env box: centre %.2f %.2f %.2f, half %.2f %.2f %.2f, yaw %.1f deg (camera %.1f %.1f %.1f)",
                 static_cast<unsigned long long>(g_frame), target.c[0], target.c[1], target.c[2], target.h[0], target.h[1], target.h[2],
                 target.yaw * 57.29578f, cam[0], cam[1], cam[2]);
    }
    return inRoom;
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
    // The box projection every flush (its data is the room's box against this frame's camera), a face drawn or not.
    const bool inRoom = EnvBoxUpdate(cam);
    if (flushes++ % rate != 0)
        return;
    // One face a call, always (entry +1 set, the face at +8 cycles): the engine's six-face pass would draw them all into
    // one slice (kTextureRtv). After a jump the faces start again from 0; the water reads the cube once it has six.
    static int facesDrawn;
    if (g_envCubeRefill)
    {
        g_envCubeRefill = false;
        facesDrawn = 0;
    }
    static float lastHours = -1.0f;
    const float dx = cam[0] - g_envCubePos[0], dy = cam[1] - g_envCubePos[1], dz = cam[2] - g_envCubePos[2];
    // A jump of the time of day (the panel's Num+ / Num-, a script) redraws the whole cube too; the fast time's small steps
    // are mixed in (the back end's blending).
    const float hours = g_giControl.timeOfDay;
    const float hourStep = hours >= 0 && lastHours >= 0 ? std::fabs(hours - lastHours) : 0.0f;
    const bool timeJump = std::min(hourStep, 24.0f - hourStep) > 0.1f;
    lastHours = hours;
    // Under the ocean (the camera below its level) the water is seen from below: its reflections look down at the sea
    // floor, so the -Z face is drawn, and crossing the level draws the whole cube again.
    const auto* terrain = *reinterpret_cast<const uint8_t* const*>(kTerrainGlobal);
    const float ocean = terrain ? *reinterpret_cast<const float*>(terrain + kTerrainOceanLevel) : -1e9f;
    const bool underwater = cam[2] < ocean;
    static bool wasUnderwater;
    const bool waterCrossed = underwater != wasUnderwater;
    wasUnderwater = underwater;
    if (dx * dx + dy * dy + dz * dz > jump * jump || timeJump || waterCrossed)
    {
        *reinterpret_cast<int*>(entry + 8) = 0;
        facesDrawn = 0;
        if (++g_envCubeFull <= 10)
            FocusLog("frame %llu: engine cube moved to %.1f %.1f %.1f: all faces again", static_cast<unsigned long long>(g_frame), cam[0], cam[1],
                     cam[2]);
    }
    entry[1] = 1;
    *reinterpret_cast<int*>(0x382E984C) = 0; // the renderer's "all faces next time" (FUN_380D4F00 clears it after a render)
    // The -Z face is drawn in its turn (CRYMT_ENVCUBE_DOWN, default 1 since 2026-11-25: the materials reflect the ground, and
    // one drawn only after moves kept what the moment after the move had shown). 0: drawn again once the camera is
    // CRYMT_ENVCUBE_DOWNMOVE metres (4) from where it was last drawn: the cube follows the camera face by face, so a walk
    // never counted as a jump and the down face kept the start's ground for the whole game (the user, island 2026-11-13:
    // a hut's floor in the cube on the beach).
    static const int downBase = EnvCubeSetting("CRYMT_ENVCUBE_DOWN", 1) != 0 ? 1 : 0;
    static const float downMove = static_cast<float>(std::max(EnvCubeSetting("CRYMT_ENVCUBE_DOWNMOVE", 4), 1));
    static float downPos[3] = {1e9f, 1e9f, 1e9f};
    const float ddx = cam[0] - downPos[0], ddy = cam[1] - downPos[1], ddz = cam[2] - downPos[2];
    const bool downMoved = ddx * ddx + ddy * ddy + ddz * ddz > downMove * downMove;
    const bool downOn = (g_giControl.envCubeDown >= 0 ? g_giControl.envCubeDown.load() : downBase) != 0 || underwater || downMoved;
    if (*reinterpret_cast<int*>(entry + 8) == 5 && facesDrawn >= 6 && !downOn)
        *reinterpret_cast<int*>(entry + 8) = 0;
    if (*reinterpret_cast<int*>(entry + 8) == 5) // the down face is drawn now
        memcpy(downPos, cam, sizeof(downPos));
    // The face's render target view: made anew for this face (the engine keeps the first one for all).
    if (auto* ct = *reinterpret_cast<uint8_t**>(texture + 0x98))
        if (auto*& rtv = *reinterpret_cast<ID3D10RenderTargetView**>(ct + kTextureRtv))
        {
            rtv->Release();
            rtv = nullptr;
        }
    for (int k = 0; k < 3; k++)
    {
        g_envCubePos[k] = cam[k];
        reinterpret_cast<float*>(entry + 0x24)[k] = cam[k];
        reinterpret_cast<float*>(entry + 0x30)[k] = cam[k];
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
            uint8_t* page = nullptr;
            for (uintptr_t hint = kRenderBase + kRenderSize + 0x200000; hint < kRenderBase + 0x40000000 && !page; hint += 0x10000)
                page = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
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
    char cubeMark[48];
    snprintf(cubeMark, sizeof(cubeMark), "%s f%d", facesDrawn < 6 ? "CryMT engine cube fresh" : "CryMT engine cube",
             std::min(std::max(*reinterpret_cast<const int*>(entry + 8), 0), 5));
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
    float* const viewDistAt = EnvCubeViewDistSet(inRoom, savedViewDist); // the objects' distance in a room's faces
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
    auto* ctexture = *reinterpret_cast<uint8_t**>(texture + 0x98);
    auto* object = ctexture ? *reinterpret_cast<ID3D10Resource**>(ctexture + kTextureDevice) : nullptr;
    if (object != lastObject)
    {
        if (lastObject) // another size (r_EnvCMResolution): the whole cube again (fresh, from the next render)
        {
            *reinterpret_cast<int*>(entry + 8) = 0;
            g_envCubeRefill = true;
        }
        lastObject = object;
        if (lastCube)
            lastCube->Release();
        lastCube = nullptr;
        if (object && FAILED(object->QueryInterface(__uuidof(ID3D10Texture2D), reinterpret_cast<void**>(&lastCube))))
            lastCube = nullptr;
        g_envCubeSwaps++;
        D3D10_TEXTURE2D_DESC d{};
        if (lastCube)
            lastCube->GetDesc(&d);
        if (g_envCubeSwaps <= 4)
            FocusLog("frame %llu: engine env cube at %.1f %.1f %.1f: device object %p, texture %p %ux%u format %d, %u mips, array %u, misc %x, "
                     "flags %x, a face every %d flushes",
                     static_cast<unsigned long long>(g_frame), cam[0], cam[1], cam[2], static_cast<void*>(object), static_cast<void*>(lastCube),
                     d.Width, d.Height, static_cast<int>(d.Format), d.MipLevels, d.ArraySize, d.MiscFlags, flags, rate);
    }
    // The water gets the cube once this texture has all its faces; a later refill (a jump, the time of day) keeps it (the old
    // faces until the new ones come: better than none; the back end's HDR copy swaps them face by face).
    static ID3D10Resource* filledObject;
    facesDrawn++;
    if (facesDrawn >= 6)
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

void CaptureRtPoses();

// CRYMT_FRUSTUMTEST: which bytes of the level-1 lights (CDLight, 0x258) and their shadow frustums (0x388,
// array of up to 8 at light+0x1F0) the render thread changes after the engine callbacks, i.e. during S.
// Renderer light list for level L: TArray at renderer + (L + 0xF4) * 16 (pointer, count).
struct ProbeCopy
{
    const uint8_t* live;
    size_t bytes;
    size_t at;
};
std::vector<ProbeCopy> g_probe;
std::vector<uint8_t> g_probeData;
uint64_t g_lightChangedP[kLightBytes]; // during preprocess and shadow prep (P)
uint64_t g_frustumChangedP[kFrustumBytes];
uint64_t g_lightChanged[kLightBytes]; // after the engine callbacks (S)
uint64_t g_frustumChanged[kFrustumBytes];
uint64_t g_probeFrames;

void ProbeSnapshot()
{
    g_probe.clear();
    g_probeData.clear();
    const auto* list = reinterpret_cast<const uint8_t*>(g_renderer) + (1 + 0xF4) * 16;
    auto* const* lights = *reinterpret_cast<uint8_t* const* const*>(list);
    const int count = *reinterpret_cast<const int*>(list + 8);
    const auto add = [](const uint8_t* p, size_t n) {
        g_probe.push_back({p, n, g_probeData.size()});
        g_probeData.insert(g_probeData.end(), p, p + n);
    };
    for (int i = 0; i < count && lights; i++)
    {
        const uint8_t* light = lights[i];
        if (!light)
            continue;
        add(light, kLightBytes);
        auto* const* frustums = *reinterpret_cast<uint8_t* const* const*>(light + 0x1F0);
        for (int k = 0; frustums && k < 8 && frustums[k]; k++)
            add(frustums[k], kFrustumBytes);
    }
}

void ProbeCompare(bool afterP)
{
    for (const ProbeCopy& p : g_probe)
    {
        uint64_t* hist = p.bytes == kLightBytes ? (afterP ? g_lightChangedP : g_lightChanged) : (afterP ? g_frustumChangedP : g_frustumChanged);
        for (size_t b = 0; b < p.bytes; b++)
            if (p.live[b] != g_probeData[p.at + b])
                hist[b]++;
    }
    if (!afterP)
        g_probeFrames++;
    g_probe.clear();
}

void ProbeCompare()
{
    ProbeCompare(false);
}

// Flush start: the level-1 light list was filled by main's frame.
void ProbeFlushStart()
{
    if (g_frustumTest)
        ProbeSnapshot();
}

void WriteProbe(FILE* f)
{
    if (!g_frustumTest)
        return;
    fprintf(f, "frustum test over %llu flushes, offsets the render thread changed during S (offset x frames):\n  lights:",
            static_cast<unsigned long long>(g_probeFrames));
    for (size_t b = 0; b < kLightBytes; b++)
        if (g_lightChanged[b])
            fprintf(f, " %zx x%llu", b, static_cast<unsigned long long>(g_lightChanged[b]));
    fprintf(f, "\n  frustums:");
    for (size_t b = 0; b < kFrustumBytes; b++)
        if (g_frustumChanged[b])
            fprintf(f, " %zx x%llu", b, static_cast<unsigned long long>(g_frustumChanged[b]));
    fprintf(f, "\n  during P, lights:");
    for (size_t b = 0; b < kLightBytes; b++)
        if (g_lightChangedP[b])
            fprintf(f, " %zx x%llu", b, static_cast<unsigned long long>(g_lightChangedP[b]));
    fprintf(f, "\n  during P, frustums:");
    for (size_t b = 0; b < kFrustumBytes; b++)
        if (g_frustumChangedP[b])
            fprintf(f, " %zx x%llu", b, static_cast<unsigned long long>(g_frustumChangedP[b]));
    fprintf(f, "\n");
}

// Fill mode: the flush works on copies of the level-1 lights and their shadow frustums, so main can rebuild the
// 3D engine's per-frame light array (C3DEngine+0x760, CDLight by value) and its frustums (InitShadowFrustums)
// for the next frame while the flush still draws this one. Measured with CRYMT_FRUSTUMTEST: during preprocess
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
    if (g_frustumTest)
    {
        ProbeCompare(true);
        ProbeSnapshot();
    }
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

void ForgetShadowSkin(void* skin)
{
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

// The .pbr companions (Pbr.cpp): every 64 frames on main, the albedo map of each .pbr material is asked from the renderer
// by name (IRenderer::EF_LoadTexture, slot 104 in the Mod SDK's order, which CryMT's other slots match): loaded already,
// it is the same CTexture the material draws with. Its device texture (+0x28) is registered with the D3D12 back end
// against the companion's _ra.dds (Dx12PbrRegister checks it is one of the back end's 2D textures); again when the device
// texture changes (streaming). The 3D engine's material manager did not hold the imports' materials (FindMaterial gave
// null and its map never gained them, 2026-11-19), so materials are not looked up at all.
ID3D10ShaderResourceView* Dx12PbrLoadDds(const wchar_t* path, bool srgb);
bool Dx12PbrRegister(ID3D10Resource* diffuse, ID3D10ShaderResourceView* view);
void Dx12PbrStats(uint64_t* binds, int* materials);
namespace
{
const uint8_t* EngineEnv(); // below: gEnv where its module is at its own base
struct PbrRegistration
{
    uintptr_t texture = 0;                     // the CTexture (one reference held for the run)
    ID3D10Resource* deviceTexture = nullptr;   // what was registered
    ID3D10ShaderResourceView* view = nullptr;  // the _ra.dds view currently registered on deviceTexture
    int logs = 0;
    uint64_t retryAt = 0;                      // a failed registration is tried again from this tick frame (as rarely as before: 64 frames)
};
std::map<std::string, PbrRegistration> g_pbrRegs; // keyed by PbrTextureKey(albedo), survives rescans without extra AddRef
std::map<std::pair<std::wstring, uint64_t>, ID3D10ShaderResourceView*> g_pbrViewByPath; // (path, writeTime): kept for the run

uint64_t FileWriteTicks(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
        return 0;
    return (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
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

// Every 8th frame on main: materials whose albedo is not found yet are looked up, at most 64 a tick (round robin; a whole
// pass right after a .pbr scan, i.e. a level load); found ones get their _ra.dds registered on the albedo's device texture.
void PbrRegisterTick()
{
    static uint64_t frames;
    static int doneSerial = -1;
    static size_t cursor;
    if (g_levelChange || (frames++ & 7) != 0)
        return;
    int serial = 0;
    const auto list = PbrMaterialList(&serial);
    if (list.empty())
        return;
    if (!EngineEnv() || !*reinterpret_cast<const uintptr_t*>(EngineEnv() + 0x18)) // gEnv->pRenderer
        return;
    const bool wholePass = serial != doneSerial;
    doneSerial = serial;
    if (wholePass)
    {
        for (auto& kv : g_pbrRegs)
        {
            if (!kv.second.deviceTexture)
                continue;
            const PbrMaterial* cur = PbrForTexture(kv.first.c_str());
            if (!cur || (cur->roughnessMap.empty() && cur->aoMap.empty()))
            {
                Dx12PbrRegister(kv.second.deviceTexture, nullptr);
                kv.second.deviceTexture = nullptr;
                kv.second.view = nullptr;
            }
        }
    }
    int lookups = 0;
    for (size_t n = 0; n < list.size(); n++)
    {
        const PbrMaterial* m = list[(cursor + n) % list.size()];
        if ((m->roughnessMap.empty() && m->aoMap.empty()) || m->albedo.empty())
            continue;
        PbrRegistration& reg = g_pbrRegs[PbrTextureKey(m->albedo.c_str())];
        if (!reg.texture)
        {
            if (!wholePass && lookups >= 64)
            {
                cursor = (cursor + n) % list.size();
                break;
            }
            lookups++;
            reg.texture = LoadedTextureByName(m->albedo.c_str());
            if (!reg.texture)
                continue;
        }
        auto* device = *reinterpret_cast<ID3D10Resource* const*>(reg.texture + 0x28);
        if (!device || (!wholePass && device == reg.deviceTexture && reg.view) || frames < reg.retryAt)
            continue;
        const std::wstring path = PbrFilePath(m->roughnessMap.empty() ? m->aoMap : m->roughnessMap);
        const uint64_t stamp = path.empty() ? 0 : FileWriteTicks(path);
        ID3D10ShaderResourceView*& view = g_pbrViewByPath[{path, stamp}];
        if (device == reg.deviceTexture && view && view == reg.view)
            continue;
        if (!view && !path.empty())
            view = Dx12PbrLoadDds(path.c_str(), false);
        const bool ok = view && Dx12PbrRegister(device, view);
        if (ok)
        {
            if (reg.deviceTexture != device)
                g_pbrRegistered++;
            reg.deviceTexture = device;
            reg.view = view;
        }
        else
            reg.retryAt = frames + 64;
        if ((!ok && reg.logs < 3) || (ok && g_pbrRegistered <= 20))
        {
            reg.logs++;
            FocusLog("frame %llu: pbr %s: %s (texture %p, device %p, view %p)", static_cast<unsigned long long>(g_frame), m->albedo.c_str(),
                     ok ? "registered" : path.empty() ? "its _ra.dds not found" : view ? "the device texture is not the back end's" : "_ra.dds not loaded",
                     reinterpret_cast<void*>(reg.texture), static_cast<void*>(device), static_cast<void*>(view));
        }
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
    uint32_t morph;
    void* quats[4];
    void* remap;
    float shape[32];
};
std::vector<PoseEntry> g_poseCache;
std::vector<uintptr_t> g_frameObjects;
std::vector<uintptr_t> g_rtFrameObjects;
uint64_t g_poseHits;
uint64_t g_poseMisses;
uint64_t g_poseMissesLate;
uint64_t g_posePrepared;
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
    for (int k = 0; k < 4; k++)
    {
        if (!live[k] || !e.bones)
        {
            e.quats[k] = live[k];
            continue;
        }
        e.quats[k] = alloc(arrayBones * kQuatTSSize);
        if (!e.quats[k])
            return false;
        memcpy(e.quats[k], live[k], arrayBones * kQuatTSSize);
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
    for (const PoseEntry& e : g_poseCache)
        if (e.skin == skin && e.lod == lod && e.matrix == matrix)
        {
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
            g_poseCache.push_back(e);
            return ReturnPose(e, l, s, mbl, mbs, shape, morph, remap);
        }
    }
    else
    {
        // Main is running: another render object of a character already taken this frame gets the same
        // bone arrays (they belong to the skeleton; lod and matrix only steer CPU-side deformation).
        for (const PoseEntry& e : g_poseCache)
            if (e.skin == skin)
            {
                g_poseHits++;
                return ReturnPose(e, l, s, mbl, mbs, shape, morph, remap);
            }
        if (g_poseMissesLate < kLateMissLog)
            g_lateMiss[g_poseMissesLate] = {*static_cast<uintptr_t*>(skin), reinterpret_cast<uintptr_t>(__builtin_return_address(0)),
                                            reinterpret_cast<uintptr_t>(matrix) - 0x14, lod};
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

void* ArenaAllocPublic(size_t bytes);

// Takes the poses of the characters on the given render objects that are not cached yet.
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
        PoseEntry e{};
        e.skin = skin;
        e.lod = *reinterpret_cast<uint8_t*>(obj + kObjLod);
        e.matrix = reinterpret_cast<const void*>(obj + kObjMatrix);
        bool seen = false;
        for (const PoseEntry& c : g_poseCache)
            if (c.skin == e.skin && c.lod == e.lod && c.matrix == e.matrix)
                seen = true;
        if (seen)
            continue;
        if (!CapturePose(e, alloc))
            break;
        g_poseCache.push_back(e);
        g_posePrepared++;
    }
    objects.clear();
}

// Main, render thread idle: the shadow-only characters the last flushes listed, unless the main view has them.
void CaptureShadowSkins()
{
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
        if (g_frame - s.seen > 300) // not drawn in shadows for ~5 s
        {
            g_shadowSkins[i] = g_shadowSkins.back();
            g_shadowSkins.pop_back();
            continue;
        }
        i++;
        bool cached = false;
        for (const PoseEntry& e : g_poseCache)
            cached = cached || e.skin == s.skin;
        if (cached)
            continue;
        const auto vt = *static_cast<const uintptr_t*>(s.skin);
        if ((vt != kCharInstanceVtable && vt != kSkinInstanceVtable) ||
            (vt == kSkinInstanceVtable && !*reinterpret_cast<void* const*>(static_cast<uint8_t*>(s.skin) + 0xE8)))
            continue; // detached (or not a character any more)
        PoseEntry e{};
        e.skin = s.skin;
        e.lod = s.lod;
        e.matrix = identity;
        if (!CapturePose(e, ArenaAllocPublic))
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

void CaptureCharacter(void* ci, const float* matrix)
{
    const auto vt = *static_cast<const uintptr_t*>(ci);
    if (vt != kCharInstanceVtable && vt != kSkinInstanceVtable)
        return;
    if (vt == kSkinInstanceVtable && !*reinterpret_cast<void* const*>(static_cast<uint8_t*>(ci) + 0xE8))
        return; // a detached skin attachment: nothing to draw
    g_casterCharSeen++;
    for (const PoseEntry& e : g_poseCache)
        if (e.skin == ci)
            return;
    PoseEntry e{};
    e.skin = ci;
    e.lod = 0;
    e.matrix = matrix;
    if (CapturePose(e, ArenaAllocPublic))
    {
        g_poseCache.push_back(e);
        g_casterCharPoses++;
    }
}

void CaptureCharacterTree(void* ci, const float* matrix, int depth)
{
    CaptureCharacter(ci, matrix);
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
            CaptureCharacterTree(child, matrix, depth + 1);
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
                    float* m = static_cast<float*>(ArenaAllocPublic(48));
                    if (!m)
                        return;
                    using GetCharFn = void*(__fastcall*)(void*, int, float*, bool);
                    void* ch = reinterpret_cast<GetCharFn>((*reinterpret_cast<void***>(node))[3])(node, s, m, false);
                    if (ch)
                        CaptureCharacterTree(ch, m, 0);
                }
            }
        }
    }
}

// Called on main with the render thread idle, right before the frame is queued.
void PrepareSkinning(uintptr_t renderer)
{
    g_poseCache.clear();
    g_rtPoseUsed = 0;
    CaptureObjectPoses(g_frameObjects, ArenaAllocPublic);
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
PostLoadLevelFn g_origPostLoadLevel;
uint64_t g_levelChanges;

void BeginLevelChange()
{
    if (g_mode != 2 || GetCurrentThreadId() != g_mainThread)
        return;
    WaitIdlePublic(297);
    RunPendingGc();
    RunPendingMaterialDeletes();
    g_levelChange = true;
}

void __fastcall HookUnloadLevel(void* engine, bool force)
{
    BeginLevelChange();
    g_levelChanges++;
    g_origUnloadLevel(engine, force);
}

bool __fastcall HookLoadLevel(void* engine, const char* folder, const char* mission)
{
    BeginLevelChange();
    Dx12PipelinesForLevel(folder);
    PbrScan(); // the .pbr companions (Pbr.cpp): new imports since the last level
    return g_origLoadLevel(engine, folder, mission);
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
    s->ret[s->depth++] = ret;
}

extern "C" uintptr_t ScenePop()
{
    auto* s = static_cast<PreStack*>(TlsGetValue(g_sceneTls));
    const uintptr_t ret = s->ret[--s->depth];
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
        g_mainInWorld.store(false, std::memory_order_release);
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

// Points a rel32 call (or tail jump) at a 12-byte absolute jump placed within 2 GB of the site.
bool RedirectCall(uintptr_t site, uintptr_t expectedTarget, const void* hook)
{
    auto* p = reinterpret_cast<uint8_t*>(site);
    int32_t rel = 0;
    memcpy(&rel, p + 1, 4);
    if ((p[0] != 0xE8 && p[0] != 0xE9) || site + 5 + rel != expectedTarget)
        return false;
    uint8_t* cave = nullptr;
    for (uintptr_t hint = (site & ~uintptr_t{0xFFFF}) + 0x4000000; hint < site + 0x40000000 && !cave; hint += 0x10000)
        cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!cave)
        return false;
    const auto target = reinterpret_cast<uint64_t>(hook);
    cave[0] = 0x48; cave[1] = 0xB8;
    memcpy(cave + 2, &target, 8);
    cave[10] = 0xFF; cave[11] = 0xE0;
    DWORD old;
    VirtualProtect(cave, 4096, PAGE_EXECUTE_READ, &old);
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
    if (g_cubeRendering && g_cubeCloudsOff && GetCurrentThreadId() == g_rtTid)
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
constexpr uintptr_t kRenderSysEventVtable = 0x38256B40;
void (*g_origRenderSysEvent)(void*, int, uintptr_t, uintptr_t);
bool g_sysEventSyncAll = false; // CRYMT_SYSEVENTSYNC 1 (all events) / 2 (the handled ones only, the default)
void RenderSysEventHook(void* self, int event, uintptr_t wparam, uintptr_t lparam)
{
    const bool main = GetCurrentThreadId() == g_mainThread;
    if (main)
        g_renderSysEvents[event >= 0 && event < 31 ? event : 31]++;
    const bool handled = g_sysEventSyncAll || event == 10 || (event >= 12 && event <= 15);
    const bool sync = handled && g_async && main;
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
uint64_t g_lightBlinks[3];
void LogLightBlinks(const uint8_t* engine, const void* const* before, int beforeCount, const void* const* passed, int passedCount)
{
    struct Track
    {
        const void* entity;
        uint64_t lastDrawn, lastFrame;
        int64_t lastTime;
        int lostStage;
        float at[4];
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
            tracks.push_back({e, frame, frame, qpc.QuadPart, 3, {}});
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
                fprintf(file, "frame %llu (light frame %llu): gone %llu frames %.1f ms, lost %s; light %.1f %.1f %.1f radius %.1f colour %.2f %.2f %.2f flags %x; camera %.2f %.2f %.2f; real %d of %d passed, list %d\n",
                        static_cast<unsigned long long>(g_frame), static_cast<unsigned long long>(frame),
                        static_cast<unsigned long long>(frame - it->lastDrawn - 1), (qpc.QuadPart - it->lastTime) * 1000.0 / freq.QuadPart,
                        it->lostStage == 0 ? "before the list" : it->lostStage == 1 ? "in the engine's tests" : "in the pick",
                        *reinterpret_cast<const float*>(l + 4), *reinterpret_cast<const float*>(l + 8), *reinterpret_cast<const float*>(l + 12),
                        *reinterpret_cast<const float*>(l + kLightRadius), *reinterpret_cast<const float*>(l + kLightColour),
                        *reinterpret_cast<const float*>(l + kLightColour + 4), *reinterpret_cast<const float*>(l + kLightColour + 8),
                        *reinterpret_cast<const uint32_t*>(l + kLightFlags), cam[3], cam[7], cam[11], real, passedCount, beforeCount);
                fflush(file);
            }
        }
        it->lastDrawn = frame;
        it->lastTime = qpc.QuadPart;
        it->lostStage = 3;
    }
    for (Track& t : tracks)
        if (t.lastDrawn + 1 == frame) // drawn the frame before, not now
            t.lostStage = has(passed, passedCount, t.entity) ? 2 : has(before, beforeCount, t.entity) ? 1 : 0;
    if (tracks.size() > 4096)
        tracks.clear();
}

// Lights the engine's portal and area tests lose for 1 to 3 frames as the camera crosses a portal (level 123, 2026-11-25: 14 in
// one flight, with the engine's own choice of lights alike): a light that passed within the last 4 frames (or 0.1 s), whose sphere the
// camera sees and whose entity is in the engine's list of this frame or among the level's lights, stays at the end of the real
// lights, with its projector's camera. CRYMT_LIGHTHOLD=0 (crymt_gictl lighthold, the panel): not.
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
    static const bool base = [] {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"CRYMT_LIGHTHOLD", v, 8) && _wtoi(v) != 0;
    }();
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
    ApplyFullOpacity();
    static const void* before[128];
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
        LogLightBlinks(engine, before, beforeCount, passed, passedCount);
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
extern "C" void LightCountHook(uint8_t* engine)
{
    if (CryMTRenderLevel() == 0)
    {
        const int count = *reinterpret_cast<const int*>(engine + kEngineLightCount);
        const uint8_t* lights = *reinterpret_cast<uint8_t* const*>(engine + kEngineLights);
        int fill = 0;
        for (int i = 0; lights && i < count; i++)
            fill += (*reinterpret_cast<const uint32_t*>(lights + i * kLightBytesSize + 0x1D4) & 0x800000) != 0; // DLF_FILL_LIGHT
        g_lightListFrames++;
        g_lightListSum += static_cast<uint64_t>(std::max(count, 0));
        g_lightListFill += static_cast<uint64_t>(fill);
        g_lightListMost = std::max(g_lightListMost, count);
        g_lightListAtCap += g_lightCapState > 0 && count > g_lightCapState;
    }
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
        uint8_t* cave = nullptr;
        for (uintptr_t hint = base + 0x10000000; hint < base + 0xF0000000 && !cave; hint += 0x10000)
            cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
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

namespace
{

// Pause menu when the game loses focus (CRYMT_PAUSEONFOCUS). The framework's PreUpdate (IGameFramework slot 9, Mod SDK
// order) runs on main every frame with the focus flag; on the frame focus goes, an Escape key event is posted through
// IInput::PostInputEvent (slot 7), which reaches the HUD exactly like the key: it opens the in-game menu and pauses
// the game, with its own checks for cutscenes and modal screens. Only while a game runs and is not paused already
// (IsGameStarted slot 15, IsGamePaused slot 14), so an open menu is never closed. The framework and the input system
// come from the CreateGameFramework / CreateInput exports.
struct InputEvent // SInputEvent, Mod SDK IInput.h
{
    int deviceId, state;
    const char* keyName;
    int keyId;
    uint32_t timestamp;
    int modifiers;
    float value;
    void* symbol;
};
void PatchVtableSlot(uintptr_t vtable, int slot, uintptr_t* original, const void* hook);
using CreateExportFn = void*(*)(void*, void*, void*, void*); // arguments passed through as they came
using PreUpdateFn = bool (*)(void*, bool, unsigned int);
using FrameworkQueryFn = bool (*)(void*);
using PostInputEventFn = void (*)(void*, const InputEvent&);
CreateExportFn g_origCreateFramework, g_origCreateInput;
PreUpdateFn g_origPreUpdate;
void* g_input;
bool g_pauseOnFocus, g_hadFocus = true;
uint64_t g_focusPauses;

void FocusLog(const char* format, ...)
{
    // Appended across sessions; it had grown to 7 MB (2026-11-19): a session's first line starts it over past 1 MB.
    static std::once_flag once;
    const std::string path = CryMTLog("crymt_focus.txt");
    std::call_once(once, [&path] {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &a) && (a.nFileSizeHigh || a.nFileSizeLow > (1u << 20)))
            DeleteFileA(path.c_str());
    });
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "a") != 0 || !f)
        return;
    va_list args;
    va_start(args, format);
    vfprintf(f, format, args);
    va_end(args);
    fputc('\n', f);
    fclose(f);
}

// CGame::Update always passes haveFocus = true (Mod SDK Game.cpp), so focus is whether the foreground window is ours.
bool GameHasFocus()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// Console commands on main, two queues. CRYMT_STARTCMD: the loader's (DbgHelpProxy: what the .cmd launchers pass, the
// ini's [CVars]), one per frame from the first frame. Test tool (CRYMT_TESTCMD="map village;map island",
// CRYMT_TESTCMDSEC=60): after those, each that many seconds after the previous one, e.g. level changes or a teleport.
// The loader used to write its commands into CRYMT_TESTCMD itself and so dropped the test scripts' commands.
// IConsole::ExecuteString is slot 31 (Mod SDK order); the console is gEnv->pConsole (+0x30) of CryAction's gEnv
// (0x30964AE0, read by IsGamePaused).
constexpr uintptr_t kCryActionEnv = 0x30964AE0;
// Whether a module is loaded at the base its own header asks for (CryMT's fixed addresses in it hold).
bool ModuleAtOwnBase(const wchar_t* name)
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(name));
    if (!base)
        return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return nt->OptionalHeader.ImageBase == base;
}

// The engine's gEnv: the renderer's copy (0x382E74D0) where the renderer is at its own base, else CryAction's while CryAction
// is at its own. A module at another base has nothing at these addresses: in an editor host CryAction was relocated (Sandbox
// X, 2026-11-19) and the console commands read unmapped memory at Ctrl+G. Null before either loads.
const uint8_t* EngineEnv()
{
    static std::atomic<bool> renderAtBase{false};
    if (!renderAtBase.load(std::memory_order_relaxed) && ModuleAtOwnBase(L"CryRenderD3D10.dll"))
        renderAtBase.store(true, std::memory_order_relaxed);
    if (renderAtBase.load(std::memory_order_relaxed))
        if (const auto* env = *reinterpret_cast<const uint8_t* const*>(0x382E74D0))
            return env;
    if (ModuleAtOwnBase(L"CryAction.dll"))
        return *reinterpret_cast<const uint8_t* const*>(kCryActionEnv);
    return nullptr;
}
uintptr_t g_origPresent10;      // the stock D3D10 path's capture (Present10Hook), 0 not hooked
std::atomic<int> g_cap10Now{0}; // frames crymt_capture still wants there; main sets it, Present counts it down

// Waits inside a queue (fast tests): "crymt_wait <seconds>" before the next command instead of the interval;
// "crymt_waitlevel" until 100 more 3D scenes were handed over (a level is running; at most 2 minutes), so it waits for the
// new level after a "map" too. The stock D3D10 renderer (MT only) hands over none: frames count there.
struct CommandQueue
{
    char text[8192]; // 1024 until 2026-11-13: a longer CRYMT_TESTCMD (Lua spawns) left the queue empty
    size_t next;
    int interval;
    DWORD last;
    bool hasDelay, waitLevel;
    DWORD delayMs;
    uint64_t waitFrom;
};
uint64_t ScenesDone()
{
    return g_dlssOn ? g_dlssFrame : g_frame;
}
CommandQueue g_startCommands, g_testCommands;

void ConsoleCommand(const char* command)
{
    const auto* env = EngineEnv();
    void* console = env ? *reinterpret_cast<void* const*>(env + 0x30) : nullptr;
    FocusLog("frame %llu: console command '%s' (console %p)", static_cast<unsigned long long>(g_frame), command, console);
    if (console)
        reinterpret_cast<void (*)(void*, const char*)>((*reinterpret_cast<void* const* const*>(console))[31])(console, command);
}

// The anti-aliasing mode (GiControl.h kAa*; the panel's Engine > Anti-aliasing, crymt_gictl aa N), main thread: the back
// end reads GiControl::aa for SMAA and DLAA, the game's edge blur follows here (r_UseEdgeAA 1 only in its two modes).
void SetAaMode(int mode)
{
    g_giControl.aa = mode;
    // The editors keep their edge blur: with r_UseEdgeAA 0 objects flickered as grey triangles in Sandbox X's game mode
    // (the user, 2026-11-20: every mode but SMAA 1x + EdgeAA), so it is only ever turned on there.
    if (AaEdge(Dx12AaMode()))
        ConsoleCommand("r_UseEdgeAA 1");
    else if (!g_editor)
        ConsoleCommand("r_UseEdgeAA 0");
    FocusLog("frame %llu: anti-aliasing mode %d", static_cast<unsigned long long>(g_frame), Dx12AaMode());
}

// Timedemo recording keys, a beep each (high: started, low: stopped). CRYMT_RECORDKEYS=<demo name>
// (Bin64\CryMT_GI_Record_Rooms.bat): Num1 "record <name>", Num2 "stoprecording", the GI keys off. CRYMT_RECORDKEYS=auto
// (Bin64\CryMT_GI_Test*.bat): Insert and Delete (free in the game's and DevMode's key maps), the GI keys stay; every
// recording gets its own name, rec_MMDD_HHMMSS, so none is overwritten. The engine writes the demo into the loaded
// level's folder (Game\Levels\<level>\<name>.tmd); logs\mt\crymt_records.txt lists them. With auto, PgUp also
// writes the next 8 frames at full size (D3D12 back end: logs\play\key_MMDD_HHMMSS_w1_c<n>.ppm), what the player sees.
char g_recordName[64];
bool g_recordAuto;
bool g_recordKeyDown[2];
bool g_captureKeyDown;

void RecordHotkeys()
{
    if (!g_recordName[0])
        return;
    static const int kNumpad[2] = {VK_NUMPAD1, VK_NUMPAD2}, kAuto[2] = {VK_INSERT, VK_DELETE};
    const int* keys = g_recordAuto ? kAuto : kNumpad;
    const bool focus = GameHasFocus();
    if (g_recordAuto)
    {
        const bool down = focus && (GetAsyncKeyState(VK_PRIOR) & 0x8000) != 0;
        if (down && !g_captureKeyDown)
        {
            Dx12CaptureNow(8, (g_giControl.enabled ? 1 : 0) | (g_giControl.gtao != 0 ? 2 : 0) | (g_giControl.contact != 0 ? 4 : 0) |
                                  ((g_giControl.bakedOff > 0 ? g_giControl.bakedOff.load() : 0) & 30) << 2);
            SYSTEMTIME t;
            GetLocalTime(&t);
            FILE* f = nullptr;
            if (fopen_s(&f, CryMTLog("crymt_records.txt").c_str(), "a") == 0 && f)
            {
                fprintf(f, "%04u-%02u-%02u %02u:%02u:%02u capture 8 frames (logs\\play\\key_*)\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
                fclose(f);
            }
            Beep(2000, 80);
        }
        g_captureKeyDown = down;
    }
    for (int i = 0; i < 2; i++)
    {
        const bool down = focus && (GetAsyncKeyState(keys[i]) & 0x8000) != 0;
        const bool pressed = down && !g_recordKeyDown[i];
        g_recordKeyDown[i] = down;
        if (!pressed)
            continue;
        SYSTEMTIME t;
        GetLocalTime(&t);
        char name[64];
        if (g_recordAuto)
            sprintf_s(name, "rec_%02u%02u_%02u%02u%02u", t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        else
            strcpy_s(name, g_recordName);
        char command[96];
        if (i == 0)
            sprintf_s(command, "record %s", name);
        else
            sprintf_s(command, "stoprecording");
        ConsoleCommand(command);
        FILE* f = nullptr;
        if (fopen_s(&f, CryMTLog("crymt_records.txt").c_str(), "a") == 0 && f)
        {
            fprintf(f, "%04u-%02u-%02u %02u:%02u:%02u %s\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, command);
            fclose(f);
        }
        Beep(i == 0 ? 1200 : 500, 150);
    }
}

void RunTestCommands()
{
    CommandQueue& q = g_startCommands.text[g_startCommands.next] ? g_startCommands : g_testCommands;
    if (!q.text[q.next])
        return;
    const DWORD now = GetTickCount();
    if (!q.last)
        q.last = now;
    if (q.waitLevel)
    {
        if (ScenesDone() < q.waitFrom + 100 && now - q.last < 120000)
            return;
        FocusLog("frame %llu: test commands: level running (scenes %llu)", static_cast<unsigned long long>(g_frame),
                 static_cast<unsigned long long>(ScenesDone()));
        q.waitLevel = false;
        q.last = now;
    }
    if (now - q.last < (q.hasDelay ? q.delayMs : static_cast<DWORD>(q.interval) * 1000))
        return;
    q.last = now;
    q.hasDelay = false;
    char command[1024];
    size_t n = 0;
    while (q.text[q.next] && q.text[q.next] != ';' && n + 1 < sizeof(command))
        command[n++] = q.text[q.next++];
    command[n] = 0;
    if (q.text[q.next] == ';')
        q.next++;
    if (_strnicmp(command, "crymt_wait ", 11) == 0)
    {
        q.hasDelay = true;
        q.delayMs = static_cast<DWORD>(atof(command + 11) * 1000.0);
        return;
    }
    if (_stricmp(command, "crymt_waitlevel") == 0)
    {
        q.waitLevel = true;
        q.waitFrom = ScenesDone();
        return;
    }
    // The game's edge blur goes off ("r_UseEdgeAA 0": the loader's in DLAA mode, CryMT's own at the start with the D3D12
    // back end) only where CryMT's anti-aliasing replaces it: the back end runs and its mode has no edge blur (DLAA where
    // DLSS started, else SMAA 1x). On D3D10, or with CRYMT_SMAA=0 and no DLSS, the game keeps its own anti-aliasing.
    // CryMT's own test commands: crymt_statsreset counts the census from here on (a test's place, not the session). Before a
    // test's quit the logs are written: the frame log otherwise keeps only whole blocks of 3000 frames (the DLL's detach
    // does not run its writes at the game's quit).
    // crymt_contact <0|1|2>: the contact shadows' mode as the panel sets it (off, the old 12 steps, Bend's screen-space
    // shadows); crymt_capture <frames>: that many back buffers as the capture key (logs\play\key_*): A/B in one run.
    if (_strnicmp(command, "crymt_contact ", 14) == 0)
    {
        g_giControl.contact = atoi(command + 14);
        g_giControl.active = true;
        FocusLog("frame %llu: contact shadows mode %d", static_cast<unsigned long long>(g_frame), g_giControl.contact.load());
        return;
    }
    if (_strnicmp(command, "crymt_sssreach ", 15) == 0)
    {
        g_giControl.sssReach = atoi(command + 15);
        g_giControl.active = true;
        FocusLog("frame %llu: screen-space shadows reach %d m", static_cast<unsigned long long>(g_frame), g_giControl.sssReach.load());
        return;
    }
    if (_strnicmp(command, "crymt_watercube ", 16) == 0) // the ocean's reflection 1 from the env cube, 0 planar (the cvar apart)
    {
        g_giControl.waterCube = atoi(command + 16);
        g_giControl.active = true;
        FocusLog("frame %llu: water cube %d", static_cast<unsigned long long>(g_frame), g_giControl.waterCube.load());
        return;
    }
    if (_stricmp(command, "crymt_pbrscan") == 0) // the .pbr companions again (an editor import while it runs)
    {
        PbrScan();
        return;
    }
    if (_strnicmp(command, "crymt_envmode ", 14) == 0) // the materials' reflection: 0 the game's maps, 1 the voxel cube, 2 the engine's
    {
        g_giControl.env = std::min(std::max(atoi(command + 14), 0), 2);
        g_giControl.active = true;
        FocusLog("frame %llu: materials' reflection mode %d", static_cast<unsigned long long>(g_frame), g_giControl.env.load());
        return;
    }
    if (_strnicmp(command, "crymt_envcubecull ", 18) == 0) // the engine's cube faces' culling: 0 the engine's, 1 none, 2 inverted, 3 per face
    {
        g_giControl.envCubeCull = std::min(std::max(atoi(command + 18), 0), 3);
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube culling %d", static_cast<unsigned long long>(g_frame), g_giControl.envCubeCull.load());
        return;
    }
    if (_strnicmp(command, "crymt_envcubemip ", 17) == 0) // the water reads the engine cube's HDR copy at this level (-1 auto)
    {
        g_giControl.envCubeMip = std::min(std::max(atoi(command + 17), -1), 8);
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube mip %d", static_cast<unsigned long long>(g_frame), g_giControl.envCubeMip.load());
        return;
    }
    if (_strnicmp(command, "crymt_envcubeents ", 18) == 0) // entities (clouds, vehicles, characters) in the engine cube 1 / 0
    {
        g_giControl.envCubeEntities = atoi(command + 18) != 0 ? 1 : 0;
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube entities %d", static_cast<unsigned long long>(g_frame), g_giControl.envCubeEntities.load());
        return;
    }
    if (_strnicmp(command, "crymt_envcubeblend ", 19) == 0) // 0 a new face replaces, 1 half, 2 a quarter
    {
        g_giControl.envCubeBlend = std::min(std::max(atoi(command + 19), 0), 2);
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube blending %d", static_cast<unsigned long long>(g_frame), g_giControl.envCubeBlend.load());
        return;
    }
    if (_strnicmp(command, "crymt_voxsnap ", 14) == 0) // the voxel grid's geometry levels to a file (tools/prof/voxsnap_diff.py)
    {
        Dx12VoxSnap(command + 14);
        FocusLog("frame %llu: voxel snapshot '%s' asked", static_cast<unsigned long long>(g_frame), command + 14);
        return;
    }
    // crymt_testcrash (tests of the crash path: the fault log, the minidump, the report): an access violation on main.
    if (_stricmp(command, "crymt_testcrash") == 0)
    {
        FocusLog("frame %llu: crymt_testcrash", static_cast<unsigned long long>(g_frame));
        *static_cast<volatile int*>(nullptr) = 0;
        return;
    }
    if (_stricmp(command, "crymt_cubepic") == 0) // the engine's cube as one picture (as Num0)
    {
        Dx12DumpEngineCube();
        FocusLog("frame %llu: engine cube picture asked; cube at %.1f %.1f %.1f", static_cast<unsigned long long>(g_frame), g_envCubePos[0],
                 g_envCubePos[1], g_envCubePos[2]);
        return;
    }
    if (_strnicmp(command, "crymt_envcuberate ", 18) == 0) // the engine's cube: frames per face (1..8)
    {
        g_giControl.envCubeRate = std::min(std::max(atoi(command + 18), 0), 8); // 0 automatic
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube a face every %d frames", static_cast<unsigned long long>(g_frame), g_giControl.envCubeRate.load());
        return;
    }
    if (_strnicmp(command, "crymt_watersky ", 15) == 0) // the cube's brightness on the water
    {
        g_giControl.waterSky = static_cast<float>(atof(command + 15));
        g_giControl.active = true;
        FocusLog("frame %llu: water sky %.2f", static_cast<unsigned long long>(g_frame), g_giControl.waterSky.load());
        return;
    }
    // crymt_gictl <name> <value> (tests that switch the GI's parts within one run, as the panel does): gi 0/1, gtao 0/1,
    // contact 0/1/2, probes 0/1/2, geometry 0/1/2, env 0/1, envall 0/1, dirlight 0/1/2, occlusion / bounce (factors),
    // vfog 0/1/2, vfoggi (factor).
    if (_strnicmp(command, "crymt_gictl ", 12) == 0)
    {
        char name[32] = {};
        float value = 0;
        if (sscanf_s(command + 12, "%31s %f", name, static_cast<unsigned>(sizeof(name)), &value) == 2)
        {
            const int v = static_cast<int>(value);
            bool known = true, keepGi = false;
            if (_stricmp(name, "gi") == 0)
                g_giControl.enabled = v != 0;
            else if (_stricmp(name, "foliagegi") == 0) // leaves: the GI's occlusion times this
                g_giControl.foliageGi = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 0), 399), keepGi = true;
            else if (_stricmp(name, "foliagebounce") == 0) // ... its bounce light
                g_giControl.foliageBounce = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 0), 300), keepGi = true;
            else if (_stricmp(name, "foliagescatter") == 0) // ... the light scattered among them
                g_giControl.foliageScatter = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 0), 95), keepGi = true;
            else if (_stricmp(name, "leafao") == 0) // leaves' AO: 0 GTAO, 1 the engine's SSAO, 2 GTAO in full
                g_giControl.leafAo = std::min(std::max(v, 0), 3), keepGi = true;
            else if (_stricmp(name, "leafshade") == 0) // GTAO on leaves in the sun's shadow, percent
                g_giControl.leafShade = std::min(std::max(v, 0), 100), keepGi = true;
            else if (_stricmp(name, "leaffar") == 0) // ... far away, percent
                g_giControl.leafFar = std::min(std::max(v, 0), 100), keepGi = true;
            else if (_stricmp(name, "gtaofarfrom") == 0) // metres from which GTAO's far weakenings count
                g_giControl.gtaoFarFrom = std::min(std::max(v, 0), 255), keepGi = true;
            else if (_stricmp(name, "leafboost") == 0) // GTAO's occlusion on leaves, percent
                g_giControl.leafBoost = std::min(std::max(v, 0), 250), keepGi = true;
            else if (_stricmp(name, "gtaofull") == 0) // GTAO at full size 1 / half 0
                g_giControl.gtaoFull = v ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "gtaohistory") == 0) // GTAO's own history: 0 off, 1 0.5, 2 0.7, 3 0.9 (the AO page's row)
                g_giControl.gtaoHistory = std::min(std::max(v, 0), 4), keepGi = true; // 4: 0.95 (tests)
            else if (_stricmp(name, "sssfacetfirst") == 0) // the first-person view's SSS only facing the sun, cosine x 1000 (0 off)
                g_giControl.sssFacetFirst = std::min(std::max(v, 0), 1000), keepGi = true;
            else if (_stricmp(name, "sssoldnear") == 0) // the old contact shadows: 1 the first-person view, 2 skin and eyes, 3 both
                g_giControl.sssOldNear = std::min(std::max(v, 0), 3), keepGi = true;
            else if (_stricmp(name, "gileafloose") == 0) // the GI filter among leaves: the distances' tolerance x this (0 as for all)
                g_giControl.giLeafLoose = std::min(std::max(v, 0), 15), keepGi = true;
            else if (_stricmp(name, "gileaftemporal") == 0) // the GI history's weight on leaves, percent (0 the common one)
                g_giControl.giLeafTemporal = std::min(std::max(v, 0), 99), keepGi = true;
            else if (_stricmp(name, "gtaoleafloose") == 0) // GTAO's blur among leaves: the distances' tolerance x this (0 as for all)
                g_giControl.gtaoLeafLoose = std::min(std::max(v, 0), 15), keepGi = true;
            else if (_stricmp(name, "gihistrange") == 0) // the GI filter's history by the distances around 1 / 0
                g_giControl.giHistRange = v ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "gtaorange") == 0) // GTAO's history by the distances around 1 / its own point's 0
                g_giControl.gtaoRange = v ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "gtaoclamp") == 0) // GTAO's history clamp: the spread x 0.1
                g_giControl.gtaoClamp = std::min(std::max(v, 1), 200), keepGi = true;
            else if (_stricmp(name, "aopreset") == 0) // the vegetation's AO: 0 the defaults, 1 as 1a94729 (GiControl.h ApplyAoPreset)
                ApplyAoPreset(v), keepGi = true;
            else if (_stricmp(name, "leafcrown") == 0) // leaves' occlusion as the SSAO's: radius x 0.1 GTAO's, 0 GTAO's horizons
                g_giControl.leafCrown = std::min(std::max(v, 0), 31), keepGi = true;
            else if (_stricmp(name, "grassao") == 0) // grass occludes the ground in GTAO 1 / 0
                g_giControl.grassAo = v == 1 ? 100 : std::min(std::max(v, 0), 100), keepGi = true; // percent (1 = 100)
            else if (_stricmp(name, "gtaofarstr") == 0) // GTAO's strength in its far part, percent
                g_giControl.gtaoFarStrength = std::min(std::max(v, 0), 100), keepGi = true;
            else if (_stricmp(name, "gtaotod") == 0) // ... times the level's SSAO amount 1 / 0
                g_giControl.gtaoTod = v ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "gtaofar") == 0) // GTAO's radius grows by itself every this many metres (0 not)
                g_giControl.gtaoFar = std::min(std::max(v, 0), 1000), keepGi = true;
            else if (_stricmp(name, "gtao") == 0)
                g_giControl.gtao = v;
            else if (_stricmp(name, "contact") == 0)
                g_giControl.contact = v;
            else if (_stricmp(name, "probes") == 0)
                g_giControl.probes = v;
            else if (_stricmp(name, "memcheck") == 0) // the replayed draws' memory looked at: 0 none, 1 every 8th draw, 2 all
                g_giControl.memCheck = v, keepGi = true;
            else if (_stricmp(name, "geometry") == 0)
                g_giControl.geometry = v;
            else if (_stricmp(name, "voxcull") == 0) // the voxel replays of objects outside a level: 1 left out, 0 all, -1 default
                g_giControl.voxCull = v, keepGi = true;
            else if (_stricmp(name, "holdkeep") == 0) // objects of recorded commands held across frames: 1, 0 no, -1 default
                D3DLayerSetHoldKeep(v), keepGi = true;
            else if (_stricmp(name, "submitdraws") == 0) // draws a command list: N, 0 automatic, -1 default
                g_giControl.submitDraws = v, keepGi = true;
            else if (_stricmp(name, "env") == 0)
                g_giControl.env = v;
            else if (_stricmp(name, "envall") == 0)
                g_giControl.envAll = v != 0;
            else if (_stricmp(name, "dirlight") == 0)
                g_giControl.dirLight = v;
            else if (_stricmp(name, "occlusion") == 0)
                g_giControl.occlusionScale = value;
            else if (_stricmp(name, "bounce") == 0)
                g_giControl.bounceScale = value;
            else if (_stricmp(name, "vfog") == 0) // the GI in the fog: 0 off, 1 on, 2 a zero volume (the engine's fog)
                g_giControl.vfog = v;
            else if (_stricmp(name, "vfoggi") == 0) // ... its strength (factor)
                g_giControl.vfogGi = static_cast<int>(value * 100.0f + 0.5f);
            else if (_stricmp(name, "vfogout") == 0) // ... its darkening outdoors (factor)
                g_giControl.vfogOut = static_cast<int>(value * 100.0f + 0.5f);
            else if (_stricmp(name, "vfogsun") == 0) // ... the sun's shadow maps in it (0..1)
                g_giControl.vfogSun = static_cast<int>(value * 100.0f + 0.5f);
            else if (_stricmp(name, "vfoghaze") == 0) // ... the near air's share of light taken (0..0.9)
                g_giControl.vfogHaze = static_cast<int>(value * 100.0f + 0.5f);
            else if (_stricmp(name, "vfogsamples") == 0) // ... the sun's shadow samples per cell (1, 4, 8)
                g_giControl.vfogSamples = v;
            else if (_stricmp(name, "probefast") == 0) // GI v2's probes: the faster response (MSME) 1 / 0
                g_giControl.probeFast = v;
            else if (_stricmp(name, "farprobes") == 0) // ... the probes' occlusion past 32 m, no cones there 1 / 0
                g_giControl.farProbes = v;
            else if (_stricmp(name, "skyocc") == 0) // the cones' occlusion from the sky only 1 / 0
                g_giControl.skyOcc = v;
            else if (_stricmp(name, "cellaxes") == 0) // the cones' surface test by the cell read 1 / 0
                g_giControl.cellAxes = v;
            else if (_stricmp(name, "pomold") == 0) // the game's parallax occlusion mapping 1 / CryMT's 0
                g_giControl.pomOld = v;
            else if (_stricmp(name, "pbrlite") == 0) // PBR-lite's specular AA and Fresnel 1 / 0
                g_giControl.pbrLite = v, keepGi = true;
            else if (_stricmp(name, "pbrenv") == 0) // PBR-lite: the environment BRDF and horizon on the reflection 1 / 0
                g_giControl.pbrEnv = v, keepGi = true;
            else if (_stricmp(name, "specshadow") == 0) // ... no light's highlight in its shadow 1 / 0
                g_giControl.specShadow = v, keepGi = true;
            else if (_stricmp(name, "envsun") == 0) // ... the environment's sun hidden in the sun's shadow 1 / 0
                g_giControl.envSun = v, keepGi = true;
            else if (_stricmp(name, "pbrenergy") == 0) // ... Illum's energy conservation of the diffuse 1 / 0
                g_giControl.pbrEnergy = v, keepGi = true;
            else if (_stricmp(name, "pbrsmith") == 0) // ... Illum's lights: Smith G and N.L on the highlight 1 / 0
                g_giControl.pbrSmith = v, keepGi = true;
            else if (_stricmp(name, "pbrfresnel") == 0) // ... Illum's lights: the Fresnel per light 1 / 0
                g_giControl.pbrLightFresnel = v, keepGi = true;
            else if (_stricmp(name, "pbrfiles") == 0) // the .pbr companions' roughness and AO on Illum 1 / 0
                g_giControl.pbrFiles = v, keepGi = true;
            else if (_stricmp(name, "aa") == 0) // the anti-aliasing mode, GiControl.h kAa*: 0 none, 1 SMAA 1x, 2 the game's
                SetAaMode(v), keepGi = true;      // edge blur, 3 both, 4 DLAA, 5 SMAA's edges, 6 SMAA on the left half
            else if (_stricmp(name, "taafeedback") == 0) // TAA: the history's share, percent (90)
                g_giControl.taaFeedback = v, keepGi = true;
            else if (_stricmp(name, "taagamma") == 0) // TAA: the variance box's half width, percent of sigma (100)
                g_giControl.taaGamma = v, keepGi = true;
            else if (_stricmp(name, "aadebug") == 0) // the temporal AA's parts off: 1 jitter, 2 motion vectors, 3 depth cut-out, 4 all
                g_giControl.aaDebug = v, keepGi = true;
            else if (_stricmp(name, "taastatic") == 0) // TAA: this frame's share on still pixels, percent (5; 0 off)
                g_giControl.taaStatic = v, keepGi = true;
            else if (_stricmp(name, "decallog") == 0) // the next frame's blended draws to d3d12.txt
                g_giControl.decalLog = true, keepGi = true;
            else if (_stricmp(name, "fullopacity") == 0) // opacity under more than 4 lights kept 1 / the engine's 0
                g_giControl.fullOpacity = v, keepGi = true;
            else if (_stricmp(name, "lighthold") == 0) // lights lost at portals held 1 / 0
                g_giControl.lightHold = v, keepGi = true;
            else if (_stricmp(name, "lightpick") == 0) // more than 32 lights in view: the most important kept 1 / the engine's 0
                g_giControl.lightPick = v, keepGi = true;
            else if (_stricmp(name, "gitest") == 0) // diagnosis: GiControl::giTest
                g_giControl.giTest = v, keepGi = true;
            else if (_stricmp(name, "stream") == 0) // the frame / GI streams (CRYMT_CAPTURE_STREAM, CRYMT_GISTREAM) 1 / 0
                g_giControl.stream = v, keepGi = true;
            else if (_stricmp(name, "panel") == 0) // the panel shown 1 / 0 (tests hide it)
                g_giControl.panel = v != 0, keepGi = true;
            else if (_stricmp(name, "glowaa") == 0) // the glow's halos resolved over time 1 / 0
                g_giControl.glowAa = v, keepGi = true;
            else if (_stricmp(name, "taasharpen") == 0) // TAA: the output's sharpening 0..100 (50)
                g_giControl.taaSharpen = v, keepGi = true;
            else if (_stricmp(name, "smaa") == 0) // SMAA 1x 1 / no anti-aliasing 0
                SetAaMode(v ? kAaSmaa : kAaOff), keepGi = true;
            else if (_stricmp(name, "suitenv") == 0) // the nanosuit's reflection: x4 x8 x16 x32
                g_giControl.suitEnv = v >= 32 ? 3 : v >= 16 ? 2 : v >= 8 ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "envshape") == 0) // ... the environment BRDF's strength, percent (0 25 50 75 100)
                g_giControl.envShape = std::min(std::max(v, 0), 100), keepGi = true;
            else if (_stricmp(name, "cubeownlight") == 0) // the engine cube's light: 0 the main view's GI, 1 its mean, 2 the engine's own
                g_giControl.envCubeOwnLight = std::max(v, 0), keepGi = true;
            else if (_stricmp(name, "cubedown") == 0) // its -Z face in its turn 1 / 0
                g_giControl.envCubeDown = v != 0 ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "envbox") == 0) // the materials' reflections projected on the camera's room 1 / 0
                g_giControl.envBox = v != 0 ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "cuberoomdist") == 0) // the objects' view distance in the cube in a room, percent (10 = the engine's)
                g_giControl.envCubeRoomDist = std::min(std::max(v, 1), 400), keepGi = true;
            else if (_stricmp(name, "matssr") == 0) // SSR on the materials 0 off, 1 on, 2 debug
                g_giControl.matSsr = v, keepGi = true;
            else if (_stricmp(name, "matssrstrength") == 0) // ... its strength (0 .. 4)
                g_giControl.matSsrStrength = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 0), 400), keepGi = true;
            else if (_stricmp(name, "matssredge") == 0) // ... the hits' fade at the screen's borders, percent (1..40)
                g_giControl.matSsrEdge = std::min(std::max(v, 1), 40), keepGi = true;
            else if (_stricmp(name, "matssrsmooth") == 0) // ... rough surfaces' hits smoothed 1 / 0
                g_giControl.matSsrSmooth = v != 0 ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "matssrenc") == 0) // ... the scene as the cube holds it 1, as on the screen 0
                g_giControl.matSsrEnc = v != 0 ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "matssrlight") == 0) // B: the materials' reflections without the engine's light factor 1 / 0
                g_giControl.matSsrLightFree = v != 0 ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "matssrsky") == 0) // the materials' missed rays: the sky from the screen 1 / 0
                g_giControl.matSsrSky = v != 0 ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "matssrfirst") == 0) // the first-person view's stock materials: 0 screen, 1 cube, 2 B, 3 B lifted
                g_giControl.matSsrFirst = std::min(std::max(v, 0), 3), keepGi = true;
            else if (_stricmp(name, "glossenv") == 0) // A: Illum's gloss map in the reflection's level 1 / 0
                g_giControl.glossEnv = v != 0 ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "gilamps") == 0) // tests: how many of the GI's lamps light the voxels
                g_giControl.giLamps = std::min(std::max(v, 0), kGiLamps), keepGi = true;
            else if (_stricmp(name, "lightareas") == 0) // lamps in VisAreas: the engine's frame tolerance (2 its own)
                g_giControl.lightAreas = std::min(std::max(v, 2), 60), keepGi = true;
            else if (_stricmp(name, "lightcap") == 0) // the 3D engine's lights a frame (0: its own 128)
                g_giControl.lightCap = std::min(std::max(v, 0), 4096), keepGi = true;
            else if (_stricmp(name, "masksun") == 0) // tests: 0 the shadow mask's red taken as the sun's everywhere, as before
                g_giControl.maskSun = v ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "sssfacet") == 0) // the screen-space shadows' fade on surfaces the sun grazes: the cosine (0: none)
                g_giControl.sssFacet = std::min(std::max(static_cast<int>(value * 1000.0f + 0.5f), 0), 1000), keepGi = true;
            else if (_stricmp(name, "sssfirst") == 0) // the screen-space shadows' longer pass for the first-person view 1 / 0
                g_giControl.sssFirst = v != 0 ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "sssturn") == 0) // tests: their sun turned (azimuth), degrees
                g_giControl.sssTurn = static_cast<int>(std::lround(value * 10.0f)), keepGi = true;
            else if (_stricmp(name, "ssslift") == 0) // ... lifted (elevation), degrees
                g_giControl.sssLift = static_cast<int>(std::lround(value * 10.0f)), keepGi = true;
            else if (_stricmp(name, "sssplanar") == 0) // the screen-space shadows tell planes from edges 1 / 0 (A/B)
                g_giControl.sssPlanar = v, keepGi = true;
            else if (_stricmp(name, "watertest") == 0) // 1: the water's mirrored ray may go below the horizon (A/B)
                g_giControl.waterTest = v, keepGi = true;
            else if (_stricmp(name, "waterfarsky") == 0) // the far water's sky: 0 the screen's, 1 the cube's
                g_giControl.waterFarSky = v, keepGi = true;
            else if (_stricmp(name, "waterblur") == 0) // the water's SSR blur 0..3
                g_giControl.waterBlur = std::min(std::max(v, 0), 3), keepGi = true;
            else if (_stricmp(name, "matssrweapon") == 0) // ... the weapon: 0 none, 1 exact, 2 the screen as a probe
                g_giControl.matSsrWeapon = v, keepGi = true;
            else if (_stricmp(name, "matssrrough") == 0) // ... the roughness it reaches to (0.1 .. 1)
                g_giControl.matSsrRough = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 10), 100), keepGi = true;
            else if (_stricmp(name, "tonemap") == 0) // tone mapping: 0 the engine's, 1 PBR Neutral, 2 AgX, 3 AgX punchy
                g_giControl.tonemap = v, keepGi = true;
            else if (_stricmp(name, "tonemapcurve") == 0) // ... its curve: 0 the game's, 1 the operator's own
                g_giControl.tonemapCurve = v ? 1 : 0, keepGi = true;
            else if (_stricmp(name, "tonemapexp") == 0) // ... its exposure, times its own (0.25 .. 4)
                g_giControl.tonemapExposure = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 25), 400), keepGi = true;
            else
                known = false;
            g_giControl.active = true;
            if (!keepGi) // the GI's history starts over (not for the picture's last steps)
                g_giControl.resetSerial++;
            FocusLog("frame %llu: crymt_gictl %s %.3f%s", static_cast<unsigned long long>(g_frame), name, value, known ? "" : " (unknown name)");
        }
        return;
    }
    if (_strnicmp(command, "crymt_envcubeclouds ", 20) == 0) // clouds in the engine cube 1 / 0
    {
        g_giControl.envCubeClouds = atoi(command + 20) != 0 ? 1 : 0;
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube clouds %d", static_cast<unsigned long long>(g_frame), g_giControl.envCubeClouds.load());
        return;
    }
    if (_strnicmp(command, "crymt_sssweapon ", 16) == 0) // the panel's list index: 0.5% 2% 5% 10% 20%
    {
        g_giControl.sssWeapon = atoi(command + 16);
        g_giControl.active = true;
        FocusLog("frame %llu: screen-space shadows weapon thickness index %d", static_cast<unsigned long long>(g_frame), g_giControl.sssWeapon.load());
        return;
    }
    if (_strnicmp(command, "crymt_dlsspreset ", 17) == 0) // the panel's DLAA model row: 0 K, 1 J, 2 L, 3 M, 4 F, 5 E
    {
        g_giControl.dlssPreset = atoi(command + 17);
        FocusLog("frame %llu: DLAA model index %d", static_cast<unsigned long long>(g_frame), g_giControl.dlssPreset.load());
        return;
    }
    if (_strnicmp(command, "crymt_dlsscompare ", 18) == 0) // the panel's comparison row: -1 off, else the right half's model index
    {
        g_giControl.dlssCompare = atoi(command + 18);
        FocusLog("frame %llu: DLAA model comparison %d", static_cast<unsigned long long>(g_frame), g_giControl.dlssCompare.load());
        return;
    }
    if (_strnicmp(command, "crymt_capture ", 14) == 0)
    {
        if (g_origPresent10) // the stock D3D10 path (CRYMT_CAPTURE_D3D10=1)
            g_cap10Now = atoi(command + 14);
        else
            Dx12CaptureNow(atoi(command + 14), (g_giControl.enabled ? 1 : 0) | (g_giControl.contact != 0 ? 4 : 0));
        FocusLog("frame %llu: capture (contact shadows mode %d)", static_cast<unsigned long long>(g_frame), g_giControl.contact.load());
        return;
    }
    if (_stricmp(command, "crymt_statsreset") == 0)
    {
        FocusLog("frame %llu: census counts reset", static_cast<unsigned long long>(g_frame));
        D3DLayerResetStats();
        g_envCubeFaces = g_envCubeTicks = g_envCubeRoomFaces = 0; // the cube's cost from here (crymt_stats "ms a render")
        return;
    }
    if (_stricmp(command, "quit") == 0)
    {
        WriteStats();
        if (g_frameLogOn)
        {
            WriteFrameLog();
            if (g_mode == 2)
                WriteDetailLog();
        }
    }
    if (_stricmp(command, "r_UseEdgeAA 0") == 0 && (!D3DLayerPacketsAvailable() || AaEdge(Dx12AaMode()) || g_editor))
    {
        SetupLog(g_editor                    ? "r_UseEdgeAA 0 skipped: the editors keep their edge blur (grey flicker in game mode without it)"
                 : D3DLayerPacketsAvailable() ? "r_UseEdgeAA 0 skipped: the anti-aliasing mode keeps the game's edge blur"
                                              : "r_UseEdgeAA 0 skipped: no D3D12 back end, the game's own anti-aliasing stays");
        return;
    }
    ConsoleCommand(command);
}

// The panel's keys (CRYMT_GI_KEYS=1, the launcher's in-game keys): the numpad on main while the game has focus (NumLock
// on), passed to the panel's item table (D3D12Backend.cpp, Device::PanelKey: tabs, rows, values; GiControl.h holds
// them, the back end applies them and draws the panel); Num+/Num- the time of day +/- 1 hour. CRYMT_GI_STARTTIME sets the
// time once 300 world frames in (a level sets its own after the start configs), CRYMT_GI_TIMESPEED the fast speed in
// game hours per second.
// The time of day goes through ITimeOfDay (gEnv->p3DEngine (+0x40) vtable 161 GetTimeOfDay; SetTime slot 3, GetTime 4,
// Mod SDK order, as e_time_of_day's change callback 0x3012CD50 calls it). The cvar itself keeps the last value set, and
// e_time_of_day_speed (fAnimSpeed) does not run the clock on a level that keeps it paused, so the fast mode moves the
// time itself each frame.
bool g_giKeys;
float g_giStartTime = -1.0f, g_giTimeSpeed = 0.3f;
bool g_giKeyDown[24];
LARGE_INTEGER g_giLastTick;

void* TimeOfDayObject()
{
    const auto* env = EngineEnv();
    void* engine = env ? *reinterpret_cast<void* const*>(env + 0x40) : nullptr;
    return engine ? reinterpret_cast<void* (*)(void*)>((*reinterpret_cast<void* const* const*>(engine))[161])(engine) : nullptr;
}

float GetTimeOfDay()
{
    void* tod = TimeOfDayObject();
    return tod ? reinterpret_cast<float (*)(void*)>((*reinterpret_cast<void* const* const*>(tod))[4])(tod) : -1.0f;
}

// force: everything recomputed at once (a jump; costs about 15 ms a call), else as the cvar's callback does.
void SetTimeOfDay(float hours, bool force = true)
{
    if (void* tod = TimeOfDayObject())
        reinterpret_cast<void (*)(void*, float, bool)>((*reinterpret_cast<void* const* const*>(tod))[3])(tod, hours, force);
}

void GiHotkeys()
{
    ApplyFullOpacity(); // the panel's "decals, glass under >4 lights" (main, once a frame)
    ApplyLightAreas();
    ApplyLightCap();
    ApplySsaoOff();
    if (!g_giKeys)
        return;
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    const float dt = g_giLastTick.QuadPart ? static_cast<float>(now.QuadPart - g_giLastTick.QuadPart) / static_cast<float>(freq.QuadPart) : 0.0f;
    g_giLastTick = now;
    if (g_giStartTime >= 0 && g_frame >= 300)
    {
        SetTimeOfDay(g_giStartTime);
        g_giStartTime = -1.0f;
    }
    float hours = GetTimeOfDay();
    if (g_giControl.fastTime && hours >= 0 && dt > 0 && dt < 0.5f)
    {
        hours += g_giTimeSpeed * dt;
        hours = hours >= 24.0f ? hours - 24.0f : hours;
        SetTimeOfDay(hours, false);
    }
    g_giControl.timeOfDay = hours;
    // e_gsm_cache: Cry3DEngine's CVars object (*0x3022B8E0) +0x368, a float (registered at 0x3012DDF0 with its default in
    // xmm3; read as an int it was never 1, so the old panel key sent "e_gsm_cache 1" every time). The value the loader /
    // launcher set at the start is the panel's default.
    if (const auto cvars = *reinterpret_cast<const uintptr_t*>(0x3022B8E0))
    {
        g_giControl.gsmCache = *reinterpret_cast<const float*>(cvars + 0x368) > 0.5f ? 1 : 0;
        if (g_giControl.gsmDefault < 0 && g_frame >= 120)
            g_giControl.gsmDefault = g_giControl.gsmCache.load();
    }
    // The panel's keys (Device::PanelKey: Num/ show / hide, Num7 / Num9 tab, Num8 / Num2 row, Num4 / Num6 value, Num5
    // default; the arrows and the value keys repeat while held) and the time of day on Num+ / Num- on any tab.
    struct Key
    {
        int vk, action; // action < 0: the time of day -1 later, -2 earlier
        bool repeat;
    };
    static const Key kKeys[] = {{VK_DIVIDE, kPanelShow, false},  {VK_NUMPAD7, kPanelTabPrev, false}, {VK_NUMPAD9, kPanelTabNext, false},
                                {VK_NUMPAD8, kPanelUp, true},     {VK_NUMPAD2, kPanelDown, true},     {VK_NUMPAD4, kPanelLess, true},
                                {VK_NUMPAD6, kPanelMore, true},   {VK_NUMPAD5, kPanelDefault, false}, {VK_ADD, -1, false},
                                {VK_SUBTRACT, -2, false},         {VK_NUMPAD0, -3, false}};
    static ULONGLONG downSince[std::size(kKeys)], lastRepeat[std::size(kKeys)];
    g_giControl.numLockOff = (GetKeyState(VK_NUMLOCK) & 1) == 0;
    const bool focus = GameHasFocus();
    const ULONGLONG ms = GetTickCount64();
    for (size_t i = 0; i < std::size(kKeys); i++)
    {
        const bool down = focus && (GetAsyncKeyState(kKeys[i].vk) & 0x8000) != 0;
        bool fire = false;
        if (down && !g_giKeyDown[i])
        {
            fire = true;
            downSince[i] = lastRepeat[i] = ms;
        }
        else if (down && kKeys[i].repeat && ms - downSince[i] > 400 && ms - lastRepeat[i] >= 110)
        {
            fire = true;
            lastRepeat[i] = ms;
        }
        g_giKeyDown[i] = down;
        if (!fire)
            continue;
        if (kKeys[i].action >= 0)
            Dx12PanelKey(kKeys[i].action);
        else if (kKeys[i].action == -3)
        {
            // Num0: the engine's cube as one picture; where it was drawn against the view camera (ISystem slot 0x280/8).
            Dx12DumpEngineCube();
            float view[3] = {};
            if (auto* sys = *reinterpret_cast<uint8_t**>(0x382E6A98))
            {
                auto* cam = reinterpret_cast<const float* (*)(void*)>((*reinterpret_cast<void***>(sys))[0x280 / 8])(sys);
                view[0] = cam[3], view[1] = cam[7], view[2] = cam[11];
            }
            FocusLog("frame %llu: engine cube picture asked; cube at %.1f %.1f %.1f, view camera at %.1f %.1f %.1f", static_cast<unsigned long long>(g_frame),
                     g_envCubePos[0], g_envCubePos[1], g_envCubePos[2], view[0], view[1], view[2]);
        }
        else if (const float tod = g_giControl.timeOfDay; tod >= 0)
        {
            const float t = tod + (kKeys[i].action == -1 ? 1.0f : -1.0f);
            SetTimeOfDay(t >= 24.0f ? t - 24.0f : t < 0.0f ? t + 24.0f : t);
        }
        FocusLog("frame %llu: panel key %d", static_cast<unsigned long long>(g_frame), kKeys[i].vk);
    }
}

// CRYMT_GI_TIMESWEEP=from,to,frames (tests): the time of day goes from `from` to `to` hours over world frames 0..frames
// (then stays), by the frame counter, so every run of a timedemo has the same time at the same frame.
void TimeSweep()
{
    // CRYMT_TODJUMPS=N (tests): every N world frames from frame 300 the time of day jumps +1 hour with everything
    // recomputed at once, as the panel's Num+ does (the user's device removal on 2026-11-11 came after such presses).
    static const int jumpEvery = [] {
        wchar_t v[16] = {};
        return GetEnvironmentVariableW(L"CRYMT_TODJUMPS", v, 16) ? _wtoi(v) : 0;
    }();
    if (jumpEvery > 0 && g_frame >= 300 && g_frame % jumpEvery == 0)
    {
        const float t = GetTimeOfDay() + 1.0f;
        if (t > 0.0f)
            SetTimeOfDay(t >= 24.0f ? t - 24.0f : t);
    }
    static int state = 0; // 0 unread, 1 on, 2 off
    static float from, to, frames;
    if (state == 0)
    {
        char text[64] = {};
        state = GetEnvironmentVariableA("CRYMT_GI_TIMESWEEP", text, sizeof(text)) && sscanf_s(text, "%f,%f,%f", &from, &to, &frames) == 3 && frames > 0 ? 1 : 2;
    }
    if (state != 1)
        return;
    const float t = static_cast<float>(g_frame) / frames;
    SetTimeOfDay(from + (to - from) * (t > 1.0f ? 1.0f : t), false);
}

// CRYMT_CAPTURE_D3D10=1 (tests on the D3D10 path: CRYMT_MODE=0 for the stock renderer, or mode 2 without CRYMT_D3D12):
// the world frames CRYMT_CAPTURE_FRAME lists, CRYMT_CAPTURE_COUNT from each (8), read back at the swap chain's Present
// into logs\play\<CRYMT_CAPTURE_TAG>_w<window>_c<n>.ppm, as the D3D12 back end's capture names them: stock references
// for the same timedemo frames. Without CRYMT_CAPTURE_FRAME: "crymt_capture <frames>" writes them (window 1, 2, ...).
using Present10Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
struct Capture10
{
    std::vector<uint64_t> starts;
    size_t window = 0;
    int count = 8, done = 0;
    char tag[64] = "capture";
};
Capture10 g_cap10;

void Capture10Write(IDXGISwapChain* sc, size_t window, int index)
{
    ID3D10Texture2D* back = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D10Texture2D), reinterpret_cast<void**>(&back))) || !back)
        return;
    D3D10_TEXTURE2D_DESC d{};
    back->GetDesc(&d);
    ID3D10Device* dev = nullptr;
    back->GetDevice(&dev);
    const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    d.Usage = D3D10_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D10_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D10Texture2D* staging = nullptr;
    if (dev && d.SampleDesc.Count == 1 && SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &staging)) && staging)
    {
        dev->CopyResource(staging, back);
        D3D10_MAPPED_TEXTURE2D m{};
        if (SUCCEEDED(staging->Map(0, D3D10_MAP_READ, 0, &m)))
        {
            char path[MAX_PATH];
            snprintf(path, sizeof(path), "%s%s_w%zu_c%d.ppm", CryMTCapture("").c_str(), g_cap10.tag, window + 1, index + 1);
            FILE* f = nullptr;
            if (fopen_s(&f, path, "wb") == 0 && f)
            {
                fprintf(f, "P6\n%u %u\n255\n", d.Width, d.Height);
                std::vector<uint8_t> row(static_cast<size_t>(d.Width) * 3);
                for (UINT y = 0; y < d.Height; y++)
                {
                    const uint8_t* src = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
                    for (UINT x = 0; x < d.Width; x++)
                    {
                        row[x * 3] = src[x * 4 + (bgra ? 2 : 0)];
                        row[x * 3 + 1] = src[x * 4 + 1];
                        row[x * 3 + 2] = src[x * 4 + (bgra ? 0 : 2)];
                    }
                    fwrite(row.data(), 1, row.size(), f);
                }
                fclose(f);
            }
            staging->Unmap(0);
        }
        staging->Release();
    }
    if (dev)
        dev->Release();
    back->Release();
}

HRESULT STDMETHODCALLTYPE Present10Hook(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    Capture10& c = g_cap10;
    if (g_cap10Now.load(std::memory_order_relaxed) > 0)
    {
        Capture10Write(sc, c.window, c.done++);
        if (g_cap10Now.fetch_sub(1, std::memory_order_relaxed) == 1)
        {
            c.done = 0;
            c.window++;
        }
    }
    else if (c.window < c.starts.size() && g_frame >= c.starts[c.window])
    {
        Capture10Write(sc, c.window, c.done);
        if (++c.done >= c.count)
        {
            c.done = 0;
            c.window++;
        }
    }
    return reinterpret_cast<Present10Fn>(g_origPresent10)(sc, sync, flags);
}

void Capture10Install()
{
    static int state = 0; // 0 unread, 1 waiting for the swap chain, 2 done or off
    if (state == 2)
        return;
    if (state == 0)
    {
        char text[256] = {};
        if (!GetEnvironmentVariableA("CRYMT_CAPTURE_D3D10", text, sizeof(text)) || strcmp(text, "0") == 0)
        {
            state = 2;
            return;
        }
        text[0] = 0;
        GetEnvironmentVariableA("CRYMT_CAPTURE_FRAME", text, sizeof(text));
        for (const char* q = text; *q;)
        {
            g_cap10.starts.push_back(static_cast<uint64_t>(atof(q)));
            while (*q && *q != ',')
                q++;
            if (*q == ',')
                q++;
        }
        if (GetEnvironmentVariableA("CRYMT_CAPTURE_COUNT", text, sizeof(text)))
            g_cap10.count = atoi(text);
        if (GetEnvironmentVariableA("CRYMT_CAPTURE_TAG", text, sizeof(text)))
            strcpy_s(g_cap10.tag, text);
        state = 1;
    }
    const auto* env = EngineEnv();
    const uintptr_t renderer = env ? *reinterpret_cast<const uintptr_t*>(env + 0x18) : 0; // gEnv->pRenderer
    auto* unk = renderer ? *reinterpret_cast<IUnknown**>(renderer + kSwapChainOffset) : nullptr;
    IDXGISwapChain* sc = nullptr;
    if (!unk || FAILED(unk->QueryInterface(__uuidof(IDXGISwapChain), reinterpret_cast<void**>(&sc))) || !sc)
        return;
    PatchVtableSlot(*reinterpret_cast<uintptr_t*>(sc), 8, &g_origPresent10, reinterpret_cast<const void*>(&Present10Hook));
    sc->Release();
    SetupLog("capture: D3D10 Present hooked");
    state = 2;
}

void InstallParticleRays()
{
    static bool tried;
    if (tried || g_mode != 2)
        return;
    tried = true;
    int patched = 0;
    for (uintptr_t site : kParticleRaySites)
        patched += RedirectCall(site, kParticleRayFn, reinterpret_cast<const void*>(&ParticleRayHook));
    char line[128];
    sprintf_s(line, "particle object rays: %s on the render thread; %d of 2 call sites", g_particleObjectRays ? "kept (CRYMT_PARTICLERAYS=1)" : "off, terrain only", patched);
    SetupLog(line);
}

bool PreUpdateTurn(void* framework, bool engineFocus, unsigned int flags)
{
    InstallParticleRays();
    return g_origPreUpdate(framework, engineFocus, flags);
}

bool HookPreUpdate(void* framework, bool engineFocus, unsigned int flags)
{
    CryMTForceNoMsaa();
    {
        static const bool camTraceGame = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_CAMTRACE", v, 8) && wcscmp(v, L"1") == 0;
        }();
        if (camTraceGame && g_frame == 600)
            g_camTraceAt = GetTickCount(); // the game (tests): the camera trace from here
    }
    RunTestCommands();
    RecordHotkeys();
    GiHotkeys();
    TimeSweep();
    Capture10Install();
    static const uint64_t keyAt = [] { // CRYMT_CAPTURE_KEYAT=<world frame> (tests): the capture key pressed at that frame
        char text[32] = {};
        return GetEnvironmentVariableA("CRYMT_CAPTURE_KEYAT", text, sizeof(text)) ? static_cast<uint64_t>(_atoi64(text)) : 0ull;
    }();
    if (keyAt && g_frame == keyAt)
    {
        Dx12CaptureNow(8, 7);
        rdoc::Trigger();
    }
    rdoc::Poll(GameHasFocus());
    if (g_dlssOn)
        SnapshotLamps();
    if (!g_pauseOnFocus)
        return PreUpdateTurn(framework, engineFocus, flags);
    const bool haveFocus = GameHasFocus();
    if (haveFocus != g_hadFocus)
        FocusLog("frame %llu: focus %d", static_cast<unsigned long long>(g_frame), haveFocus);
    if (!haveFocus && g_hadFocus && g_input)
    {
        auto* const* slots = *reinterpret_cast<void* const* const*>(framework);
        const bool started = reinterpret_cast<FrameworkQueryFn>(slots[15])(framework);
        const bool paused = reinterpret_cast<FrameworkQueryFn>(slots[14])(framework);
        FocusLog("  game started %d, paused %d", started, paused);
        if (started && !paused)
        {
            const auto post = reinterpret_cast<PostInputEventFn>((*reinterpret_cast<void* const* const*>(g_input))[7]);
            InputEvent e{0, 1, "escape", 0, GetTickCount(), 0, 1.0f, nullptr}; // keyboard, pressed, eKI_Escape
            post(g_input, e);
            e.state = 2; // released
            e.value = 0.0f;
            post(g_input, e);
            g_focusPauses++;
        }
    }
    g_hadFocus = haveFocus;
    return PreUpdateTurn(framework, engineFocus, flags);
}

// Save file written on a worker (CRYMT_ASYNCSAVE, default on). A save captures the game state into an XML tree on main
// (entities, AI, ...: ~155 ms on harbor) and then calls the save object's Complete(true), which converts the tree to text,
// compresses it, writes the file through ICryPak and deletes the object (~110 ms of the ~270 ms freeze). Nothing touches
// the object or the file after that call, so the call site hands the object to a worker and reports success. The next
// save, LoadGame and process exit wait for the write. A failed write is logged (the game had already shown success).
using SaveCompleteFn = bool(__fastcall*)(void*, bool);

DWORD WINAPI SaveWriterMain(void* save)
{
    const int64_t start = Now();
    const bool ok = reinterpret_cast<SaveCompleteFn>((*static_cast<void***>(save))[kSaveCompleteSlot])(save, true);
    g_saveWriteTicks += Now() - start;
    g_saveWrites++;
    if (!ok)
    {
        g_saveWriteFailures++;
        SetupLog("async save: the write failed");
    }
    return ok ? 0 : 1;
}

void WaitSaveWriter(DWORD timeoutMs)
{
    if (HANDLE h = g_saveWriter.exchange(nullptr))
    {
        g_saveWaits += WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
        WaitForSingleObject(h, timeoutMs);
        CloseHandle(h);
    }
}

extern "C" bool SaveCompleteHook(void* save)
{
    WaitSaveWriter(INFINITE); // one write at a time (a quicksave may rewrite the file of the previous one)
    HANDLE h = CreateThread(nullptr, 0, SaveWriterMain, save, 0, nullptr);
    if (!h)
        return reinterpret_cast<SaveCompleteFn>((*static_cast<void***>(save))[kSaveCompleteSlot])(save, true);
    g_saveWriter = h;
    return true;
}

using LoadGameFn = uint64_t(__fastcall*)(void*, uint64_t, uint64_t, uint64_t);
LoadGameFn g_origLoadGame;
uint64_t __fastcall HookLoadGame(void* framework, uint64_t path, uint64_t quick, uint64_t ignoreDelay)
{
    WaitSaveWriter(INFINITE);
    return g_origLoadGame(framework, path, quick, ignoreDelay);
}

using ExitProcessFn = void(WINAPI*)(UINT);
using TerminateProcessFn = BOOL(WINAPI*)(HANDLE, UINT);
ExitProcessFn g_origExitProcess;
TerminateProcessFn g_origTerminateProcess;
// The frame log (CRYMT_FRAMELOG) is written every 3000 frames; a benchmark ends with TerminateProcess (no DLL detach),
// so the last block (a benchmark's second pass) was lost (2026-11-18). Written once more here, at the game's exit.
void WriteLogsAtExit()
{
    static std::atomic<bool> done{false};
    if (!g_frameLogOn || done.exchange(true))
        return;
    WriteStats();
    WriteFrameLog();
    if (g_mode == 2)
        WriteDetailLog();
}
void WINAPI HookExitProcess(UINT code)
{
    WaitSaveWriter(10000);
    WriteLogsAtExit();
    g_origExitProcess(code);
}
BOOL WINAPI HookTerminateProcess(HANDLE process, UINT code)
{
    if (process == GetCurrentProcess() || GetProcessId(process) == GetCurrentProcessId())
    {
        WaitSaveWriter(10000);
        WriteLogsAtExit();
    }
    return g_origTerminateProcess(process, code);
}

// The call sequence is replaced by "mov rcx,rbx; call cave" (the cave jumps to SaveCompleteHook, whose bool lands in al
// as Complete's did). CryAction has no ASLR, so the cave is allocated within rel32 reach above the module.
void InstallAsyncSave(uintptr_t base)
{
    wchar_t value[8] = {};
    if (GetEnvironmentVariableW(L"CRYMT_ASYNCSAVE", value, 8) && wcscmp(value, L"0") == 0)
        return;
    auto* site = reinterpret_cast<uint8_t*>(kSaveCompleteSite);
    if (memcmp(site, kSaveCompleteCode, sizeof(kSaveCompleteCode)) != 0)
    {
        SetupLog("async save: CryAction code differs, off");
        return;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    uint8_t* cave = nullptr;
    for (uintptr_t hint = base + nt->OptionalHeader.SizeOfImage + 0x100000; hint < base + 0x40000000 && !cave; hint += 0x10000)
        cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!cave)
    {
        SetupLog("async save: no code cave, off");
        return;
    }
    cave[0] = 0x48; // movabs rax, SaveCompleteHook
    cave[1] = 0xB8;
    const auto hook = reinterpret_cast<uint64_t>(&SaveCompleteHook);
    memcpy(cave + 2, &hook, 8);
    cave[10] = 0xFF; // jmp rax
    cave[11] = 0xE0;
    DWORD old;
    VirtualProtect(cave, 4096, PAGE_EXECUTE_READ, &old);
    VirtualProtect(site, sizeof(kSaveCompleteCode), PAGE_EXECUTE_READWRITE, &old);
    site[0] = 0x48; // mov rcx, rbx
    site[1] = 0x8B;
    site[2] = 0xCB;
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cave) - reinterpret_cast<intptr_t>(site + 8));
    site[3] = 0xE8;
    memcpy(site + 4, &rel, 4);
    memset(site + 8, 0x90, sizeof(kSaveCompleteCode) - 8);
    VirtualProtect(site, sizeof(kSaveCompleteCode), old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(kSaveCompleteCode));
    // Quitting while a write runs would cut the file short: the game ends with TerminateProcess (CrySystem) or
    // ExitProcess (the CRT, the launcher).
    HMODULE kernel = GetModuleHandleW(L"KERNEL32.dll");
    g_origExitProcess = reinterpret_cast<ExitProcessFn>(GetProcAddress(kernel, "ExitProcess"));
    g_origTerminateProcess = reinterpret_cast<TerminateProcessFn>(GetProcAddress(kernel, "TerminateProcess"));
    static const char* const names[] = {"ExitProcess", "TerminateProcess"};
    static const void* const hooks[] = {reinterpret_cast<const void*>(&HookExitProcess), reinterpret_cast<const void*>(&HookTerminateProcess)};
    int patched = 0;
    for (const wchar_t* module : {static_cast<const wchar_t*>(nullptr), L"CrySystem.dll", L"MSVCR80.dll", L"CryGame.dll", L"CryAction.dll"})
        if (HMODULE m = module ? GetModuleHandleW(module) : GetModuleHandleW(nullptr))
            patched += CryMTPatchImports(reinterpret_cast<uintptr_t>(m), "KERNEL32.dll", names, hooks, 2);
    g_saveWriterOn = true;
    char line[96];
    sprintf_s(line, "async save: on (exit imports patched %d)", patched);
    SetupLog(line);
}

void* HookCreateGameFramework(void* a, void* b, void* c, void* d)
{
    void* framework = g_origCreateFramework(a, b, c, d);
    if (framework && !g_origLoadGame && g_saveWriterOn)
        PatchVtableSlot(**reinterpret_cast<uintptr_t**>(&framework), kFrameworkLoadGameSlot, reinterpret_cast<uintptr_t*>(&g_origLoadGame),
                        reinterpret_cast<const void*>(&HookLoadGame));
    if (framework && !g_origPreUpdate)
        PatchVtableSlot(**reinterpret_cast<uintptr_t**>(&framework), 9, reinterpret_cast<uintptr_t*>(&g_origPreUpdate),
                        reinterpret_cast<const void*>(&HookPreUpdate));
    FocusLog("framework %p, vtable %p, PreUpdate %p", framework, framework ? *reinterpret_cast<void**>(framework) : nullptr,
             reinterpret_cast<void*>(g_origPreUpdate));
    return framework;
}

void* HookCreateInput(void* a, void* b, void* c, void* d)
{
    g_input = g_origCreateInput(a, b, c, d);
    FocusLog("input %p", g_input);
    return g_input;
}

// CryAction and CryInput of build 6156; another build keeps the feature off (CryMT itself still runs).
void InstallPauseOnFocus(const UNICODE_STRING* n, uintptr_t base)
{
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const DWORD stamp = nt->FileHeader.TimeDateStamp;
    if (NameIs(n, L"CryAction.dll") && stamp == 0x47D6DE82)
        InstallAsyncSave(base);
    if (NameIs(n, L"CryAction.dll") && stamp == 0x47D6DE82)
        g_origCreateFramework = reinterpret_cast<CreateExportFn>(PatchModuleExport(base, "CreateGameFramework", reinterpret_cast<const void*>(&HookCreateGameFramework)));
    else if (NameIs(n, L"CryInput.dll") && stamp == 0x47D6E17A)
        g_origCreateInput = reinterpret_cast<CreateExportFn>(PatchModuleExport(base, "CreateInput", reinterpret_cast<const void*>(&HookCreateInput)));
}

// More back buffers (CRYMT_BUFFERS). The renderer creates its swap chain with BufferCount 1, so when the GPU
// is the limit it waits inside Present for the presented buffer before it can start the next frame
// (0.2 ms of GPU time in Present in calm frames, 1.7 ms in explosions at 5120x1440). The renderer gets
// CreateDXGIFactory through GetProcAddress, so the dxgi export is redirected and the factory's
// CreateSwapChain (vtable slot 10) and the swap chain's ResizeBuffers (slot 13) raise the count.
using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
constexpr int kCreateSwapChainSlot = 10;
constexpr int kResizeBuffersSlot = 13;
UINT g_backBuffers;
bool g_dxgiPatched;
CreateFactoryFn g_origCreateFactory;
CreateSwapChainFn g_origCreateSwapChain;
ResizeBuffersFn g_origResizeBuffers;

void PatchVtableSlot(uintptr_t vtable, int slot, uintptr_t* original, const void* hook);

HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags)
{
    if (count != 0 && count < g_backBuffers)
        count = g_backBuffers;
    return g_origResizeBuffers(sc, count, w, h, fmt, flags);
}

// Borderless fullscreen on the D3D10 swap chain (Window.h): the chain stays windowed, the game is told what it asked for.
using SetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using GetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL*, IDXGIOutput**);
using ResizeTargetFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, const DXGI_MODE_DESC*);
SetFullscreenStateFn g_origSetFullscreenState;
GetFullscreenStateFn g_origGetFullscreenState;
ResizeTargetFn g_origResizeTarget;

HRESULT STDMETHODCALLTYPE HookSetFullscreenState(IDXGISwapChain* sc, BOOL fullscreen, IDXGIOutput*)
{
    DXGI_SWAP_CHAIN_DESC d{};
    sc->GetDesc(&d);
    BorderlessSetFullscreen(d.OutputWindow, fullscreen != FALSE);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE HookGetFullscreenState(IDXGISwapChain*, BOOL* fullscreen, IDXGIOutput** target)
{
    if (fullscreen)
        *fullscreen = BorderlessFullscreen();
    if (target)
        *target = nullptr;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE HookResizeTarget(IDXGISwapChain* sc, const DXGI_MODE_DESC* mode)
{
    return BorderlessFullscreen() ? S_OK : g_origResizeTarget(sc, mode);
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out)
{
    DXGI_SWAP_CHAIN_DESC d = *desc;
    d.BufferCount = std::max(d.BufferCount, g_backBuffers);
    const bool borderless = BorderlessOn();
    if (borderless)
        d.Windowed = TRUE;
    HRESULT hr = g_origCreateSwapChain(factory, device, &d, out);
    if (FAILED(hr) && d.BufferCount != desc->BufferCount)
    {
        d.BufferCount = desc->BufferCount;
        hr = g_origCreateSwapChain(factory, device, &d, out);
    }
    if (SUCCEEDED(hr) && *out && !g_origResizeBuffers)
        PatchVtableSlot(**reinterpret_cast<uintptr_t**>(out), kResizeBuffersSlot, reinterpret_cast<uintptr_t*>(&g_origResizeBuffers),
                        reinterpret_cast<const void*>(&HookResizeBuffers));
    if (SUCCEEDED(hr) && *out && borderless)
    {
        if (!g_origSetFullscreenState)
        {
            const uintptr_t table = **reinterpret_cast<uintptr_t**>(out);
            PatchVtableSlot(table, 10, reinterpret_cast<uintptr_t*>(&g_origSetFullscreenState), reinterpret_cast<const void*>(&HookSetFullscreenState));
            PatchVtableSlot(table, 11, reinterpret_cast<uintptr_t*>(&g_origGetFullscreenState), reinterpret_cast<const void*>(&HookGetFullscreenState));
            PatchVtableSlot(table, 14, reinterpret_cast<uintptr_t*>(&g_origResizeTarget), reinterpret_cast<const void*>(&HookResizeTarget));
        }
        factory->MakeWindowAssociation(d.OutputWindow, DXGI_MWA_NO_ALT_ENTER);
        BorderlessSetFullscreen(d.OutputWindow, !desc->Windowed);
    }
    char line[96];
    sprintf_s(line, "swap chain created: buffers %u -> %u hr=%lx", desc->BufferCount, SUCCEEDED(hr) ? d.BufferCount : desc->BufferCount,
              static_cast<unsigned long>(hr));
    SetupLog(line);
    return hr;
}

HRESULT WINAPI HookCreateDXGIFactory(REFIID riid, void** out)
{
    const HRESULT hr = g_origCreateFactory(riid, out);
    IDXGIFactory* factory = nullptr;
    if (SUCCEEDED(hr) && *out && !g_origCreateSwapChain &&
        SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory))))
    {
        PatchVtableSlot(*reinterpret_cast<uintptr_t*>(factory), kCreateSwapChainSlot, reinterpret_cast<uintptr_t*>(&g_origCreateSwapChain),
                        reinterpret_cast<const void*>(&HookCreateSwapChain));
        factory->Release();
    }
    return hr;
}

void PatchDxgi(uintptr_t dxgi)
{
    if (g_dxgiPatched || (!g_backBuffers && !BorderlessOn()) || !dxgi)
        return;
    g_dxgiPatched = true;
    g_origCreateFactory = reinterpret_cast<CreateFactoryFn>(
        PatchModuleExport(dxgi, "CreateDXGIFactory", reinterpret_cast<const void*>(&HookCreateDXGIFactory)));
    SetupLog(g_origCreateFactory ? "dxgi CreateDXGIFactory redirected" : "dxgi CreateDXGIFactory not found");
}

void InstallDeferredFree()
{
    const auto exe = GetModuleHandleW(nullptr);
    g_origCryMalloc = reinterpret_cast<CryMallocFn>(GetProcAddress(exe, "CryMalloc"));
    g_origCryGetMemSize = reinterpret_cast<CryGetMemSizeFn>(GetProcAddress(exe, "CryGetMemSize"));
    if (!g_origCryMalloc || !g_origCryGetMemSize)
    {
        SetupLog("EXE does not export CryMalloc, deferred free not installed");
        return;
    }
    g_origCryFree = reinterpret_cast<CryFreeFn>(PatchExeExport("CryFree", reinterpret_cast<const void*>(&HookCryFree)));
    g_origCryRealloc = reinterpret_cast<CryReallocFn>(PatchExeExport("CryRealloc", reinterpret_cast<const void*>(&HookCryRealloc)));
    g_origCrtFree = reinterpret_cast<CrtFreeFn>(PatchExeExport("CrySystemCrtFree", reinterpret_cast<const void*>(&HookCrtFree)));
    char line[96];
    sprintf_s(line, "deferred free installed: free=%d realloc=%d crtfree=%d", g_origCryFree != nullptr,
              g_origCryRealloc != nullptr, g_origCrtFree != nullptr);
    SetupLog(line);
}

} // namespace

// For the panel's item table (D3D12Backend.cpp), on main.
void CryMTConsoleCommand(const char* command) { ConsoleCommand(command); }
void CryMTSetTimeOfDay(float hours) { SetTimeOfDay(hours, true); }
void CryMTSetAaMode(int mode) { SetAaMode(mode); }
bool CryMTIsEditor() { return g_editor; }
int CryMTFullOpacityBase() { return FullOpacityBase(); }
int CryMTFullOpacity() { return FullOpacityNow(); }

extern "C" void __cdecl FenceHook(int reason)
{
    if (g_mode == 2 && g_async && GetCurrentThreadId() == g_mainThread)
        WaitIdlePublic(reason);
}

// With CRYMT_EARLYBARRIER: main waits only until the last flush's shadow prep is done (reason 1: entity system update,
// 2: terrain calls of C3DEngine::Update), not for the whole flush.
extern "C" void __cdecl ShadowFenceHook(int site)
{
    if (GetCurrentThreadId() == g_mainThread)
        WaitShadowPrep(site);
}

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

VOID CALLBACK OnDll(ULONG reason, const LdrNotification* data, PVOID)
{
    if (reason != 1 || g_off)
        return;
    const UNICODE_STRING* n = data->baseName;
    // The engine's code for the vectored handler (InEngineCode): the game's Cry*.dll, their CRT, the stock editor.
    if ((n->Length >= 6 && _wcsnicmp(n->Buffer, L"Cry", 3) == 0) || NameIs(n, L"MSVCR80.dll") || NameIs(n, L"MSVCP80.dll") || NameIs(n, L"Editor.exe"))
        AddCodeRange(reinterpret_cast<uintptr_t>(data->base), data->size);
    if (NameIs(n, L"CryNetwork.dll"))
    {
        const int hooked = HookGameSpyLookups(reinterpret_cast<uintptr_t>(data->base));
        SetupLog(hooked ? "GameSpy name lookups: at most 1 s each (CryNetwork's gethostbyname)" : "GameSpy name lookups: CryNetwork's gethostbyname not hooked");
    }
    if (NameIs(n, L"CryRenderD3D9.dll"))
    {
        TurnOff("CryMT off: the game runs the DX9 renderer (start it with -dx10)");
        return;
    }
    if (!ModuleMatches(n, reinterpret_cast<uintptr_t>(data->base)))
        return;
    if (NameIs(n, L"CryPhysics.dll"))
        PatchPhysicsRelocation(reinterpret_cast<uintptr_t>(data->base));
    // CryAction (framework: pause on focus loss, test commands, the async save's LoadGame wait; the async save itself) and
    // CryInput hooks; each one is inert when its feature is off.
    InstallPauseOnFocus(n, reinterpret_cast<uintptr_t>(data->base));
    if (NameIs(n, L"Cry3DEngine.dll"))
        zpass::OnEngineLoaded();
    D3DLayerOnDll(n->Buffer, n->Length / 2, reinterpret_cast<uintptr_t>(data->base));
    if (g_mode == 2 && n->Length == 13 * 2 && _wcsnicmp(n->Buffer, L"CrySystem.dll", 13) == 0)
    {
        wchar_t mask[16] = {};
        const int fences = GetEnvironmentVariableW(L"CRYMT_FENCE", mask, 16) ? _wtoi(mask) : 0;
        if (fences & 512)
            FenceVtableEntry(0x3676AC30, 0x36558250, 410); // CTimer slot 1, frame start update
        else if (reinterpret_cast<uintptr_t*>(kTimerVtable)[1] == 0x36558250)
        {
            const struct
            {
                int slot;
                const void* hook;
            } timerHooks[] = {
                {1, reinterpret_cast<const void*>(&TimerUpdateOnFrameStart)},
                {2, reinterpret_cast<const void*>(&TimerGetCurrTime)},
                {3, reinterpret_cast<const void*>(&TimerGetFrameStartTime)},
                {6, reinterpret_cast<const void*>(&TimerGetFrameTime)},
                {7, reinterpret_cast<const void*>(&TimerGetRealFrameTime)},
                {8, reinterpret_cast<const void*>(&TimerGetTimeScale)},
                {12, reinterpret_cast<const void*>(&TimerGetFrameRate)},
            };
            for (const auto& h : timerHooks)
                PatchVtableSlot(kTimerVtable, h.slot, &g_timerOrig[h.slot], h.hook);
            SetupLog("render-thread frame time installed");
        }
    }
    if (g_mode == 2 && n->Length == 16 * 2 && _wcsnicmp(n->Buffer, L"CryAnimation.dll", 16) == 0 &&
        reinterpret_cast<uintptr_t>(data->base) == 0x31500000)
        PatchSkinRelease();
    if ((g_mode == 2 || g_censusOn) && n->Length == 15 * 2 && _wcsnicmp(n->Buffer, L"Cry3DEngine.dll", 15) == 0)
    {
        // r_DisplayInfo names the API from a literal used only there: show the back end in use.
        if (D3DLayerPacketsAvailable())
            PatchText(kDisplayApiName, "DX10", "DX12");
        if (g_mode == 2)
        {
            PatchVtableSlot(k3DEngineVtable, 7, reinterpret_cast<uintptr_t*>(&g_origLoadLevel), reinterpret_cast<const void*>(&HookLoadLevel));
            PatchVtableSlot(k3DEngineVtable, 9, reinterpret_cast<uintptr_t*>(&g_origUnloadLevel), reinterpret_cast<const void*>(&HookUnloadLevel));
            PatchVtableSlot(k3DEngineVtable, 10, reinterpret_cast<uintptr_t*>(&g_origPostLoadLevel), reinterpret_cast<const void*>(&HookPostLoadLevel));
            const auto* slots = reinterpret_cast<const uintptr_t*>(k3DEngineVtable);
            if (slots[173] == 0x300FC0C0 && slots[174] == 0x300F4F50)
            {
                g_loadProfileThread = GetCurrentThreadId();
                PatchVtableSlot(k3DEngineVtable, 173, reinterpret_cast<uintptr_t*>(&g_origLoadSectionStart), reinterpret_cast<const void*>(&HookLoadSectionStart));
                PatchVtableSlot(k3DEngineVtable, 174, reinterpret_cast<uintptr_t*>(&g_origLoadSectionEnd), reinterpret_cast<const void*>(&HookLoadSectionEnd));
                SetupLog("level-loading profiler kept to the loading thread");
            }
        }
        PatchRenderSceneVtable(reinterpret_cast<uintptr_t>(data->base));
        // RenderWorld's inner render (FUN_3010AAC0) starts with CPartManager::Update (FUN_3007CFA0), which releases
        // dead emitters while the flush builds their vertices (crashed on a null container parameter block in
        // fill mode); clouds and volume objects are only moved there. Particle destruction is deferred.
        PatchParticleDelete();
        if (EnvCubeSetting("CRYMT_NONULLFRUSTUMS", 1) != 0)
            SetupLog(PatchNoNullFrustums() ? "shadow frustum lists: null cascades left out"
                                           : "shadow frustum list append site mismatch, not patched");
        if (EnvCubeSetting("CRYMT_NONULLLIGHTS", 1) != 0)
            SetupLog(PatchNullShadowLights() ? "shadow frustum lists: lights past the frame's list left out"
                                             : "shadow light use site mismatch, not patched");
        if (EnvCubeSetting("CRYMT_PARTICLESOUND_RT", 0) == 0)
            SetupLog(RedirectCall(kParticleSoundCall1, kParticleSoundFn, reinterpret_cast<const void*>(&ParticleSoundHook)) &&
                             RedirectCall(kParticleSoundCall2, kParticleSoundFn, reinterpret_cast<const void*>(&ParticleSoundHook))
                         ? "particle sounds left to main (not on the render thread)"
                         : "particle sound call sites mismatch, not patched");
        SetupLog(RedirectCall(kCloudRecursiveCall, kCloudRecursiveFn, reinterpret_cast<const void*>(&CloudRecursiveHook))
                     ? "recursive cloud draw checked (no clouds in the engine cube)"
                     : "recursive cloud draw site mismatch, clouds may show in the engine cube");
        SetupLog(ApplyFullOpacity() ? "transparent materials: the opacity's division by light passes found"
                                    : "transparent materials: the opacity's code differs, the engine's stays");
        SetupLog(ApplyLightAreas() ? "lamps in VisAreas: the engine's frame tolerance found" : "lamps in VisAreas: the code of the engine's frame tolerance differs, it stays");
        SetupLog(ApplyLightCap() ? "lights a frame: the 3D engine's cap found (CRYMT_LIGHTCAP)" : "lights a frame: the cap's code differs, the engine's 128 stay");
        // The light pick and hold (LightPrepareHook) are PARKED (the user, 2026-11-25: lights still blink while moving
        // through level 123 with them; back later): the engine's own choice unless CRYMT_LIGHTPICK=1 or CRYMT_LIGHTHOLD=1.
        {
            wchar_t v[8] = {};
            const bool lightsWanted = (GetEnvironmentVariableW(L"CRYMT_LIGHTPICK", v, 8) && _wtoi(v) != 0) ||
                                      (GetEnvironmentVariableW(L"CRYMT_LIGHTHOLD", v, 8) && _wtoi(v) != 0);
            if (!lightsWanted)
            {
                SetupLog("lights: the engine's own choice (CryMT's pick and hold parked: CRYMT_LIGHTPICK=1 / CRYMT_LIGHTHOLD=1)");
                if (!RedirectCall(kLightPrepareCall, kLightPrepareFn, reinterpret_cast<const void*>(&LightCountHook)))
                    SetupLog("lights: the light preparation's call differs, not counted");
            }
            else
                SetupLog(RedirectLightPrepare() ? "lights: the 32 most important kept (the engine keeps 32 by address)"
                                                : "lights: the light preparation's code differs, the engine's 32 stay");
        }
        if (EnvCubeSetting("CRYMT_LIGHTCAMCHECK", 1) != 0) // 0: the engine's own test (A/B)
            SetupLog(RedirectCall(kLightCamTestCall, kLightCamTestFn, reinterpret_cast<const void*>(&LightCamTestThunk))
                         ? "projector lights' camera test checked (camera-index crash)"
                         : "projector lights' camera test site mismatch, not checked");
        if (g_fillOn && !RedirectCall(kRenderInnerCall, kRenderInnerFn, reinterpret_cast<const void*>(&RenderInnerHook)))
            SetupLog("fill window: render inner call not hooked");
        if (g_fillOn && EnvCubeSetting("CRYMT_OCEANFLAGS", 1) != 0)
            SetupLog(RedirectOceanFlags() ? "caustics: the ocean's visibility taken at the flush's start"
                                          : "caustics: the ocean flag's read site mismatch, not patched");
        SetupLog(PatchMaterialRefCount() ? "material reference counts made atomic" : "material reference count code differs, not patched");
        if (g_fillOn && GetEnvironmentVariableW(L"CRYMT_TERRAINOWN", nullptr, 0) &&
            (!RedirectCall(kTerrainReuseCall, kTerrainUpdateRenderMeshFn, reinterpret_cast<const void*>(&TerrainReuseHook)) ||
             !RedirectCall(kTerrainSurfaceCall, kTerrainSurfaceUpdateFn, reinterpret_cast<const void*>(&SurfaceUpdateHook))))
            SetupLog("terrain ownership: sector update calls not hooked");
        wchar_t terrainTex[8];
        g_terrainTexQueue = g_fillOn && GetEnvironmentVariableW(L"CRYMT_TERRAINTEX", terrainTex, 8) && wcscmp(terrainTex, L"0") != 0;
        if (g_terrainTexQueue && !RedirectCall(kTerrainTexturesCall, kTerrainTexturesFn, reinterpret_cast<const void*>(&TerrainTexturesHook)))
        {
            g_terrainTexQueue = false;
            SetupLog("fill window: terrain texture call not hooked");
        }
        // Terrain: CTerrain::CheckVis (0x300A7890) and UpdateNodesIncrementaly (0x300A8DC0, right after it) change
        // engine-side node data; what the flush draws (sector meshes, textures) changes through renderer calls, which
        // are sync points, except the sector texture ids (TerrainTexturesHook), and sectors are drawn into shadow maps
        // while main is held. Fence on request.
        if (g_fillOn && GetEnvironmentVariableW(L"CRYMT_TERRAINFENCE", nullptr, 0) &&
            !RedirectCall(0x3010E9C8, 0x300A7890, MakeFenceThunk(0x300A7890, 433)))
            SetupLog("fill window: terrain fence not installed");
        if (g_fillOn && GetEnvironmentVariableW(L"CRYMT_COMPILEFENCE", terrainTex, 8) && wcscmp(terrainTex, L"0") != 0 &&
            (!RedirectCall(kVoxelCompileCall, kVoxelCompileFn, reinterpret_cast<const void*>(&VoxelCompileHook)) ||
             !RedirectCall(kRoadCompileCall, kRoadCompileFn, reinterpret_cast<const void*>(&RoadCompileHook))))
            SetupLog("fill window: voxel/road compile calls not hooked");
        // Experiments: CRYMT_FENCEAT=site:target[,site:target...] (hex) makes main wait for the render thread before
        // those direct calls (reasons 440, 441, ...), to find which part of the fill window races with the flush.
        wchar_t fenceAt[256];
        if (g_fillOn && GetEnvironmentVariableW(L"CRYMT_FENCEAT", fenceAt, 256))
        {
            int reason = 440;
            for (wchar_t* p = fenceAt; *p;)
            {
                wchar_t* end = nullptr;
                const uintptr_t site = wcstoull(p, &end, 16);
                const uintptr_t target = *end == L':' ? wcstoull(end + 1, &end, 16) : 0;
                if (!target || !RedirectCall(site, target, MakeFenceThunk(target, reason++)))
                    SetupLog("fill window: a CRYMT_FENCEAT entry was not installed");
                p = *end == L',' ? end + 1 : end;
                if (!*end)
                    break;
            }
        }
        wchar_t mask[16] = {};
        int fences = GetEnvironmentVariableW(L"CRYMT_FENCE", mask, 16) ? _wtoi(mask) : 0;
        // The early release (main let go when preprocess is done, before shadow prep; per-thread render levels and the
        // casters' poses taken on main make it safe): on by default since 2026-11-18 (18 bench runs clean, MT +4..+12 %).
        // It dropped the sun's shadow for single frames until 2026-11-21: main's next UpdateLightSources refilled the
        // frustums' caster lists in place while shadow prep still drew them (now copied, FlushLightsBegin).
        // CRYMT_EARLYBARRIER=0 keeps the barrier. Not in the editor.
        g_shadowBarrier = g_editor || (GetEnvironmentVariableW(L"CRYMT_EARLYBARRIER", mask, 16) && wcscmp(mask, L"0") == 0);
        g_casterCensus = GetEnvironmentVariableW(L"CRYMT_CASTERCENSUS", nullptr, 0) != 0;
        if (GetEnvironmentVariableW(L"CRYMT_PAK_RESTORED", mask, 16))
            SetupLog(wcscmp(mask, L"1") == 0 ? "GI: Game\\zzCryMT.pak was missing, the loader put it back (CryMTSettings.exe --gi-install)"
                                             : "GI: Game\\zzCryMT.pak is missing and could not be put back: no GI");
        // Per-thread render levels: with the early barrier always, otherwise on request (CRYMT_THREADLEVEL=1).
        const bool levelVar = GetEnvironmentVariableW(L"CRYMT_THREADLEVEL", mask, 16) != 0;
        if (levelVar ? wcscmp(mask, L"0") != 0 : !g_shadowBarrier)
        {
            g_threadLevel = InstallThreadLevel();
            char line[160];
            if (g_threadLevel)
                sprintf_s(line, "render recursion level: one per thread (%zu sites, TLS slot %lu)", std::size(kRenderLevelSites),
                          g_levelTlsReserved);
            else
                sprintf_s(line, "render recursion level stays shared: %s", g_threadLevelWhy);
            SetupLog(line);
        }
        if (!g_shadowBarrier && !g_threadLevel)
        {
            g_shadowBarrier = true;
            SetupLog("early barrier needs per-thread render levels: barrier kept");
        }
        g_levelWatch = GetEnvironmentVariableW(L"CRYMT_LEVELWATCH", nullptr, 0) != 0;
        if (g_levelWatch)
            AddVectoredExceptionHandler(1, OnLevelWatch);
        g_overlay.on = GetEnvironmentVariableW(L"CRYMT_OVERLAY", nullptr, 0) != 0; // Ctrl+F11 toggles it in game
        if (!g_shadowBarrier)
        {
            // Terrain work in C3DEngine::Update must not overlap shadow prep drawing terrain sectors: wait for shadow
            // prep only (CRYMT_EARLYIDLE=1: the old fences, which waited for the whole flush).
            if (GetEnvironmentVariableW(L"CRYMT_EARLYIDLE", nullptr, 0))
            {
                fences |= 16 | 32;
                RedirectCall(0x300F81B5, 0x30142AF0, MakeFenceThunk(0x30142AF0, 420));
                RedirectCall(0x300F831E, 0x300B6C00, MakeFenceThunk(0x300B6C00, 421));
            }
            else
            {
                RedirectCall(0x300F8143, 0x30141FE0, MakeShadowFenceThunk(0x30141FE0, 2));
                RedirectCall(0x300F814F, 0x301415C0, MakeShadowFenceThunk(0x301415C0, 2));
                RedirectCall(0x300F81B5, 0x30142AF0, MakeShadowFenceThunk(0x30142AF0, 2));
                RedirectCall(0x300F831E, 0x300B6C00, MakeShadowFenceThunk(0x300B6C00, 2));
            }
            SetupLog(FenceEntityUpdate() ? "early barrier: AI and entity system updates wait for shadow prep"
                                         : "early barrier: CSystem::Update's AI or entity update call differs, a fence is missing");
        }
        if (fences & 1)
            FenceVtableEntry(0x301D3840, 0x300F5450, 401); // C3DEngine::OnFrameStart
        if (fences & 2)
            FenceVtableEntry(0x301D37F0, 0x300F7FB0, 402); // C3DEngine::Update
        if (fences & 4)
            FenceVtableEntry(0x301D3C78, 0x3001F0C0, 403); // C3DEngine::UpdateDeformableStatObj
        // Calls inside C3DEngine::Update, in order.
        const struct
        {
            int bit;
            uintptr_t site, target;
        } inner[] = {
            {8, 0x300F8132, 0x300E9C70},     // object manager update
            {16, 0x300F8143, 0x30141FE0},    // terrain
            {32, 0x300F814F, 0x301415C0},    // terrain
            {64, 0x300F8176, 0x300334B0},
            {128, 0x300F81BD, 0x3010DF20},
            {256, 0x300F8477, 0x3001E850},   // foliage list
        };
        for (const auto& c : inner)
            if (fences & c.bit)
                RedirectCall(c.site, c.target, MakeFenceThunk(c.target, 400 + c.bit));
    }
    if (n->Length == 8 * 2 && _wcsnicmp(n->Buffer, L"dxgi.dll", 8) == 0)
        PatchDxgi(reinterpret_cast<uintptr_t>(data->base));
    if (n->Length == 18 * 2 && _wcsnicmp(n->Buffer, L"CryRenderD3D10.dll", 18) == 0)
    {
        SetupLog(GuardNvidiaQuery() ? "renderer's NVIDIA query guarded (registers kept: NVIDIA 591.86 clobbers rsi)"
                                    : "renderer's NVIDIA query: call site differs (or another tool guards it), not guarded");
        PatchDxgi(reinterpret_cast<uintptr_t>(GetModuleHandleW(L"dxgi.dll")));
        TryPatchRenderer(reinterpret_cast<uintptr_t>(data->base));
        g_sysEventSyncAll = EnvCubeSetting("CRYMT_SYSEVENTSYNC", 2) == 1;
        if (g_mode == 2 && EnvCubeSetting("CRYMT_SYSEVENTSYNC", 2) != 0)
            PatchVtableSlot(kRenderSysEventVtable, 0, reinterpret_cast<uintptr_t*>(&g_origRenderSysEvent), reinterpret_cast<const void*>(&RenderSysEventHook));
        if (g_censusOn)
            InstallCensus();
        if (g_fillOn)
        {
            InstallFillHooks();
            if (!GetEnvironmentVariableW(L"CRYMT_NOPROXY", nullptr, 0))
                InstallProxyHooks();
            if (!RedirectCall(kMatricesDirtyJump, kMatricesDirtyFn, reinterpret_cast<const void*>(&MatricesDirtyHook)))
                SetupLog("fill window: matrices-dirty jump not patched");
        }
        if (g_dlssOn)
            InstallDlssHooks();
        else if (g_passNames && !InstallGpuProf())
            SetupLog("pass names: render list hook not installed");
        zpass::Install();
        if (g_gpuProf)
        {
            g_gpuProf = InstallGpuProf();
            int inner = 0;
            for (int i = 0; g_gpuProf && i < static_cast<int>(std::size(kGpuInnerSites)); i++)
                inner += RedirectCall(kGpuInnerSites[i].site, kGpuInnerSites[i].target,
                                      MakeHookThunk(kGpuInnerSites[i].target, &GpuInnerHook, i));
            char line[64];
            sprintf_s(line, "gpu pass timer installed=%d endframe marks=%d", g_gpuProf, inner);
            SetupLog(line);
        }
        WriteStats();
    }
}
} // namespace

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID)
{
    if (reason == DLL_THREAD_ATTACH)
    {
        if (g_levelTls != TLS_OUT_OF_INDEXES) // per-thread render levels: a new thread is outside rendering
            SetThreadRenderLevel(-1);
        return TRUE;
    }
    if (reason == DLL_THREAD_DETACH)
        return TRUE;
    if (reason == DLL_PROCESS_ATTACH)
    {
        // Per-thread render levels need a TLS slot below 64 (it lives in the TEB): take one now, while they are free.
        g_levelTlsReserved = TlsAlloc();
        if (g_levelTlsReserved != TLS_OUT_OF_INDEXES && g_levelTlsReserved >= 64)
        {
            TlsFree(g_levelTlsReserved);
            g_levelTlsReserved = TLS_OUT_OF_INDEXES;
        }
        g_faultPath = CryMTLog("crymt_fault.txt");
        g_hangPath = CryMTLog("crymt_hang.txt");
        g_dumpPath = CryMTDirW() + L"logs\\mt\\crymt_crash.dmp";
        g_dumpStatusPath = CryMTDirW() + L"logs\\mt\\crymt_dump.txt";
        DeleteFileW(g_dumpPath.c_str());
        DeleteFileW(g_dumpStatusPath.c_str());
        {
            wchar_t exe[MAX_PATH] = {}, mark[4] = {};
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            const wchar_t* name = wcsrchr(exe, L'\\');
            name = name ? name + 1 : exe;
            g_editor = _wcsicmp(name, L"Editor.exe") == 0 || _wcsicmp(name, L"EditorLauncher.exe") == 0 ||
                       (GetEnvironmentVariableW(L"CRYMT_EDITOR", mark, 4) && wcscmp(mark, L"1") == 0);
        }
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        g_qpcToMs = 1000.0 / freq.QuadPart;
        // The frame limiter (PaceFrame): CRYMT_FPSLIMIT=<fps> (10..1000) or "auto" (a little under the display's refresh).
        wchar_t fpsLimit[16] = {};
        if (GetEnvironmentVariableW(L"CRYMT_FPSLIMIT", fpsLimit, 16))
        {
            if (_wcsicmp(fpsLimit, L"auto") == 0)
                g_fpsLimitAuto = true;
            else if (const double fps = _wtof(fpsLimit); fps >= 10 && fps <= 1000)
                g_fpsLimit = fps;
            if (g_fpsLimitAuto || g_fpsLimit > 0)
                SetupLog(g_fpsLimitAuto ? "frame limiter: auto (the display's refresh, a little under)" : "frame limiter: set");
        }
        wchar_t mode[8] = {};
        if (GetEnvironmentVariableW(L"CRYMT_MODE", mode, 8))
            g_mode = _wtoi(mode);
        // c1-launcher v8 carries the fix for the 64-bit allocator (pointers above 4 GB) and exports the memory
        // functions the engine modules look for in the executable first; the deferred free hooks them there. Without
        // it (GOG's c1-launcher v7 and others) CryMT brings the same fix (MemoryFix.cpp): a pool below 4 GB and the
        // same exports added to the executable's export table in memory, before the engine modules load.
        wchar_t memfixVar[8] = {};
        if (GetEnvironmentVariableW(L"CRYMT_MEMFIX", memfixVar, 8) && wcscmp(memfixVar, L"0") == 0)
            SetupLog("memory fix off (CRYMT_MEMFIX=0, tests)");
        else if (!GetProcAddress(GetModuleHandleW(nullptr), "CryMalloc"))
        {
            const bool pool = memfix::Init();
            if (!memfix::ExportFromExe())
                TurnOff("CryMT off: no c1-launcher v8, and the memory functions could not be added to Crysis.exe");
            else
                SetupLog(pool ? "no c1-launcher v8: CryMT's memory fix on (pool below 4 GB, exports added to Crysis.exe)"
                              : "no c1-launcher v8: CryMT's memory functions exported, NO pool (CRYMT_SAFEPOOL_MB=0)");
        }
        if (g_off)
            g_mode = 0;
        else
            DeleteFileA(CryMTLog("crymt_off.txt").c_str());
        wchar_t trace[16] = {};
        if (GetEnvironmentVariableW(L"CRYMT_TRACE_FRAME", trace, 16))
            g_traceFrame = _wtoi(trace);
        wchar_t level[8] = {};
        if (GetEnvironmentVariableW(L"CRYMT_LEVEL", level, 8))
            g_level = _wtoi(level);
        g_sfQueue = !(GetEnvironmentVariableW(L"CRYMT_SFQUEUE", level, 8) && wcscmp(level, L"0") == 0);
        g_particleObjectRays = GetEnvironmentVariableW(L"CRYMT_PARTICLERAYS", level, 8) && wcscmp(level, L"0") != 0;
        SetPolicies();
        if (g_mode == 2 && !GetEnvironmentVariableW(L"CRYMT_NODEFERFREE", level, 8))
            InstallDeferredFree();
        g_sceneSync = GetEnvironmentVariableW(L"CRYMT_SCENESYNC", level, 8) != 0;
        g_noPump = GetEnvironmentVariableW(L"CRYMT_NOPUMP", level, 8) != 0;
        g_worldSync = GetEnvironmentVariableW(L"CRYMT_WORLDSYNC", level, 8) != 0;
        g_gpuProf = g_mode == 2 && GetEnvironmentVariableW(L"CRYMT_GPUPROF", level, 8) != 0;
        g_passNames = g_mode == 2 && (rdoc::Requested() || GetEnvironmentVariableW(L"CRYMT_MARKERS", level, 8) != 0);
        // The scene hand-over (DLSS, GI, and since 2026-11-20 the anti-aliasing modes SMAA T2x, TAA and FSR, which need its
        // camera jitter and motion vectors): with DLSS or GI asked for, or the D3D12 back end (the DX12 preset; the editors
        // too since their viewports' depth is cut out at the colour's size, D3D12Backend SceneDone).
        g_dlssOn = g_mode == 2 && (GetEnvironmentVariableW(L"CRYMT_DLSS", level, 8) != 0 || GetEnvironmentVariableW(L"CRYMT_GI", level, 8) != 0 ||
                                   (GetEnvironmentVariableW(L"CRYMT_D3D12", level, 8) != 0 && wcscmp(level, L"0") != 0));
        g_pauseOnFocus = g_mode == 2 && !GetEnvironmentVariableW(L"CRYMT_BACKGROUND", nullptr, 0) && GetEnvironmentVariableW(L"CRYMT_PAUSEONFOCUS", level, 8) != 0 && wcscmp(level, L"0") != 0;
        g_giKeys = GetEnvironmentVariableW(L"CRYMT_GI_KEYS", level, 8) != 0 && wcscmp(level, L"0") != 0;
        if (GetEnvironmentVariableA("CRYMT_RECORDKEYS", g_recordName, sizeof(g_recordName)) && g_recordName[0])
        {
            g_recordAuto = _stricmp(g_recordName, "auto") == 0;
            if (!g_recordAuto)
                g_giKeys = false; // the numpad records
        }
        g_giControl.active = g_giKeys;
        if (GetEnvironmentVariableW(L"CRYMT_GI_STARTTIME", level, 8))
            g_giStartTime = static_cast<float>(_wtof(level));
        if (g_giStartTime >= 0)
            g_giControl.startTime = g_giStartTime;
        if (GetEnvironmentVariableW(L"CRYMT_GI_TIMESPEED", level, 8))
            g_giTimeSpeed = static_cast<float>(_wtof(level));
        GetEnvironmentVariableA("CRYMT_STARTCMD", g_startCommands.text, sizeof(g_startCommands.text));
        // CryMT's anti-aliasing (SMAA 1x or DLAA) replaces the game's edge blur: off from the start with the D3D12 back end
        // (where it runs, the check above keeps the blur in the modes that want it), unless the loader or the ini set it.
        bool edgeSet = false;
        for (const char* c = g_startCommands.text; *c && !edgeSet; c++)
            edgeSet = _strnicmp(c, "r_UseEdgeAA", 11) == 0;
        // The launcher's "game's EdgeAA" (CRYMT_AA edge / smaaedge) turns it on instead.
        char aa[16] = {};
        GetEnvironmentVariableA("CRYMT_AA", aa, sizeof(aa));
        const bool edgeWanted = _stricmp(aa, "edge") == 0 || _stricmp(aa, "smaaedge") == 0;
        if (GetEnvironmentVariableW(L"CRYMT_D3D12", level, 8) && wcscmp(level, L"0") != 0 && !edgeSet && !g_editor) // editors: see SetAaMode
            strcat_s(g_startCommands.text, g_startCommands.text[0] ? (edgeWanted ? ";r_UseEdgeAA 1" : ";r_UseEdgeAA 0")
                                                                  : (edgeWanted ? "r_UseEdgeAA 1" : "r_UseEdgeAA 0"));
        g_bfIdentity = !(GetEnvironmentVariableW(L"CRYMT_BFIDENTITY", level, 8) && wcscmp(level, L"0") == 0);
        g_fillLightQueue = !(GetEnvironmentVariableW(L"CRYMT_FILLLIGHTQ", level, 8) && wcscmp(level, L"0") == 0);
        g_query17 = !(GetEnvironmentVariableW(L"CRYMT_Q17", level, 8) && wcscmp(level, L"0") == 0);
        if (GetEnvironmentVariableA("CRYMT_TESTCMD", g_testCommands.text, sizeof(g_testCommands.text)))
            g_testCommands.interval = GetEnvironmentVariableW(L"CRYMT_TESTCMDSEC", level, 8) ? _wtoi(level) : 60;
        g_frameLogOn = GetEnvironmentVariableW(L"CRYMT_FRAMELOG", level, 8) != 0 || g_gpuProf;
        g_censusOn = g_mode == 0 && GetEnvironmentVariableW(L"CRYMT_CENSUS", level, 8) != 0;
        g_fillOn = g_mode == 2 && GetEnvironmentVariableW(L"CRYMT_FILL", level, 8) != 0 && wcscmp(level, L"0") != 0; // 0: off
        g_carryMainWins = !(GetEnvironmentVariableW(L"CRYMT_CARRYWIN", level, 8) && _wcsicmp(level, L"old") == 0);
        g_jitterCheck = GetEnvironmentVariableW(L"CRYMT_JITTERCHECK", level, 8) != 0 && wcscmp(level, L"0") != 0;
        g_casterCopy = !(GetEnvironmentVariableW(L"CRYMT_CASTERCOPY", level, 8) && wcscmp(level, L"0") == 0);
        g_frustumLogOn = g_mode == 2 && GetEnvironmentVariableW(L"CRYMT_FRUSTUMLOG", level, 8) != 0 && wcscmp(level, L"0") != 0;
        g_frustumTest = g_mode == 2 && GetEnvironmentVariableW(L"CRYMT_FRUSTUMTEST", level, 8) != 0;
        if (g_fillOn)
            for (int s : {static_cast<int>(kSetDeferredTextures), 193}) // 193: 0x380E5860 stores a pointer at +0x28FA0
                g_policy[s] = kDefer;
        if (GetEnvironmentVariableW(L"CRYMT_BUFFERS", level, 8))
            g_backBuffers = static_cast<UINT>(std::min(_wtoi(level), 3));
        if (GetEnvironmentVariableW(L"CRYMT_SYNC_BEGINFRAME", level, 8))
            g_policy[kBeginFrame] = kSync;
        if (GetEnvironmentVariableW(L"CRYMT_WARMUP", level, 8))
            g_warmupFrames = _wtoi(level);
        EnsureUnhandledExceptionFilter();
        // The engine's code the vectored handler looks at (InEngineCode): the executable, CryMT and its loader, and the
        // engine's modules already loaded; the rest are added as they load (OnDll).
        {
            AddModuleCodeRange(GetModuleHandleW(nullptr));
            HMODULE self = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&OnException), &self);
            AddModuleCodeRange(self);
            static const wchar_t* const kEngine[] = {L"dbghelp.dll", L"CrySystem.dll", L"CryRenderD3D10.dll", L"Cry3DEngine.dll", L"CryAction.dll",
                                                     L"CryGame.dll", L"CryAnimation.dll", L"CryPhysics.dll", L"CryNetwork.dll", L"CryEntitySystem.dll",
                                                     L"CryScriptSystem.dll", L"CryInput.dll", L"CrySoundSystem.dll", L"CryFont.dll", L"CryAISystem.dll",
                                                     L"CryMovie.dll", L"MSVCR80.dll", L"MSVCP80.dll", L"Editor.exe"};
            for (const wchar_t* name : kEngine)
                AddModuleCodeRange(GetModuleHandleW(name));
        }
        AddVectoredExceptionHandler(1, OnException);
        if (g_mode == 2)
            CreateThread(nullptr, 0, WatchdogMain, nullptr, 0, nullptr);
        if (g_mode == 2 || g_off)
            CreateThread(nullptr, 0, TitleMain, nullptr, 0, nullptr);
        if (GetEnvironmentVariableW(L"CRYMT_HEARTBEAT", trace, 16))
            CreateThread(nullptr, 0, [](void*) -> DWORD {
                for (;;)
                {
                    Sleep(1000);
                    WriteStats();
                }
            }, nullptr, 0, nullptr);
        char line[48];
        sprintf_s(line, "mode=%d level=%d", g_mode, g_level);
        SetupLog(line);
        using Reg = LONG(NTAPI*)(ULONG, void*, void*, void**);
        auto reg = reinterpret_cast<Reg>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
        void* cookie = nullptr;
        if (reg)
            reg(0, reinterpret_cast<void*>(&OnDll), nullptr, &cookie);
        if (const HMODULE physics = GetModuleHandleW(L"CryPhysics.dll"); physics && !g_off)
            PatchPhysicsRelocation(reinterpret_cast<uintptr_t>(physics));
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        WriteStats();
        if (g_frameLogOn)
            WriteFrameLog();
    }
    return TRUE;
}
