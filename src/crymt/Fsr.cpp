// AMD FidelityFX Super Resolution through the FidelityFX API (SDK 2.4): native anti-aliasing for the D3D12 back end's
// anti-aliasing mode kAaFsr (Fsr.h). The signed amd_fidelityfx_loader_dx12.dll and amd_fidelityfx_upscaler_dx12.dll are
// loaded from CryMT\fidelityfx on the first use, the upscaler first by its full path (the loader asks for it by name and
// gets the module already loaded). The inputs are DLAA's (d3d12/dlss.inc): the sanitized HDR colour, the motion vectors
// in UV units (current -> previous, as Streamline's), CryMT's camera jitter (Halton 2,3, pixels, +y down: FSR's own
// convention, the projection moved by (2 jx / W, -2 jy / H)), plus a R32F copy of the depth (d3d12/fsr.inc).
#include "Fsr.h"

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#include "Paths.h"
#include "third_party/fidelityfx/api/include/dx12/ffx_api_dx12.h"
#include "third_party/fidelityfx/upscalers/include/ffx_upscale.h"

namespace fsr
{
namespace
{
PfnFfxCreateContext g_create;
PfnFfxDestroyContext g_destroy;
PfnFfxQuery g_query;
PfnFfxDispatch g_dispatch;
std::atomic<int> g_loaded{-1}; // -1 not tried, 0 failed, 1 loaded
SRWLOCK g_loadLock = SRWLOCK_INIT;
char g_initMsg[256] = {};
ffxContext g_ctx = nullptr;
uint32_t g_ctxWidth, g_ctxHeight;
bool g_ctxOwnExposure;
char g_provider[64];
void (*g_log)(const char*);
uint64_t g_dispatches, g_failures, g_resets, g_contexts;
bool g_havePrev;
float g_prevView[16], g_prevPos[3];
LARGE_INTEGER g_prevTime;
int g_messages;

void Logf(const char* format, ...)
{
    if (!g_log)
        return;
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    g_log(text);
}

void Message(uint32_t type, const wchar_t* text)
{
    if (g_messages++ >= 20)
        return;
    char narrow[400] = {};
    WideCharToMultiByte(CP_UTF8, 0, text, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
    Logf("fsr %s: %s", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", narrow);
}

template <class T>
bool Resolve(HMODULE module, const char* name, T& out)
{
    out = reinterpret_cast<T>(GetProcAddress(module, name));
    if (!out)
        Logf("fsr: %s missing in the loader", name);
    return out != nullptr;
}
} // namespace

void Init(void (*log)(const char*))
{
    AcquireSRWLockExclusive(&g_loadLock);
    g_log = log;
    if (g_log && g_initMsg[0])
    {
        g_log(g_initMsg);
        g_initMsg[0] = 0;
    }
    ReleaseSRWLockExclusive(&g_loadLock);
}

bool Available()
{
    int st = g_loaded.load(std::memory_order_acquire);
    if (st >= 0)
        return st == 1;
    AcquireSRWLockExclusive(&g_loadLock);
    st = g_loaded.load(std::memory_order_relaxed);
    if (st >= 0)
    {
        ReleaseSRWLockExclusive(&g_loadLock);
        return st == 1;
    }
    const auto note = [](const char* format, ...) {
        char text[256];
        va_list args;
        va_start(args, format);
        vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        if (g_log)
            g_log(text);
        else
            snprintf(g_initMsg, sizeof(g_initMsg), "%s", text);
    };
    const std::wstring dir = CryMTDirW() + L"fidelityfx\\";
    HMODULE upscaler = LoadLibraryW((dir + L"amd_fidelityfx_upscaler_dx12.dll").c_str());
    HMODULE loader = upscaler ? LoadLibraryW((dir + L"amd_fidelityfx_loader_dx12.dll").c_str()) : nullptr;
    bool ok = false;
    if (!loader)
    {
        note("fsr: %s not loaded from CryMT\\fidelityfx (%lu): FSR unavailable", upscaler ? "the loader" : "the upscaler", GetLastError());
    }
    else if (Resolve(loader, "ffxCreateContext", g_create) && Resolve(loader, "ffxDestroyContext", g_destroy) &&
             Resolve(loader, "ffxQuery", g_query) && Resolve(loader, "ffxDispatch", g_dispatch))
    {
        ok = true;
        note("fsr: FidelityFX API loaded (SDK upscaler headers %d.%d.%d)", FFX_UPSCALER_VERSION_MAJOR, FFX_UPSCALER_VERSION_MINOR, FFX_UPSCALER_VERSION_PATCH);
    }
    g_loaded.store(ok ? 1 : 0, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_loadLock);
    return ok;
}

bool ContextFits(uint32_t width, uint32_t height, bool ownExposure)
{
    return !g_ctx || (g_ctxWidth == width && g_ctxHeight == height && g_ctxOwnExposure == ownExposure);
}

void DestroyContext()
{
    if (g_ctx)
        g_destroy(&g_ctx, nullptr);
    g_ctx = nullptr;
    g_havePrev = false;
}

void ForgetHistory()
{
    g_havePrev = false;
}

const char* ProviderName()
{
    return g_provider;
}

bool Dispatch(ID3D12Device* device, ID3D12GraphicsCommandList* list, const Images& images, const DlssSceneInfo& scene)
{
    if (!Available())
        return false;
    const bool ownExposure = images.exposure != nullptr;
    if (!g_ctx)
    {
        static const bool debugChecks = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_FSR_DEBUG", v, 8) && wcscmp(v, L"0") != 0;
        }();
        ffxCreateContextDescUpscale desc{};
        desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        // The scene's colour is HDR before tone mapping; the depth is not inverted and has a far plane.
        desc.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | (ownExposure ? 0 : FFX_UPSCALE_ENABLE_AUTO_EXPOSURE) |
                     (debugChecks ? FFX_UPSCALE_ENABLE_DEBUG_CHECKING : 0);
        desc.maxRenderSize = {images.width, images.height};
        desc.maxUpscaleSize = {images.width, images.height};
        desc.fpMessage = Message;
        ffxCreateBackendDX12Desc backend{};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.device = device;
        ffxCreateContextDescUpscaleVersion version{};
        version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
        version.version = FFX_UPSCALER_VERSION;
        desc.header.pNext = &backend.header;
        backend.header.pNext = &version.header;
        const ffxReturnCode_t r = g_create(&g_ctx, &desc.header, nullptr);
        if (r != FFX_API_RETURN_OK)
        {
            g_ctx = nullptr;
            if (g_failures++ < 5)
                Logf("fsr: ffxCreateContext %ux%u failed %u", images.width, images.height, r);
            return false;
        }
        g_contexts++;
        g_ctxWidth = images.width;
        g_ctxHeight = images.height;
        g_ctxOwnExposure = ownExposure;
        g_havePrev = false;
        ffxQueryGetProviderVersion provider{};
        provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        if (g_query(&g_ctx, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
            snprintf(g_provider, sizeof(g_provider), "%s", provider.versionName);
        Logf("fsr: context %ux%u, upscaler %s (provider id %llx)%s", images.width, images.height, g_provider[0] ? g_provider : "?",
             static_cast<unsigned long long>(provider.versionId), debugChecks ? ", debug checks on" : "");
    }
    // A camera cut (teleport, level start, cutscene: more than 10 m or 45 degrees in a frame) has no usable history.
    const float* pos = scene.camPos[3] == 1.0f ? scene.camPos : nullptr;
    float moved = 0.0f;
    double turn = 3.0;
    if (g_havePrev)
    {
        if (pos)
            for (int i = 0; i < 3; i++)
                moved += (pos[i] - g_prevPos[i]) * (pos[i] - g_prevPos[i]);
        turn = 0.0;
        for (int r = 0; r < 3; r++)
            for (int k = 0; k < 3; k++)
                turn += static_cast<double>(scene.view[r * 4 + k]) * g_prevView[r * 4 + k];
    }
    const bool reset = scene.reset || !g_havePrev || moved > 100.0f || (turn - 1.0) / 2.0 < 0.7071;
    memcpy(g_prevView, scene.view, sizeof(g_prevView));
    if (pos)
        memcpy(g_prevPos, pos, sizeof(g_prevPos));
    g_havePrev = true;
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    float ms = g_prevTime.QuadPart ? static_cast<float>(static_cast<double>(now.QuadPart - g_prevTime.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart)) : 16.7f;
    g_prevTime = now;
    ms = ms < 1.0f ? 1.0f : ms > 100.0f ? 100.0f : ms;

    ffxDispatchDescUpscale d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = list;
    d.color = ffxApiGetResourceDX12(images.color, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.depth = ffxApiGetResourceDX12(images.depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.motionVectors = ffxApiGetResourceDX12(images.mvec, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.exposure = ffxApiGetResourceDX12(images.exposure, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.reactive = ffxApiGetResourceDX12(images.reactive, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.transparencyAndComposition = ffxApiGetResourceDX12(nullptr);
    d.output = ffxApiGetResourceDX12(images.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    d.jitterOffset = {scene.jitterX, scene.jitterY};
    d.motionVectorScale = {static_cast<float>(images.width), static_cast<float>(images.height)}; // UV units -> pixels
    d.renderSize = {images.width, images.height};
    d.upscaleSize = {images.width, images.height};
    d.enableSharpening = false;
    d.sharpness = 0.0f;
    d.frameTimeDelta = ms;
    d.preExposure = 1.0f;
    d.reset = reset;
    d.cameraNear = scene.nearZ;
    d.cameraFar = scene.farZ;
    d.cameraFovAngleVertical = scene.fov;
    d.viewSpaceToMetersFactor = 1.0f; // the engine's units are metres
    d.flags = 0;
    const ffxReturnCode_t r = g_dispatch(&g_ctx, &d.header);
    if (r != FFX_API_RETURN_OK)
    {
        if (g_failures++ < 5)
            Logf("fsr: ffxDispatch failed %u", r);
        return false;
    }
    g_dispatches++;
    if (reset)
        g_resets++;
    return true;
}

void WriteStats(FILE* f)
{
    const int loaded = g_loaded.load(std::memory_order_relaxed);
    if (loaded < 0)
        return;
    fprintf(f, "  fsr: loaded %d, upscaler %s, contexts %llu, dispatches %llu, failures %llu, history resets %llu\n", loaded,
            g_provider[0] ? g_provider : "-", static_cast<unsigned long long>(g_contexts), static_cast<unsigned long long>(g_dispatches),
            static_cast<unsigned long long>(g_failures), static_cast<unsigned long long>(g_resets));
}
} // namespace fsr
