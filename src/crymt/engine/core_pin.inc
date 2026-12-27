// CryMT engine layer: thread placement / physical core pinning (CRYMT_COREPIN=auto|off).
// Uses GetLogicalProcessorInformationEx (RelationProcessorCore, RelationCache) to place CryMT's
// hot threads (Main, RenderThread, D3D12 Stream Thread) on distinct physical cores sharing a
// single LLC (L3, or L2 if no L3 exists), preferring higher EfficiencyClass (P-cores) and avoiding
// physical core 0 when enough cores are available.
// Other threads in the process are restricted to the remaining logical processors (both SMT
// siblings of each pinned core are excluded) via DLL_THREAD_ATTACH and an out-of-loader-lock
// toolhelp sweep when the render and stream threads start.
// Note: SetProcessAffinityMask is intentionally NOT called because Windows requires every thread's
// affinity mask to be a subset of the process affinity mask (excluding hot cores from the process
// mask makes SetThreadAffinityMask fail with ERROR_INVALID_PARAMETER / 87).

void CryMTCorePinInit(int mode, bool editor, bool streamWanted);
void CryMTCorePinOnThreadAttach();
void CryMTCorePinConfirmMainThread(DWORD mainTid);
void CryMTCorePinRenderThread();
void CryMTCorePinStreamThread();
void CryMTCorePinWriteStats(FILE* f);

namespace
{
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

std::atomic<bool> g_pinActive{false};
std::atomic<DWORD> g_pinMainTid{0};
std::atomic<DWORD> g_pinRtTid{0};
std::atomic<DWORD> g_pinStreamTid{0};
std::atomic<uint64_t> g_pinAttachedOther{0};
std::atomic<uint64_t> g_pinSweptOther{0};
std::atomic<uint64_t> g_pinFailures{0};
std::atomic<uint64_t> g_pinMainConfirmed{0};

bool g_pinEnabled = false;
bool g_pinStreamWanted = false;
WORD g_pinGroup = 0;
KAFFINITY g_pinProcMask = 0;
KAFFINITY g_pinMainMask = 0;
KAFFINITY g_pinRtMask = 0;
KAFFINITY g_pinStreamMask = 0;
KAFFINITY g_pinOtherMask = 0;
DWORD g_pinMainLp = 0;
DWORD g_pinRtLp = 0;
DWORD g_pinStreamLp = 0;
char g_pinStatus[256] = "not initialized";

std::atomic<bool> g_pinMainApplied{false};
std::atomic<bool> g_pinRtApplied{false};
std::atomic<bool> g_pinStreamApplied{false};
DWORD g_pinMainPrevErr = 0;
DWORD g_pinRtPrevErr = 0;
DWORD g_pinStreamPrevErr = 0;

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

void PinSweepExistingOtherThreads()
{
    if (!g_pinActive.load(std::memory_order_acquire) || !g_pinOtherMask)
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
            if (te.th32OwnerProcessID != selfPid)
                continue;
            if (PinIsHotTid(te.th32ThreadID))
                continue;
            HANDLE h = OpenThread(THREAD_SET_LIMITED_INFORMATION | THREAD_SET_INFORMATION, FALSE, te.th32ThreadID);
            if (!h)
                continue;
            // Re-check after OpenThread in case this thread just registered as a hot thread.
            if (!PinIsHotTid(te.th32ThreadID))
            {
                if (SetThreadAffinityMask(h, g_pinOtherMask) != 0)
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

DWORD PinCountBits(KAFFINITY m)
{
    return static_cast<DWORD>(__builtin_popcountll(static_cast<unsigned long long>(m)));
}

void PinLogOff(const char* reason)
{
    g_pinEnabled = false;
    g_pinActive.store(false, std::memory_order_release);
    sprintf_s(g_pinStatus, "off (%s)", reason);
    char line[300];
    sprintf_s(line, "core pin: %s", g_pinStatus);
    SetupLog(line);
}
} // namespace

void CryMTCorePinInit(int mode, bool editor, bool streamWanted)
{
    g_pinStreamWanted = streamWanted;
    wchar_t val[32] = {};
    const DWORD n = GetEnvironmentVariableW(L"CRYMT_COREPIN", val, 32);
    if (n > 0 && (_wcsicmp(val, L"off") == 0 || wcscmp(val, L"0") == 0))
    {
        PinLogOff("CRYMT_COREPIN=off");
        return;
    }
    if (n > 0 && _wcsicmp(val, L"auto") != 0 && _wcsicmp(val, L"on") != 0 && wcscmp(val, L"1") != 0)
    {
        PinLogOff("unknown CRYMT_COREPIN value");
        return;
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
    constexpr int kMaxCores = 128;
    PinCoreInfo cores[kMaxCores] = {};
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
                if (coreCount < kMaxCores)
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

    if (coreCount < 4)
    {
        char reason[128];
        sprintf_s(reason, "%d physical cores in process mask 0x%llx, need >= 4", coreCount, static_cast<unsigned long long>(g_pinProcMask));
        PinLogOff(reason);
        return;
    }

    // 2. Enumerate LLC (prefer L3, fall back to L2 if no L3 exists).
    constexpr int kMaxLlcs = 32;
    PinLlcInfo llcs[kMaxLlcs] = {};
    int llcCount = 0;
    int maxCacheLevel = 0;

    uint8_t cacheStack[16384];
    uint8_t* cacheBuf = nullptr;
    DWORD cacheLen = 0;
    bool cacheHeap = false;
    if (PinQueryRelation(RelationCache, cacheStack, sizeof(cacheStack), &cacheBuf, &cacheLen, &cacheHeap))
    {
        // Pass 1: find highest cache level (3 preferred, else 2) present in this group & process mask.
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
        // Pass 2: collect LLC domains of maxCacheLevel.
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
                        if (avail != 0 && llcCount < kMaxLlcs)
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

    if (llcCount == 0)
    {
        llcs[0].mask = g_pinProcMask;
        llcs[0].cacheSize = 0;
        llcs[0].level = 0;
        llcs[0].firstLp = static_cast<DWORD>(__builtin_ctzll(static_cast<unsigned long long>(g_pinProcMask)));
        llcCount = 1;
    }

    // Assign cores to LLC domains and compute per-domain metrics.
    for (int i = 0; i < coreCount; i++)
    {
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

    const int hotCount = streamWanted ? 3 : 2;
    const KAFFINITY curLpMask = (pn.Number < 64) ? (KAFFINITY{1} << pn.Number) : KAFFINITY{0};

    // 3. Choose the best LLC domain holding >= hotCount physical cores.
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
            char reason[128];
            sprintf_s(reason, "no single L3 cache holds %d physical cores in mask 0x%llx", hotCount, static_cast<unsigned long long>(g_pinProcMask));
            PinLogOff(reason);
            return;
        }
    }

    // 4. Gather candidate cores and sort by: P-core > E-core, non-zero core > core 0, lower LP index.
    PinCoreInfo cands[kMaxCores];
    int candCount = 0;
    for (int i = 0; i < coreCount; i++)
    {
        if (chosenLlc < 0 || cores[i].llcId == chosenLlc)
            cands[candCount++] = cores[i];
    }
    if (candCount < hotCount)
    {
        PinLogOff("insufficient candidate cores");
        return;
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
    const KAFFINITY otherMask = g_pinProcMask & ~hotFullUnion;
    if (!otherMask)
    {
        PinLogOff("empty remaining affinity mask for other threads");
        return;
    }

    g_pinMainMask = cands[0].primaryLpMask;
    g_pinMainLp = cands[0].primaryLpIndex;
    g_pinRtMask = cands[1].primaryLpMask;
    g_pinRtLp = cands[1].primaryLpIndex;
    if (streamWanted)
    {
        g_pinStreamMask = cands[2].primaryLpMask;
        g_pinStreamLp = cands[2].primaryLpIndex;
    }
    else
    {
        g_pinStreamMask = 0;
        g_pinStreamLp = 0;
    }
    g_pinOtherMask = otherMask;
    g_pinEnabled = true;

    const DWORD mainTid = GetCurrentThreadId();
    g_pinMainTid.store(mainTid, std::memory_order_release);
    g_pinActive.store(true, std::memory_order_release);

    const bool ok = PinApplyToThread(GetCurrentThread(), g_pinMainMask, g_pinMainLp, true, &g_pinMainPrevErr);
    g_pinMainApplied.store(ok, std::memory_order_release);

    const DWORD llcKB = (chosenLlc >= 0) ? (llcs[chosenLlc].cacheSize / 1024u) : 0u;
    const int llcLvl = (chosenLlc >= 0) ? llcs[chosenLlc].level : 0;
    if (streamWanted)
    {
        sprintf_s(g_pinStatus, "auto cores=%d L%d=%uKB(%d) main=LP%lu(0x%llx) rt=LP%lu(0x%llx) stream=LP%lu(0x%llx) other=0x%llx(%luLP)",
                  coreCount, llcLvl, llcKB, llcCount,
                  static_cast<unsigned long>(g_pinMainLp), static_cast<unsigned long long>(cands[0].fullMask),
                  static_cast<unsigned long>(g_pinRtLp), static_cast<unsigned long long>(cands[1].fullMask),
                  static_cast<unsigned long>(g_pinStreamLp), static_cast<unsigned long long>(cands[2].fullMask),
                  static_cast<unsigned long long>(g_pinOtherMask), static_cast<unsigned long>(PinCountBits(g_pinOtherMask)));
    }
    else
    {
        sprintf_s(g_pinStatus, "auto cores=%d L%d=%uKB(%d) main=LP%lu(0x%llx) rt=LP%lu(0x%llx) other=0x%llx(%luLP)",
                  coreCount, llcLvl, llcKB, llcCount,
                  static_cast<unsigned long>(g_pinMainLp), static_cast<unsigned long long>(cands[0].fullMask),
                  static_cast<unsigned long>(g_pinRtLp), static_cast<unsigned long long>(cands[1].fullMask),
                  static_cast<unsigned long long>(g_pinOtherMask), static_cast<unsigned long>(PinCountBits(g_pinOtherMask)));
    }
    char line[300];
    sprintf_s(line, "core pin: %s", g_pinStatus);
    SetupLog(line);
}

void CryMTCorePinOnThreadAttach()
{
    if (!g_pinActive.load(std::memory_order_acquire) || !g_pinOtherMask)
        return;
    const DWORD tid = GetCurrentThreadId();
    if (PinIsHotTid(tid))
        return;
    if (SetThreadAffinityMask(GetCurrentThread(), g_pinOtherMask) != 0)
        g_pinAttachedOther.fetch_add(1, std::memory_order_relaxed);
}

void CryMTCorePinConfirmMainThread(DWORD mainTid)
{
    if (!g_pinActive.load(std::memory_order_acquire))
        return;
    const DWORD prevTid = g_pinMainTid.exchange(mainTid, std::memory_order_acq_rel);
    if (prevTid != mainTid || !g_pinMainApplied.load(std::memory_order_acquire))
    {
        const bool ok = PinApplyToThread(GetCurrentThread(), g_pinMainMask, g_pinMainLp, true, &g_pinMainPrevErr);
        g_pinMainApplied.store(ok, std::memory_order_release);
        g_pinMainConfirmed.fetch_add(1, std::memory_order_relaxed);
    }
}

void CryMTCorePinRenderThread()
{
    if (!g_pinActive.load(std::memory_order_acquire) || !g_pinRtMask)
        return;
    g_pinRtTid.store(GetCurrentThreadId(), std::memory_order_release);
    const bool ok = PinApplyToThread(GetCurrentThread(), g_pinRtMask, g_pinRtLp, true, &g_pinRtPrevErr);
    g_pinRtApplied.store(ok, std::memory_order_release);
    PinSweepExistingOtherThreads();
}

void CryMTCorePinStreamThread()
{
    if (!g_pinActive.load(std::memory_order_acquire) || !g_pinStreamMask)
        return;
    g_pinStreamTid.store(GetCurrentThreadId(), std::memory_order_release);
    const bool ok = PinApplyToThread(GetCurrentThread(), g_pinStreamMask, g_pinStreamLp, true, &g_pinStreamPrevErr);
    g_pinStreamApplied.store(ok, std::memory_order_release);
    PinSweepExistingOtherThreads();
}

void CryMTCorePinWriteStats(FILE* f)
{
    if (!f)
        return;
    fprintf(f, "corePin: %s | mainTid=%lu(ok=%d,err=%lu) rtTid=%lu(ok=%d,err=%lu) streamTid=%lu(ok=%d,err=%lu) | "
               "attachedOther=%llu sweptOther=%llu failures=%llu reconfirmedMain=%llu\n",
            g_pinStatus,
            static_cast<unsigned long>(g_pinMainTid.load()), g_pinMainApplied.load() ? 1 : 0, static_cast<unsigned long>(g_pinMainPrevErr),
            static_cast<unsigned long>(g_pinRtTid.load()), g_pinRtApplied.load() ? 1 : 0, static_cast<unsigned long>(g_pinRtPrevErr),
            static_cast<unsigned long>(g_pinStreamTid.load()), g_pinStreamApplied.load() ? 1 : 0, static_cast<unsigned long>(g_pinStreamPrevErr),
            static_cast<unsigned long long>(g_pinAttachedOther.load()),
            static_cast<unsigned long long>(g_pinSweptOther.load()),
            static_cast<unsigned long long>(g_pinFailures.load()),
            static_cast<unsigned long long>(g_pinMainConfirmed.load()));
}
