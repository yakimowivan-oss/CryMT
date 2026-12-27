// CryMT engine layer: O(1) hash-table replacement for MergeParticleObject (0x38103600 in 6156, 0x38103850 in Wars 6729)
// called from EF_AddParticlesToScene (0x38104840 / 0x38104A90).
// Clean-room reverse engineering of shipped CryRenderD3D10.dll:
//   - If obj == nullptr: return nullptr.
//   - Pass 1 (pointer identity): if obj is already in rd->m_MergedObjs (rd+0x14210), return obj immediately
//     (no free-list push, no append to m_MergedObjs).
//   - Pass 2 (11-field equality, first match j in 0..count-1 wins):
//       u16 +0xCE, u16 +0xD0, u32 +0x8C, u32 +0xC0,
//       f32 +0xC4 (ucomiss ZF==1, no JP check),
//       u32 +0x10 masked by 0xC020u, u16 +0x0E,
//       f32 +0x44, +0x48, +0x4C, +0x50 (ucomiss ZF==1, no JP check).
//     On match: push obj into rd->m_FreedObjs (rd+0x141B8) via 0x381A5D60 (Wars 0x38021380), return data[j].
//   - On miss: append obj to rd->m_MergedObjs (rd+0x14210), return obj.
// Float edge cases:
//   - +0.0f (0x00000000) and -0.0f (0x80000000) both yield ZF==1 in ucomiss -> normalized to 0.
//   - Any NaN yields ZF==1 in ucomiss against ANY float when JP is not tested -> exact linear fallback whenever
//     the input object or any already-indexed object in the current pass contains a NaN in one of the 5 float fields.
// Controls:
//   - CRYMT_PARTICLE_MERGE=1 (default: hash table) | 0 (original linear function, timed for profiling / A/B).
//   - CRYMT_PARTICLE_VERIFY=1 (runs both hash decision and original function on every call and asserts exact match).

void CryMTParticleMergeInit();
bool CryMTInstallParticleMergePatch();
void CryMTParticleMergeResetStats();
void CryMTParticleMergeWriteStats(FILE* f, double frames, double rtFlushMs, double frameAvgMs);
void CryMTParticleNoteAddCall(int64_t ticks);

namespace
{
using MergeParticleFn = uint8_t*(__fastcall*)(uint8_t* rd, uint8_t* obj);
using TArrayAddPtrFn = void(__fastcall*)(void* tarray, void* elem);

bool g_partMergeOn = true;
bool g_partVerifyOn = false;
bool g_partPatchInstalled = false;
SRWLOCK g_partMergeLock = SRWLOCK_INIT;

std::atomic<uint64_t> g_partCalls{0};
std::atomic<uint64_t> g_partPtrHits{0};
std::atomic<uint64_t> g_partFieldMerges{0};
std::atomic<uint64_t> g_partUniqueAdded{0};
std::atomic<uint64_t> g_partNanFallbacks{0};
std::atomic<uint32_t> g_partPeakMerged{0};
std::atomic<uint64_t> g_partMergeTsc{0};
std::atomic<uint64_t> g_partAddRtCalls{0};
std::atomic<int64_t> g_partAddRtTicks{0};
std::atomic<uint64_t> g_partVerifyCalls{0};
std::atomic<uint64_t> g_partVerifyMismatches{0};
uint64_t g_partTscStart = 0;
int64_t g_partQpcStart = 0;

struct ParticleKey
{
    uint64_t w0; // u16[+0xCE] | u16[+0xD0]<<16 | u16[+0x0E]<<32 | (u32[+0x10]&0xC020u)<<48
    uint64_t w1; // u32[+0x8C] | u32[+0xC0]<<32
    uint64_t w2; // norm(f32[+0xC4]) | norm(f32[+0x44])<<32
    uint64_t w3; // norm(f32[+0x48]) | norm(f32[+0x4C])<<32
    uint32_t w4; // norm(f32[+0x50])
    bool hasNan;
};

inline bool PartIsNanBits(uint32_t b)
{
    return (b & 0x7FFFFFFFu) > 0x7F800000u;
}

inline uint32_t PartNormFloatBits(uint32_t b)
{
    return ((b & 0x7FFFFFFFu) == 0u) ? 0u : b;
}

inline uint32_t PartReadU32(const uint8_t* p, size_t off)
{
    uint32_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

inline uint16_t PartReadU16(const uint8_t* p, size_t off)
{
    uint16_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

inline bool PartUcomissZf1(uint32_t a, uint32_t b)
{
    return PartIsNanBits(a) || PartIsNanBits(b) || PartNormFloatBits(a) == PartNormFloatBits(b);
}

inline ParticleKey PartExtractKey(const uint8_t* obj)
{
    const uint16_t f_ce = PartReadU16(obj, 0xCE);
    const uint16_t f_d0 = PartReadU16(obj, 0xD0);
    const uint16_t f_0e = PartReadU16(obj, 0x0E);
    const uint32_t f_10 = PartReadU32(obj, 0x10) & 0xC020u;
    const uint32_t f_8c = PartReadU32(obj, 0x8C);
    const uint32_t f_c0 = PartReadU32(obj, 0xC0);
    const uint32_t r_c4 = PartReadU32(obj, 0xC4);
    const uint32_t r_44 = PartReadU32(obj, 0x44);
    const uint32_t r_48 = PartReadU32(obj, 0x48);
    const uint32_t r_4c = PartReadU32(obj, 0x4C);
    const uint32_t r_50 = PartReadU32(obj, 0x50);

    ParticleKey k;
    k.w0 = static_cast<uint64_t>(f_ce) |
           (static_cast<uint64_t>(f_d0) << 16) |
           (static_cast<uint64_t>(f_0e) << 32) |
           (static_cast<uint64_t>(f_10) << 48);
    k.w1 = static_cast<uint64_t>(f_8c) |
           (static_cast<uint64_t>(f_c0) << 32);
    k.w2 = static_cast<uint64_t>(PartNormFloatBits(r_c4)) |
           (static_cast<uint64_t>(PartNormFloatBits(r_44)) << 32);
    k.w3 = static_cast<uint64_t>(PartNormFloatBits(r_48)) |
           (static_cast<uint64_t>(PartNormFloatBits(r_4c)) << 32);
    k.w4 = PartNormFloatBits(r_50);
    k.hasNan = PartIsNanBits(r_c4) || PartIsNanBits(r_44) || PartIsNanBits(r_48) ||
               PartIsNanBits(r_4c) || PartIsNanBits(r_50);
    return k;
}

inline uint64_t PartMix64(uint64_t x)
{
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return x;
}

inline uint64_t PartHashKey(const ParticleKey& k)
{
    uint64_t h = PartMix64(k.w0 ^ 0x9E3779B97F4A7C15ull);
    h = PartMix64(h ^ k.w1);
    h = PartMix64(h ^ k.w2);
    h = PartMix64(h ^ k.w3);
    h = PartMix64(h ^ static_cast<uint64_t>(k.w4));
    return h;
}

inline uint64_t PartHashPtr(const uint8_t* p)
{
    return PartMix64(reinterpret_cast<uintptr_t>(p));
}

inline bool PartObjectsMatchExact(const uint8_t* cand, const uint8_t* obj)
{
    if (PartReadU16(cand, 0xCE) != PartReadU16(obj, 0xCE))
        return false;
    if (PartReadU16(cand, 0xD0) != PartReadU16(obj, 0xD0))
        return false;
    if (PartReadU32(cand, 0x8C) != PartReadU32(obj, 0x8C))
        return false;
    if (PartReadU32(cand, 0xC0) != PartReadU32(obj, 0xC0))
        return false;
    if (!PartUcomissZf1(PartReadU32(obj, 0xC4), PartReadU32(cand, 0xC4)))
        return false;
    if (((PartReadU32(cand, 0x10) ^ PartReadU32(obj, 0x10)) & 0xC020u) != 0u)
        return false;
    if (PartReadU16(cand, 0x0E) != PartReadU16(obj, 0x0E))
        return false;
    if (!PartUcomissZf1(PartReadU32(obj, 0x44), PartReadU32(cand, 0x44)))
        return false;
    if (!PartUcomissZf1(PartReadU32(obj, 0x48), PartReadU32(cand, 0x48)))
        return false;
    if (!PartUcomissZf1(PartReadU32(obj, 0x4C), PartReadU32(cand, 0x4C)))
        return false;
    if (!PartUcomissZf1(PartReadU32(obj, 0x50), PartReadU32(cand, 0x50)))
        return false;
    return true;
}

struct PartPtrSlot
{
    uint32_t gen;
    uint32_t pad;
    uint8_t* ptr;
};

struct alignas(64) PartKeySlot
{
    uint64_t w0;
    uint64_t w1;
    uint64_t w2;
    uint64_t w3;
    uint32_t w4;
    uint32_t gen;
    uint8_t* firstObj;
    uint64_t hash;
};
static_assert(sizeof(PartKeySlot) == 64, "PartKeySlot must fit in one 64-byte cache line");

struct ParticleMergeTable
{
    uint8_t* lastRd = nullptr;
    uint8_t* firstPtr = nullptr;
    uint32_t indexedCount = 0;
    uint32_t gen = 1;
    bool hasNan = false;

    PartPtrSlot* ptrSlots = nullptr;
    uint32_t ptrCap = 0;
    uint32_t ptrUsed = 0;

    PartKeySlot* keySlots = nullptr;
    uint32_t keyCap = 0;
    uint32_t keyUsed = 0;

    void EnsureInit()
    {
        if (!ptrSlots)
        {
            ptrCap = 8192;
            ptrSlots = static_cast<PartPtrSlot*>(VirtualAlloc(nullptr, ptrCap * sizeof(PartPtrSlot), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        }
        if (!keySlots)
        {
            keyCap = 8192;
            keySlots = static_cast<PartKeySlot*>(VirtualAlloc(nullptr, keyCap * sizeof(PartKeySlot), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        }
    }

    void GrowPtr()
    {
        const uint32_t newCap = ptrCap * 2;
        auto* n = static_cast<PartPtrSlot*>(VirtualAlloc(nullptr, newCap * sizeof(PartPtrSlot), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!n)
            return;
        const uint32_t mask = newCap - 1;
        for (uint32_t i = 0; i < ptrCap; i++)
        {
            if (ptrSlots[i].gen != gen)
                continue;
            uint32_t idx = static_cast<uint32_t>(PartHashPtr(ptrSlots[i].ptr)) & mask;
            while (n[idx].gen == gen)
                idx = (idx + 1) & mask;
            n[idx] = ptrSlots[i];
        }
        VirtualFree(ptrSlots, 0, MEM_RELEASE);
        ptrSlots = n;
        ptrCap = newCap;
    }

    void GrowKey()
    {
        const uint32_t newCap = keyCap * 2;
        auto* n = static_cast<PartKeySlot*>(VirtualAlloc(nullptr, newCap * sizeof(PartKeySlot), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!n)
            return;
        const uint32_t mask = newCap - 1;
        for (uint32_t i = 0; i < keyCap; i++)
        {
            if (keySlots[i].gen != gen)
                continue;
            uint32_t idx = static_cast<uint32_t>(keySlots[i].hash) & mask;
            while (n[idx].gen == gen)
                idx = (idx + 1) & mask;
            n[idx] = keySlots[i];
        }
        VirtualFree(keySlots, 0, MEM_RELEASE);
        keySlots = n;
        keyCap = newCap;
    }

    void Reset(uint8_t* rd)
    {
        EnsureInit();
        gen++;
        if (gen == 0)
        {
            gen = 1;
            if (ptrSlots)
                memset(ptrSlots, 0, ptrCap * sizeof(PartPtrSlot));
            if (keySlots)
                memset(keySlots, 0, keyCap * sizeof(PartKeySlot));
        }
        lastRd = rd;
        firstPtr = nullptr;
        indexedCount = 0;
        ptrUsed = 0;
        keyUsed = 0;
        hasNan = false;
    }

    bool FindPtr(const uint8_t* obj) const
    {
        if (!ptrSlots || ptrUsed == 0)
            return false;
        const uint32_t mask = ptrCap - 1;
        uint32_t idx = static_cast<uint32_t>(PartHashPtr(obj)) & mask;
        while (ptrSlots[idx].gen == gen)
        {
            if (ptrSlots[idx].ptr == obj)
                return true;
            idx = (idx + 1) & mask;
        }
        return false;
    }

    void InsertPtr(uint8_t* obj)
    {
        if (!ptrSlots)
            return;
        if ((ptrUsed + 1u) * 2u > ptrCap)
            GrowPtr();
        const uint32_t mask = ptrCap - 1;
        uint32_t idx = static_cast<uint32_t>(PartHashPtr(obj)) & mask;
        while (ptrSlots[idx].gen == gen)
        {
            if (ptrSlots[idx].ptr == obj)
                return;
            idx = (idx + 1) & mask;
        }
        ptrSlots[idx].gen = gen;
        ptrSlots[idx].ptr = obj;
        ptrUsed++;
    }

    uint8_t* FindKey(const ParticleKey& k, uint64_t h) const
    {
        if (!keySlots || keyUsed == 0)
            return nullptr;
        const uint32_t mask = keyCap - 1;
        uint32_t idx = static_cast<uint32_t>(h) & mask;
        while (keySlots[idx].gen == gen)
        {
            const PartKeySlot& s = keySlots[idx];
            if (s.hash == h && s.w0 == k.w0 && s.w1 == k.w1 && s.w2 == k.w2 && s.w3 == k.w3 && s.w4 == k.w4)
                return s.firstObj;
            idx = (idx + 1) & mask;
        }
        return nullptr;
    }

    // Preserves "first match wins": never overwrites an existing entry with the same key.
    void InsertKeyFirst(const ParticleKey& k, uint64_t h, uint8_t* obj)
    {
        if (!keySlots || k.hasNan)
            return;
        if ((keyUsed + 1u) * 2u > keyCap)
            GrowKey();
        const uint32_t mask = keyCap - 1;
        uint32_t idx = static_cast<uint32_t>(h) & mask;
        while (keySlots[idx].gen == gen)
        {
            const PartKeySlot& s = keySlots[idx];
            if (s.hash == h && s.w0 == k.w0 && s.w1 == k.w1 && s.w2 == k.w2 && s.w3 == k.w3 && s.w4 == k.w4)
                return;
            idx = (idx + 1) & mask;
        }
        PartKeySlot& s = keySlots[idx];
        s.w0 = k.w0;
        s.w1 = k.w1;
        s.w2 = k.w2;
        s.w3 = k.w3;
        s.w4 = k.w4;
        s.gen = gen;
        s.firstObj = obj;
        s.hash = h;
        keyUsed++;
    }

    void Sync(uint8_t* rd, uint8_t* const* data, uint32_t count)
    {
        if (count == 0 || rd != lastRd || count < indexedCount || (indexedCount > 0 && (!data || data[0] != firstPtr)))
            Reset(rd);
        if (indexedCount < count && data)
        {
            if (indexedCount == 0)
                firstPtr = data[0];
            for (uint32_t i = indexedCount; i < count; i++)
            {
                uint8_t* e = data[i];
                if (!e)
                    continue;
                InsertPtr(e);
                const ParticleKey ek = PartExtractKey(e);
                if (ek.hasNan)
                    hasNan = true;
                else
                    InsertKeyFirst(ek, PartHashKey(ek), e);
            }
            indexedCount = count;
        }
    }
};

ParticleMergeTable g_partTable;

inline void PartTArrayPush(uint8_t* tarray, uint8_t* elem)
{
    uint32_t cnt = 0, cap = 0;
    memcpy(&cnt, tarray + 8, 4);
    memcpy(&cap, tarray + 0xC, 4);
    if (cnt < cap)
    {
        uint8_t** data = nullptr;
        memcpy(&data, tarray, sizeof(data));
        data[cnt] = elem;
        cnt++;
        memcpy(tarray + 8, &cnt, 4);
    }
    else
    {
        reinterpret_cast<TArrayAddPtrFn>(kTArrayAddPtrFn)(tarray, elem);
    }
}

inline void PartUpdatePeak(uint32_t v)
{
    uint32_t cur = g_partPeakMerged.load(std::memory_order_relaxed);
    while (v > cur && !g_partPeakMerged.compare_exchange_weak(cur, v, std::memory_order_relaxed))
    {
    }
}

uint8_t* __fastcall MergeParticleObjectHook(uint8_t* rd, uint8_t* obj)
{
    if (!obj)
        return nullptr;

    const uint64_t t0 = __rdtsc();
    g_partCalls.fetch_add(1, std::memory_order_relaxed);

    if (!g_partMergeOn && !g_partVerifyOn)
    {
        uint8_t* ret = reinterpret_cast<MergeParticleFn>(kMergeParticleObjFn)(rd, obj);
        const uint32_t cnt = PartReadU32(rd, kRdMergedParticleObjects + 8);
        PartUpdatePeak(cnt);
        g_partMergeTsc.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
        return ret;
    }

    AcquireSRWLockExclusive(&g_partMergeLock);
    uint8_t* const* data = nullptr;
    memcpy(&data, rd + kRdMergedParticleObjects, sizeof(data));
    const uint32_t count = PartReadU32(rd, kRdMergedParticleObjects + 8);
    g_partTable.Sync(rd, data, count);

    uint8_t* decisionRet = obj;
    bool expectAddMerged = false;
    bool expectAddFreed = false;
    ParticleKey objKey{};
    uint64_t objHash = 0;
    bool haveKey = false;
    bool usedNanFallback = false;

    if (g_partTable.FindPtr(obj))
    {
        g_partPtrHits.fetch_add(1, std::memory_order_relaxed);
        decisionRet = obj;
    }
    else
    {
        objKey = PartExtractKey(obj);
        haveKey = true;
        uint8_t* match = nullptr;
        if (g_partTable.hasNan || objKey.hasNan)
        {
            usedNanFallback = true;
            g_partNanFallbacks.fetch_add(1, std::memory_order_relaxed);
            for (uint32_t j = 0; j < count; j++)
            {
                if (PartObjectsMatchExact(data[j], obj))
                {
                    match = data[j];
                    break;
                }
            }
        }
        else
        {
            objHash = PartHashKey(objKey);
            match = g_partTable.FindKey(objKey, objHash);
        }

        if (match)
        {
            g_partFieldMerges.fetch_add(1, std::memory_order_relaxed);
            expectAddFreed = true;
            decisionRet = match;
        }
        else
        {
            g_partUniqueAdded.fetch_add(1, std::memory_order_relaxed);
            expectAddMerged = true;
            decisionRet = obj;
        }
    }

    if (g_partVerifyOn)
    {
        const uint32_t oldMerged = count;
        const uint32_t oldFreed = PartReadU32(rd, kRdFreedObjects + 8);
        uint8_t* origRet = reinterpret_cast<MergeParticleFn>(kMergeParticleObjFn)(rd, obj);
        uint8_t* const* newMergedData = nullptr;
        uint8_t* const* newFreedData = nullptr;
        memcpy(&newMergedData, rd + kRdMergedParticleObjects, sizeof(newMergedData));
        memcpy(&newFreedData, rd + kRdFreedObjects, sizeof(newFreedData));
        const uint32_t newMerged = PartReadU32(rd, kRdMergedParticleObjects + 8);
        const uint32_t newFreed = PartReadU32(rd, kRdFreedObjects + 8);

        const bool retOk = (decisionRet == origRet);
        const bool mergedCntOk = (newMerged == oldMerged + (expectAddMerged ? 1u : 0u));
        const bool mergedElemOk = (!expectAddMerged || (newMergedData && newMergedData[oldMerged] == obj));
        const bool freedCntOk = (newFreed == oldFreed + (expectAddFreed ? 1u : 0u));
        const bool freedElemOk = (!expectAddFreed || (newFreedData && newFreedData[oldFreed] == obj));

        g_partVerifyCalls.fetch_add(1, std::memory_order_relaxed);
        if (!(retOk && mergedCntOk && mergedElemOk && freedCntOk && freedElemOk))
        {
            const uint64_t mm = g_partVerifyMismatches.fetch_add(1, std::memory_order_relaxed) + 1;
            if (mm <= 8)
            {
                char msg[256];
                sprintf_s(msg, "particle verify mismatch #%llu: cnt=%u->%u(exp+%d) freed=%u->%u(exp+%d) ret=%p/%p nan=%d ok=%d%d%d%d%d",
                          static_cast<unsigned long long>(mm),
                          oldMerged, newMerged, expectAddMerged ? 1 : 0,
                          oldFreed, newFreed, expectAddFreed ? 1 : 0,
                          decisionRet, origRet, usedNanFallback ? 1 : 0,
                          retOk ? 1 : 0, mergedCntOk ? 1 : 0, mergedElemOk ? 1 : 0, freedCntOk ? 1 : 0, freedElemOk ? 1 : 0);
                SetupLog(msg);
                FocusLog("%s", msg);
            }
        }
        g_partTable.Sync(rd, newMergedData, newMerged);
        PartUpdatePeak(newMerged);
        ReleaseSRWLockExclusive(&g_partMergeLock);
        g_partMergeTsc.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
        return origRet;
    }

    if (expectAddFreed)
    {
        PartTArrayPush(rd + kRdFreedObjects, obj);
        PartUpdatePeak(count);
    }
    else if (expectAddMerged)
    {
        PartTArrayPush(rd + kRdMergedParticleObjects, obj);
        uint8_t* const* newData = nullptr;
        memcpy(&newData, rd + kRdMergedParticleObjects, sizeof(newData));
        if (count == 0 && newData)
            g_partTable.firstPtr = newData[0];
        g_partTable.InsertPtr(obj);
        if (haveKey)
        {
            if (objKey.hasNan)
                g_partTable.hasNan = true;
            else
                g_partTable.InsertKeyFirst(objKey, objHash, obj);
        }
        g_partTable.indexedCount = count + 1;
        PartUpdatePeak(count + 1);
    }
    else
    {
        PartUpdatePeak(count);
    }

    ReleaseSRWLockExclusive(&g_partMergeLock);
    g_partMergeTsc.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
    return decisionRet;
}
} // namespace

void CryMTParticleMergeInit()
{
    wchar_t v[16] = {};
    if (GetEnvironmentVariableW(L"CRYMT_PARTICLE_MERGE", v, 16) && wcscmp(v, L"0") == 0)
        g_partMergeOn = false;
    else
        g_partMergeOn = true;
    g_partVerifyOn = GetEnvironmentVariableW(L"CRYMT_PARTICLE_VERIFY", v, 16) && wcscmp(v, L"0") != 0;
    g_partTscStart = __rdtsc();
    g_partQpcStart = Now();
}

bool CryMTInstallParticleMergePatch()
{
    g_partPatchInstalled = RedirectCall(kAddParticlesMergeCall, kMergeParticleObjFn, reinterpret_cast<const void*>(&MergeParticleObjectHook));
    char line[160];
    sprintf_s(line, "particle merge patch: %s (mode=%s, verify=%d)",
              g_partPatchInstalled ? "installed" : "site mismatch, not patched",
              g_partMergeOn ? "hash" : "orig_timed",
              g_partVerifyOn ? 1 : 0);
    SetupLog(line);
    return g_partPatchInstalled;
}

void CryMTParticleMergeResetStats()
{
    g_partCalls.store(0, std::memory_order_relaxed);
    g_partPtrHits.store(0, std::memory_order_relaxed);
    g_partFieldMerges.store(0, std::memory_order_relaxed);
    g_partUniqueAdded.store(0, std::memory_order_relaxed);
    g_partNanFallbacks.store(0, std::memory_order_relaxed);
    g_partPeakMerged.store(0, std::memory_order_relaxed);
    g_partMergeTsc.store(0, std::memory_order_relaxed);
    g_partAddRtCalls.store(0, std::memory_order_relaxed);
    g_partAddRtTicks.store(0, std::memory_order_relaxed);
    g_partVerifyCalls.store(0, std::memory_order_relaxed);
    g_partVerifyMismatches.store(0, std::memory_order_relaxed);
    g_partTscStart = __rdtsc();
    g_partQpcStart = Now();
}

void CryMTParticleNoteAddCall(int64_t ticks)
{
    g_partAddRtCalls.fetch_add(1, std::memory_order_relaxed);
    g_partAddRtTicks.fetch_add(ticks, std::memory_order_relaxed);
}

void CryMTParticleMergeWriteStats(FILE* f, double frames, double rtFlushMs, double frameAvgMs)
{
    if (!f)
        return;
    const uint64_t tscNow = __rdtsc();
    const int64_t qpcNow = Now();
    const double wallMs = (qpcNow - g_partQpcStart) * g_qpcToMs;
    const double tscDelta = static_cast<double>(tscNow - g_partTscStart);
    const double tscToMs = (wallMs > 1.0 && tscDelta > 1e6) ? (wallMs / tscDelta) : 0.0;

    const uint64_t calls = g_partCalls.load();
    const double mergeMs = g_partMergeTsc.load() * tscToMs;
    const double mergeMsPerFrame = frames > 0 ? mergeMs / frames : 0.0;
    const double addMs = g_partAddRtTicks.load() * g_qpcToMs;
    const double addMsPerFrame = frames > 0 ? addMs / frames : 0.0;
    const double pctFlush = rtFlushMs > 0.001 ? (mergeMsPerFrame * 100.0 / rtFlushMs) : 0.0;
    const double pctFrame = frameAvgMs > 0.001 ? (mergeMsPerFrame * 100.0 / frameAvgMs) : 0.0;
    const double addPctFlush = rtFlushMs > 0.001 ? (addMsPerFrame * 100.0 / rtFlushMs) : 0.0;

    fprintf(f, "particleMerge: mode=%s installed=%d verify=%d calls=%llu avg/f=%.1f peakN=%u "
               "ptrHits=%llu fieldMerges=%llu unique=%llu nanFb=%llu | "
               "merge=%.3f ms/f (%.2f%% rtFlush, %.2f%% frame) addParticles=%.3f ms/f (%.2f%% rtFlush, %llu calls) | "
               "verifyCalls=%llu verifyMismatches=%llu\n",
            g_partMergeOn ? "hash" : "orig",
            g_partPatchInstalled ? 1 : 0,
            g_partVerifyOn ? 1 : 0,
            static_cast<unsigned long long>(calls),
            frames > 0 ? static_cast<double>(calls) / frames : 0.0,
            g_partPeakMerged.load(),
            static_cast<unsigned long long>(g_partPtrHits.load()),
            static_cast<unsigned long long>(g_partFieldMerges.load()),
            static_cast<unsigned long long>(g_partUniqueAdded.load()),
            static_cast<unsigned long long>(g_partNanFallbacks.load()),
            mergeMsPerFrame, pctFlush, pctFrame,
            addMsPerFrame, addPctFlush,
            static_cast<unsigned long long>(g_partAddRtCalls.load()),
            static_cast<unsigned long long>(g_partVerifyCalls.load()),
            static_cast<unsigned long long>(g_partVerifyMismatches.load()));
}
