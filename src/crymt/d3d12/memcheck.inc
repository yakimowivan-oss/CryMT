// CryMT D3D12 back end: does memory outlive what reads it. Included in infra.inc (the heaps below it use this).
// What our own draws replay later (the GI's voxel geometry) reads buffers by address, after the engine may have let them go;
// the engine's own use of a buffer is covered by the list it was retired in. Twice (2026-11-11, 2026-11-25) such memory was
// written again before the replay, and only the picture showed it.
// - Counters (always on, every 8th replayed draw; crymt_gictl memcheck 0 off, 2 every draw): each 256-byte unit of the buffer
//   heaps that starts a slice or block has a MemTrack. A draw kept for a replay notes it; at the replay a freed or rewritten
//   one counts, and so does memory freed while the list of a replay is still running. The census line "memory check"; its
//   first three numbers must be 0.
// - CRYMT_POISON=all, or letters of s (dynamic slices), r (upload rings), b (default blocks), d (descriptors), o (the D3D10
//   objects): what is let go is filled with garbage at once (random floats of 10..4000, null descriptors, 0xDD in objects,
//   which then stay allocated for a while): use after release breaks the picture or crashes at its place, instead of working
//   by luck. Tests only.
enum PoisonBits : uint32_t
{
    kPoisonSlices = 1,
    kPoisonRings = 2,
    kPoisonBlocks = 4,
    kPoisonDescriptors = 8,
    kPoisonObjects = 16,
};

uint32_t PoisonMask()
{
    static const uint32_t mask = [] {
        wchar_t v[16] = {};
        if (!GetEnvironmentVariableW(L"CRYMT_POISON", v, 16))
            return uint32_t{0};
        if (_wcsicmp(v, L"all") == 0)
            return uint32_t{31};
        uint32_t m = 0;
        for (const wchar_t* p = v; *p; p++)
            m |= *p == L's' ? kPoisonSlices : *p == L'r' ? kPoisonRings : *p == L'b' ? kPoisonBlocks : *p == L'd' ? kPoisonDescriptors
                 : *p == L'o' ? kPoisonObjects : 0;
        return m;
    }();
    return mask;
}

struct MemTrack
{
    uint16_t frees, writes; // let go / written in place so many times
    uint32_t reader;        // the main list of the last replay that reads it (low bits)
};

// Stream thread (the context's) only, like the frees and the replays.
struct MemCheck
{
    uint64_t replays, refs;                  // replayed draws checked, their buffers
    uint64_t reused, reusedRefs;             // replays whose memory was let go before they were recorded
    uint64_t freedEarly;                     // memory let go while a replay's list was running
    uint64_t updated;                        // replays whose own bytes of a default buffer were written since the draw
    uint64_t updatedFrames, updatedLast;     // ... in how many frames
    uint64_t updatedElsewhere;               // ... other bytes of such a buffer (the terrain's shared 256 KB vertex buffers)
    uint64_t dedicated;                      // buffers with memory of their own (not tracked)
    uint64_t poisonBytes, poisonDescriptors; // filled so far
    uint64_t poisonBlocks;
    std::atomic<uint64_t> objects, objectWrites; // objects filled, found written after their release
};
MemCheck g_mem{};

constexpr uint64_t kPoisonPattern = 4u << 20;

// Random floats of 10..4000 with either sign: far triangles, not points or NaN that vanish.
const uint8_t* PoisonPattern()
{
    static const std::vector<uint32_t> pattern = [] {
        std::vector<uint32_t> p(kPoisonPattern / 4);
        uint32_t s = 0x2545F491u;
        for (uint32_t& w : p)
        {
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            const float f = (10.0f + static_cast<float>(s % 3990000u) * 0.001f) * ((s >> 31) ? -1.0f : 1.0f);
            memcpy(&w, &f, 4);
        }
        return p;
    }();
    return reinterpret_cast<const uint8_t*>(pattern.data());
}

void PoisonFill(uint8_t* p, uint64_t bytes)
{
    const uint8_t* pattern = PoisonPattern();
    for (uint64_t at = 0; at < bytes; at += kPoisonPattern)
        memcpy(p + at, pattern, static_cast<size_t>(std::min(bytes - at, kPoisonPattern)));
    g_mem.poisonBytes += bytes;
}

// The memory goes back to its heap.
void MemFreed(MemTrack* t)
{
    if (!t)
        return;
    t->frees++;
    if (t->reader && static_cast<int32_t>(t->reader - static_cast<uint32_t>(g_doneSerial.load(std::memory_order_acquire))) > 0)
    {
        g_mem.freedEarly++;
        LogLimited("memfreed", "memory check: let go while the list of a replay was running (list %u, done %llu, recording %llu)", t->reader,
                   static_cast<unsigned long long>(g_doneSerial.load()), static_cast<unsigned long long>(g_mainSerial));
    }
}

// A draw's buffers as it was kept for a replay, with the bytes it reads of them (vertices: the first one; how many it reads is
// not known - the terrain's sectors lie one after another in shared buffers and are written whole, 2026-11-25).
struct MemRef
{
    MemTrack* track;
    uint16_t frees, writes;
    uint32_t from, to;
};

// The last writes into default buffers in place (stream order).
struct MemWriteNote
{
    const MemTrack* track;
    uint32_t from, to;
};
constexpr size_t kMemWrites = 256;
MemWriteNote g_memWrites[kMemWrites];
uint64_t g_memWriteCount;

// ... of vertices and indices, by GPU address: a replay whose first vertex or index was written since its draw is left out
// (ReplayRewritten). Level changes: a terrain sector of the shared vertex buffers, 2 replays of 3 million (2026-11-25).
struct GeometryWrite
{
    D3D12_GPU_VIRTUAL_ADDRESS from, to;
};
GeometryWrite g_geometryWrites[kMemWrites];
uint64_t g_geometryWriteCount, g_geometryRewritten;

void MemWritten(MemTrack* t, D3D12_GPU_VIRTUAL_ADDRESS gpu, uint32_t from, uint32_t bytes, bool geometry)
{
    if (geometry)
        g_geometryWrites[g_geometryWriteCount++ % kMemWrites] = {gpu + from, gpu + from + bytes};
    if (!t)
        return;
    t->writes++;
    g_memWrites[g_memWriteCount++ % kMemWrites] = {t, from, from + bytes};
}

// Whether one of the buffer's last `count` writes touched the bytes (writes too far back to know: yes).
bool MemWrittenIn(const MemRef& r, uint32_t count)
{
    for (size_t i = 0; i < kMemWrites && count && i < g_memWriteCount; i++)
    {
        const MemWriteNote& w = g_memWrites[(g_memWriteCount - 1 - i) % kMemWrites];
        if (w.track != r.track)
            continue;
        if (w.from < r.to && w.to > r.from)
            return true;
        count--;
    }
    return count != 0;
}

// Released D3D10 objects (Child's operator delete): filled, kept in a queue of up to 64 MB, then looked at and deleted.
struct Quarantine
{
    std::mutex m;
    std::deque<std::pair<uint8_t*, size_t>> held;
    size_t bytes = 0;
};
Quarantine& ObjectQuarantine()
{
    static auto* q = new Quarantine; // not destroyed at exit: objects may still be released then
    return *q;
}

bool PoisonIntact(const uint8_t* p, size_t n, size_t& at)
{
    for (at = 0; at < n; at++)
        if (p[at] != 0xDD)
            return false;
    return true;
}

void CheckQuarantined(const std::pair<uint8_t*, size_t>& o)
{
    size_t at;
    if (PoisonIntact(o.first, o.second, at))
        return;
    g_mem.objectWrites++;
    LogLimited("objwrite", "poison: an object of %zu bytes was written after its release, first at +0x%zX", o.second, at);
    memset(o.first, 0xDD, o.second); // counted once
}

void ObjectDelete(void* p, size_t n)
{
    if (!(PoisonMask() & kPoisonObjects))
    {
        ::operator delete(p);
        return;
    }
    memset(p, 0xDD, n);
    g_mem.objects++;
    Quarantine& q = ObjectQuarantine();
    std::lock_guard<std::mutex> guard(q.m);
    q.held.push_back({static_cast<uint8_t*>(p), n});
    q.bytes += n;
    while (q.bytes > (64u << 20))
    {
        const auto o = q.held.front();
        q.held.pop_front();
        q.bytes -= o.second;
        CheckQuarantined(o);
        ::operator delete(o.first);
    }
}

void MemCheckWrite(FILE* f)
{
    if (PoisonMask() & kPoisonObjects)
    {
        Quarantine& q = ObjectQuarantine();
        std::lock_guard<std::mutex> guard(q.m);
        for (const auto& o : q.held)
            CheckQuarantined(o);
    }
    fprintf(f, "  GI geometry: replays left out as their vertices or indices were written in place since the draw %llu\n",
            static_cast<unsigned long long>(g_geometryRewritten));
    fprintf(f, "  memory check: replays of reused memory %llu (buffers %llu), memory let go under a running replay %llu, replays of bytes written since the draw %llu (in %llu frames); "
               "other bytes of their buffers %llu, replays looked at %llu (%llu buffers, %llu with memory of their own)\n",
            static_cast<unsigned long long>(g_mem.reused), static_cast<unsigned long long>(g_mem.reusedRefs), static_cast<unsigned long long>(g_mem.freedEarly),
            static_cast<unsigned long long>(g_mem.updated), static_cast<unsigned long long>(g_mem.updatedFrames),
            static_cast<unsigned long long>(g_mem.updatedElsewhere), static_cast<unsigned long long>(g_mem.replays), static_cast<unsigned long long>(g_mem.refs),
            static_cast<unsigned long long>(g_mem.dedicated));
    if (PoisonMask())
        fprintf(f, "  poison (mask %u): %.1f MB of slices and rings, %llu blocks, %llu descriptors, %llu objects; objects written after their release %llu\n",
                PoisonMask(), g_mem.poisonBytes / 1048576.0, static_cast<unsigned long long>(g_mem.poisonBlocks),
                static_cast<unsigned long long>(g_mem.poisonDescriptors), static_cast<unsigned long long>(g_mem.objects.load()),
                static_cast<unsigned long long>(g_mem.objectWrites.load()));
}
