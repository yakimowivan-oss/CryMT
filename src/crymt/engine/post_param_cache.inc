// CryMT engine layer: safe fill-window sync elimination (included by CryMT.cpp).
// Clean-room implementation from shipped CryRenderD3D10.dll 6156 and Wars 6729 disassembly:
//   - No hardcoded 0x38xxxxxx addresses (build_wars.py compatible without manual entries).
//   - Never calls CPostEffectsMgr::GetByName (0x381AF8B0 / Wars 0x381B0860) while async:
//     it writes a non-thread-safe global 1-entry cache (s_lastCrc / s_lastParam).
//     Instead, LookupPostEffectParam walks mgr+0x120 (CRC32) and mgr+0xC0 (STLport RB-tree) read-only.
//   - Never pushes raw const char* parameter names or caller Vec4* pointers into the RT queue;
//     resolves CEffectParam* on Main and copies Vec4 payload into the frame arena.
//   - Excludes all 3 RT-written params found by full CryRenderD3D10 GetByName audit:
//     "Glow_Active", "WaterVolume_Amount", "WaterPuddles_Amount", and guards against RT Reset
//     (rd+0xF18 HDR mode and rd+kRdShaderQuality+9*8 PostProcess shader quality).
//   - Supports CParamBool, CParamInt, unsmoothed CParamFloat (param[0x0C]==0), unsmoothed CParamVec4
//     (param[0x18]==0) for both Get & Set, and queued Set for smoothed CParamFloat / CParamVec4
//     (Get on smoothed params always falls back to WaitIdle so ITimer smoothing runs on idle state).
//   - Verifies exact machine-code bytes for CTexture::8, CShader::0, CShader::22, CRenderMesh::57.

namespace
{
bool g_fillSyncVerify = false;
bool g_fillFastGetter[kRendererMethodMax];
bool g_meshFastSlot57 = false;

int g_postSetFloatMethod = -1;
int g_postSetVec4Method = -1;
int g_postGetFloatMethod = -1;
int g_postGetVec4Method = -1;
uintptr_t g_paramBoolVt = 0;
uintptr_t g_paramIntVt = 0;
uintptr_t g_paramFloatVt = 0;
uintptr_t g_paramVec4Vt = 0;
void* g_paramBoolSetOrig = nullptr;
void* g_paramIntSetOrig = nullptr;
void* g_paramFloatSetOrig = nullptr;
void* g_paramVec4SetOrig = nullptr;
uintptr_t g_postEffectsMgr = 0;
using PostGetByNameFn = uint8_t*(__fastcall*)(uintptr_t mgr, const char* name);
PostGetByNameFn g_origPostGetByName = nullptr;
bool g_postSigOk = false;
bool g_postVec4SigOk = false;
bool g_postSelfTestDone = false;
bool g_postFastReady = false;
uint8_t* g_rtWrittenParams[3] = {}; // Glow_Active, WaterVolume_Amount, WaterPuddles_Amount
int g_postSnapHdr = 0;
int g_postSnapPpQual = 0;
bool g_postSnapValid = false;

struct PostShadowEntry
{
    uint8_t* param;
    uintptr_t vt;
    uint32_t bits[4];
    bool isVec4;
    bool isSmoothed;
};
constexpr int kPostShadowMax = 128;
PostShadowEntry g_postShadow[kPostShadowMax];
int g_postShadowCount = 0;

std::atomic<uint64_t> g_postSetFastHits{0};
std::atomic<uint64_t> g_postSetSmoothedHits{0};
std::atomic<uint64_t> g_postGetFastHits{0};
std::atomic<uint64_t> g_postFallbackCalls{0};
std::atomic<uint64_t> g_postVerifyCalls{0};
std::atomic<uint64_t> g_postVerifyMismatches{0};
std::atomic<uint64_t> g_fillSyncGetterFast{0};
std::atomic<uint64_t> g_fillSyncMeshStreamFast{0};
std::atomic<uint64_t> g_viewVerifyCalls{0};
std::atomic<uint64_t> g_viewVerifyMismatches{0};
char g_postSelfTestMsg[96] = "pending";

uint32_t PartPostBoolNormBits(uint32_t rawBits)
{
    const bool daz = (_mm_getcsr() & 0x0040u) != 0;
    const uint32_t absBits = rawBits & 0x7FFFFFFFu;
    // ucomiss xmm1, [0.0f]; je zero -> ZF=1 on unordered NaN, +/-0.0f, and denormals when DAZ=1.
    const bool zf1 = (absBits > 0x7F800000u) || (absBits == 0u) || (daz && (absBits & 0x7F800000u) == 0u);
    const float norm = zf1 ? 0.0f : 1.0f;
    uint32_t out = 0;
    memcpy(&out, &norm, 4);
    return out;
}

uint32_t PartPostIntNormBits(uint32_t rawBits)
{
    float f = 0.0f;
    memcpy(&f, &rawBits, 4);
    const int iv = _mm_cvtt_ss2si(_mm_set_ss(f));
    const float norm = _mm_cvtss_f32(_mm_cvt_si2ss(_mm_setzero_ps(), iv));
    uint32_t out = 0;
    memcpy(&out, &norm, 4);
    return out;
}

uint32_t PostParamReadRealBits(const uint8_t* param, uintptr_t vt)
{
    if (vt == g_paramBoolVt)
    {
        const float v = static_cast<float>(*reinterpret_cast<const uint8_t*>(param + 0x08));
        uint32_t b = 0;
        memcpy(&b, &v, 4);
        return b;
    }
    if (vt == g_paramIntVt)
    {
        const int32_t iv = *reinterpret_cast<const int32_t*>(param + 0x08);
        const float v = _mm_cvtss_f32(_mm_cvt_si2ss(_mm_setzero_ps(), iv));
        uint32_t b = 0;
        memcpy(&b, &v, 4);
        return b;
    }
    return *reinterpret_cast<const uint32_t*>(param + 0x08);
}

struct PostLookupResult
{
    uint8_t* param;
    bool ok;
};

// Thread-safe read-only replica of CPostEffectsMgr::GetByName (6156 0x381AF8B0 / Wars 0x381B0860):
// touches no global 1-entry cache.
PostLookupResult LookupPostEffectParam(const char* name)
{
    if (!g_postEffectsMgr)
        return {nullptr, false};
    uint32_t crc = 0;
    if (name && name[0])
    {
        crc = 0xFFFFFFFFu;
        const auto* tbl = reinterpret_cast<const uint32_t*>(g_postEffectsMgr + 0x120);
        for (const auto* s = reinterpret_cast<const uint8_t*>(name); *s; ++s)
        {
            uint8_t ch = *s;
            if (static_cast<uint8_t>(ch - 'a') <= 25u)
                ch = static_cast<uint8_t>(ch - 0x20u);
            crc = tbl[(crc ^ ch) & 0xFFu] ^ (crc >> 8);
        }
        crc = ~crc;
    }
    const auto* header = reinterpret_cast<const uint8_t*>(g_postEffectsMgr + 0xC0);
    const auto* y = header;
    const auto* x = *reinterpret_cast<const uint8_t* const*>(header + 0x08);
    int steps = 0;
    while (x)
    {
        if (++steps > 32)
            return {nullptr, false};
        const uint32_t key = *reinterpret_cast<const uint32_t*>(x + 0x20);
        if (key >= crc)
        {
            y = x;
            x = *reinterpret_cast<const uint8_t* const*>(x + 0x10);
        }
        else
        {
            x = *reinterpret_cast<const uint8_t* const*>(x + 0x18);
        }
    }
    if (y == header || crc < *reinterpret_cast<const uint32_t*>(y + 0x20))
        return {nullptr, true};
    return {*reinterpret_cast<uint8_t* const*>(y + 0x28), true};
}

bool PostParamSnapshotMatches()
{
    if (!g_postSnapValid || !g_renderer)
        return false;
    return *reinterpret_cast<const int*>(g_renderer + 0xF18) == g_postSnapHdr &&
           *reinterpret_cast<const int*>(g_renderer + kRdShaderQuality + 9 * 8) == g_postSnapPpQual;
}

bool IsRtWrittenParam(const uint8_t* param)
{
    for (const uint8_t* p : g_rtWrittenParams)
        if (p && p == param)
            return true;
    return false;
}

bool PostParamShadowUpsert(uint8_t* param, uintptr_t vt, const uint32_t bits[4], bool isVec4, bool isSmoothed)
{
    for (int i = 0; i < g_postShadowCount; i++)
    {
        if (g_postShadow[i].param == param)
        {
            memcpy(g_postShadow[i].bits, bits, 16);
            g_postShadow[i].isVec4 = isVec4;
            g_postShadow[i].isSmoothed = isSmoothed;
            return true;
        }
    }
    if (g_postShadowCount >= kPostShadowMax)
        return false;
    PostShadowEntry& e = g_postShadow[g_postShadowCount++];
    e.param = param;
    e.vt = vt;
    memcpy(e.bits, bits, 16);
    e.isVec4 = isVec4;
    e.isSmoothed = isSmoothed;
    return true;
}

bool PostParamShadowFind(const uint8_t* param, uint32_t outBits[4])
{
    for (int i = 0; i < g_postShadowCount; i++)
    {
        if (g_postShadow[i].param == param)
        {
            if (g_postShadow[i].isSmoothed)
                return false;
            memcpy(outBits, g_postShadow[i].bits, 16);
            return true;
        }
    }
    return false;
}

} // namespace

bool FillSyncOptOn()
{
    static const bool base = [] {
        wchar_t v[8] = {};
        if (GetEnvironmentVariableW(L"CRYMT_FILLSYNC", v, 8))
            return _wtoi(v) != 0;
        return true;
    }();
    static const bool verifyInit = [] {
        wchar_t v[8] = {};
        g_fillSyncVerify = GetEnvironmentVariableW(L"CRYMT_FILLSYNC_VERIFY", v, 8) && _wtoi(v) != 0;
        return g_fillSyncVerify;
    }();
    (void)verifyInit;
    const int live = g_giControl.fillSyncOpt.load(std::memory_order_relaxed);
    return live >= 0 ? live != 0 : base;
}

bool CryMTFillSyncVerifyOn()
{
    FillSyncOptOn();
    return g_fillSyncVerify;
}

bool CryMTFillSyncIsFastGetter(int method)
{
    return method >= 0 && method < kRendererMethodMax && g_fillFastGetter[method];
}

bool CryMTFillSyncMeshSlot57()
{
    return g_meshFastSlot57;
}

void CryMTFillSyncNoteGetterFast()
{
    g_fillSyncGetterFast.fetch_add(1, std::memory_order_relaxed);
}

void CryMTFillSyncNoteMeshStreamFast()
{
    g_fillSyncMeshStreamFast.fetch_add(1, std::memory_order_relaxed);
}

void CryMTViewVerifyNote(int slot, bool match, const char* detail)
{
    g_viewVerifyCalls.fetch_add(1, std::memory_order_relaxed);
    if (!match)
    {
        g_viewVerifyMismatches.fetch_add(1, std::memory_order_relaxed);
        FocusLog("fillSync VERIFY mismatch (view slot %d): %s", slot, detail ? detail : "");
    }
}

void CryMTFillSyncSetMode(int mode)
{
    const int m = mode != 0 ? 1 : 0;
    if (m == 0)
        g_postShadowCount = 0;
    g_giControl.fillSyncOpt.store(m, std::memory_order_release);
}

void CryMTPostParamOnAsyncBegin(const uint8_t* renderer)
{
    if (!renderer)
    {
        g_postSnapValid = false;
        return;
    }
    g_postSnapHdr = *reinterpret_cast<const int*>(renderer + 0xF18);
    g_postSnapPpQual = *reinterpret_cast<const int*>(renderer + kRdShaderQuality + 9 * 8);
    g_postSnapValid = true;
}

void CryMTPostParamOnWaitIdle()
{
    if (g_fillSyncVerify && g_postShadowCount > 0)
    {
        for (int i = 0; i < g_postShadowCount; i++)
        {
            const PostShadowEntry& e = g_postShadow[i];
            if (e.isSmoothed)
                continue; // RT accumulates smoothed targets (+0x14/+0x18 or +0x2C..+0x3C) until EF_EndEf3D's GetParam
            if (e.isVec4)
            {
                const bool ok = memcmp(e.param + 0x08, e.bits, 16) == 0;
                g_postVerifyCalls.fetch_add(1, std::memory_order_relaxed);
                if (!ok)
                {
                    g_postVerifyMismatches.fetch_add(1, std::memory_order_relaxed);
                    FocusLog("fillSync VERIFY mismatch (post SetVec4): param=%p", static_cast<void*>(e.param));
                }
            }
            else
            {
                const uint32_t realBits = PostParamReadRealBits(e.param, e.vt);
                g_postVerifyCalls.fetch_add(1, std::memory_order_relaxed);
                if (realBits != e.bits[0])
                {
                    g_postVerifyMismatches.fetch_add(1, std::memory_order_relaxed);
                    FocusLog("fillSync VERIFY mismatch (post SetParam): param=%p shadow=%08x real=%08x",
                             static_cast<void*>(e.param), e.bits[0], realBits);
                }
            }
        }
    }
    g_postShadowCount = 0;
}

void CryMTFillSyncInitClasses()
{
    memset(g_fillFastGetter, 0, sizeof(g_fillFastGetter));
    g_meshFastSlot57 = false;
    g_postSigOk = false;
    g_postVec4SigOk = false;
    g_postFastReady = false;
    g_postSelfTestDone = false;
    g_postSetFloatMethod = -1;
    g_postSetVec4Method = -1;
    g_postGetFloatMethod = -1;
    g_postGetVec4Method = -1;

    static constexpr uint8_t kMovEax14Ret[4] = {0x8B, 0x41, 0x14, 0xC3};
    static constexpr uint8_t kMovEax44Ret[4] = {0x8B, 0x41, 0x44, 0xC3};
    static constexpr uint8_t kMovRax128Ret[8] = {0x48, 0x8B, 0x81, 0x28, 0x01, 0x00, 0x00, 0xC3};

    int gettersOk = 0;
    for (const RendererClass& cls : g_rendererClasses)
    {
        if (strcmp(cls.name, ".?AUCSystemEventListner_Render@@") == 0)
            g_renderSysEventReason = kMethodReasonBase + cls.first;
        else if (strcmp(cls.name, ".?AVCTexture@@") == 0 && cls.count > 8)
        {
            const auto* fn = reinterpret_cast<const uint8_t*>(g_methodOrig[cls.first + 8]);
            if (memcmp(fn, kMovEax14Ret, sizeof(kMovEax14Ret)) == 0)
            {
                g_fillFastGetter[cls.first + 8] = true;
                gettersOk++;
            }
        }
        else if (strcmp(cls.name, ".?AVCShader@@") == 0)
        {
            const auto* fn0 = reinterpret_cast<const uint8_t*>(g_methodOrig[cls.first + 0]);
            if (memcmp(fn0, kMovEax14Ret, sizeof(kMovEax14Ret)) == 0)
            {
                g_fillFastGetter[cls.first + 0] = true;
                gettersOk++;
            }
            if (cls.count > 22)
            {
                const auto* fn22 = reinterpret_cast<const uint8_t*>(g_methodOrig[cls.first + 22]);
                if (memcmp(fn22, kMovEax44Ret, sizeof(kMovEax44Ret)) == 0)
                {
                    g_fillFastGetter[cls.first + 22] = true;
                    gettersOk++;
                }
            }
        }
        else if (strcmp(cls.name, ".?AUCRenderMesh@@") == 0 && cls.count > 57)
        {
            const auto* fn57 = reinterpret_cast<const uint8_t*>(g_methodOrig[cls.first + 57]);
            if (memcmp(fn57, kMovRax128Ret, sizeof(kMovRax128Ret)) == 0)
            {
                g_meshFastSlot57 = true;
                gettersOk++;
            }
        }
        else if (strcmp(cls.name, ".?AVCREPostProcess@@") == 0 && cls.count == 28)
        {
            g_postSetFloatMethod = cls.first + 22;
            g_postSetVec4Method = cls.first + 23;
            g_postGetFloatMethod = cls.first + 25;
            g_postGetVec4Method = cls.first + 26;
        }
        else if (strcmp(cls.name, ".?AVCParamBool@NPostEffects@@") == 0 && cls.count == 10)
        {
            g_paramBoolVt = cls.vtable;
            g_paramBoolSetOrig = reinterpret_cast<void*>(g_methodOrig[cls.first + 2]);
        }
        else if (strcmp(cls.name, ".?AVCParamInt@NPostEffects@@") == 0 && cls.count == 10)
        {
            g_paramIntVt = cls.vtable;
            g_paramIntSetOrig = reinterpret_cast<void*>(g_methodOrig[cls.first + 2]);
        }
        else if (strcmp(cls.name, ".?AVCParamFloat@NPostEffects@@") == 0 && cls.count == 10)
        {
            g_paramFloatVt = cls.vtable;
            g_paramFloatSetOrig = reinterpret_cast<void*>(g_methodOrig[cls.first + 2]);
        }
        else if (strcmp(cls.name, ".?AVCParamVec4@NPostEffects@@") == 0 && cls.count == 10)
        {
            g_paramVec4Vt = cls.vtable;
            g_paramVec4SetOrig = reinterpret_cast<void*>(g_methodOrig[cls.first + 3]);
        }
    }

    bool sigOk = g_postSetFloatMethod >= 0 && g_postGetFloatMethod >= 0 &&
                 g_paramBoolVt && g_paramIntVt && g_paramFloatVt &&
                 g_paramBoolSetOrig && g_paramIntSetOrig && g_paramFloatSetOrig;
    bool vec4Ok = false;
    if (sigOk)
    {
        const auto* fn22 = reinterpret_cast<const uint8_t*>(g_methodOrig[g_postSetFloatMethod]);
        const auto* fn25 = reinterpret_cast<const uint8_t*>(g_methodOrig[g_postGetFloatMethod]);
        // fn22: sub rsp,0x38 (+0); lea rcx,[rip+disp] (+4); ... call GetByName (+19); ... call [rax+0x10] (+51)
        const bool ok22 = fn22[0] == 0x48 && fn22[1] == 0x83 && fn22[2] == 0xEC && fn22[3] == 0x38 &&
                          fn22[4] == 0x48 && fn22[5] == 0x8D && fn22[6] == 0x0D &&
                          fn22[19] == 0xE8 &&
                          fn22[51] == 0xFF && fn22[52] == 0x50 && fn22[53] == 0x10;
        // fn25: push rbx; sub rsp,0x20 (+0); lea rcx,[rip+disp] (+6); ... call GetByName (+16); ... call [rdx+0x38] (+32)
        const bool ok25 = fn25[0] == 0x40 && fn25[1] == 0x53 && fn25[2] == 0x48 && fn25[3] == 0x83 && fn25[4] == 0xEC && fn25[5] == 0x20 &&
                          fn25[6] == 0x48 && fn25[7] == 0x8D && fn25[8] == 0x0D &&
                          fn25[16] == 0xE8 &&
                          fn25[32] == 0xFF && fn25[33] == 0x52 && fn25[34] == 0x38;
        sigOk = ok22 && ok25;
        if (sigOk)
        {
            int32_t d22 = 0, r22 = 0, d25 = 0, r25 = 0;
            memcpy(&d22, fn22 + 7, 4);
            memcpy(&r22, fn22 + 20, 4);
            memcpy(&d25, fn25 + 9, 4);
            memcpy(&r25, fn25 + 17, 4);
            const uintptr_t mgr22 = reinterpret_cast<uintptr_t>(fn22 + 11) + d22;
            const uintptr_t mgr25 = reinterpret_cast<uintptr_t>(fn25 + 13) + d25;
            const uintptr_t gbn22 = reinterpret_cast<uintptr_t>(fn22 + 24) + r22;
            const uintptr_t gbn25 = reinterpret_cast<uintptr_t>(fn25 + 21) + r25;
            sigOk = mgr22 == mgr25 && gbn22 == gbn25 &&
                    gbn22 - kRenderBase < kRenderSize &&
                    mgr22 - kRenderBase < kRenderSize;
            if (sigOk)
            {
                g_postEffectsMgr = mgr22;
                g_origPostGetByName = reinterpret_cast<PostGetByNameFn>(gbn22);
                const auto* gbn = reinterpret_cast<const uint8_t*>(gbn22);
                // Verify CRC32 table offset (+0x120 at +0x43) and RB-tree header offset (+0xC0 at +0x6E).
                static constexpr uint8_t kCrcOff[4] = {0x20, 0x01, 0x00, 0x00};
                static constexpr uint8_t kMapOff[4] = {0xC0, 0x00, 0x00, 0x00};
                sigOk = memcmp(gbn + 0x43, kCrcOff, 4) == 0 && memcmp(gbn + 0x6E, kMapOff, 4) == 0;
            }
        }
        if (sigOk)
        {
            const auto* bSet = static_cast<const uint8_t*>(g_paramBoolSetOrig);
            const auto* iSet = static_cast<const uint8_t*>(g_paramIntSetOrig);
            const auto* fSet = static_cast<const uint8_t*>(g_paramFloatSetOrig);
            static constexpr uint8_t kBoolTail[12] = {0x74, 0x05, 0xC6, 0x41, 0x08, 0x01, 0xC3, 0xC6, 0x41, 0x08, 0x00, 0xC3};
            static constexpr uint8_t kIntHead[8] = {0xF3, 0x0F, 0x2C, 0xC1, 0x89, 0x41, 0x08, 0xC3};
            static constexpr uint8_t kFloatHead[6] = {0x80, 0x79, 0x0C, 0x00, 0x74, 0x48};
            static constexpr uint8_t kFloatFast[6] = {0xF3, 0x0F, 0x11, 0x49, 0x08, 0xC3};
            const bool bOk = bSet[0] == 0x0F && bSet[1] == 0x2E && bSet[2] == 0x0D && memcmp(bSet + 7, kBoolTail, sizeof(kBoolTail)) == 0;
            const bool iOk = memcmp(iSet, kIntHead, sizeof(kIntHead)) == 0;
            const bool fOk = memcmp(fSet, kFloatHead, sizeof(kFloatHead)) == 0 && memcmp(fSet + 0x4E, kFloatFast, sizeof(kFloatFast)) == 0;
            sigOk = bOk && iOk && fOk;
        }
        if (sigOk && g_postSetVec4Method >= 0 && g_postGetVec4Method >= 0 && g_paramVec4Vt && g_paramVec4SetOrig)
        {
            const auto* fn23 = reinterpret_cast<const uint8_t*>(g_methodOrig[g_postSetVec4Method]);
            const auto* fn26 = reinterpret_cast<const uint8_t*>(g_methodOrig[g_postGetVec4Method]);
            const auto* v4Set = static_cast<const uint8_t*>(g_paramVec4SetOrig);
            static constexpr uint8_t kFn23Head[9] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8D, 0x0D};
            static constexpr uint8_t kFn26Head[9] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8D, 0x0D};
            static constexpr uint8_t kV4Head[10] = {0x80, 0x79, 0x18, 0x00, 0x0F, 0x84, 0xD2, 0x00, 0x00, 0x00};
            static constexpr uint8_t kV4Fast[11] = {0x8B, 0x02, 0x89, 0x41, 0x08, 0x8B, 0x42, 0x04, 0x89, 0x41, 0x0C};
            const bool ok23 = memcmp(fn23, kFn23Head, 9) == 0 && fn23[16] == 0xE8 &&
                              fn23[44] == 0xFF && fn23[45] == 0x50 && fn23[46] == 0x18;
            const bool ok26 = memcmp(fn26, kFn26Head, 9) == 0 && fn26[16] == 0xE8 &&
                              fn26[37] == 0x41 && fn26[38] == 0xFF && fn26[39] == 0x51 && fn26[40] == 0x40;
            if (ok23 && ok26 && memcmp(v4Set, kV4Head, sizeof(kV4Head)) == 0 && memcmp(v4Set + 0xDC, kV4Fast, sizeof(kV4Fast)) == 0)
            {
                int32_t d23 = 0, r23 = 0, d26 = 0, r26 = 0;
                memcpy(&d23, fn23 + 9, 4);
                memcpy(&r23, fn23 + 17, 4);
                memcpy(&d26, fn26 + 9, 4);
                memcpy(&r26, fn26 + 17, 4);
                const uintptr_t mgr23 = reinterpret_cast<uintptr_t>(fn23 + 13) + d23;
                const uintptr_t mgr26 = reinterpret_cast<uintptr_t>(fn26 + 13) + d26;
                const uintptr_t gbn23 = reinterpret_cast<uintptr_t>(fn23 + 21) + r23;
                const uintptr_t gbn26 = reinterpret_cast<uintptr_t>(fn26 + 21) + r26;
                vec4Ok = mgr23 == g_postEffectsMgr && mgr26 == g_postEffectsMgr &&
                         gbn23 == reinterpret_cast<uintptr_t>(g_origPostGetByName) &&
                         gbn26 == reinterpret_cast<uintptr_t>(g_origPostGetByName);
            }
        }
    }
    g_postSigOk = sigOk;
    g_postVec4SigOk = vec4Ok;
    char line[192];
    sprintf_s(line, "fill sync: getters=%d/4, post-effect parameter cache %s (vec4=%s, sysEvent reason %d)",
              gettersOk, sigOk ? "armed" : "NOT armed (signature mismatch)", vec4Ok ? "armed" : "off", g_renderSysEventReason);
    SetupLog(line);
}

// Called on Main in HookEndEf3D right after WaitIdle(295) (render thread guaranteed idle).
void CryMTPostParamIdleSelfTest()
{
    if (!g_postSigOk || g_postSelfTestDone || !g_postEffectsMgr || !g_origPostGetByName)
        return;
    if (*reinterpret_cast<const uintptr_t*>(g_postEffectsMgr + 0xC8) == 0)
        return;
    g_postSelfTestDone = true;
    static const char* const kNames[9] = {
        "SunShafts_Active",
        "ColorGrading_GrainAmount",
        "Glow_Active",
        "WaterPuddles_Amount",
        "WaterVolume_Amount",
        "NightVision_Active",
        "Global_User_ColorC",
        "clr_ColorGrading_SelectiveColor",
        "__CryMT_NoSuch__",
    };
    int pass = 0;
    for (const char* name : kNames)
    {
        uint8_t* real = g_origPostGetByName(g_postEffectsMgr, name);
        const PostLookupResult ours = LookupPostEffectParam(name);
        if (ours.ok && ours.param == real)
            pass++;
        else
            FocusLog("postEffect self-test MISMATCH '%s': real=%p ours=%p ok=%d", name, static_cast<void*>(real),
                     static_cast<void*>(ours.param), ours.ok ? 1 : 0);
    }
    const PostLookupResult sun = LookupPostEffectParam("SunShafts_Active");
    const PostLookupResult glow = LookupPostEffectParam("Glow_Active");
    const PostLookupResult wvol = LookupPostEffectParam("WaterVolume_Amount");
    const PostLookupResult wpud = LookupPostEffectParam("WaterPuddles_Amount");
    g_rtWrittenParams[0] = glow.ok ? glow.param : nullptr;
    g_rtWrittenParams[1] = wvol.ok ? wvol.param : nullptr;
    g_rtWrittenParams[2] = wpud.ok ? wpud.param : nullptr;
    const bool ready = pass == 9 && sun.ok && sun.param && g_rtWrittenParams[0] != nullptr;
    g_postFastReady = ready;
    sprintf_s(g_postSelfTestMsg, "%s (%d/9)", ready ? "PASS" : "FAIL", pass);
    FocusLog("postEffect self-test: %s (rtWrite=%p,%p,%p)", g_postSelfTestMsg,
             static_cast<void*>(g_rtWrittenParams[0]), static_cast<void*>(g_rtWrittenParams[1]),
             static_cast<void*>(g_rtWrittenParams[2]));
}

int CryMTPostParamFillHook(int method, uintptr_t ret, uint64_t* frame)
{
    (void)ret;
    if (!g_async || !g_postFastReady || !FillSyncOptOn())
        return 0;
    const bool isSetF = method == g_postSetFloatMethod;
    const bool isGetF = method == g_postGetFloatMethod;
    const bool isSetV4 = g_postVec4SigOk && method == g_postSetVec4Method;
    const bool isGetV4 = g_postVec4SigOk && method == g_postGetVec4Method;
    if (!isSetF && !isGetF && !isSetV4 && !isGetV4)
        return 0;
    if (!PostParamSnapshotMatches())
    {
        g_postFallbackCalls.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const char* name = reinterpret_cast<const char*>(frame[2]);
    const PostLookupResult lr = LookupPostEffectParam(name);
    if (!lr.ok)
    {
        g_postFallbackCalls.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    uint8_t* param = lr.param;
    if (!param)
    {
        if (isSetF || isSetV4)
            g_postSetFastHits.fetch_add(1, std::memory_order_relaxed);
        else
            g_postGetFastHits.fetch_add(1, std::memory_order_relaxed);
        return 1; // thunk returns 0; Get leaves output buffer untouched
    }
    if (IsRtWrittenParam(param))
    {
        g_postFallbackCalls.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(param);

    // Vec4 Set / Get (slots 23 / 26)
    if (isSetV4)
    {
        const auto* srcVec = reinterpret_cast<const uint32_t*>(frame[1]);
        if (vt != g_paramVec4Vt || !srcVec)
        {
            g_postFallbackCalls.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        auto* vecCopy = static_cast<uint32_t*>(ArenaAllocPublic(16));
        if (!vecCopy)
        {
            g_postFallbackCalls.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        memcpy(vecCopy, srcVec, 16);
        const bool smoothed = *reinterpret_cast<const uint8_t*>(param + 0x18) != 0;
        if (!PostParamShadowUpsert(param, vt, vecCopy, true, smoothed))
        {
            g_postFallbackCalls.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        Command& c = BeginCommand(0);
        c.slot = kMethodReasonBase + method;
        c.target = g_paramVec4SetOrig;
        c.regs = {};
        c.regs.rcx = reinterpret_cast<uintptr_t>(param);
        c.regs.rdx = reinterpret_cast<uintptr_t>(vecCopy);
        c.regs.r8 = 0;
        memset(c.stack, 0, sizeof(c.stack));
        PublishCommand();
        g_postSetFastHits.fetch_add(1, std::memory_order_relaxed);
        if (smoothed)
            g_postSetSmoothedHits.fetch_add(1, std::memory_order_relaxed);
        return 2; // thunk returns 1
    }
    if (isGetV4)
    {
        auto* outVec = reinterpret_cast<uint32_t*>(frame[1]);
        if (vt != g_paramVec4Vt || !outVec || *reinterpret_cast<const uint8_t*>(param + 0x18) != 0)
        {
            g_postFallbackCalls.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        uint32_t fastVec[4];
        if (!PostParamShadowFind(param, fastVec))
            memcpy(fastVec, param + 0x08, 16);
        if (g_fillSyncVerify)
        {
            WaitIdlePublic(kMethodReasonBase + method);
            reinterpret_cast<void(__fastcall*)(uintptr_t, const char*, uint32_t*)>(g_methodOrig[method])(frame[3], name, outVec);
            g_postVerifyCalls.fetch_add(1, std::memory_order_relaxed);
            if (memcmp(outVec, fastVec, 16) != 0)
            {
                g_postVerifyMismatches.fetch_add(1, std::memory_order_relaxed);
                FocusLog("fillSync VERIFY mismatch (post GetVec4 '%s')", name ? name : "(null)");
            }
            return 1;
        }
        memcpy(outVec, fastVec, 16);
        g_postGetFastHits.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }

    // Float Set / Get (slots 22 / 25)
    void* setOrig = nullptr;
    bool smoothed = false;
    if (vt == g_paramBoolVt)
        setOrig = g_paramBoolSetOrig;
    else if (vt == g_paramIntVt)
        setOrig = g_paramIntSetOrig;
    else if (vt == g_paramFloatVt)
    {
        smoothed = *reinterpret_cast<const uint8_t*>(param + 0x0C) != 0;
        if (smoothed && isGetF)
        {
            g_postFallbackCalls.fetch_add(1, std::memory_order_relaxed);
            return 0; // smoothed Get mutates via ITimer; sync & flush queued Sets first
        }
        setOrig = g_paramFloatSetOrig;
    }
    else
    {
        g_postFallbackCalls.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    if (isSetF)
    {
        // EmitFillThunk saves xmm2 at frame - 0x28.
        uint32_t rawBits = 0;
        memcpy(&rawBits, reinterpret_cast<const uint8_t*>(frame) - 0x28, 4);
        const uint32_t normBits = vt == g_paramBoolVt ? PartPostBoolNormBits(rawBits)
                                : vt == g_paramIntVt  ? PartPostIntNormBits(rawBits)
                                                      : rawBits;
        const uint32_t entryBits[4] = {normBits, 0, 0, 0};
        if (!PostParamShadowUpsert(param, vt, entryBits, false, smoothed))
        {
            g_postFallbackCalls.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        Command& c = BeginCommand(0);
        c.slot = kMethodReasonBase + method;
        c.target = setOrig;
        c.regs = {};
        c.regs.rcx = reinterpret_cast<uintptr_t>(param);
        memcpy(c.regs.xmm[1], &rawBits, 4);
        c.regs.r8 = 0;
        memset(c.stack, 0, sizeof(c.stack));
        PublishCommand();
        g_postSetFastHits.fetch_add(1, std::memory_order_relaxed);
        if (smoothed)
            g_postSetSmoothedHits.fetch_add(1, std::memory_order_relaxed);
        return 2; // thunk returns 1 (matches 0x38129700 / Wars 0x381296A0)
    }

    auto* outPtr = reinterpret_cast<uint32_t*>(frame[1]);
    if (!outPtr)
    {
        g_postFallbackCalls.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    uint32_t fastVec[4] = {};
    const uint32_t fastBits = PostParamShadowFind(param, fastVec) ? fastVec[0] : PostParamReadRealBits(param, vt);
    if (g_fillSyncVerify)
    {
        WaitIdlePublic(kMethodReasonBase + method);
        reinterpret_cast<void(__fastcall*)(uintptr_t, const char*, uint32_t*)>(g_methodOrig[method])(frame[3], name, outPtr);
        g_postVerifyCalls.fetch_add(1, std::memory_order_relaxed);
        if (*outPtr != fastBits)
        {
            g_postVerifyMismatches.fetch_add(1, std::memory_order_relaxed);
            FocusLog("fillSync VERIFY mismatch (post GetParam '%s'): fast=%08x real=%08x", name ? name : "(null)", fastBits, *outPtr);
        }
        return 1;
    }
    *outPtr = fastBits;
    g_postGetFastHits.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

void CryMTFillSyncResetStats()
{
    g_fillSyncSysEventFast.store(0, std::memory_order_relaxed);
    g_fillSyncGetterFast.store(0, std::memory_order_relaxed);
    g_fillSyncMeshStreamFast.store(0, std::memory_order_relaxed);
    g_postSetFastHits.store(0, std::memory_order_relaxed);
    g_postSetSmoothedHits.store(0, std::memory_order_relaxed);
    g_postGetFastHits.store(0, std::memory_order_relaxed);
    g_postFallbackCalls.store(0, std::memory_order_relaxed);
    g_postVerifyCalls.store(0, std::memory_order_relaxed);
    g_postVerifyMismatches.store(0, std::memory_order_relaxed);
    g_viewVerifyCalls.store(0, std::memory_order_relaxed);
    g_viewVerifyMismatches.store(0, std::memory_order_relaxed);
}

void CryMTFillSyncWriteStats(FILE* f, double frames)
{
    fprintf(f, "fillSyncOpt: mode=%d verify=%d postSelfTest=\"%s\" sysEvFast=%llu getterFast=%llu meshStreamFast=%llu "
               "postSet=%llu (smooth=%llu) postGet=%llu postFallback=%llu (%.2f/f) postVerify=%llu mismatches=%llu viewVerify=%llu mismatches=%llu\n",
            FillSyncOptOn() ? 1 : 0, g_fillSyncVerify ? 1 : 0, g_postSelfTestMsg,
            static_cast<unsigned long long>(g_fillSyncSysEventFast.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_fillSyncGetterFast.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_fillSyncMeshStreamFast.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_postSetFastHits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_postSetSmoothedHits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_postGetFastHits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_postFallbackCalls.load(std::memory_order_relaxed)),
            static_cast<double>(g_postSetFastHits.load(std::memory_order_relaxed) + g_postGetFastHits.load(std::memory_order_relaxed)) / frames,
            static_cast<unsigned long long>(g_postVerifyCalls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_postVerifyMismatches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_viewVerifyCalls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_viewVerifyMismatches.load(std::memory_order_relaxed)));
}
