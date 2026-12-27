// CryMT engine layer: thread placement / physical core pinning (CRYMT_COREPIN=auto|off|1|2).
// Uses GetLogicalProcessorInformationEx (RelationProcessorCore, RelationCache) to place CryMT's
// hot threads (Main, RenderThread, D3D12 Stream Thread) on distinct physical cores sharing a
// single LLC (L3, or L2 if no L3 exists), preferring higher EfficiencyClass (P-cores) and avoiding
// physical core 0 when enough cores are available.
// Other threads in the process are restricted to the remaining logical processors (both SMT
// siblings of each pinned core are excluded) via DLL_THREAD_ATTACH and an out-of-lock toolhelp
// sweep when the render and stream threads start.
//
// Core pinning modes (live-switchable via `crymt_gictl corepin 0|1|2`):
//   0: off (all threads receive g_pinProcMask)
//   1: primaryLpMask (1 LP per hot thread) + SetThreadIdealProcessor(primaryLp)
//   2: fullMask (both SMT siblings of the dedicated physical core) + SetThreadIdealProcessor(primaryLp)
// In both modes 1 and 2, other threads are excluded from all SMT siblings of every hot core.
//
// Safety floor against thread starvation:
//   - Requires coreCount >= hotCount + 2 (at least 5 physical cores with D3D12 stream, 4 without),
//     leaving >= 2 physical cores in otherMask for CryPhysics, D3D12 driver threads, audio, and PSO workers.
//   - On hybrid P+E CPUs (minEff < maxEff), also requires at least 1 P-core OR >= 4 E-cores remaining
//     in otherMask (so e.g. 3P+2E with stream=true is automatically disabled).
//
// Note: SetProcessAffinityMask is intentionally NOT called because Windows requires every thread's
// affinity mask to be a subset of the process affinity mask (excluding hot cores from the process
// mask makes SetThreadAffinityMask fail with ERROR_INVALID_PARAMETER / 87).

void CryMTCorePinInit(int mode, bool editor, bool streamWanted);
void CryMTCorePinOnThreadAttach();
void CryMTCorePinConfirmMainThread(DWORD mainTid);
void CryMTCorePinRenderThread();
void CryMTCorePinStreamThread();
void CryMTCorePinSetMode(int mode);
void CryMTCorePinWriteStats(FILE* f);

namespace
{
constexpr int kPinMaxCores = 128;
constexpr int kPinMaxLlcs = 32;
// Default mode for CRYMT_COREPIN=auto (1 = primaryLpMask, 2 = fullMask + IdealProcessor).
// Single-process interleaved A/B/C (4 rounds each): mode 1 beat both 0 and 2 on island, village, and harbor.
constexpr int kPinAutoDefaultMode = 1;

struct PinCoreInfo
{
    KAFFINITY fullMask;
    KAFFINITY primaryLpMask;
    DWORD primaryLpIndex;
    BYTE efficiencyClass;
    bool isCoreZero;
    int llcId;
};

struct PinLlcInfo
{
    KAFFINITY mask;
    DWORD cacheSize;
    int level;
    int coreCount;
    BYTE maxEff;
    int maxEffCores;
    int maxEffNonZeroCores;
    DWORD firstLp;
};

struct PinLayout
{
    int hotCount;
    PinCoreInfo hotCores[3];
    KAFFINITY otherMask;
    int chosenLlc;
    int llcLevel;
    DWORD llcKB;
    int llcCount;
    int otherPhysCores;
    int otherPCores;
    bool isHybrid;
};

std::atomic<bool> g_pinActive{false};
std::atomic<int> g_pinMode{0};
std::atomic<DWORD> g_pinMainTid{0};
std::atomic<DWORD> g_pinRtTid{0};
std::atomic<DWORD> g_pinStreamTid{0};
std::atomic<uint64_t> g_pinAttachedOther{0};
std::atomic<uint64_t> g_pinSweptOther{0};
std::atomic<uint64_t> g_pinFailures{0};
std::atomic<uint64_t> g_pinMainConfirmed{0};
std::atomic<uint64_t> g_pinModeSwitches{0};

bool g_pinTopologyValid = false;
bool g_pinStreamWanted = false;
WORD g_pinGroup = 0;
KAFFINITY g_pinProcMask = 0;
PinLayout g_pinLayout{};
int g_pinCoreCount = 0;
char g_pinStatus[320] = "not initialized";
char g_pinSelfTest[96] = "not run";

std::atomic<bool> g_pinMainApplied{false};
std::atomic<bool> g_pinRtApplied{false};
std::atomic<bool> g_pinStreamApplied{false};
DWORD g_pinMainPrevErr = 0;
DWORD g_pinRtPrevErr = 0;
DWORD g_pinStreamPrevErr = 0;

DWORD PinCountBits(KAFFINITY m)
{
    return static_cast<DWORD>(__builtin_popcountll(static_cast<unsigned long long>(m)));
}

KAFFINITY PinHotMaskFor(int slot, int mode)
{
    if (!g_pinTopologyValid || slot < 0 || slot >= g_pinLayout.hotCount)
        return g_pinProcMask;
    if (mode == 1)
        return g_pinLayout.hotCores[slot].primaryLpMask;
    if (mode == 2)
        return g_pinLayout.hotCores[slot].fullMask;
    return g_pinProcMask;
}

bool PinApplyToThread(HANDLE hThread, KAFFINITY mask, DWORD idealLp, bool setIdeal, DWORD* outErr)
{
    if (!hThread || !mask)
        return false;
    DWORD_PTR prev = SetThreadAffinityMask(hThread, mask);
    if (prev == 0)
    {
        DWORD err = GetLastError();
        if (outErr)
            *outErr = err;
        g_pinFailures.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (setIdeal)
        SetThreadIdealProcessor(hThread, idealLp);
    return true;
}

bool PinIsHotTid(DWORD tid)
{
    return (tid != 0) &&
           (tid == g_pinMainTid.load(std::memory_order_acquire) ||
            tid == g_pinRtTid.load(std::memory_order_acquire) ||
            tid == g_pinStreamTid.load(std::memory_order_acquire));
}

// Pure layout selector so both real topology discovery and synthetic unit tests share the exact same logic.
bool PinSelectLayout(const PinCoreInfo* rawCores, int coreCount, const PinLlcInfo* rawLlcs, int llcCount,
                     int maxCacheLevel, KAFFINITY procMask, KAFFINITY curLpMask, bool streamWanted,
                     PinLayout* out, char* errReason, size_t errCap)
{
    memset(out, 0, sizeof(*out));
    const int hotCount = streamWanted ? 3 : 2;
    if (coreCount < hotCount + 2)
    {
        sprintf_s(errReason, errCap, "%d physical cores in process mask 0x%llx, need >= %d (hot=%d + >=2 other)",
                  coreCount, static_cast<unsigned long long>(procMask), hotCount + 2, hotCount);
        return false;
    }

    PinCoreInfo cores[kPinMaxCores];
    PinLlcInfo llcs[kPinMaxLlcs];
    if (coreCount > kPinMaxCores)
        coreCount = kPinMaxCores;
    memcpy(cores, rawCores, coreCount * sizeof(PinCoreInfo));

    if (llcCount <= 0)
    {
        memset(&llcs[0], 0, sizeof(PinLlcInfo));
        llcs[0].mask = procMask;
        llcs[0].cacheSize = 0;
        llcs[0].level = 0;
        llcs[0].firstLp = static_cast<DWORD>(__builtin_ctzll(static_cast<unsigned long long>(procMask)));
        llcCount = 1;
    }
    else
    {
        if (llcCount > kPinMaxLlcs)
            llcCount = kPinMaxLlcs;
        memcpy(llcs, rawLlcs, llcCount * sizeof(PinLlcInfo));
        for (int l = 0; l < llcCount; l++)
        {
            llcs[l].coreCount = 0;
            llcs[l].maxEff = 0;
            llcs[l].maxEffCores = 0;
            llcs[l].maxEffNonZeroCores = 0;
        }
    }

    BYTE minEff = cores[0].efficiencyClass;
    BYTE maxEffGlobal = cores[0].efficiencyClass;
    for (int i = 0; i < coreCount; i++)
    {
        if (cores[i].efficiencyClass < minEff)
            minEff = cores[i].efficiencyClass;
        if (cores[i].efficiencyClass > maxEffGlobal)
            maxEffGlobal = cores[i].efficiencyClass;
        cores[i].llcId = -1;
        for (int l = 0; l < llcCount; l++)
        {
            if ((llcs[l].mask & cores[i].primaryLpMask) != 0)
            {
                cores[i].llcId = l;
                llcs[l].coreCount++;
                if (cores[i].efficiencyClass > llcs[l].maxEff)
                    llcs[l].maxEff = cores[i].efficiencyClass;
                break;
            }
        }
    }
    const bool isHybrid = (minEff < maxEffGlobal);

    for (int i = 0; i < coreCount; i++)
    {
        const int l = cores[i].llcId;
        if (l >= 0 && cores[i].efficiencyClass == llcs[l].maxEff)
        {
            llcs[l].maxEffCores++;
            if (!cores[i].isCoreZero)
                llcs[l].maxEffNonZeroCores++;
        }
    }

    int chosenLlc = -1;
    if (maxCacheLevel == 3)
    {
        for (int l = 0; l < llcCount; l++)
        {
            if (llcs[l].coreCount < hotCount)
                continue;
            if (chosenLlc < 0)
            {
                chosenLlc = l;
                continue;
            }
            const PinLlcInfo& a = llcs[l];
            const PinLlcInfo& b = llcs[chosenLlc];
            const bool aNonZeroOk = a.maxEffNonZeroCores >= hotCount;
            const bool bNonZeroOk = b.maxEffNonZeroCores >= hotCount;
            const bool aHasCur = (a.mask & curLpMask) != 0;
            const bool bHasCur = (b.mask & curLpMask) != 0;
            bool better = false;
            if (a.maxEff != b.maxEff)
                better = a.maxEff > b.maxEff;
            else if (aNonZeroOk != bNonZeroOk)
                better = aNonZeroOk;
            else if (a.maxEffCores != b.maxEffCores)
                better = a.maxEffCores > b.maxEffCores;
            else if (a.cacheSize != b.cacheSize)
                better = a.cacheSize > b.cacheSize;
            else if (aHasCur != bHasCur)
                better = aHasCur;
            else
                better = a.firstLp < b.firstLp;
            if (better)
                chosenLlc = l;
        }
        if (chosenLlc < 0)
        {
            sprintf_s(errReason, errCap, "no single L3 cache holds %d physical cores in mask 0x%llx",
                      hotCount, static_cast<unsigned long long>(procMask));
            return false;
        }
    }

    PinCoreInfo cands[kPinMaxCores];
    int candCount = 0;
    for (int i = 0; i < coreCount; i++)
    {
        if (chosenLlc < 0 || cores[i].llcId == chosenLlc)
            cands[candCount++] = cores[i];
    }
    if (candCount < hotCount)
    {
        sprintf_s(errReason, errCap, "insufficient candidate cores (%d < %d)", candCount, hotCount);
        return false;
    }

    std::sort(cands, cands + candCount, [](const PinCoreInfo& a, const PinCoreInfo& b) {
        if (a.efficiencyClass != b.efficiencyClass)
            return a.efficiencyClass > b.efficiencyClass;
        if (a.isCoreZero != b.isCoreZero)
            return !a.isCoreZero;
        return a.primaryLpIndex < b.primaryLpIndex;
    });

    KAFFINITY hotFullUnion = 0;
    for (int i = 0; i < hotCount; i++)
        hotFullUnion |= cands[i].fullMask;
    const KAFFINITY otherMask = procMask & ~hotFullUnion;
    if (!otherMask)
    {
        sprintf_s(errReason, errCap, "empty remaining affinity mask for other threads");
        return false;
    }

    int otherPhysCores = 0;
    int otherPCores = 0;
    for (int i = 0; i < coreCount; i++)
    {
        if ((cores[i].fullMask & otherMask) != 0 && (cores[i].fullMask & hotFullUnion) == 0)
        {
            otherPhysCores++;
            if (cores[i].efficiencyClass > minEff)
                otherPCores++;
        }
    }

    if (otherPhysCores < 2)
    {
        sprintf_s(errReason, errCap, "otherMask leaves only %d physical cores (need >= 2)", otherPhysCores);
        return false;
    }
    if (isHybrid && otherPCores < 1 && otherPhysCores < 4)
    {
        sprintf_s(errReason, errCap, "hybrid CPU: otherMask leaves %d E-cores and 0 P-cores (need >=1 P or >=4 E)", otherPhysCores);
        return false;
    }

    out->hotCount = hotCount;
    for (int i = 0; i < hotCount; i++)
        out->hotCores[i] = cands[i];
    out->otherMask = otherMask;
    out->chosenLlc = chosenLlc;
    out->llcLevel = (chosenLlc >= 0) ? llcs[chosenLlc].level : 0;
    out->llcKB = (chosenLlc >= 0) ? (llcs[chosenLlc].cacheSize / 1024u) : 0u;
    out->llcCount = llcCount;
    out->otherPhysCores = otherPhysCores;
    out->otherPCores = otherPCores;
    out->isHybrid = isHybrid;
    return true;
}

PinCoreInfo PinMakeSynthCore(int lp0, int width, BYTE eff, bool core0)
{
    PinCoreInfo c{};
    c.fullMask = ((width >= 2) ? KAFFINITY{3} : KAFFINITY{1}) << lp0;
    c.primaryLpMask = KAFFINITY{1} << lp0;
    c.primaryLpIndex = static_cast<DWORD>(lp0);
    c.efficiencyClass = eff;
    c.isCoreZero = core0;
    c.llcId = -1;
    return c;
}

int PinRunTopologySelfTest()
{
    int passed = 0;
    char err[160];
    PinLayout lay{};

    // 1. 4C/8T + stream=true -> OFF (need >= 5)
    {
        PinCoreInfo cs[4] = {
            PinMakeSynthCore(0, 2, 0, true), PinMakeSynthCore(2, 2, 0, false),
            PinMakeSynthCore(4, 2, 0, false), PinMakeSynthCore(6, 2, 0, false),
        };
        PinLlcInfo l{0xFF, 8u * 1024u * 1024u, 3, 0, 0, 0, 0, 0};
        if (!PinSelectLayout(cs, 4, &l, 1, 3, 0xFF, 1, true, &lay, err, sizeof(err)))
            passed++;
    }
    // 2. 4C/8T + stream=false -> ON (cores 1,2 hot; cores 0,3 in other)
    {
        PinCoreInfo cs[4] = {
            PinMakeSynthCore(0, 2, 0, true), PinMakeSynthCore(2, 2, 0, false),
            PinMakeSynthCore(4, 2, 0, false), PinMakeSynthCore(6, 2, 0, false),
        };
        PinLlcInfo l{0xFF, 8u * 1024u * 1024u, 3, 0, 0, 0, 0, 0};
        if (PinSelectLayout(cs, 4, &l, 1, 3, 0xFF, 1, false, &lay, err, sizeof(err)) &&
            lay.hotCount == 2 && lay.hotCores[0].primaryLpIndex == 2 && lay.hotCores[1].primaryLpIndex == 4 &&
            lay.otherMask == 0xC3 && lay.otherPhysCores == 2)
            passed++;
    }
    // 3. 5C/10T + stream=true -> ON (cores 1,2,3 hot; cores 0,4 in other)
    {
        PinCoreInfo cs[5];
        for (int i = 0; i < 5; i++)
            cs[i] = PinMakeSynthCore(i * 2, 2, 0, i == 0);
        PinLlcInfo l{0x3FF, 12u * 1024u * 1024u, 3, 0, 0, 0, 0, 0};
        if (PinSelectLayout(cs, 5, &l, 1, 3, 0x3FF, 1, true, &lay, err, sizeof(err)) &&
            lay.hotCount == 3 && lay.hotCores[0].primaryLpIndex == 2 && lay.hotCores[2].primaryLpIndex == 6 &&
            lay.otherMask == 0x303 && lay.otherPhysCores == 2)
            passed++;
    }
    // 4. 8C/16T Ryzen 5800X (1 L3) -> ON (LP2, LP4, LP6; other=0xFF03)
    {
        PinCoreInfo cs[8];
        for (int i = 0; i < 8; i++)
            cs[i] = PinMakeSynthCore(i * 2, 2, 0, i == 0);
        PinLlcInfo l{0xFFFF, 32u * 1024u * 1024u, 3, 0, 0, 0, 0, 0};
        if (PinSelectLayout(cs, 8, &l, 1, 3, 0xFFFF, 1, true, &lay, err, sizeof(err)) &&
            lay.hotCores[0].primaryLpIndex == 2 && lay.hotCores[1].primaryLpIndex == 4 &&
            lay.hotCores[2].primaryLpIndex == 6 && lay.otherMask == 0xFF03 && lay.otherPhysCores == 5)
            passed++;
    }
    // 5. 12C/24T 2-CCD Ryzen 5900X (6+6, 2 L3) -> ON, all 3 hot cores share one L3
    {
        PinCoreInfo cs[12];
        for (int i = 0; i < 12; i++)
            cs[i] = PinMakeSynthCore(i * 2, 2, 0, i == 0);
        PinLlcInfo ls[2] = {
            {0x000FFF, 32u * 1024u * 1024u, 3, 0, 0, 0, 0, 0},
            {0xFFF000, 32u * 1024u * 1024u, 3, 0, 0, 0, 0, 12},
        };
        if (PinSelectLayout(cs, 12, ls, 2, 3, 0xFFFFFF, 1, true, &lay, err, sizeof(err)) &&
            lay.chosenLlc == 0 && (lay.hotCores[0].fullMask & 0x000FFF) && (lay.hotCores[2].fullMask & 0x000FFF))
            passed++;
    }
    // 6. 16C/32T Ryzen 7950X3D (2 L3: 96 MB + 32 MB) -> ON, picks 96 MB V-Cache CCD
    {
        PinCoreInfo cs[16];
        for (int i = 0; i < 16; i++)
            cs[i] = PinMakeSynthCore(i * 2, 2, 0, i == 0);
        PinLlcInfo ls[2] = {
            {0x0000FFFFull, 96u * 1024u * 1024u, 3, 0, 0, 0, 0, 0},
            {0xFFFF0000ull, 32u * 1024u * 1024u, 3, 0, 0, 0, 0, 16},
        };
        if (PinSelectLayout(cs, 16, ls, 2, 3, 0xFFFFFFFFull, KAFFINITY{1} << 20, true, &lay, err, sizeof(err)) &&
            lay.chosenLlc == 0 && lay.llcKB == 96u * 1024u)
            passed++;
    }
    // 7. Intel 6P+8E (20 threads) -> ON, picks 3 P-cores avoiding Core 0, keeps 3P+8E in otherMask
    {
        PinCoreInfo cs[14];
        for (int i = 0; i < 6; i++)
            cs[i] = PinMakeSynthCore(i * 2, 2, 1, i == 0);
        for (int i = 0; i < 8; i++)
            cs[6 + i] = PinMakeSynthCore(12 + i, 1, 0, false);
        PinLlcInfo l{(KAFFINITY{1} << 20) - 1, 24u * 1024u * 1024u, 3, 0, 0, 0, 0, 0};
        if (PinSelectLayout(cs, 14, &l, 1, 3, l.mask, 1, true, &lay, err, sizeof(err)) &&
            lay.isHybrid && lay.hotCores[0].efficiencyClass == 1 && lay.hotCores[0].primaryLpIndex == 2 &&
            lay.otherPCores == 3 && lay.otherPhysCores == 11)
            passed++;
    }
    // 8. Intel 2P+2E (4 cores, stream=true) -> OFF
    {
        PinCoreInfo cs[4] = {
            PinMakeSynthCore(0, 2, 1, true), PinMakeSynthCore(2, 2, 1, false),
            PinMakeSynthCore(4, 1, 0, false), PinMakeSynthCore(5, 1, 0, false),
        };
        PinLlcInfo l{0x3F, 12u * 1024u * 1024u, 3, 0, 0, 0, 0, 0};
        if (!PinSelectLayout(cs, 4, &l, 1, 3, 0x3F, 1, true, &lay, err, sizeof(err)))
            passed++;
    }
    // 9. Intel 3P+2E (5 cores, stream=true) -> OFF (only 2 E-cores left), 3P+4E -> ON (4 E-cores left)
    {
        PinCoreInfo cs5[5] = {
            PinMakeSynthCore(0, 2, 1, true), PinMakeSynthCore(2, 2, 1, false), PinMakeSynthCore(4, 2, 1, false),
            PinMakeSynthCore(6, 1, 0, false), PinMakeSynthCore(7, 1, 0, false),
        };
        PinLlcInfo l5{0xFF, 16u * 1024u * 1024u, 3, 0, 0, 0, 0, 0};
        PinCoreInfo cs7[7] = {
            PinMakeSynthCore(0, 2, 1, true), PinMakeSynthCore(2, 2, 1, false), PinMakeSynthCore(4, 2, 1, false),
            PinMakeSynthCore(6, 1, 0, false), PinMakeSynthCore(7, 1, 0, false),
            PinMakeSynthCore(8, 1, 0, false), PinMakeSynthCore(9, 1, 0, false),
        };
        PinLlcInfo l7{0x3FF, 16u * 1024u * 1024u, 3, 0, 0, 0, 0, 0};
        if (!PinSelectLayout(cs5, 5, &l5, 1, 3, 0xFF, 1, true, &lay, err, sizeof(err)) &&
            PinSelectLayout(cs7, 7, &l7, 1, 3, 0x3FF, 1, true, &lay, err, sizeof(err)) &&
            lay.otherPCores == 0 && lay.otherPhysCores == 4)
            passed++;
    }
    return passed;
}

void PinSweepAllThreads(int mode)
{
    if (!g_pinTopologyValid)
        return;
    const DWORD selfPid = GetCurrentProcessId();
    const DWORD mainTid = g_pinMainTid.load(std::memory_order_acquire);
    const DWORD rtTid = g_pinRtTid.load(std::memory_order_acquire);
    const DWORD stTid = g_pinStreamTid.load(std::memory_order_acquire);

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
    {
        g_pinFailures.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te))
    {
        do
        {
            if (te.dwSize < offsetof(THREADENTRY32, th32OwnerProcessID) + sizeof(te.th32OwnerProcessID))
                continue;
            if (te.th32OwnerProcessID != selfPid)
                continue;
            const DWORD tid = te.th32ThreadID;
            HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, tid);
            if (!h)
                continue;
            if (mode == 0)
            {
                if (SetThreadAffinityMask(h, g_pinProcMask) != 0)
                    g_pinSweptOther.fetch_add(1, std::memory_order_relaxed);
            }
            else if (tid == mainTid)
            {
                const bool ok = PinApplyToThread(h, PinHotMaskFor(0, mode), g_pinLayout.hotCores[0].primaryLpIndex, true, &g_pinMainPrevErr);
                g_pinMainApplied.store(ok, std::memory_order_release);
            }
            else if (tid == rtTid)
            {
                const bool ok = PinApplyToThread(h, PinHotMaskFor(1, mode), g_pinLayout.hotCores[1].primaryLpIndex, true, &g_pinRtPrevErr);
                g_pinRtApplied.store(ok, std::memory_order_release);
            }
            else if (stTid != 0 && tid == stTid && g_pinLayout.hotCount >= 3)
            {
                const bool ok = PinApplyToThread(h, PinHotMaskFor(2, mode), g_pinLayout.hotCores[2].primaryLpIndex, true, &g_pinStreamPrevErr);
                g_pinStreamApplied.store(ok, std::memory_order_release);
            }
            else if (!PinIsHotTid(tid))
            {
                if (SetThreadAffinityMask(h, g_pinLayout.otherMask) != 0)
                    g_pinSweptOther.fetch_add(1, std::memory_order_relaxed);
            }
            CloseHandle(h);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

void PinSweepExistingOtherThreads()
{
    const int mode = g_pinMode.load(std::memory_order_acquire);
    if (!g_pinActive.load(std::memory_order_acquire) || !g_pinTopologyValid || mode == 0)
        return;
    const DWORD selfPid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
    {
        g_pinFailures.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te))
    {
        do
        {
            if (te.dwSize < offsetof(THREADENTRY32, th32OwnerProcessID) + sizeof(te.th32OwnerProcessID))
                continue;
            if (te.th32OwnerProcessID != selfPid || PinIsHotTid(te.th32ThreadID))
                continue;
            HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (!h)
                continue;
            if (!PinIsHotTid(te.th32ThreadID))
            {
                if (SetThreadAffinityMask(h, g_pinLayout.otherMask) != 0)
                    g_pinSweptOther.fetch_add(1, std::memory_order_relaxed);
            }
            CloseHandle(h);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

bool PinQueryRelation(LOGICAL_PROCESSOR_RELATIONSHIP rel, uint8_t* stackBuf, DWORD stackCap, uint8_t** outBuf, DWORD* outLen, bool* outHeap)
{
    DWORD needed = stackCap;
    if (GetLogicalProcessorInformationEx(rel, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(stackBuf), &needed))
    {
        *outBuf = stackBuf;
        *outLen = needed;
        *outHeap = false;
        return true;
    }
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || needed == 0 || needed > 4u * 1024u * 1024u)
        return false;
    uint8_t* heap = static_cast<uint8_t*>(HeapAlloc(GetProcessHeap(), 0, needed));
    if (!heap)
        return false;
    if (!GetLogicalProcessorInformationEx(rel, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(heap), &needed))
    {
        HeapFree(GetProcessHeap(), 0, heap);
        return false;
    }
    *outBuf = heap;
    *outLen = needed;
    *outHeap = true;
    return true;
}

void PinFormatStatus(int mode)
{
    if (!g_pinTopologyValid)
        return;
    const char* mname = mode == 0 ? "off" : (mode == 1 ? "lp" : "full");
    if (g_pinLayout.hotCount >= 3)
    {
        sprintf_s(g_pinStatus, "mode=%d(%s) cores=%d L%d=%uKB(%d) main=0x%llx(id%lu) rt=0x%llx(id%lu) stream=0x%llx(id%lu) other=0x%llx(%dC/%luLP)",
                  mode, mname, g_pinCoreCount, g_pinLayout.llcLevel, g_pinLayout.llcKB, g_pinLayout.llcCount,
                  static_cast<unsigned long long>(PinHotMaskFor(0, mode)), static_cast<unsigned long>(g_pinLayout.hotCores[0].primaryLpIndex),
                  static_cast<unsigned long long>(PinHotMaskFor(1, mode)), static_cast<unsigned long>(g_pinLayout.hotCores[1].primaryLpIndex),
                  static_cast<unsigned long long>(PinHotMaskFor(2, mode)), static_cast<unsigned long>(g_pinLayout.hotCores[2].primaryLpIndex),
                  static_cast<unsigned long long>(g_pinLayout.otherMask), g_pinLayout.otherPhysCores,
                  static_cast<unsigned long>(PinCountBits(g_pinLayout.otherMask)));
    }
    else
    {
        sprintf_s(g_pinStatus, "mode=%d(%s) cores=%d L%d=%uKB(%d) main=0x%llx(id%lu) rt=0x%llx(id%lu) other=0x%llx(%dC/%luLP)",
                  mode, mname, g_pinCoreCount, g_pinLayout.llcLevel, g_pinLayout.llcKB, g_pinLayout.llcCount,
                  static_cast<unsigned long long>(PinHotMaskFor(0, mode)), static_cast<unsigned long>(g_pinLayout.hotCores[0].primaryLpIndex),
                  static_cast<unsigned long long>(PinHotMaskFor(1, mode)), static_cast<unsigned long>(g_pinLayout.hotCores[1].primaryLpIndex),
                  static_cast<unsigned long long>(g_pinLayout.otherMask), g_pinLayout.otherPhysCores,
                  static_cast<unsigned long>(PinCountBits(g_pinLayout.otherMask)));
    }
}

void PinLogOff(const char* reason)
{
    g_pinActive.store(false, std::memory_order_release);
    g_pinMode.store(0, std::memory_order_release);
    sprintf_s(g_pinStatus, "off (%s)", reason);
    char line[360];
    sprintf_s(line, "core pin: %s", g_pinStatus);
    SetupLog(line);
}
} // namespace

void CryMTCorePinInit(int mode, bool editor, bool streamWanted)
{
    g_pinStreamWanted = streamWanted;
    const int stPass = PinRunTopologySelfTest();
    sprintf_s(g_pinSelfTest, "%s (%d/9)", stPass == 9 ? "PASS" : "FAIL", stPass);
    {
        char line[128];
        sprintf_s(line, "core pin topology self-test: %s", g_pinSelfTest);
        SetupLog(line);
    }

    int wantMode = kPinAutoDefaultMode;
    wchar_t val[32] = {};
    const DWORD n = GetEnvironmentVariableW(L"CRYMT_COREPIN", val, 32);
    if (n > 0)
    {
        if (_wcsicmp(val, L"off") == 0 || wcscmp(val, L"0") == 0)
            wantMode = 0;
        else if (_wcsicmp(val, L"lp") == 0 || wcscmp(val, L"1") == 0)
            wantMode = 1;
        else if (_wcsicmp(val, L"full") == 0 || wcscmp(val, L"2") == 0)
            wantMode = 2;
        else if (_wcsicmp(val, L"auto") == 0 || _wcsicmp(val, L"on") == 0)
            wantMode = kPinAutoDefaultMode;
        else
        {
            PinLogOff("unknown CRYMT_COREPIN value");
            return;
        }
    }
    if (mode != 2)
    {
        PinLogOff("render thread disabled");
        return;
    }
    if (editor)
    {
        PinLogOff("editor mode");
        return;
    }

    DWORD_PTR procMask = 0, sysMask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) || procMask == 0)
    {
        PinLogOff("process affinity query failed");
        return;
    }
    g_pinProcMask = static_cast<KAFFINITY>(procMask);

    PROCESSOR_NUMBER pn{};
    GetCurrentProcessorNumberEx(&pn);
    g_pinGroup = pn.Group;

    // 1. Enumerate physical cores intersecting the process affinity mask.
    PinCoreInfo cores[kPinMaxCores] = {};
    int coreCount = 0;

    uint8_t coreStack[16384];
    uint8_t* coreBuf = nullptr;
    DWORD coreLen = 0;
    bool coreHeap = false;
    if (!PinQueryRelation(RelationProcessorCore, coreStack, sizeof(coreStack), &coreBuf, &coreLen, &coreHeap))
    {
        PinLogOff("GetLogicalProcessorInformationEx(Core) failed");
        return;
    }

    for (DWORD off = 0; off + sizeof(LOGICAL_PROCESSOR_RELATIONSHIP) + sizeof(DWORD) <= coreLen;)
    {
        const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(coreBuf + off);
        if (info->Size == 0 || off + info->Size > coreLen)
            break;
        if (info->Relationship == RelationProcessorCore)
        {
            const auto& pr = info->Processor;
            for (WORD g = 0; g < pr.GroupCount; g++)
            {
                if (pr.GroupMask[g].Group != g_pinGroup)
                    continue;
                const KAFFINITY avail = pr.GroupMask[g].Mask & g_pinProcMask;
                if (!avail)
                    continue;
                if (coreCount < kPinMaxCores)
                {
                    const KAFFINITY primaryMask = avail & (~avail + 1);
                    PinCoreInfo& c = cores[coreCount++];
                    c.fullMask = avail;
                    c.primaryLpMask = primaryMask;
                    c.primaryLpIndex = static_cast<DWORD>(__builtin_ctzll(static_cast<unsigned long long>(primaryMask)));
                    c.efficiencyClass = pr.EfficiencyClass;
                    c.isCoreZero = (g_pinGroup == 0) && ((pr.GroupMask[g].Mask & 1u) != 0);
                    c.llcId = -1;
                }
            }
        }
        off += info->Size;
    }
    if (coreHeap)
        HeapFree(GetProcessHeap(), 0, coreBuf);
    g_pinCoreCount = coreCount;

    // 2. Enumerate LLC domains (prefer L3, fall back to L2).
    PinLlcInfo llcs[kPinMaxLlcs] = {};
    int llcCount = 0;
    int maxCacheLevel = 0;

    uint8_t cacheStack[16384];
    uint8_t* cacheBuf = nullptr;
    DWORD cacheLen = 0;
    bool cacheHeap = false;
    if (PinQueryRelation(RelationCache, cacheStack, sizeof(cacheStack), &cacheBuf, &cacheLen, &cacheHeap))
    {
        for (DWORD off = 0; off + sizeof(LOGICAL_PROCESSOR_RELATIONSHIP) + sizeof(DWORD) <= cacheLen;)
        {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(cacheBuf + off);
            if (info->Size == 0 || off + info->Size > cacheLen)
                break;
            if (info->Relationship == RelationCache)
            {
                const auto& ca = info->Cache;
                if ((ca.Type == CacheUnified || ca.Type == CacheData) && ca.Level >= 2 && ca.Level <= 3 &&
                    ca.GroupMask.Group == g_pinGroup && (ca.GroupMask.Mask & g_pinProcMask) != 0)
                {
                    if (ca.Level > maxCacheLevel)
                        maxCacheLevel = ca.Level;
                }
            }
            off += info->Size;
        }
        if (maxCacheLevel >= 2)
        {
            for (DWORD off = 0; off + sizeof(LOGICAL_PROCESSOR_RELATIONSHIP) + sizeof(DWORD) <= cacheLen;)
            {
                const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(cacheBuf + off);
                if (info->Size == 0 || off + info->Size > cacheLen)
                    break;
                if (info->Relationship == RelationCache)
                {
                    const auto& ca = info->Cache;
                    if ((ca.Type == CacheUnified || ca.Type == CacheData) && ca.Level == maxCacheLevel &&
                        ca.GroupMask.Group == g_pinGroup)
                    {
                        const KAFFINITY avail = ca.GroupMask.Mask & g_pinProcMask;
                        if (avail != 0 && llcCount < kPinMaxLlcs)
                        {
                            PinLlcInfo& l = llcs[llcCount++];
                            l.mask = avail;
                            l.cacheSize = ca.CacheSize;
                            l.level = ca.Level;
                            l.firstLp = static_cast<DWORD>(__builtin_ctzll(static_cast<unsigned long long>(avail)));
                        }
                    }
                }
                off += info->Size;
            }
        }
        if (cacheHeap)
            HeapFree(GetProcessHeap(), 0, cacheBuf);
    }

    const KAFFINITY curLpMask = (pn.Number < 64) ? (KAFFINITY{1} << pn.Number) : KAFFINITY{0};
    char errReason[160] = {};
    if (!PinSelectLayout(cores, coreCount, llcs, llcCount, maxCacheLevel, g_pinProcMask, curLpMask, streamWanted,
                         &g_pinLayout, errReason, sizeof(errReason)))
    {
        g_pinTopologyValid = false;
        PinLogOff(errReason);
        return;
    }

    // Topology stays cached even when initial wantMode == 0 so live `crymt_gictl corepin 0|1|2` works in both directions.
    g_pinTopologyValid = true;
    g_pinMainTid.store(GetCurrentThreadId(), std::memory_order_release);
    g_pinMode.store(wantMode, std::memory_order_release);
    g_pinActive.store(wantMode != 0, std::memory_order_release);

    if (wantMode != 0)
    {
        const bool ok = PinApplyToThread(GetCurrentThread(), PinHotMaskFor(0, wantMode),
                                         g_pinLayout.hotCores[0].primaryLpIndex, true, &g_pinMainPrevErr);
        g_pinMainApplied.store(ok, std::memory_order_release);
    }
    PinFormatStatus(wantMode);
    char line[360];
    sprintf_s(line, "core pin: %s", g_pinStatus);
    SetupLog(line);
}

void CryMTCorePinOnThreadAttach()
{
    if (!g_pinActive.load(std::memory_order_acquire) || !g_pinTopologyValid || !g_pinLayout.otherMask)
        return;
    const DWORD tid = GetCurrentThreadId();
    if (PinIsHotTid(tid))
        return;
    if (SetThreadAffinityMask(GetCurrentThread(), g_pinLayout.otherMask) != 0)
        g_pinAttachedOther.fetch_add(1, std::memory_order_relaxed);
}

void CryMTCorePinConfirmMainThread(DWORD mainTid)
{
    if (!g_pinTopologyValid)
        return;
    const DWORD prevTid = g_pinMainTid.exchange(mainTid, std::memory_order_acq_rel);
    const int mode = g_pinMode.load(std::memory_order_acquire);
    if (mode != 0 && (prevTid != mainTid || !g_pinMainApplied.load(std::memory_order_acquire)))
    {
        const bool ok = PinApplyToThread(GetCurrentThread(), PinHotMaskFor(0, mode),
                                         g_pinLayout.hotCores[0].primaryLpIndex, true, &g_pinMainPrevErr);
        g_pinMainApplied.store(ok, std::memory_order_release);
        g_pinMainConfirmed.fetch_add(1, std::memory_order_relaxed);
    }
}

void CryMTCorePinRenderThread()
{
    g_pinRtTid.store(GetCurrentThreadId(), std::memory_order_release);
    const int mode = g_pinMode.load(std::memory_order_acquire);
    if (!g_pinTopologyValid || mode == 0)
        return;
    const bool ok = PinApplyToThread(GetCurrentThread(), PinHotMaskFor(1, mode),
                                     g_pinLayout.hotCores[1].primaryLpIndex, true, &g_pinRtPrevErr);
    g_pinRtApplied.store(ok, std::memory_order_release);
    PinSweepExistingOtherThreads();
}

void CryMTCorePinStreamThread()
{
    g_pinStreamTid.store(GetCurrentThreadId(), std::memory_order_release);
    const int mode = g_pinMode.load(std::memory_order_acquire);
    if (!g_pinTopologyValid || mode == 0 || g_pinLayout.hotCount < 3)
        return;
    const bool ok = PinApplyToThread(GetCurrentThread(), PinHotMaskFor(2, mode),
                                     g_pinLayout.hotCores[2].primaryLpIndex, true, &g_pinStreamPrevErr);
    g_pinStreamApplied.store(ok, std::memory_order_release);
    PinSweepExistingOtherThreads();
}

void CryMTCorePinSetMode(int mode)
{
    if (mode < 0)
        mode = 0;
    if (mode > 2)
        mode = 2;
    if (!g_pinTopologyValid)
    {
        FocusLog("core pin: live switch to %d ignored (topology invalid or disabled at start)", mode);
        return;
    }
    g_pinMode.store(mode, std::memory_order_release);
    g_pinActive.store(mode != 0, std::memory_order_release);
    PinSweepAllThreads(mode);
    PinFormatStatus(mode);
    g_pinModeSwitches.fetch_add(1, std::memory_order_relaxed);
    FocusLog("core pin: live switch -> %s", g_pinStatus);
}

void CryMTCorePinWriteStats(FILE* f)
{
    if (!f)
        return;
    fprintf(f, "corePin: %s | selftest=%s | mainTid=%lu(ok=%d,err=%lu) rtTid=%lu(ok=%d,err=%lu) streamTid=%lu(ok=%d,err=%lu) | "
               "attachedOther=%llu sweptOther=%llu failures=%llu reconfirmedMain=%llu switches=%llu\n",
            g_pinStatus, g_pinSelfTest,
            static_cast<unsigned long>(g_pinMainTid.load()), g_pinMainApplied.load() ? 1 : 0, static_cast<unsigned long>(g_pinMainPrevErr),
            static_cast<unsigned long>(g_pinRtTid.load()), g_pinRtApplied.load() ? 1 : 0, static_cast<unsigned long>(g_pinRtPrevErr),
            static_cast<unsigned long>(g_pinStreamTid.load()), g_pinStreamApplied.load() ? 1 : 0, static_cast<unsigned long>(g_pinStreamPrevErr),
            static_cast<unsigned long long>(g_pinAttachedOther.load()),
            static_cast<unsigned long long>(g_pinSweptOther.load()),
            static_cast<unsigned long long>(g_pinFailures.load()),
            static_cast<unsigned long long>(g_pinMainConfirmed.load()),
            static_cast<unsigned long long>(g_pinModeSwitches.load()));
}
