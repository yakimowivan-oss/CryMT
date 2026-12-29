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
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <map>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "Crysis6156.h"
#include "Dlss.h"
#include "DlssScene.h"
#include "GiControl.h"
#include "MemoryFix.h"
#include "Paths.h"
#include "PakVersion.h"
#include "Pbr.h"
#include "RenderDocCapture.h"
#include "RenderLevelSites.h"
#include "RendererClasses6156.h"
#include "Window.h"
#include "ZPass.h"
using namespace ce2;

// D3DLayer.cpp: the D3D10 layer, the command stream and the D3D12 back end.
void Dx12PbrStats(uint64_t* binds, int* materials); // D3D12Backend.cpp: the .pbr companions bound
void Dx12PbrEmisStats(uint64_t* binds, int* materials); // D3D12Backend.cpp: .pbr emissive bound
void D3DLayerOnDll(const wchar_t* name, size_t chars, uintptr_t base);
void CryMTCorePinSetMode(int mode);
void CryMTCorePinWriteStats(FILE* f);
void CryMTParticleMergeInit();
void CryMTParticleMergeSetMode(int mode);
bool CryMTInstallParticleMergePatch();
void CryMTParticleMergeResetStats();
void CryMTParticleMergeWriteStats(FILE* f, double frames, double rtFlushMs, double frameAvgMs);
void CryMTParticleNoteAddCall(int64_t ticks);
bool FillSyncOptOn();
bool CryMTFillSyncVerifyOn();
void CryMTFillSyncSetMode(int mode);
void CryMTFillSyncInitClasses();
bool CryMTFillSyncIsFastGetter(int method);
bool CryMTFillSyncMeshSlot57();
void CryMTFillSyncNoteGetterFast();
void CryMTFillSyncNoteMeshStreamFast();
void CryMTViewVerifyNote(int slot, bool match, const char* detail);
int CryMTPostParamFillHook(int method, uintptr_t ret, uint64_t* frame);
void CryMTPostParamOnAsyncBegin(const uint8_t* renderer);
void CryMTPostParamOnWaitIdle();
void CryMTPostParamIdleSelfTest();
void CryMTFillSyncResetStats();
void CryMTFillSyncWriteStats(FILE* f, double frames);
void D3DLayerFrame(void* device);
void D3DLayerWriteStats();
void D3DLayerResetStats();
void D3DLayerSetHoldKeep(int v);
bool D3DLayerPacketsAvailable(); // the renderer's device is on the D3D12 back end
void D3DLayerSceneDone(const DlssSceneInfo* info);
void D3DLayerCamera(const DlssSceneInfo* info);
void D3DLayerPassName(const char* text); // a pass name for frame debuggers, in stream order (null ends it)
bool D3DLayerDlssScreen(uint32_t* width, uint32_t* height);
struct Dx12AaDiag
{
    uint64_t scenes, applied;
    uint64_t skipNoBind, skipSize, skipInvalid, skipEvalFail;
    uint64_t fallbackTarget, targetResets, depthVpFix;
};
void Dx12GetAaDiag(Dx12AaDiag* out);
void Dx12CaptureNow(int frames, int flags); // D3D12Backend.cpp: the capture key
void Dx12SetObjectMotion(bool on);           // D3D12Backend.cpp: object velocities in DLSS's motion vectors
bool Dx12DlssActive();                       // D3D12Backend.cpp: DLSS runs (Streamline started on an RTX card)
bool Dx12GtaoConfigured();                    // D3D12Backend.cpp: the GI on with GTAO in place of the engine's SSAO
int Dx12AaMode();                            // D3D12Backend.cpp: the anti-aliasing mode now (GiControl.h kAa*)
bool D3DLayerScreen(uint32_t* width, uint32_t* height);
bool D3DLayerReadThumbnail(uint8_t* pDst, int stridePx, int dstW, int dstH, bool bRGBA);
extern uint64_t g_gcDeferred;
extern uint64_t g_releaseDeferred;
void RunDeferredFrees();
extern uint64_t g_freesDeferred;
extern uint64_t g_posePrepared;
extern uint64_t g_prevPoseHits, g_prevPoseMisses, g_prevPoseDiff;
extern uint64_t g_skinChunkCalls, g_skinChunkGe75;
extern uint32_t g_skinChunkMaxBones;
extern uint64_t g_poseHits;
extern uint64_t g_poseMisses;
extern uint64_t g_poseMissesLate;
extern uint64_t g_poseMissesLatePost;
struct LateMiss
{
    uintptr_t vtable, ret, obj;
    uint64_t frame;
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
void FlushLightsBegin();
void CarryBack(bool frustumsOnly);
void WriteCarryStats(FILE* f);
extern bool g_carryMainWins;
void FrustumLogWrite(int phase);
extern bool g_frustumLogOn;
void (*g_translateProxies)(uint64_t* regs, int nregs, uint64_t* stack, int nstack); // set by InstallProxyHooks
uint64_t g_flushLightsCopied; // fill mode light copies (FlushLightsBegin)
int g_flushOceanFlags = -1;   // the 3D engine's ocean render flags as the flush found them at its start (OceanFlagsHook)
uint64_t g_oceanFlagReads, g_oceanFlagRaced;
uint64_t g_lightIdChecks;     // EF_ADDDlight ids emulated by main and checked on the render thread
uint64_t g_lightIdMismatch;
const char* RendererMethodName(int method);
void WaitIdlePublic(int reason);
void* ArenaAllocPublic(size_t bytes);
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
SRWLOCK g_setupLogLock = SRWLOCK_INIT;
uint64_t g_pbrLookups, g_pbrFound, g_pbrRegistered, g_pbrEmisRegistered; // PbrRegisterTick: albedo lookups, found loaded, _ra / emissive registrations
uint64_t g_pbrIoLoaded, g_pbrIoFailed, g_pbrIoUnchanged, g_pbrTickMaxUs;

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
struct PrevPoseGateState
{
    uint32_t mainTid;        // +0x00: g_mainThread
    uint32_t mainInWorld;    // +0x04: 1 inside WorldPush..WorldPop on mainThread
    uint32_t mainSceneDepth; // +0x08: ScenePush depth on mainThread (1 = primary scene)
    uint32_t tracked;        // +0x0C: 1 once PatchRenderSceneVtable hooked SceneThunk & WorldThunk
};
PrevPoseGateState g_prevPoseGate{};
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
int* g_mbVisualBlur;      // 1 = run visual Object Motion Blur post, 0 = skip straight to epilogue
uint32_t* g_mbVisualSkipped;
uint32_t* g_mbVisualRan;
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
bool g_renderSysEventKnownSwitch = false;
int g_renderSysEventReason = 1311;
std::atomic<uint64_t> g_fillSyncSysEventFast{0};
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
uint64_t g_mirrorJitterDiffs;
uint64_t g_mirrorMethodCalls; // a mirrored setter reached another renderer object (not expected)
bool g_dlssOn;

void CopyRendererToFake(const uint8_t* renderer)
{
    if (g_renderer && reinterpret_cast<uintptr_t>(renderer) != g_renderer)
        return;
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
    g_snapMatrixInvalid = false;
    g_matrixDepth = 0;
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
std::atomic<uint64_t> g_saveCaptures, g_saveCaptureBytes, g_saveReplayTicks, g_saveThumbFastHits;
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
constexpr size_t kRePoolSize = 1024; // raised from 256 (harbor had 355 pool-empty syncs, village 1361)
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
    if (memcmp(&now, &e, sizeof(now)) == 0)
        return true;
    // DLAA/TAA jitter only modifies proj[8] and proj[9] on the real renderer (ApplyJitter).
    if (g_dlssOn && memcmp(now.camera, e.camera, sizeof(e.camera)) == 0 && memcmp(now.mv, e.mv, sizeof(e.mv)) == 0 &&
        memcmp(now.viewport, e.viewport, sizeof(e.viewport)) == 0)
    {
        bool otherProjSame = true;
        for (int k = 0; k < 16; k++)
            if (k != 8 && k != 9 && memcmp(&now.proj[k], &e.proj[k], 4) != 0)
            {
                otherProjSame = false;
                break;
            }
        if (otherProjSame && std::fabs(now.proj[8] - e.proj[8]) < 0.02f && std::fabs(now.proj[9] - e.proj[9]) < 0.02f)
        {
            g_mirrorJitterDiffs++;
            return true;
        }
    }
    return false;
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
    AcquireSRWLockExclusive(&g_setupLogLock);
    strncat_s(g_setupLog, text, _TRUNCATE);
    strncat_s(g_setupLog, "\n", _TRUNCATE);
    ReleaseSRWLockExclusive(&g_setupLogLock);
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
int CBufferVegMode();
std::atomic<uint64_t> g_cbOcclCalls[4], g_cbOcclCulled[4], g_cbOcclSkipped[4];

void WriteStats()
{
    ReportNvidiaQuery();
    D3DLayerWriteStats();
    zpass::WriteStats();
    FILE* f = nullptr;
    if (fopen_s(&f, CryMTLog("crymt_stats.txt").c_str(), "w") != 0 || !f)
        return;
    const double frames = g_frame ? static_cast<double>(g_frame) : 1.0;
    {
        char setupCopy[sizeof(g_setupLog)];
        AcquireSRWLockShared(&g_setupLogLock);
        memcpy(setupCopy, g_setupLog, sizeof(setupCopy));
        ReleaseSRWLockShared(&g_setupLogLock);
        setupCopy[sizeof(setupCopy) - 1] = '\0';
        fprintf(f, "%s", setupCopy);
    }
    CryMTCorePinWriteStats(f);
    memfix::WriteStats(f);
    DlssWriteStats(f);
    fprintf(f, "frames=%llu avgRenderMs=%.3f avgWindowMs=%.3f otherEndEfCalls=%llu slots=%d\n",
            static_cast<unsigned long long>(g_frame), g_renderSum * g_qpcToMs / frames,
            g_windowSum * g_qpcToMs / frames, static_cast<unsigned long long>(g_otherEndEf), g_slotCount);
    CryMTParticleMergeWriteStats(f, frames,
                                 g_rtEndEfTicks.load() * g_qpcToMs / frames,
                                 (g_renderSum + g_windowSum) * g_qpcToMs / frames);
    CryMTFillSyncWriteStats(f, frames);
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
            uint64_t binds = 0, emisBinds = 0;
            int registered = 0, emisRegistered = 0;
            Dx12PbrStats(&binds, &registered);
            Dx12PbrEmisStats(&emisBinds, &emisRegistered);
            fprintf(f, "pbr companions: %zu materials in .pbr files, %d diffuse textures registered, %llu draws took a _ra.dds; "
                       "emissive %d registered, %llu draws; albedo lookups %llu, loaded by the game %llu, registrations %llu (emis %llu); "
                       "io loaded %llu unchanged %llu failed %llu, maxTick %.2f ms\n",
                    PbrMaterialCount(), registered, static_cast<unsigned long long>(binds), emisRegistered,
                    static_cast<unsigned long long>(emisBinds), static_cast<unsigned long long>(g_pbrLookups),
                    static_cast<unsigned long long>(g_pbrFound), static_cast<unsigned long long>(g_pbrRegistered),
                    static_cast<unsigned long long>(g_pbrEmisRegistered),
                    static_cast<unsigned long long>(g_pbrIoLoaded), static_cast<unsigned long long>(g_pbrIoUnchanged),
                    static_cast<unsigned long long>(g_pbrIoFailed), static_cast<double>(g_pbrTickMaxUs) / 1000.0);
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
            fprintf(f,
                    "exact object motion (CRYMT_OMB_EXACT): %s; at any preset (CRYMT_OMB_ANYPRESET) %s, frames let run below r_MotionBlur 3: %llu, "
                    "visual post skipped %u ran %u\n",
                    bend, g_mbGateOn ? "on" : "off", static_cast<unsigned long long>(g_mbGateForced),
                    g_mbVisualSkipped ? *g_mbVisualSkipped : 0u, g_mbVisualRan ? *g_mbVisualRan : 0u);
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
        fprintf(f, "fill mirror: view setters mirrored=%llu checked=%llu mismatches=%llu (projJitter=%llu) other renderer objects reached=%llu\n",
                static_cast<unsigned long long>(g_mirrorCalls), static_cast<unsigned long long>(g_mirrorChecks),
                static_cast<unsigned long long>(g_mirrorMismatch), static_cast<unsigned long long>(g_mirrorJitterDiffs),
                static_cast<unsigned long long>(g_mirrorMethodCalls));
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
        {
            const uint64_t caps = g_saveCaptures.load();
            fprintf(f, "async save: writes %llu (failed %llu), %.1f ms each on the worker (bin=%llu, %.1f KB/save, %.1f ms replay, thumbFast=%llu), waited for %llu times\n",
                    static_cast<unsigned long long>(g_saveWrites.load()), static_cast<unsigned long long>(g_saveWriteFailures.load()),
                    g_saveWriteTicks.load() * g_qpcToMs / g_saveWrites.load(),
                    static_cast<unsigned long long>(caps),
                    caps ? g_saveCaptureBytes.load() / 1024.0 / caps : 0.0,
                    caps ? g_saveReplayTicks.load() * g_qpcToMs / caps : 0.0,
                    static_cast<unsigned long long>(g_saveThumbFastHits.load()),
                    static_cast<unsigned long long>(g_saveWaits.load()));
        }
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
        fprintf(f, "cbuffer occlusion: mode=%d veg=%llu/%llu (skipped %llu) obj=%llu/%llu octree=%llu/%llu (skipped %llu) other=%llu/%llu\n",
                CBufferVegMode(),
                static_cast<unsigned long long>(g_cbOcclCulled[0].load()), static_cast<unsigned long long>(g_cbOcclCalls[0].load()),
                static_cast<unsigned long long>(g_cbOcclSkipped[0].load()),
                static_cast<unsigned long long>(g_cbOcclCulled[1].load()), static_cast<unsigned long long>(g_cbOcclCalls[1].load()),
                static_cast<unsigned long long>(g_cbOcclCulled[2].load()), static_cast<unsigned long long>(g_cbOcclCalls[2].load()),
                static_cast<unsigned long long>(g_cbOcclSkipped[2].load()),
                static_cast<unsigned long long>(g_cbOcclCulled[3].load()), static_cast<unsigned long long>(g_cbOcclCalls[3].load()));
        fprintf(f, "particle destructions deferred=%llu, inner render flags:", static_cast<unsigned long long>(g_particleDeferred));
        for (int i = 0; i < 8 && g_innerFlagCount[i]; i++)
            fprintf(f, " %x x%llu", g_innerFlagValue[i], static_cast<unsigned long long>(g_innerFlagCount[i]));
        fprintf(f, "\n");
        fprintf(f, "freesDeferred=%llu posesPrepared=%llu poseHits=%llu poseMisses=%llu (after main released %llu, post-warmup %llu) prevPoseHits=%llu prevPoseMisses=%llu prevPoseDiff=%llu skinChunks=%llu maxChunkBones=%u ge75=%llu\n",
                static_cast<unsigned long long>(g_freesDeferred), static_cast<unsigned long long>(g_posePrepared),
                static_cast<unsigned long long>(g_poseHits), static_cast<unsigned long long>(g_poseMisses),
                static_cast<unsigned long long>(g_poseMissesLate), static_cast<unsigned long long>(g_poseMissesLatePost),
                static_cast<unsigned long long>(g_prevPoseHits),
                static_cast<unsigned long long>(g_prevPoseMisses), static_cast<unsigned long long>(g_prevPoseDiff),
                static_cast<unsigned long long>(g_skinChunkCalls), g_skinChunkMaxBones,
                static_cast<unsigned long long>(g_skinChunkGe75));
        PrintShadowSkins(f);
        for (uint64_t i = 0; i < std::min(g_poseMissesLatePost ? g_poseMissesLatePost : g_poseMissesLate, kLateMissLog); i++)
            fprintf(f, "  late pose miss: frame %llu skin vtable %llx caller %llx object %llx lod %d\n",
                    static_cast<unsigned long long>(g_lateMiss[i].frame),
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
bool CryMTVisualMotionBlur() { return g_mbVisualBlur && *g_mbVisualBlur != 0; }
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

#include "engine/fill_census.inc"
#include "engine/dlss_camera.inc"
namespace
{
void GiHotkeysFallback();
// Shared page within RIP-relative disp32 (+-2 GB) of CryRenderD3D10.dll, preallocated at startup before heavy levels
// (e.g. miami in Sandbox X) exhaust the low 4 GB address space: +0x00..+0xFF for env_cube near/FOV constants,
// +0x100..+0x2FF for OmbAnyPreset gate & visual-blur trampoline.
uint8_t* g_renderNearPage = nullptr;
uint8_t* AllocNearRendererPage()
{
    uint8_t* page = nullptr;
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
                if (cand + 4096 <= regEnd)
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
    return page;
}
}
#include "engine/core_pin.inc"
#include "engine/render_thread.inc"
#include "engine/env_cube.inc"
#include "engine/flush_lights.inc"
#include "engine/skinning_level.inc"
#include "engine/crash_watchdog.inc"
#include "engine/patches_lights.inc"
#include "engine/save_recorder.inc"
#include "engine/console_save.inc"
#include "engine/locks_fences.inc"
#include "engine/particle_merge.inc"
#include "engine/post_param_cache.inc"

namespace
{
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
    if (NameIs(n, L"CrySoundSystem.dll"))
    {
        if (memfix::HookSoundSystemIat(reinterpret_cast<uintptr_t>(data->base)) > 0)
            SetupLog("CrySoundSystem (Wars 6729): IAT malloc/free/realloc routed to <4GB pool");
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
            PatchVtableSlot(k3DEngineVtable, 8, reinterpret_cast<uintptr_t*>(&g_origInitLevelForEditor), reinterpret_cast<const void*>(&HookInitLevelForEditor));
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
        // Install at Cry3DEngine load so Sandbox X edit mode is protected and trampolines are allocated before level VA pressure.
        InstallParticleRays();
        SetupLog(RedirectCall(kCloudRecursiveCall, kCloudRecursiveFn, reinterpret_cast<const void*>(&CloudRecursiveHook))
                     ? "recursive cloud draw checked (no clouds in the engine cube)"
                     : "recursive cloud draw site mismatch, clouds may show in the engine cube");
        SetupLog(ApplyFullOpacity() ? "transparent materials: the opacity's division by light passes found"
                                    : "transparent materials: the opacity's code differs, the engine's stays");
        SetupLog(ApplyLightAreas() ? "lamps in VisAreas: the engine's frame tolerance found" : "lamps in VisAreas: the code of the engine's frame tolerance differs, it stays");
        SetupLog(ApplyLightPortal() ? "lights: Test 2 portal bypass site found (CRYMT_LIGHTPORTAL)" : "lights: Test 2 portal bypass site differs, it stays");
        SetupLog(ApplyLightAge() ? "lights: Test 3 age window site found (CRYMT_LIGHTAGE)" : "lights: Test 3 age window site differs, it stays");
        SetupLog(ApplyLightCap() ? "lights a frame: the 3D engine's cap found (CRYMT_LIGHTCAP)" : "lights a frame: the cap's code differs, the engine's 128 stay");
        SetupLog(InstallCBufferVegPatch() ? "cbuffer occlusion: vegetation/sprite filter installed (CRYMT_CBUFFER_VEG)"
                                          : "cbuffer occlusion: call site mismatch, not patched");
        if (EnvCubeSetting("CRYMT_CBUFSHADOWS", 1) != 0) // 0: engine zeroes e_shadows during software cbuffer pass (A/B)
            SetupLog(InstallCBufferShadowsPatch() ? "cbuffer occlusion: e_shadows kept during software pass (CRYMT_CBUFSHADOWS)"
                                                  : "cbuffer occlusion: e_shadows site mismatch, not patched");
        if (EnvCubeSetting("CRYMT_RAIN_SMOOTH", 1) != 0) // 0: per-mesh rain layer fade stays (A/B)
            SetupLog(InstallRainSmoothPatch() ? "rain layer: per-mesh fade removed for smooth pixel falloff (CRYMT_RAIN_SMOOTH)"
                                              : "rain layer: per-mesh fade site mismatch, not patched");
        // LightHold is on by default in Full (independently of LIGHTPICK, which stays parked: CRYMT_LIGHTPICK=1).
        {
            wchar_t v[8] = {};
            const bool pickWanted = GetEnvironmentVariableW(L"CRYMT_LIGHTPICK", v, 8) && _wtoi(v) != 0;
            const bool holdWanted = LightHoldBase();
            const bool lightsWanted = pickWanted || holdWanted;
            if (!lightsWanted)
            {
                SetupLog("lights: the engine's own choice (CryMT's pick and hold off: CRYMT_LIGHTPICK=1 / CRYMT_LIGHTHOLD=1)");
                if (!RedirectCall(kLightPrepareCall, kLightPrepareFn, reinterpret_cast<const void*>(&LightCountHook)))
                    SetupLog("lights: the light preparation's call differs, not counted");
            }
            else
                SetupLog(RedirectLightPrepare()
                             ? (pickWanted ? "lights: the 32 most important kept (the engine keeps 32 by address)"
                                           : "lights: held at portals (engine's own 32; CRYMT_LIGHTHOLD=0 off)")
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
        // Off by default since 2026-12-04: main's work between RenderScene's return and AI/entity update raced shadow prep,
        // dropping player shadows (mine demo #1) and local lamp shadows (mine demo #3 frame 909) for single frames, while
        // saving ~0% in MT/DX12 and ~4% in Full. CRYMT_EARLYBARRIER=1 turns it back on (never in the editor).
        g_shadowBarrier = g_editor || !(GetEnvironmentVariableW(L"CRYMT_EARLYBARRIER", mask, 16) && wcscmp(mask, L"1") == 0);
        g_casterCensus = GetEnvironmentVariableW(L"CRYMT_CASTERCENSUS", nullptr, 0) != 0;
        if (GetEnvironmentVariableW(L"CRYMT_PAK_RESTORED", mask, 16))
            SetupLog(wcscmp(mask, L"1") == 0 ? "GI: Game\\zzCryMT.pak was missing or outdated, the loader put it back (CryMTLauncher.exe --gi-install)"
                                             : "GI: Game\\zzCryMT.pak is missing or outdated and could not be put back: no GI");
        {
            wchar_t giVal[16] = {}, dlssVal[16] = {}, aaVal[32] = {}, d3d12Val[16] = {};
            const bool giOn = GetEnvironmentVariableW(L"CRYMT_GI", giVal, 16) && wcscmp(giVal, L"0") != 0;
            const bool d3d12On = GetEnvironmentVariableW(L"CRYMT_D3D12", d3d12Val, 16) && wcscmp(d3d12Val, L"0") != 0;
            const bool dlssOn = GetEnvironmentVariableW(L"CRYMT_DLSS", dlssVal, 16) && wcscmp(dlssVal, L"0") != 0;
            const bool aaHas = GetEnvironmentVariableW(L"CRYMT_AA", aaVal, 32) > 0;
            const bool aaAuto = !aaHas || !aaVal[0] || _wcsicmp(aaVal, L"auto") == 0;
            const bool aaTemp = aaAuto || _wcsicmp(aaVal, L"dlaa") == 0 || _wcsicmp(aaVal, L"fsr") == 0 ||
                                _wcsicmp(aaVal, L"taa") == 0 || _wcsicmp(aaVal, L"smaat2x") == 0 || _wcsicmp(aaVal, L"t2x") == 0;
            const std::wstring pakPath = CryMTDirW() + L"..\\Game\\zzCryMT.pak";
            const bool pakExists = GetFileAttributesW(pakPath.c_str()) != INVALID_FILE_ATTRIBUTES;
            const char* wantKind = (d3d12On && giOn) ? "full" : (d3d12On && (dlssOn || aaTemp)) ? "dlaa" : nullptr;
            if (wantKind || pakExists)
            {
                const PakCheckResult pr = CrymtCheckStoredZipPak(pakPath, wantKind ? wantKind : "");
                char line[340];
                if (pr.ok)
                {
                    snprintf(line, sizeof(line), "shader pak: Game\\zzCryMT.pak %s", pr.message);
                    SetupLog(line);
                }
                else if (wantKind || !pr.missing)
                {
                    g_giControl.pakMismatch.store(true, std::memory_order_release);
                    strncpy_s(g_giControl.pakWarning, pr.message, _TRUNCATE);
                    snprintf(line, sizeof(line), "WARNING: shader pak: %s", pr.message);
                    SetupLog(line);
                }
            }
        }
        wchar_t modMan[256] = {};
        if (GetEnvironmentVariableW(L"CRYMT_MOD_MANIFEST", modMan, 256))
        {
            char narrow[300] = {};
            WideCharToMultiByte(CP_UTF8, 0, modMan, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
            char line[340];
            sprintf_s(line, "mod manifest (crymt_mod.ini): %s", narrow);
            SetupLog(line);
        }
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
        SetupLog(InstallShaderSlotOverflowPatch()
                     ? "shader sampler map: t16+ slots skipped (no mod-16 overwrite of t0..t15)"
                     : "shader sampler map: slot dispatch site mismatch, not patched");
        CryMTInstallParticleMergePatch();
        g_sysEventSyncAll = EnvCubeSetting("CRYMT_SYSEVENTSYNC", 2) == 1;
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
        // Install RenderSysEventHook AFTER InstallFillHooks so EmitFillThunk does not wrap it with WaitIdle(1311).
        if (g_mode == 2 && EnvCubeSetting("CRYMT_SYSEVENTSYNC", 2) != 0)
        {
            const uintptr_t target = *reinterpret_cast<const uintptr_t*>(kRenderSysEventVtable);
            if (target - kRenderBase < kRenderSize)
            {
                const auto* code = reinterpret_cast<const uint8_t*>(target);
                // Verify 0x380E7FA0 (6156) / 0x380E8080 (Wars): sub edx,0xA at +0x11 and sub edx,2 at +0x20 (handles only 10, 12..15).
                g_renderSysEventKnownSwitch = code[0x11] == 0x83 && code[0x12] == 0xEA && code[0x13] == 0x0A &&
                                              code[0x20] == 0x83 && code[0x21] == 0xEA && code[0x22] == 0x02;
                PatchVtableSlot(kRenderSysEventVtable, 0, reinterpret_cast<uintptr_t*>(&g_origRenderSysEvent),
                                reinterpret_cast<const void*>(&RenderSysEventHook));
            }
            else
                SetupLog("renderer system event vtable target outside CryRenderD3D10, not hooked");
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
        CryMTCorePinOnThreadAttach();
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
        if (!g_off)
        {
            CryMTParticleMergeInit();
            wchar_t streamVar[8] = {};
            const bool streamWanted = GetEnvironmentVariableW(L"CRYMT_D3DSTREAM", streamVar, 8) != 0 && wcscmp(streamVar, L"0") != 0;
            CryMTCorePinInit(g_mode, g_editor, streamWanted);
        }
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
        if (const HMODULE sound = GetModuleHandleW(L"CrySoundSystem.dll"); sound && !g_off)
            if (memfix::HookSoundSystemIat(reinterpret_cast<uintptr_t>(sound)) > 0)
                SetupLog("CrySoundSystem (Wars 6729): IAT malloc/free/realloc routed to <4GB pool");
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        WriteStats();
        if (g_frameLogOn)
            WriteFrameLog();
    }
    return TRUE;
}
