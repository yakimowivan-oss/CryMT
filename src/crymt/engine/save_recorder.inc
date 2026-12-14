// Flat binary ISerialize recorder for fast main-thread SaveGame capture (CRYMT_ASYNCSAVE_BIN, default on).
// On the main thread ISaveGame::AddSection returns a lightweight ISerialize recorder whose 45 virtual slots match
// CrySystem's CSimpleSerialize<CSerializeXMLWriter> vtable (0x36774948 in build 6156). All primitives, strings,
// CTimeValue and synchronous Lua ScriptAnyValue table traversals are appended sequentially into a chunked linear
// arena (zero XML node allocations, zero sprintf, zero CXmlStringPool lookups). On SaveCompleteHook the capture
// is handed off to SaveWriterMain, which replays the records into the original ISaveGame/ISerialize on the worker
// thread before calling ISaveGame::Complete(true).

namespace
{

constexpr size_t kSaveChunkSmallCap = 8 * 1024;
constexpr size_t kSaveChunkLargeCap = 64 * 1024;
constexpr size_t kSaveChunkPoolMaxBytes = 24 * 1024 * 1024;
constexpr uint8_t kSaveOpInlineName = 0x80;

enum SaveRecOp : uint8_t
{
    kRecBeginGroup = 1,
    kRecEndGroup = 2,
    kRecBool = 3,
    kRecFloat = 4,
    kRecVec2 = 5,
    kRecVec3 = 6,
    kRecQuat = 7,
    kRecAng3 = 8,
    kRecI8 = 9,
    kRecI16 = 10,
    kRecI32 = 11,
    kRecI64 = 12,
    kRecU8 = 13,
    kRecU16 = 14,
    kRecU32 = 15,
    kRecU64 = 16,
    kRecTime = 17,
    kRecStr = 18,        // non-empty string via WriteStringValue (slot 1)
    kRecRawAttrStr = 19, // IXmlNode::setAttr(const char*, const char*) (ScriptAnyValue)
    kRecQuatDef = 20,    // Quat ValueWithDefault (needs Quat::IsEquivalent on worker)
    kRecRawAttrI32 = 21, // IXmlNode::setAttr(const char*, int) (keeps 0)
    kRecRawAttrU32 = 22, // IXmlNode::setAttr(const char*, unsigned int) (keeps 0)
    kRecRawAttrFloat = 23, // IXmlNode::setAttr(const char*, float) (keeps 0)
    kRecRawAttrVec3 = 24,  // IXmlNode::setAttr(const char*, const Vec3&) (keeps 0,0,0)
};

struct SaveChunk
{
    SaveChunk* next;
    uint32_t capacity;
    uint32_t used;
    uint8_t data[1];
};

SRWLOCK g_saveChunkPoolLock = SRWLOCK_INIT;
SaveChunk* g_saveChunkPoolSmall = nullptr;
SaveChunk* g_saveChunkPoolLarge = nullptr;
size_t g_saveChunkPoolBytes = 0;

SaveChunk* AllocSaveChunk(size_t minPayload)
{
    if (minPayload <= kSaveChunkSmallCap || minPayload <= kSaveChunkLargeCap)
    {
        const bool wantSmall = (minPayload <= kSaveChunkSmallCap);
        AcquireSRWLockExclusive(&g_saveChunkPoolLock);
        SaveChunk** head = wantSmall ? &g_saveChunkPoolSmall : &g_saveChunkPoolLarge;
        SaveChunk* c = *head;
        if (!c && wantSmall && g_saveChunkPoolLarge)
        {
            head = &g_saveChunkPoolLarge;
            c = *head;
        }
        if (c)
        {
            *head = c->next;
            g_saveChunkPoolBytes -= offsetof(SaveChunk, data) + c->capacity;
            ReleaseSRWLockExclusive(&g_saveChunkPoolLock);
            c->next = nullptr;
            c->used = 0;
            return c;
        }
        ReleaseSRWLockExclusive(&g_saveChunkPoolLock);
    }

    const size_t cap = (minPayload <= kSaveChunkSmallCap) ? kSaveChunkSmallCap
                     : (minPayload <= kSaveChunkLargeCap) ? kSaveChunkLargeCap
                                                          : minPayload;
    const size_t total = offsetof(SaveChunk, data) + cap;
    auto* c = static_cast<SaveChunk*>(HeapAlloc(GetProcessHeap(), 0, total));
    if (!c)
        return nullptr;
    c->next = nullptr;
    c->capacity = static_cast<uint32_t>(cap);
    c->used = 0;
    return c;
}

void RecycleSaveChunks(SaveChunk* head)
{
    if (!head)
        return;
    AcquireSRWLockExclusive(&g_saveChunkPoolLock);
    while (head)
    {
        SaveChunk* next = head->next;
        const size_t total = offsetof(SaveChunk, data) + head->capacity;
        if ((head->capacity == kSaveChunkSmallCap || head->capacity == kSaveChunkLargeCap) &&
            g_saveChunkPoolBytes + total <= kSaveChunkPoolMaxBytes)
        {
            SaveChunk** pool = (head->capacity == kSaveChunkSmallCap) ? &g_saveChunkPoolSmall : &g_saveChunkPoolLarge;
            head->next = *pool;
            head->used = 0;
            *pool = head;
            g_saveChunkPoolBytes += total;
            head = next;
            continue;
        }
        ReleaseSRWLockExclusive(&g_saveChunkPoolLock);
        HeapFree(GetProcessHeap(), 0, head);
        AcquireSRWLockExclusive(&g_saveChunkPoolLock);
        head = next;
    }
    ReleaseSRWLockExclusive(&g_saveChunkPoolLock);
}

struct ModuleSpan
{
    uintptr_t lo;
    uintptr_t hi;
};

constexpr int kMaxStaticMods = 32;
ModuleSpan g_staticModSpans[kMaxStaticMods];
int g_staticModSpanCount = 0;
INIT_ONCE g_staticModOnce = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK InitStaticModSpansOnce(PINIT_ONCE, PVOID, PVOID*)
{
    static const wchar_t* const kMods[] = {
        nullptr,
        L"CryAction.dll",
        L"CryEntitySystem.dll",
        L"CryAISystem.dll",
        L"CryGame.dll",
        L"Cry3DEngine.dll",
        L"CrySystem.dll",
        L"CryPhysics.dll",
        L"CryAnimation.dll",
        L"CryNetwork.dll",
        L"CryScriptSystem.dll",
        L"CrySoundSystem.dll",
    };
    int n = 0;
    for (const wchar_t* name : kMods)
    {
        HMODULE h = GetModuleHandleW(name);
        if (!h)
            continue;
        const auto base = reinterpret_cast<uintptr_t>(h);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            continue;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
            continue;
        // Only immutable read-only sections (never .data/.bss, where e.g. CGameObject's "aprofile0..7" mutates in place).
        const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections && n < kMaxStaticMods; i++)
        {
            const DWORD ch = sec[i].Characteristics;
            if (!(ch & IMAGE_SCN_MEM_WRITE) && (ch & IMAGE_SCN_CNT_INITIALIZED_DATA))
            {
                const size_t sz = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
                if (sz)
                    g_staticModSpans[n++] = {base + sec[i].VirtualAddress, base + sec[i].VirtualAddress + sz};
            }
        }
    }
    g_staticModSpanCount = n;
    return TRUE;
}

inline bool IsStaticModulePtr(const char* p)
{
    if (!p)
        return true;
    InitOnceExecuteOnce(&g_staticModOnce, InitStaticModSpansOnce, nullptr, nullptr);
    const auto addr = reinterpret_cast<uintptr_t>(p);
    for (int i = 0; i < g_staticModSpanCount; i++)
        if (addr >= g_staticModSpans[i].lo && addr < g_staticModSpans[i].hi)
            return true;
    return false;
}

struct SectionStream
{
    const char* name;
    char* heapName;
    SaveChunk* head;
    SaveChunk* tail;
    uint8_t* cur;
    uint8_t* end;
    uint64_t totalBytes;
    bool failed;

    uint8_t* Reserve(size_t bytes)
    {
        if (failed)
            return nullptr;
        if (static_cast<size_t>(end - cur) >= bytes)
        {
            uint8_t* p = cur;
            cur += bytes;
            return p;
        }
        if (tail)
        {
            tail->used = static_cast<uint32_t>(cur - tail->data);
            totalBytes += tail->used;
        }
        const size_t minCap = head ? (bytes > kSaveChunkLargeCap ? bytes : kSaveChunkLargeCap)
                                   : (bytes > kSaveChunkSmallCap ? bytes : kSaveChunkSmallCap);
        SaveChunk* c = AllocSaveChunk(minCap);
        if (!c)
        {
            failed = true;
            return nullptr;
        }
        if (!head)
            head = c;
        else
            tail->next = c;
        tail = c;
        cur = c->data + bytes;
        end = c->data + c->capacity;
        return c->data;
    }

    void Finish()
    {
        if (tail)
        {
            const uint32_t u = static_cast<uint32_t>(cur - tail->data);
            totalBytes += u - tail->used;
            tail->used = u;
        }
    }
};

struct FastSerializeRecorder
{
    const void* const* vtable;
    SectionStream* stream;
};

struct SaveSectionEntry
{
    FastSerializeRecorder recorder;
    SectionStream stream;
};

struct SaveCapture
{
    void* save;
    int64_t saveCurTime;
    std::deque<SaveSectionEntry> sections;
};

SaveCapture* g_activeCapture = nullptr;

inline void EmitOpWithName(SectionStream* s, uint8_t op, const char* name, size_t payloadBytes, const void* payload)
{
    if (!s || s->failed)
        return;
    const bool isStatic = IsStaticModulePtr(name);
    if (isStatic)
    {
        const size_t total = 1 + sizeof(const char*) + payloadBytes;
        uint8_t* p = s->Reserve(total);
        if (!p)
            return;
        p[0] = op;
        memcpy(p + 1, &name, sizeof(const char*));
        if (payloadBytes)
            memcpy(p + 1 + sizeof(const char*), payload, payloadBytes);
    }
    else
    {
        const size_t nlen = strlen(name);
        const uint16_t nlen16 = nlen <= 0xFFFE ? static_cast<uint16_t>(nlen) : 0xFFFE;
        const size_t total = 1 + 2 + nlen16 + 1 + payloadBytes;
        uint8_t* p = s->Reserve(total);
        if (!p)
            return;
        p[0] = static_cast<uint8_t>(op | kSaveOpInlineName);
        memcpy(p + 1, &nlen16, 2);
        memcpy(p + 3, name, nlen16);
        p[3 + nlen16] = '\0';
        if (payloadBytes)
            memcpy(p + 4 + nlen16, payload, payloadBytes);
    }
}

inline void EmitOpWithNameAndStr(SectionStream* s, uint8_t op, const char* name, const char* val)
{
    if (!s || s->failed)
        return;
    const char* safeVal = val ? val : "";
    const uint32_t vlen = static_cast<uint32_t>(strlen(safeVal));
    const bool isStatic = IsStaticModulePtr(name);
    if (isStatic)
    {
        const size_t total = 1 + sizeof(const char*) + 4 + vlen + 1;
        uint8_t* p = s->Reserve(total);
        if (!p)
            return;
        p[0] = op;
        memcpy(p + 1, &name, sizeof(const char*));
        memcpy(p + 1 + sizeof(const char*), &vlen, 4);
        memcpy(p + 1 + sizeof(const char*) + 4, safeVal, vlen + 1);
    }
    else
    {
        const size_t nlen = strlen(name);
        const uint16_t nlen16 = nlen <= 0xFFFE ? static_cast<uint16_t>(nlen) : 0xFFFE;
        const size_t total = 1 + 2 + nlen16 + 1 + 4 + vlen + 1;
        uint8_t* p = s->Reserve(total);
        if (!p)
            return;
        p[0] = static_cast<uint8_t>(op | kSaveOpInlineName);
        memcpy(p + 1, &nlen16, 2);
        memcpy(p + 3, name, nlen16);
        p[3 + nlen16] = '\0';
        memcpy(p + 4 + nlen16, &vlen, 4);
        memcpy(p + 4 + nlen16 + 4, safeVal, vlen + 1);
    }
}

inline void EmitEndGroup(SectionStream* s)
{
    if (!s || s->failed)
        return;
    uint8_t* p = s->Reserve(1);
    if (p)
        *p = kRecEndGroup;
}

// ---------------------------------------------------------------------------------------------------------
// Synchronous Lua ScriptAnyValue traversal (must run on the main thread, matching CrySystem 0x365828b0/2f30)
// ---------------------------------------------------------------------------------------------------------
struct FastScriptAny
{
    int32_t type;
    uint32_t pad;
    union
    {
        bool b;
        float number;
        const char* str;
        void* table;
        const void* ptr;
        float vec3[3];
    };
};
static_assert(sizeof(FastScriptAny) == 24, "ScriptAnyValue must be 24 bytes");

struct FastScriptIterator
{
    const char* sKey;
    int32_t nKey;
    uint32_t pad0;
    FastScriptAny value;
    int32_t nInternal;
    uint32_t pad1;
};
static_assert(sizeof(FastScriptIterator) == 48, "IScriptTable::Iterator must be 48 bytes");

inline void ScriptTableRelease(void* tbl)
{
    if (!tbl)
        return;
    using ReleaseFn = void(__fastcall*)(void*);
    reinterpret_cast<ReleaseFn>((*static_cast<void***>(tbl))[2])(tbl);
}

inline bool ScriptTableGetValueAny(void* tbl, const char* key, FastScriptAny& any)
{
    using GetValueAnyFn = bool(__fastcall*)(void*, const char*, FastScriptAny*, bool);
    return reinterpret_cast<GetValueAnyFn>((*static_cast<void***>(tbl))[6])(tbl, key, &any, false);
}

inline bool ScriptTableGetAtAny(void* tbl, int idx, FastScriptAny& any)
{
    using GetAtAnyFn = bool(__fastcall*)(void*, int, FastScriptAny*);
    return reinterpret_cast<GetAtAnyFn>((*static_cast<void***>(tbl))[12])(tbl, idx, &any);
}

inline void ScriptTableBeginIteration(void* tbl, FastScriptIterator& it)
{
    memset(&it, 0, sizeof(it));
    using BeginIterFn = FastScriptIterator*(__fastcall*)(void*, FastScriptIterator*);
    reinterpret_cast<BeginIterFn>((*static_cast<void***>(tbl))[13])(tbl, &it);
}

inline bool ScriptTableMoveNext(void* tbl, FastScriptIterator& it)
{
    using MoveNextFn = bool(__fastcall*)(void*, FastScriptIterator*);
    return reinterpret_cast<MoveNextFn>((*static_cast<void***>(tbl))[14])(tbl, &it);
}

inline void ScriptTableEndIteration(void* tbl, FastScriptIterator& it)
{
    using EndIterFn = void(__fastcall*)(void*, const FastScriptIterator*);
    reinterpret_cast<EndIterFn>((*static_cast<void***>(tbl))[15])(tbl, &it);
    if (it.value.type == 6 && it.value.table)
    {
        ScriptTableRelease(it.value.table);
        it.value.table = nullptr;
        it.value.type = 0;
    }
}

inline int ScriptTableCount(void* tbl)
{
    using CountFn = int(__fastcall*)(void*);
    return reinterpret_cast<CountFn>((*static_cast<void***>(tbl))[17])(tbl);
}

bool IsVectorScriptTable(void* tbl)
{
    if (ScriptTableCount(tbl) != 0)
        return false;
    FastScriptIterator it;
    ScriptTableBeginIteration(tbl, it);
    bool has[3] = {false, false, false};
    bool ok = true;
    while (ScriptTableMoveNext(tbl, it))
    {
        if (!it.sKey)
            continue;
        if (it.sKey[0] == '\0' || it.sKey[1] != '\0' || it.sKey[0] < 'x' || it.sKey[0] > 'z')
        {
            ok = false;
            break;
        }
        has[it.sKey[0] - 'x'] = true;
    }
    ScriptTableEndIteration(tbl, it);
    return ok && has[0] && has[1] && has[2];
}

void RecordScriptAny(SectionStream* s, std::vector<void*>& visited, const char* tag, const char* name, const FastScriptAny& val)
{
    // Prevent writing a half-opened child node if this table is already on the recursion stack (matches 0x36582b0c).
    if (val.type == 6 && val.table)
    {
        for (void* v : visited)
            if (v == val.table)
                return;
    }

    const char* elemTag = tag ? tag : name;
    EmitOpWithName(s, kRecBeginGroup, elemTag, 0, nullptr);
    if (tag && name)
        EmitOpWithNameAndStr(s, kRecRawAttrStr, "n", name);

    switch (val.type)
    {
    case 1: // ANY_TNIL
        EmitOpWithNameAndStr(s, kRecRawAttrStr, "t", "nil");
        break;
    case 2: // ANY_TBOOLEAN
    {
        const int32_t bv = val.b ? 1 : 0;
        EmitOpWithName(s, kRecRawAttrI32, "v", 4, &bv);
        EmitOpWithNameAndStr(s, kRecRawAttrStr, "t", "b");
        break;
    }
    case 3: // ANY_THANDLE
    {
        const uint32_t hv = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(val.ptr));
        EmitOpWithName(s, kRecRawAttrU32, "v", 4, &hv);
        EmitOpWithNameAndStr(s, kRecRawAttrStr, "t", "h");
        break;
    }
    case 4: // ANY_TNUMBER
        EmitOpWithName(s, kRecRawAttrFloat, "v", 4, &val.number);
        EmitOpWithNameAndStr(s, kRecRawAttrStr, "t", "n");
        break;
    case 5: // ANY_TSTRING
        EmitOpWithNameAndStr(s, kRecRawAttrStr, "v", val.str ? val.str : "");
        EmitOpWithNameAndStr(s, kRecRawAttrStr, "t", "s");
        break;
    case 9: // ANY_TVECTOR
        EmitOpWithName(s, kRecRawAttrVec3, "v", 12, val.vec3);
        EmitOpWithNameAndStr(s, kRecRawAttrStr, "t", "v");
        break;
    case 6: // ANY_TTABLE
    {
        void* tbl = val.table;
        if (!tbl)
        {
            EmitOpWithNameAndStr(s, kRecRawAttrStr, "t", "nil");
            break;
        }
        visited.push_back(tbl);

        // 1. Entity reference check ("id" handle + "__this" handle matching IEntitySystem::GetEntity(id))
        bool isEntity = false;
        uint32_t entityIdVal = 0;
        FastScriptAny anyId{};
        anyId.type = 3; // ANY_THANDLE
        if (ScriptTableGetValueAny(tbl, "id", anyId) && anyId.type == 3 && anyId.ptr != nullptr)
        {
            const uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(anyId.ptr));
            FastScriptAny anyThis{};
            anyThis.type = 3;
            if (ScriptTableGetValueAny(tbl, "__this", anyThis))
            {
                if (anyThis.type == 3)
                {
                    const uint8_t* env = EngineEnv();
                    void* entitySystem = env ? *reinterpret_cast<void* const*>(env + 0x70) : nullptr;
                    if (entitySystem)
                    {
                        using GetEntityFn = void*(__fastcall*)(void*, uint32_t);
                        void* ent = reinterpret_cast<GetEntityFn>((*static_cast<void***>(entitySystem))[8])(entitySystem, id);
                        if (ent == anyThis.ptr)
                            entityIdVal = id;
                    }
                    isEntity = true;
                }
                else if (anyThis.type == 6 && anyThis.table)
                {
                    ScriptTableRelease(anyThis.table);
                }
            }
        }
        else if (anyId.type == 6 && anyId.table)
        {
            ScriptTableRelease(anyId.table);
        }

        if (isEntity)
        {
            EmitOpWithNameAndStr(s, kRecRawAttrStr, "t", "entityId");
            EmitOpWithName(s, kRecRawAttrU32, "v", 4, &entityIdVal);
        }
        else if (IsVectorScriptTable(tbl))
        {
            float vec[3] = {0.0f, 0.0f, 0.0f};
            static const char* const kAxes[3] = {"x", "y", "z"};
            for (int a = 0; a < 3; a++)
            {
                FastScriptAny ax{};
                ax.type = 4; // ANY_TNUMBER
                if (ScriptTableGetValueAny(tbl, kAxes[a], ax) && ax.type == 4)
                    vec[a] = ax.number;
                else if (ax.type == 6 && ax.table)
                    ScriptTableRelease(ax.table);
            }
            EmitOpWithNameAndStr(s, kRecRawAttrStr, "t", "vec");
            EmitOpWithName(s, kRecRawAttrVec3, "v", 12, vec);
        }
        else
        {
            EmitOpWithNameAndStr(s, kRecRawAttrStr, "t", "table");
            const int cnt = ScriptTableCount(tbl);
            if (cnt > 0)
            {
                EmitOpWithName(s, kRecRawAttrI32, "count", 4, &cnt);
                for (int i = 1; i <= cnt; i++)
                {
                    FastScriptAny elem{};
                    ScriptTableGetAtAny(tbl, i, elem);
                    if (elem.type != 7 && elem.type != 8 && elem.type != 0)
                        RecordScriptAny(s, visited, "i", nullptr, elem);
                    if (elem.type == 6 && elem.table)
                        ScriptTableRelease(elem.table);
                }
            }
            else
            {
                FastScriptIterator it;
                ScriptTableBeginIteration(tbl, it);
                while (ScriptTableMoveNext(tbl, it))
                {
                    if (!it.sKey)
                        continue;
                    const size_t klen = strlen(it.sKey);
                    if (klen == 0 || (klen >= 2 && it.sKey[0] == '_' && it.sKey[1] == '_'))
                        continue;
                    FastScriptAny elem{};
                    ScriptTableGetValueAny(tbl, it.sKey, elem);
                    bool skip = (elem.type <= 0 || elem.type == 7 || elem.type == 8 || elem.type > 9);
                    if (!skip && elem.type == 6 && elem.table)
                    {
                        FastScriptAny np{};
                        ScriptTableGetValueAny(elem.table, "__nopersist", np);
                        if (np.type != 1)
                            skip = true;
                        if (np.type == 6 && np.table)
                            ScriptTableRelease(np.table);
                    }
                    if (!skip)
                        RecordScriptAny(s, visited, "te", it.sKey, elem);
                    if (elem.type == 6 && elem.table)
                        ScriptTableRelease(elem.table);
                }
                ScriptTableEndIteration(tbl, it);
            }
        }
        visited.pop_back();
        break;
    }
    default:
        break;
    }

    EmitEndGroup(s);
}

// ---------------------------------------------------------------------------------------------------------
// FastSerializeRecorder 45 virtual slots (strictly matching CrySystem 0x36774948)
// ---------------------------------------------------------------------------------------------------------
inline SectionStream* RecStream(void* self)
{
    return static_cast<FastSerializeRecorder*>(self)->stream;
}

void __fastcall Rec_WriteStringValue(void* self, const char* name, const char* const* buf, uint32_t)
{
    const char* str = buf ? *buf : nullptr;
    if (!str || !str[0])
        return;
    EmitOpWithNameAndStr(RecStream(self), kRecStr, name, str);
}

void __fastcall Rec_NoOpUpdate(void*, void*) {}
void __fastcall Rec_NoOpVoid(void*) {}

void __fastcall Rec_BeginGroup(void* self, const char* name)
{
    EmitOpWithName(RecStream(self), kRecBeginGroup, name, 0, nullptr);
}

bool __fastcall Rec_BeginOptionalGroup(void* self, const char* name, bool condition)
{
    if (!condition)
        return false;
    EmitOpWithName(RecStream(self), kRecBeginGroup, name, 0, nullptr);
    return true;
}

void __fastcall Rec_EndGroup(void* self)
{
    EmitEndGroup(RecStream(self));
}

bool __fastcall Rec_IsReading(void*) { return false; }
bool __fastcall Rec_ShouldCommitValues(void*) { return true; }
int __fastcall Rec_GetTarget(void*) { return 0; } // eST_SaveGame
bool __fastcall Rec_Ok(void*) { return true; }
void __fastcall Rec_ValueNoOp(void*, const char*, void*, uint32_t) {}
void __fastcall Rec_ValueDefNoOp(void*, const char*, void*, const void*) {}

void __fastcall Rec_Value_CTimeValue(void* self, const char* name, const int64_t* x, uint32_t)
{
    EmitOpWithName(RecStream(self), kRecTime, name, 8, x);
}

void __fastcall Rec_Value_ScriptAny(void* self, const char* name, const FastScriptAny* x, uint32_t)
{
    if (!x)
        return;
    std::vector<void*> visited;
    visited.reserve(16);
    RecordScriptAny(RecStream(self), visited, nullptr, name, *x);
}

template <SaveRecOp Op, typename T>
void __fastcall Rec_ValuePod(void* self, const char* name, const T* x, uint32_t)
{
    EmitOpWithName(RecStream(self), Op, name, sizeof(T), x);
}

template <SaveRecOp Op, typename T, size_t Count>
void __fastcall Rec_ValueArr(void* self, const char* name, const T* x, uint32_t)
{
    EmitOpWithName(RecStream(self), Op, name, sizeof(T) * Count, x);
}

void __fastcall Rec_ValueDef_CTimeValue(void* self, const char* name, const int64_t* x, const int64_t* def)
{
    if (*x == *def)
        return;
    EmitOpWithName(RecStream(self), kRecTime, name, 8, x);
}

void __fastcall Rec_ValueDef_ScriptAny(void* self, const char* name, const FastScriptAny* x, const FastScriptAny* def)
{
    if (memcmp(x, def, sizeof(FastScriptAny)) == 0)
        return;
    Rec_Value_ScriptAny(self, name, x, 0);
}

template <SaveRecOp Op, typename T>
void __fastcall Rec_ValueDefPod(void* self, const char* name, const T* x, const T* def)
{
    if (*x == *def)
        return;
    EmitOpWithName(RecStream(self), Op, name, sizeof(T), x);
}

template <SaveRecOp Op, typename T, size_t Count>
void __fastcall Rec_ValueDefArr(void* self, const char* name, const T* x, const T* def)
{
    bool eq = true;
    for (size_t i = 0; i < Count; i++)
        if (!(x[i] == def[i]))
            eq = false;
    if (eq)
        return;
    EmitOpWithName(RecStream(self), Op, name, sizeof(T) * Count, x);
}

void __fastcall Rec_ValueDef_Quat(void* self, const char* name, const float* x, const float* def)
{
    float both[8];
    memcpy(both, x, 16);
    memcpy(both + 4, def, 16);
    EmitOpWithName(RecStream(self), kRecQuatDef, name, sizeof(both), both);
}

const void* const kFastSerVtable[45] = {
    reinterpret_cast<const void*>(&Rec_WriteStringValue),              // 0: ReadStringValue
    reinterpret_cast<const void*>(&Rec_WriteStringValue),              // 1: WriteStringValue
    reinterpret_cast<const void*>(&Rec_NoOpUpdate),                    // 2: Update
    reinterpret_cast<const void*>(&Rec_NoOpVoid),                      // 3: FlagPartialRead
    reinterpret_cast<const void*>(&Rec_BeginGroup),                    // 4: BeginGroup
    reinterpret_cast<const void*>(&Rec_BeginOptionalGroup),            // 5: BeginOptionalGroup
    reinterpret_cast<const void*>(&Rec_EndGroup),                      // 6: EndGroup
    reinterpret_cast<const void*>(&Rec_IsReading),                     // 7: IsReading
    reinterpret_cast<const void*>(&Rec_ShouldCommitValues),            // 8: ShouldCommitValues
    reinterpret_cast<const void*>(&Rec_GetTarget),                     // 9: GetSerializationTarget
    reinterpret_cast<const void*>(&Rec_Ok),                            // 10: Ok
    reinterpret_cast<const void*>(&Rec_ValueNoOp),                     // 11: Value(SNetObjectID)
    reinterpret_cast<const void*>(&Rec_Value_CTimeValue),              // 12: Value(CTimeValue)
    reinterpret_cast<const void*>(&Rec_Value_ScriptAny),               // 13: Value(ScriptAnyValue)
    reinterpret_cast<const void*>(&Rec_ValuePod<kRecU64, uint64_t>),   // 14: Value(uint64)
    reinterpret_cast<const void*>(&Rec_ValuePod<kRecU32, uint32_t>),   // 15: Value(uint32)
    reinterpret_cast<const void*>(&Rec_ValuePod<kRecU16, uint16_t>),   // 16: Value(uint16)
    reinterpret_cast<const void*>(&Rec_ValuePod<kRecU8, uint8_t>),     // 17: Value(uint8)
    reinterpret_cast<const void*>(&Rec_ValuePod<kRecI64, int64_t>),    // 18: Value(int64)
    reinterpret_cast<const void*>(&Rec_ValuePod<kRecI32, int32_t>),    // 19: Value(int32)
    reinterpret_cast<const void*>(&Rec_ValuePod<kRecI16, int16_t>),    // 20: Value(int16)
    reinterpret_cast<const void*>(&Rec_ValuePod<kRecI8, int8_t>),      // 21: Value(int8)
    reinterpret_cast<const void*>(&Rec_ValueArr<kRecAng3, float, 3>),  // 22: Value(Ang3)
    reinterpret_cast<const void*>(&Rec_ValueArr<kRecQuat, float, 4>),  // 23: Value(Quat)
    reinterpret_cast<const void*>(&Rec_ValueArr<kRecVec3, float, 3>),  // 24: Value(Vec3)
    reinterpret_cast<const void*>(&Rec_ValueArr<kRecVec2, float, 2>),  // 25: Value(Vec2)
    reinterpret_cast<const void*>(&Rec_ValuePod<kRecFloat, float>),    // 26: Value(float)
    reinterpret_cast<const void*>(&Rec_ValuePod<kRecBool, uint8_t>),   // 27: Value(bool)
    reinterpret_cast<const void*>(&Rec_ValueDefNoOp),                  // 28: ValueWithDefault(SNetObjectID)
    reinterpret_cast<const void*>(&Rec_ValueDef_CTimeValue),           // 29: ValueWithDefault(CTimeValue)
    reinterpret_cast<const void*>(&Rec_ValueDef_ScriptAny),            // 30: ValueWithDefault(ScriptAnyValue)
    reinterpret_cast<const void*>(&Rec_ValueDefPod<kRecU64, uint64_t>),// 31: ValueWithDefault(uint64)
    reinterpret_cast<const void*>(&Rec_ValueDefPod<kRecU32, uint32_t>),// 32: ValueWithDefault(uint32)
    reinterpret_cast<const void*>(&Rec_ValueDefPod<kRecU16, uint16_t>),// 33: ValueWithDefault(uint16)
    reinterpret_cast<const void*>(&Rec_ValueDefPod<kRecU8, uint8_t>),  // 34: ValueWithDefault(uint8)
    reinterpret_cast<const void*>(&Rec_ValueDefPod<kRecI64, int64_t>), // 35: ValueWithDefault(int64)
    reinterpret_cast<const void*>(&Rec_ValueDefPod<kRecI32, int32_t>), // 36: ValueWithDefault(int32)
    reinterpret_cast<const void*>(&Rec_ValueDefPod<kRecI16, int16_t>), // 37: ValueWithDefault(int16)
    reinterpret_cast<const void*>(&Rec_ValueDefPod<kRecI8, int8_t>),   // 38: ValueWithDefault(int8)
    reinterpret_cast<const void*>(&Rec_ValueDefArr<kRecAng3, float, 3>),// 39: ValueWithDefault(Ang3)
    reinterpret_cast<const void*>(&Rec_ValueDef_Quat),                 // 40: ValueWithDefault(Quat)
    reinterpret_cast<const void*>(&Rec_ValueDefArr<kRecVec3, float, 3>),// 41: ValueWithDefault(Vec3)
    reinterpret_cast<const void*>(&Rec_ValueDefArr<kRecVec2, float, 2>),// 42: ValueWithDefault(Vec2)
    reinterpret_cast<const void*>(&Rec_ValueDefPod<kRecFloat, float>), // 43: ValueWithDefault(float)
    reinterpret_cast<const void*>(&Rec_ValueDefPod<kRecBool, uint8_t>),// 44: ValueWithDefault(bool)
};

// ---------------------------------------------------------------------------------------------------------
// Capture lifecycle & worker replay
// ---------------------------------------------------------------------------------------------------------
using SaveAddSectionFn = void**(__fastcall*)(void*, void**, const char*);
SaveAddSectionFn g_origSaveAddSection = nullptr;
bool g_saveBinOn = false;

int64_t CaptureMainFrameStartTime()
{
    const uint8_t* env = EngineEnv();
    void* timer = env ? *reinterpret_cast<void* const*>(env + 0x28) : nullptr;
    if (!timer)
        return 0;
    using GetFrameStartTimeFn = const int64_t*(__fastcall*)(void*, int64_t*, int);
    int64_t tmp = 0;
    const int64_t* res = reinterpret_cast<GetFrameStartTimeFn>((*static_cast<void***>(timer))[3])(timer, &tmp, 0);
    return res ? *res : tmp;
}

void DestroySaveCapture(SaveCapture* cap)
{
    if (!cap)
        return;
    for (SaveSectionEntry& sec : cap->sections)
    {
        RecycleSaveChunks(sec.stream.head);
        sec.stream.head = sec.stream.tail = nullptr;
        if (sec.stream.heapName)
        {
            HeapFree(GetProcessHeap(), 0, sec.stream.heapName);
            sec.stream.heapName = nullptr;
        }
    }
    delete cap;
}

void** __fastcall HookSaveAddSection(void* save, void** outSer, const char* section)
{
    if (!g_saveBinOn || !save || !outSer || (g_mainThread && GetCurrentThreadId() != g_mainThread))
        return g_origSaveAddSection(save, outSer, section);

    if (g_activeCapture && g_activeCapture->save != save)
    {
        DestroySaveCapture(g_activeCapture);
        g_activeCapture = nullptr;
    }
    if (!g_activeCapture)
    {
        g_activeCapture = new SaveCapture();
        g_activeCapture->save = save;
        g_activeCapture->saveCurTime = CaptureMainFrameStartTime();
    }

    g_activeCapture->sections.emplace_back();
    SaveSectionEntry& entry = g_activeCapture->sections.back();
    memset(&entry.stream, 0, sizeof(entry.stream));
    if (IsStaticModulePtr(section))
    {
        entry.stream.name = section;
    }
    else if (section)
    {
        const size_t n = strlen(section) + 1;
        entry.stream.heapName = static_cast<char*>(HeapAlloc(GetProcessHeap(), 0, n));
        if (entry.stream.heapName)
            memcpy(entry.stream.heapName, section, n);
        entry.stream.name = entry.stream.heapName ? entry.stream.heapName : "";
    }
    entry.recorder.vtable = kFastSerVtable;
    entry.recorder.stream = &entry.stream;
    *outSer = &entry.recorder;
    return outSer;
}

SaveCapture* TakeActiveSaveCapture(void* save)
{
    if (!g_activeCapture || g_activeCapture->save != save)
        return nullptr;
    SaveCapture* cap = g_activeCapture;
    g_activeCapture = nullptr;
    for (SaveSectionEntry& sec : cap->sections)
        sec.stream.Finish();
    return cap;
}

void DiscardActiveSaveCapture()
{
    if (g_activeCapture)
    {
        DestroySaveCapture(g_activeCapture);
        g_activeCapture = nullptr;
    }
}

struct FakeSerString
{
    const char* ptr;
    const char* pad0;
    const char* pad1;
};

void ReplaySaveCapture(void* save, SaveCapture* cap)
{
    if (!cap)
        return;
    const int64_t t0 = Now();
    uint64_t totalBytes = 0;

    for (SaveSectionEntry& sec : cap->sections)
    {
        totalBytes += sec.stream.totalBytes;
        void* realSer = nullptr;
        g_origSaveAddSection(save, &realSer, sec.stream.name);
        if (!realSer)
            continue;

        // CSimpleSerialize<CSerializeXMLWriter> holds CSerializeXMLWriter* at +0x08; writer->m_curTime at +0x08.
        uint8_t* writer = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(realSer) + 8);
        if (writer)
            *reinterpret_cast<int64_t*>(writer + 8) = cap->saveCurTime;

        void* const* vt = *reinterpret_cast<void* const* const*>(realSer);
        using WriteStrFn = void(__fastcall*)(void*, const char*, FakeSerString*, uint32_t);
        using BeginGroupFn = void(__fastcall*)(void*, const char*);
        using EndGroupFn = void(__fastcall*)(void*);
        using ValueFn = void(__fastcall*)(void*, const char*, void*, uint32_t);
        using ValueDefQuatFn = void(__fastcall*)(void*, const char*, void*, const void*);
        using XmlSetAttrStrFn = void(__fastcall*)(void*, const char*, const char*);
        using XmlSetAttrI32Fn = void(__fastcall*)(void*, const char*, int32_t);
        using XmlSetAttrU32Fn = void(__fastcall*)(void*, const char*, uint32_t);
        using XmlSetAttrF32Fn = void(__fastcall*)(void*, const char*, float);
        using XmlSetAttrVec3Fn = void(__fastcall*)(void*, const char*, const float*);

        auto CurrentXmlNode = [writer]() -> void* {
            if (!writer)
                return nullptr;
            auto* const stackBeg = *reinterpret_cast<void***>(writer + 0x10);
            auto* const stackEnd = *reinterpret_cast<void***>(writer + 0x18);
            return (stackEnd > stackBeg) ? *(stackEnd - 1) : nullptr;
        };

        const auto fnWriteStr = reinterpret_cast<WriteStrFn>(vt[1]);
        const auto fnBeginGroup = reinterpret_cast<BeginGroupFn>(vt[4]);
        const auto fnEndGroup = reinterpret_cast<EndGroupFn>(vt[6]);
        const auto fnTime = reinterpret_cast<ValueFn>(vt[12]);
        const auto fnU64 = reinterpret_cast<ValueFn>(vt[14]);
        const auto fnU32 = reinterpret_cast<ValueFn>(vt[15]);
        const auto fnU16 = reinterpret_cast<ValueFn>(vt[16]);
        const auto fnU8 = reinterpret_cast<ValueFn>(vt[17]);
        const auto fnI64 = reinterpret_cast<ValueFn>(vt[18]);
        const auto fnI32 = reinterpret_cast<ValueFn>(vt[19]);
        const auto fnI16 = reinterpret_cast<ValueFn>(vt[20]);
        const auto fnI8 = reinterpret_cast<ValueFn>(vt[21]);
        const auto fnAng3 = reinterpret_cast<ValueFn>(vt[22]);
        const auto fnQuat = reinterpret_cast<ValueFn>(vt[23]);
        const auto fnVec3 = reinterpret_cast<ValueFn>(vt[24]);
        const auto fnVec2 = reinterpret_cast<ValueFn>(vt[25]);
        const auto fnFloat = reinterpret_cast<ValueFn>(vt[26]);
        const auto fnBool = reinterpret_cast<ValueFn>(vt[27]);
        const auto fnQuatDef = reinterpret_cast<ValueDefQuatFn>(vt[40]);

        for (SaveChunk* c = sec.stream.head; c; c = c->next)
        {
            uint8_t* p = c->data;
            uint8_t* const end = c->data + c->used;
            while (p < end)
            {
                const uint8_t rawOp = *p++;
                const uint8_t op = rawOp & 0x7F;
                if (op == kRecEndGroup)
                {
                    fnEndGroup(realSer);
                    continue;
                }
                const char* name = nullptr;
                if (rawOp & kSaveOpInlineName)
                {
                    uint16_t nlen = 0;
                    memcpy(&nlen, p, 2);
                    name = reinterpret_cast<const char*>(p + 2);
                    p += 2 + nlen + 1;
                }
                else
                {
                    memcpy(&name, p, sizeof(const char*));
                    p += sizeof(const char*);
                }

                switch (op)
                {
                case kRecBeginGroup:
                    fnBeginGroup(realSer, name);
                    break;
                case kRecBool:
                {
                    uint8_t v = *p++;
                    fnBool(realSer, name, &v, 0);
                    break;
                }
                case kRecFloat:
                {
                    float v;
                    memcpy(&v, p, 4);
                    p += 4;
                    fnFloat(realSer, name, &v, 0);
                    break;
                }
                case kRecVec2:
                {
                    float v[2];
                    memcpy(v, p, 8);
                    p += 8;
                    fnVec2(realSer, name, v, 0);
                    break;
                }
                case kRecVec3:
                {
                    float v[3];
                    memcpy(v, p, 12);
                    p += 12;
                    fnVec3(realSer, name, v, 0);
                    break;
                }
                case kRecQuat:
                {
                    float v[4];
                    memcpy(v, p, 16);
                    p += 16;
                    fnQuat(realSer, name, v, 0);
                    break;
                }
                case kRecAng3:
                {
                    float v[3];
                    memcpy(v, p, 12);
                    p += 12;
                    fnAng3(realSer, name, v, 0);
                    break;
                }
                case kRecI8:
                {
                    int8_t v = static_cast<int8_t>(*p++);
                    fnI8(realSer, name, &v, 0);
                    break;
                }
                case kRecI16:
                {
                    int16_t v;
                    memcpy(&v, p, 2);
                    p += 2;
                    fnI16(realSer, name, &v, 0);
                    break;
                }
                case kRecI32:
                {
                    int32_t v;
                    memcpy(&v, p, 4);
                    p += 4;
                    fnI32(realSer, name, &v, 0);
                    break;
                }
                case kRecI64:
                {
                    int64_t v;
                    memcpy(&v, p, 8);
                    p += 8;
                    fnI64(realSer, name, &v, 0);
                    break;
                }
                case kRecU8:
                {
                    uint8_t v = *p++;
                    fnU8(realSer, name, &v, 0);
                    break;
                }
                case kRecU16:
                {
                    uint16_t v;
                    memcpy(&v, p, 2);
                    p += 2;
                    fnU16(realSer, name, &v, 0);
                    break;
                }
                case kRecU32:
                {
                    uint32_t v;
                    memcpy(&v, p, 4);
                    p += 4;
                    fnU32(realSer, name, &v, 0);
                    break;
                }
                case kRecU64:
                {
                    uint64_t v;
                    memcpy(&v, p, 8);
                    p += 8;
                    fnU64(realSer, name, &v, 0);
                    break;
                }
                case kRecTime:
                {
                    int64_t v;
                    memcpy(&v, p, 8);
                    p += 8;
                    fnTime(realSer, name, &v, 0);
                    break;
                }
                case kRecStr:
                {
                    uint32_t vlen = 0;
                    memcpy(&vlen, p, 4);
                    const char* str = reinterpret_cast<const char*>(p + 4);
                    p += 4 + vlen + 1;
                    FakeSerString f{str, nullptr, nullptr};
                    fnWriteStr(realSer, name, &f, 0);
                    break;
                }
                case kRecRawAttrStr:
                {
                    uint32_t vlen = 0;
                    memcpy(&vlen, p, 4);
                    const char* str = reinterpret_cast<const char*>(p + 4);
                    p += 4 + vlen + 1;
                    if (void* node = CurrentXmlNode())
                        reinterpret_cast<XmlSetAttrStrFn>((*static_cast<void***>(node))[49])(node, name, str);
                    break;
                }
                case kRecRawAttrI32:
                {
                    int32_t v;
                    memcpy(&v, p, 4);
                    p += 4;
                    if (void* node = CurrentXmlNode())
                        reinterpret_cast<XmlSetAttrI32Fn>((*static_cast<void***>(node))[48])(node, name, v);
                    break;
                }
                case kRecRawAttrU32:
                {
                    uint32_t v;
                    memcpy(&v, p, 4);
                    p += 4;
                    if (void* node = CurrentXmlNode())
                        reinterpret_cast<XmlSetAttrU32Fn>((*static_cast<void***>(node))[47])(node, name, v);
                    break;
                }
                case kRecRawAttrFloat:
                {
                    float v;
                    memcpy(&v, p, 4);
                    p += 4;
                    if (void* node = CurrentXmlNode())
                        reinterpret_cast<XmlSetAttrF32Fn>((*static_cast<void***>(node))[44])(node, name, v);
                    break;
                }
                case kRecRawAttrVec3:
                {
                    float v[3];
                    memcpy(v, p, 12);
                    p += 12;
                    if (void* node = CurrentXmlNode())
                        reinterpret_cast<XmlSetAttrVec3Fn>((*static_cast<void***>(node))[41])(node, name, v);
                    break;
                }
                case kRecQuatDef:
                {
                    float x[4], d[4];
                    memcpy(x, p, 16);
                    memcpy(d, p + 16, 16);
                    p += 32;
                    fnQuatDef(realSer, name, x, d);
                    break;
                }
                default:
                    p = end;
                    break;
                }
            }
        }
    }

    g_saveCaptureBytes += totalBytes;
    g_saveReplayTicks += Now() - t0;
    g_saveCaptures++;
    DestroySaveCapture(cap);
}

} // namespace
