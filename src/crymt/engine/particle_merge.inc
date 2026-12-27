// CryMT engine layer: O(1) hash-table replacement for MergeParticleObject (0x38103600 in 6156, 0x38103850 in Wars 6729)
// called from EF_AddParticlesToScene (0x38104840 / 0x38104A90).
//
// Exhaustive PE xref check (all sections .text/.rdata/.data):
//   - Crysis 6156:     0x38103600 has ONLY one code xref: 0x38104861 (call inside EF_AddParticlesToScene).
//                      (.rdata hits 0x3829F340/0x3829F378 are chained UNWIND_INFO entries [0x103600, 0x10364A].)
//   - Crysis Wars 6729: 0x38103850 has ONLY one code xref: 0x38104AB1 (call inside EF_AddParticlesToScene).
//                      (.rdata hits 0x382A1488/0x382A14C0 are chained UNWIND_INFO entries [0x103850, 0x10389A].)
//   - kFrameIdOffset = 0x291E8 (CD3D9Renderer::GetFrameID(false), slot 128) is identical in both 6156 and Wars 6729.
//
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
//   - When MXCSR.DAZ (0x0040) is set, denormals ((b & 0x7F800000u) == 0u) behave as 0.0f in hardware ucomiss ->
//     normalized to 0; switching DAZ triggers a clean table reset and reindex.
//   - Any NaN yields ZF==1 in ucomiss against ANY float when JP is not tested -> exact linear fallback whenever
//     the input object or any already-indexed object in the current pass contains a NaN in one of the 5 float fields.
// OOM safety:
//   - EnsureInit/GrowPtr/GrowKey/InsertPtr/InsertKeyFirst/Sync all return bool and bail out BEFORE probing if
//     capacity cannot grow (prevents infinite loops on VirtualAlloc failure or capacity overflow).
//   - When OOM occurs, falls back cleanly to original kMergeParticleObjFn(rd, obj).
// Frame/recursion boundary safety:
//   - Tracks rd->m_nFrameID (+0x291E8) so a new frame always resets the table even if count == 1 and data[0] == firstPtr.
//   - Nested recursions (water/cubemap/scope) within the same frame keep the same +0x291E8 and never clear m_MergedObjs.
// Controls:
//   - CRYMT_PARTICLE_MERGE=0 (default: original function) | 1 (O(1) hash table).
//   - CRYMT_PARTICLE_VERIFY=1 (runs both hash decision and original function on every call and asserts exact match).

void CryMTParticleMergeInit();
void CryMTParticleMergeSetMode(int mode);
bool CryMTInstallParticleMergePatch();
void CryMTParticleMergeResetStats();
void CryMTParticleMergeWriteStats(FILE* f, double frames, double rtFlushMs, double frameAvgMs);
void CryMTParticleNoteAddCall(int64_t ticks);

namespace
{
using MergeParticleFn = uint8_t*(__fastcall*)(uint8_t* rd, uint8_t* obj);
using TArrayAddPtrFn = void(__fastcall*)(void* tarray, void* elem);

std::atomic<bool> g_partMergeOn{false};
bool g_partVerifyOn = false;
bool g_partPatchInstalled = false;
SRWLOCK g_partMergeLock = SRWLOCK_INIT;

std::atomic<uint64_t> g_partCalls{0};
std::atomic<uint64_t> g_partPtrHits{0};
std::atomic<uint64_t> g_partFieldMerges{0};
std::atomic<uint64_t> g_partUniqueAdded{0};
std::atomic<uint64_t> g_partNanFallbacks{0};
std::atomic<uint64_t> g_partOomFallbacks{0};
std::atomic<uint64_t> g_partDazResets{0};
std::atomic<uint64_t> g_partFrameResets{0};
std::atomic<uint32_t> g_partPeakMerged{0};
std::atomic<uint64_t> g_partMergeTsc{0};
std::atomic<uint64_t> g_partAddRtCalls{0};
std::atomic<int64_t> g_partAddRtTicks{0};
std::atomic<uint64_t> g_partVerifyCalls{0};
std::atomic<uint64_t> g_partVerifyMismatches{0};
uint64_t g_partTscStart = 0;
int64_t g_partQpcStart = 0;
char g_partSelfTest[96] = "not run";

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

inline uint32_t PartNormFloatBits(uint32_t b, bool daz)
{
    if (daz)
        return ((b & 0x7F800000u) == 0u) ? 0u : b;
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

inline bool PartUcomissZf1(uint32_t a, uint32_t b, bool daz)
{
    return PartIsNanBits(a) || PartIsNanBits(b) || PartNormFloatBits(a, daz) == PartNormFloatBits(b, daz);
}

inline ParticleKey PartExtractKey(const uint8_t* obj, bool daz)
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
    k.w2 = static_cast<uint64_t>(PartNormFloatBits(r_c4, daz)) |
           (static_cast<uint64_t>(PartNormFloatBits(r_44, daz)) << 32);
    k.w3 = static_cast<uint64_t>(PartNormFloatBits(r_48, daz)) |
           (static_cast<uint64_t>(PartNormFloatBits(r_4c, daz)) << 32);
    k.w4 = PartNormFloatBits(r_50, daz);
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

inline bool PartObjectsMatchExact(const uint8_t* cand, const uint8_t* obj, bool daz)
{
    if (PartReadU16(cand, 0xCE) != PartReadU16(obj, 0xCE))
        return false;
    if (PartReadU16(cand, 0xD0) != PartReadU16(obj, 0xD0))
        return false;
    if (PartReadU32(cand, 0x8C) != PartReadU32(obj, 0x8C))
        return false;
    if (PartReadU32(cand, 0xC0) != PartReadU32(obj, 0xC0))
        return false;
    if (!PartUcomissZf1(PartReadU32(obj, 0xC4), PartReadU32(cand, 0xC4), daz))
        return false;
    if (((PartReadU32(cand, 0x10) ^ PartReadU32(obj, 0x10)) & 0xC020u) != 0u)
        return false;
    if (PartReadU16(cand, 0x0E) != PartReadU16(obj, 0x0E))
        return false;
    if (!PartUcomissZf1(PartReadU32(obj, 0x44), PartReadU32(cand, 0x44), daz))
        return false;
    if (!PartUcomissZf1(PartReadU32(obj, 0x48), PartReadU32(cand, 0x48), daz))
        return false;
    if (!PartUcomissZf1(PartReadU32(obj, 0x4C), PartReadU32(cand, 0x4C), daz))
        return false;
    if (!PartUcomissZf1(PartReadU32(obj, 0x50), PartReadU32(cand, 0x50), daz))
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
    uint32_t lastFrameId = 0xFFFFFFFFu;
    uint32_t indexedCount = 0;
    uint32_t gen = 1;
    bool hasNan = false;
    bool lastDaz = false;
    bool oomPoisoned = false;
    bool simulateGrowFail = false;

    PartPtrSlot* ptrSlots = nullptr;
    uint32_t ptrCap = 0;
    uint32_t ptrUsed = 0;

    PartKeySlot* keySlots = nullptr;
    uint32_t keyCap = 0;
    uint32_t keyUsed = 0;

    bool EnsureInit()
    {
        if (!ptrSlots)
        {
            const uint32_t cap = 8192;
            auto* mem = static_cast<PartPtrSlot*>(VirtualAlloc(nullptr, cap * sizeof(PartPtrSlot), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!mem)
                return false;
            ptrSlots = mem;
            ptrCap = cap;
        }
        if (!keySlots)
        {
            const uint32_t cap = 8192;
            auto* mem = static_cast<PartKeySlot*>(VirtualAlloc(nullptr, cap * sizeof(PartKeySlot), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!mem)
                return false;
            keySlots = mem;
            keyCap = cap;
        }
        return true;
    }

    bool GrowPtr()
    {
        if (simulateGrowFail || ptrCap == 0 || ptrCap >= (1u << 24))
            return false;
        const uint32_t newCap = ptrCap * 2u;
        auto* n = static_cast<PartPtrSlot*>(VirtualAlloc(nullptr, static_cast<size_t>(newCap) * sizeof(PartPtrSlot), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!n)
            return false;
        const uint32_t mask = newCap - 1u;
        for (uint32_t i = 0; i < ptrCap; i++)
        {
            if (ptrSlots[i].gen != gen)
                continue;
            uint32_t idx = static_cast<uint32_t>(PartHashPtr(ptrSlots[i].ptr)) & mask;
            while (n[idx].gen == gen)
                idx = (idx + 1u) & mask;
            n[idx] = ptrSlots[i];
        }
        VirtualFree(ptrSlots, 0, MEM_RELEASE);
        ptrSlots = n;
        ptrCap = newCap;
        return true;
    }

    bool GrowKey()
    {
        if (simulateGrowFail || keyCap == 0 || keyCap >= (1u << 23))
            return false;
        const uint32_t newCap = keyCap * 2u;
        auto* n = static_cast<PartKeySlot*>(VirtualAlloc(nullptr, static_cast<size_t>(newCap) * sizeof(PartKeySlot), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!n)
            return false;
        const uint32_t mask = newCap - 1u;
        for (uint32_t i = 0; i < keyCap; i++)
        {
            if (keySlots[i].gen != gen)
                continue;
            uint32_t idx = static_cast<uint32_t>(keySlots[i].hash) & mask;
            while (n[idx].gen == gen)
                idx = (idx + 1u) & mask;
            n[idx] = keySlots[i];
        }
        VirtualFree(keySlots, 0, MEM_RELEASE);
        keySlots = n;
        keyCap = newCap;
        return true;
    }

    bool Reset(uint8_t* rd, uint32_t frameId, bool daz)
    {
        if (!EnsureInit())
        {
            oomPoisoned = true;
            return false;
        }
        gen++;
        if (gen == 0)
        {
            gen = 1;
            memset(ptrSlots, 0, static_cast<size_t>(ptrCap) * sizeof(PartPtrSlot));
            memset(keySlots, 0, static_cast<size_t>(keyCap) * sizeof(PartKeySlot));
        }
        lastRd = rd;
        firstPtr = nullptr;
        lastFrameId = frameId;
        lastDaz = daz;
        indexedCount = 0;
        ptrUsed = 0;
        keyUsed = 0;
        hasNan = false;
        oomPoisoned = false;
        return true;
    }

    bool FindPtr(const uint8_t* obj) const
    {
        if (!ptrSlots || ptrUsed == 0)
            return false;
        const uint32_t mask = ptrCap - 1u;
        uint32_t idx = static_cast<uint32_t>(PartHashPtr(obj)) & mask;
        for (uint32_t probe = 0; probe < ptrCap && ptrSlots[idx].gen == gen; probe++)
        {
            if (ptrSlots[idx].ptr == obj)
                return true;
            idx = (idx + 1u) & mask;
        }
        return false;
    }

    bool InsertPtr(uint8_t* obj)
    {
        if (!ptrSlots)
            return false;
        if (simulateGrowFail || (ptrUsed + 1u) * 2u > ptrCap)
        {
            if (!GrowPtr())
                return false;
        }
        const uint32_t mask = ptrCap - 1u;
        uint32_t idx = static_cast<uint32_t>(PartHashPtr(obj)) & mask;
        for (uint32_t probe = 0; probe < ptrCap && ptrSlots[idx].gen == gen; probe++)
        {
            if (ptrSlots[idx].ptr == obj)
                return true;
            idx = (idx + 1u) & mask;
        }
        if (ptrSlots[idx].gen == gen)
            return false;
        ptrSlots[idx].gen = gen;
        ptrSlots[idx].ptr = obj;
        ptrUsed++;
        return true;
    }

    uint8_t* FindKey(const ParticleKey& k, uint64_t h) const
    {
        if (!keySlots || keyUsed == 0)
            return nullptr;
        const uint32_t mask = keyCap - 1u;
        uint32_t idx = static_cast<uint32_t>(h) & mask;
        for (uint32_t probe = 0; probe < keyCap && keySlots[idx].gen == gen; probe++)
        {
            const PartKeySlot& s = keySlots[idx];
            if (s.hash == h && s.w0 == k.w0 && s.w1 == k.w1 && s.w2 == k.w2 && s.w3 == k.w3 && s.w4 == k.w4)
                return s.firstObj;
            idx = (idx + 1u) & mask;
        }
        return nullptr;
    }

    // Preserves "first match wins": never overwrites an existing entry with the same key.
    bool InsertKeyFirst(const ParticleKey& k, uint64_t h, uint8_t* obj)
    {
        if (k.hasNan)
            return true;
        if (!keySlots)
            return false;
        if (simulateGrowFail || (keyUsed + 1u) * 2u > keyCap)
        {
            if (!GrowKey())
                return false;
        }
        const uint32_t mask = keyCap - 1u;
        uint32_t idx = static_cast<uint32_t>(h) & mask;
        for (uint32_t probe = 0; probe < keyCap && keySlots[idx].gen == gen; probe++)
        {
            const PartKeySlot& s = keySlots[idx];
            if (s.hash == h && s.w0 == k.w0 && s.w1 == k.w1 && s.w2 == k.w2 && s.w3 == k.w3 && s.w4 == k.w4)
                return true;
            idx = (idx + 1u) & mask;
        }
        if (keySlots[idx].gen == gen)
            return false;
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
        return true;
    }

    bool Sync(uint8_t* rd, uint8_t* const* data, uint32_t count, uint32_t frameId, bool daz)
    {
        const bool frameChanged = (frameId != lastFrameId);
        const bool dazChanged = (daz != lastDaz);
        if (count == 0 || rd != lastRd || frameChanged || dazChanged || count < indexedCount ||
            (indexedCount > 0 && (!data || data[0] != firstPtr)))
        {
            if (frameChanged && lastFrameId != 0xFFFFFFFFu)
                g_partFrameResets.fetch_add(1, std::memory_order_relaxed);
            if (dazChanged && lastFrameId != 0xFFFFFFFFu)
                g_partDazResets.fetch_add(1, std::memory_order_relaxed);
            if (!Reset(rd, frameId, daz))
                return false;
        }
        if (oomPoisoned)
            return false;
        if (indexedCount < count)
        {
            if (!data)
            {
                oomPoisoned = true;
                return false;
            }
            if (indexedCount == 0)
                firstPtr = data[0];
            for (uint32_t i = indexedCount; i < count; i++)
            {
                uint8_t* e = data[i];
                if (!e)
                    continue;
                if (!InsertPtr(e))
                {
                    oomPoisoned = true;
                    return false;
                }
                const ParticleKey ek = PartExtractKey(e, daz);
                if (ek.hasNan)
                    hasNan = true;
                else if (!InsertKeyFirst(ek, PartHashKey(ek), e))
                {
                    oomPoisoned = true;
                    return false;
                }
            }
            indexedCount = count;
        }
        return true;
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

    if (!g_partMergeOn.load(std::memory_order_relaxed) && !g_partVerifyOn)
    {
        return reinterpret_cast<MergeParticleFn>(kMergeParticleObjFn)(rd, obj);
    }

    const bool daz = (_mm_getcsr() & 0x0040u) != 0u;
    const uint32_t frameId = PartReadU32(rd, kFrameIdOffset);

    AcquireSRWLockExclusive(&g_partMergeLock);
    uint8_t* const* data = nullptr;
    memcpy(&data, rd + kRdMergedParticleObjects, sizeof(data));
    const uint32_t count = PartReadU32(rd, kRdMergedParticleObjects + 8);

    if (!g_partTable.Sync(rd, data, count, frameId, daz))
    {
        g_partOomFallbacks.fetch_add(1, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_partMergeLock);
        uint8_t* ret = reinterpret_cast<MergeParticleFn>(kMergeParticleObjFn)(rd, obj);
        PartUpdatePeak(PartReadU32(rd, kRdMergedParticleObjects + 8));
        g_partMergeTsc.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
        return ret;
    }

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
        objKey = PartExtractKey(obj, daz);
        haveKey = true;
        uint8_t* match = nullptr;
        if (g_partTable.hasNan || objKey.hasNan)
        {
            usedNanFallback = true;
            g_partNanFallbacks.fetch_add(1, std::memory_order_relaxed);
            for (uint32_t j = 0; j < count; j++)
            {
                if (PartObjectsMatchExact(data[j], obj, daz))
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
                sprintf_s(msg, "particle verify mismatch #%llu: cnt=%u->%u(exp+%d) freed=%u->%u(exp+%d) ret=%p/%p nan=%d daz=%d ok=%d%d%d%d%d",
                          static_cast<unsigned long long>(mm),
                          oldMerged, newMerged, expectAddMerged ? 1 : 0,
                          oldFreed, newFreed, expectAddFreed ? 1 : 0,
                          decisionRet, origRet, usedNanFallback ? 1 : 0, daz ? 1 : 0,
                          retOk ? 1 : 0, mergedCntOk ? 1 : 0, mergedElemOk ? 1 : 0, freedCntOk ? 1 : 0, freedElemOk ? 1 : 0);
                SetupLog(msg);
                FocusLog("%s", msg);
            }
        }
        g_partTable.Sync(rd, newMergedData, newMerged, frameId, daz);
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
        bool okIns = g_partTable.InsertPtr(obj);
        if (okIns && haveKey)
        {
            if (objKey.hasNan)
                g_partTable.hasNan = true;
            else
                okIns = g_partTable.InsertKeyFirst(objKey, objHash, obj);
        }
        if (okIns)
            g_partTable.indexedCount = count + 1;
        else
            g_partTable.oomPoisoned = true;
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

inline bool PartHwUcomissZf1(uint32_t aBits, uint32_t bBits)
{
    float a, b;
    memcpy(&a, &aBits, 4);
    memcpy(&b, &bBits, 4);
    uint8_t zf = 0;
    asm volatile("ucomiss %1, %2\n\tsete %0" : "=q"(zf) : "x"(a), "x"(b) : "cc");
    return zf != 0;
}

inline void PartSetU32(uint8_t* p, size_t off, uint32_t v)
{
    memcpy(p + off, &v, 4);
}

inline void PartClearFakeRd(uint8_t* rd, uint8_t** mBuf, uint32_t mCap, uint8_t** fBuf, uint32_t fCap, uint32_t frameId)
{
    memcpy(rd + kRdMergedParticleObjects, &mBuf, sizeof(mBuf));
    PartSetU32(rd, kRdMergedParticleObjects + 8, 0);
    PartSetU32(rd, kRdMergedParticleObjects + 12, mCap);
    memcpy(rd + kRdFreedObjects, &fBuf, sizeof(fBuf));
    PartSetU32(rd, kRdFreedObjects + 8, 0);
    PartSetU32(rd, kRdFreedObjects + 12, fCap);
    PartSetU32(rd, kFrameIdOffset, frameId);
}

int CryMTParticleMergeSelfTest()
{
    int passed = 0;
    const unsigned int savedCsr = _mm_getcsr();
    const bool savedMergeOn = g_partMergeOn.load(std::memory_order_relaxed);
    const bool savedVerifyOn = g_partVerifyOn;
    g_partMergeOn.store(true, std::memory_order_relaxed);
    g_partVerifyOn = false;

    auto* rd = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x2A000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!rd)
    {
        g_partMergeOn.store(savedMergeOn, std::memory_order_relaxed);
        g_partVerifyOn = savedVerifyOn;
        return 0;
    }

    alignas(16) uint8_t objs[8][0x140];
    memset(objs, 0, sizeof(objs));
    uint8_t* mBuf[16] = {};
    uint8_t* fBuf[16] = {};
    static const size_t kFloatOffs[5] = {0xC4, 0x44, 0x48, 0x4C, 0x50};

    // 1. +0.0f vs -0.0f in all 5 float fields (compare with hw ucomiss and real kMergeParticleObjFn).
    {
        bool ok = true;
        _mm_setcsr(savedCsr & ~0x0040u);
        for (int fi = 0; fi < 5; fi++)
        {
            memset(objs[0], 0, sizeof(objs[0]));
            memset(objs[1], 0, sizeof(objs[1]));
            PartSetU32(objs[0], kFloatOffs[fi], 0x00000000u);
            PartSetU32(objs[1], kFloatOffs[fi], 0x80000000u);
            PartClearFakeRd(rd, mBuf, 16, fBuf, 16, 10 + static_cast<uint32_t>(fi));
            uint8_t* r0 = MergeParticleObjectHook(rd, objs[0]);
            uint8_t* r1 = MergeParticleObjectHook(rd, objs[1]);
            if (r0 != objs[0] || r1 != objs[0] || PartReadU32(rd, kRdFreedObjects + 8) != 1 ||
                !PartHwUcomissZf1(0x00000000u, 0x80000000u))
                ok = false;
        }
        if (ok)
            passed++;
    }

    // 2. Denormals vs +/-0.0f and each other under DAZ=0 and DAZ=1 (verified against hw ucomiss).
    {
        bool ok = true;
        static const uint32_t kDenorms[3] = {0x00000001u, 0x80000001u, 0x007FFFFFu};
        for (int dazMode = 0; dazMode <= 1; dazMode++)
        {
            if (dazMode)
                _mm_setcsr(savedCsr | 0x0040u);
            else
                _mm_setcsr(savedCsr & ~0x0040u);
            for (uint32_t d : kDenorms)
            {
                const bool hwEqZero = PartHwUcomissZf1(0x00000000u, d);
                memset(objs[0], 0, sizeof(objs[0]));
                memset(objs[1], 0, sizeof(objs[1]));
                PartSetU32(objs[0], 0xC4, 0x00000000u);
                PartSetU32(objs[1], 0xC4, d);
                PartClearFakeRd(rd, mBuf, 16, fBuf, 16, 30u + static_cast<uint32_t>(dazMode) * 10u + (d & 7u));
                MergeParticleObjectHook(rd, objs[0]);
                uint8_t* r1 = MergeParticleObjectHook(rd, objs[1]);
                const bool hookEqZero = (r1 == objs[0]);
                if (hookEqZero != hwEqZero || (dazMode == 0 && hookEqZero) || (dazMode == 1 && !hookEqZero))
                    ok = false;
            }
            // Cross-denormal equality under DAZ=1 vs DAZ=0.
            const bool hwCross = PartHwUcomissZf1(kDenorms[0], kDenorms[2]);
            memset(objs[0], 0, sizeof(objs[0]));
            memset(objs[1], 0, sizeof(objs[1]));
            PartSetU32(objs[0], 0x44, kDenorms[0]);
            PartSetU32(objs[1], 0x44, kDenorms[2]);
            PartClearFakeRd(rd, mBuf, 16, fBuf, 16, 50u + static_cast<uint32_t>(dazMode));
            MergeParticleObjectHook(rd, objs[0]);
            uint8_t* rc = MergeParticleObjectHook(rd, objs[1]);
            if ((rc == objs[0]) != hwCross)
                ok = false;
        }
        // Check switching DAZ mid-frame resets & reindexes properly.
        {
            _mm_setcsr(savedCsr & ~0x0040u);
            memset(objs[0], 0, sizeof(objs[0]));
            memset(objs[1], 0, sizeof(objs[1]));
            PartSetU32(objs[0], 0xC4, 0x00000000u);
            PartSetU32(objs[1], 0xC4, 0x00000001u);
            PartClearFakeRd(rd, mBuf, 16, fBuf, 16, 60u);
            MergeParticleObjectHook(rd, objs[0]);
            _mm_setcsr(savedCsr | 0x0040u);
            uint8_t* rSwitch = MergeParticleObjectHook(rd, objs[1]);
            if (rSwitch != objs[0])
                ok = false;
        }
        _mm_setcsr(savedCsr);
        if (ok)
            passed++;
    }

    // 3. qNaN in each of the 5 float fields (both as cand and as incoming obj).
    {
        bool ok = true;
        _mm_setcsr(savedCsr & ~0x0040u);
        for (int fi = 0; fi < 5; fi++)
        {
            memset(objs[0], 0, sizeof(objs[0]));
            memset(objs[1], 0, sizeof(objs[1]));
            PartSetU32(objs[0], kFloatOffs[fi], 0x7FC00001u); // NaN in cand
            PartSetU32(objs[1], kFloatOffs[fi], 0x3F800000u); // 1.0f in obj
            PartClearFakeRd(rd, mBuf, 16, fBuf, 16, 70u + static_cast<uint32_t>(fi));
            MergeParticleObjectHook(rd, objs[0]);
            if (MergeParticleObjectHook(rd, objs[1]) != objs[0] || !PartHwUcomissZf1(0x7FC00001u, 0x3F800000u))
                ok = false;

            memset(objs[0], 0, sizeof(objs[0]));
            memset(objs[1], 0, sizeof(objs[1]));
            PartSetU32(objs[0], kFloatOffs[fi], 0x40000000u); // 2.0f in cand
            PartSetU32(objs[1], kFloatOffs[fi], 0x7FC00001u); // NaN in obj
            PartClearFakeRd(rd, mBuf, 16, fBuf, 16, 80u + static_cast<uint32_t>(fi));
            MergeParticleObjectHook(rd, objs[0]);
            if (MergeParticleObjectHook(rd, objs[1]) != objs[0])
                ok = false;
        }
        if (ok)
            passed++;
    }

    // 4. First-match-wins + Pass 1 duplicate pointer (no free-list push).
    {
        memset(objs[0], 0, sizeof(objs[0]));
        memset(objs[1], 0, sizeof(objs[1]));
        memset(objs[2], 0, sizeof(objs[2]));
        PartSetU32(objs[0], 0xC4, 0x40400000u);
        PartSetU32(objs[1], 0xC4, 0x40400000u);
        PartSetU32(objs[2], 0xC4, 0x40400000u);
        PartClearFakeRd(rd, mBuf, 16, fBuf, 16, 90u);
        uint8_t* r0 = MergeParticleObjectHook(rd, objs[0]);
        uint8_t* rDup = MergeParticleObjectHook(rd, objs[0]); // Pass 1
        uint32_t freedAfterDup = PartReadU32(rd, kRdFreedObjects + 8);
        uint8_t* r1 = MergeParticleObjectHook(rd, objs[1]); // Pass 2 -> objs[0]
        uint8_t* r2 = MergeParticleObjectHook(rd, objs[2]); // Pass 2 -> objs[0]
        if (r0 == objs[0] && rDup == objs[0] && freedAfterDup == 0 &&
            r1 == objs[0] && r2 == objs[0] && PartReadU32(rd, kRdFreedObjects + 8) == 2 &&
            PartReadU32(rd, kRdMergedParticleObjects + 8) == 1)
            passed++;
    }

    // 5. Generation counter wrap-around (0xFFFFFFFFu -> 1).
    {
        g_partTable.gen = 0xFFFFFFFFu;
        memset(objs[0], 0, sizeof(objs[0]));
        memset(objs[1], 0, sizeof(objs[1]));
        PartSetU32(objs[0], 0xC4, 0x41200000u);
        PartSetU32(objs[1], 0xC4, 0x41200000u);
        PartClearFakeRd(rd, mBuf, 16, fBuf, 16, 95u);
        uint8_t* r0 = MergeParticleObjectHook(rd, objs[0]);
        uint8_t* r1 = MergeParticleObjectHook(rd, objs[1]);
        if (g_partTable.gen == 1u && r0 == objs[0] && r1 == objs[0])
            passed++;
    }

    // 6. FrameId change (+0x291E8: 100 -> 101) with count==1 and identical data[0]==firstPtr.
    {
        memset(objs[0], 0, sizeof(objs[0]));
        memset(objs[1], 0, sizeof(objs[1]));
        PartSetU32(objs[0], 0xC4, 0x3F800000u); // 1.0f
        PartSetU32(objs[1], 0xC4, 0x40000000u); // 2.0f
        PartClearFakeRd(rd, mBuf, 16, fBuf, 16, 100u);
        MergeParticleObjectHook(rd, objs[0]);
        // Mutate objs[0] in place at new frameId with count==1 and same mBuf[0]==objs[0].
        PartSetU32(objs[0], 0xC4, 0x40000000u); // now 2.0f!
        PartSetU32(rd, kFrameIdOffset, 101u);
        uint8_t* rAfter = MergeParticleObjectHook(rd, objs[1]);
        if (rAfter == objs[0] && PartReadU32(rd, kRdFreedObjects + 8) == 1)
            passed++;
    }

    // 7. Simulated GrowKey OOM -> clean fallback to real shipped kMergeParticleObjFn without hanging.
    {
        memset(objs[0], 0, sizeof(objs[0]));
        memset(objs[1], 0, sizeof(objs[1]));
        PartSetU32(objs[0], 0xC4, 0x40A00000u);
        PartSetU32(objs[1], 0xC4, 0x40A00000u);
        PartClearFakeRd(rd, mBuf, 16, fBuf, 16, 110u);
        const uint64_t oomBefore = g_partOomFallbacks.load();
        g_partTable.simulateGrowFail = true;
        uint8_t* r0 = MergeParticleObjectHook(rd, objs[0]);
        uint8_t* r1 = MergeParticleObjectHook(rd, objs[1]);
        g_partTable.simulateGrowFail = false;
        g_partTable.oomPoisoned = false;
        g_partTable.lastFrameId = 0xFFFFFFFFu;
        const uint64_t oomAfter = g_partOomFallbacks.load();
        if (r0 == objs[0] && r1 == objs[0] && oomAfter > oomBefore && PartReadU32(rd, kRdFreedObjects + 8) == 1)
            passed++;
    }

    VirtualFree(rd, 0, MEM_RELEASE);
    _mm_setcsr(savedCsr);
    g_partMergeOn.store(savedMergeOn, std::memory_order_relaxed);
    g_partVerifyOn = savedVerifyOn;
    // Reset runtime counters polluted by self-test.
    CryMTParticleMergeResetStats();
    g_partTable.lastFrameId = 0xFFFFFFFFu;
    g_partTable.indexedCount = 0;
    g_partTable.lastRd = nullptr;
    g_partTable.oomPoisoned = false;
    return passed;
}
} // namespace

void CryMTParticleMergeInit()
{
    wchar_t v[16] = {};
    if (GetEnvironmentVariableW(L"CRYMT_PARTICLE_MERGE", v, 16) && wcscmp(v, L"1") == 0)
        g_partMergeOn.store(true, std::memory_order_relaxed);
    else
        g_partMergeOn.store(false, std::memory_order_relaxed);
    g_partVerifyOn = GetEnvironmentVariableW(L"CRYMT_PARTICLE_VERIFY", v, 16) && wcscmp(v, L"0") != 0;
    g_partTscStart = __rdtsc();
    g_partQpcStart = Now();
}

void CryMTParticleMergeSetMode(int mode)
{
    g_partMergeOn.store(mode > 0, std::memory_order_release);
}

bool CryMTInstallParticleMergePatch()
{
    g_partPatchInstalled = RedirectCall(kAddParticlesMergeCall, kMergeParticleObjFn, reinterpret_cast<const void*>(&MergeParticleObjectHook));
    const int stPass = CryMTParticleMergeSelfTest();
    sprintf_s(g_partSelfTest, "%s (%d/7)", stPass == 7 ? "PASS" : "FAIL", stPass);
    char line[220];
    sprintf_s(line, "particle merge patch: %s (mode=%s, verify=%d) | self-test: %s",
              g_partPatchInstalled ? "installed" : "site mismatch, not patched",
              g_partMergeOn.load(std::memory_order_relaxed) ? "hash" : "orig",
              g_partVerifyOn ? 1 : 0,
              g_partSelfTest);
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
    g_partOomFallbacks.store(0, std::memory_order_relaxed);
    g_partDazResets.store(0, std::memory_order_relaxed);
    g_partFrameResets.store(0, std::memory_order_relaxed);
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

    fprintf(f, "particleMerge: mode=%s installed=%d verify=%d selftest=%s calls=%llu avg/f=%.1f peakN=%u "
               "ptrHits=%llu fieldMerges=%llu unique=%llu nanFb=%llu oomFb=%llu dazRes=%llu frameRes=%llu | "
               "merge=%.3f ms/f (%.2f%% rtFlush, %.2f%% frame) addParticles=%.3f ms/f (%.2f%% rtFlush, %llu calls) | "
               "verifyCalls=%llu verifyMismatches=%llu\n",
            g_partMergeOn.load(std::memory_order_relaxed) ? "hash" : "orig",
            g_partPatchInstalled ? 1 : 0,
            g_partVerifyOn ? 1 : 0,
            g_partSelfTest,
            static_cast<unsigned long long>(calls),
            frames > 0 ? static_cast<double>(calls) / frames : 0.0,
            g_partPeakMerged.load(),
            static_cast<unsigned long long>(g_partPtrHits.load()),
            static_cast<unsigned long long>(g_partFieldMerges.load()),
            static_cast<unsigned long long>(g_partUniqueAdded.load()),
            static_cast<unsigned long long>(g_partNanFallbacks.load()),
            static_cast<unsigned long long>(g_partOomFallbacks.load()),
            static_cast<unsigned long long>(g_partDazResets.load()),
            static_cast<unsigned long long>(g_partFrameResets.load()),
            mergeMsPerFrame, pctFlush, pctFrame,
            addMsPerFrame, addPctFlush,
            static_cast<unsigned long long>(g_partAddRtCalls.load()),
            static_cast<unsigned long long>(g_partVerifyCalls.load()),
            static_cast<unsigned long long>(g_partVerifyMismatches.load()));
}
