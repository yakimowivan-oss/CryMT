// D3D12 back end (CRYMT_D3D12=1). The renderer's final D3D10 device, every object it creates through it and its swap
// chain are implemented on D3D12; the probe devices it creates first stay real D3D10.
// The immediate context is translated into one direct command list per submission. State is tracked D3D10-style and
// applied at each draw: pipeline state objects cached by state ids, root CBVs for the constant buffer slots the shaders
// declare, SRV tables built in a shader-visible descriptor ring, sampler tables cached by sampler set. Textures carry their
// D3D12 state and get barriers when their use changes; D3D10's binding hazard rules (a resource bound for output is
// unbound from shader inputs) are kept. Dynamic buffers rename into upload memory on Map(DISCARD); default buffers are
// sub-allocated from default-heap pages; creation uploads go through their own list, executed before the main list.
// Main lists are numbered (serials); objects released by the renderer are freed once the list being recorded at that
// time has completed on the GPU.
#define WIDL_EXPLICIT_AGGREGATE_RETURNS // MSVC ABI for COM methods that return structures
#include <windows.h>
#include <d3d10_1.h>
#include <d3d10shader.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "D3D12Backend.h"
#include "Dlss.h"
#include "Fsr.h"
#include "Paths.h"
#include "Pbr.h"
#include "DrawPacket.h"
#include "Window.h"
#include "GiControl.h"
#include "RenderDocCapture.h"
#include "BendSss.h"
#include "ZPass.h"

// (The contact shadows' frame-to-frame mix, CRYMT_SSS_TEMPORAL, made for the test camera's drift taken for flicker,
// was removed 2026-11-15: tag experiments-2026-11-15.)

#include <string>

uint64_t CryMTWorldFrame(); // CryMT.cpp: world frames since start
uint32_t CryMTTopFlush();   // CryMT.cpp: top-level flushes the render thread began (the GI log)
void CryMTConsoleCommand(const char* command); // CryMT.cpp, main thread: the panel's engine settings
void CryMTSetTimeOfDay(float hours);           // CryMT.cpp, main thread: the panel's time of day
void CryMTSetAaMode(int mode);                  // CryMT.cpp, main thread: the panel's anti-aliasing mode
int CryMTFullOpacity();                         // CryMT.cpp: opacity under more than 4 lights kept, now and by default
int CryMTFullOpacityBase();
int CryMTCBufferVegMode();                      // CryMT.cpp: e_cbuffer vegetation/sprite culling mode (0..3)
int CryMTCBufferVegBase();
bool CryMTIsEditor();                           // CryMT.cpp: an editor hosts the engine (Editor.exe, CRYMT_EDITOR=1)
bool CryMTGetWaterTerrain(uint32_t& inOutSerial, int outOrigin[2], float* out128x128, bool& outChanged);
bool CryMTGetGiTerrain(uint32_t& inOutSerial, float outOriginWorld[2], float* out256x256, bool& outChanged);
bool CryMTGetRiverField(uint32_t& inOutSerial, int outOrigin[2], float* out64x64x4, bool& outChanged);
void CryMTGetRiverFieldStats(int& wetCells, int& physCells, int& slopeCells, float& avgSlopeSpd);
ID3D10ShaderResourceView* Dx12PbrLoadDds(const wchar_t* path, bool srgb);
GiControl g_giControl;

namespace dx12
{
namespace
{
#include "d3d12/infra.inc"

// Non-atomic stream-thread reference holding for Device's currently bound slots (cpuOpt2): avoids 250k+ atomic
// AddRef/Release lock bounces per frame on m_refs against Render Thread's Hold(). Kept strictly on the stream thread
// (and Present / WaitIdle when no stream command executes concurrently).
struct StreamHold
{
    uint32_t streamBinds = 0;
    uint32_t streamEpoch = 0;
    bool streamHeld = false;
};
struct StreamHeldItem
{
    IUnknown* unknown;
    StreamHold* hold;
};
std::vector<StreamHeldItem> g_streamHeld;
uint32_t g_streamEpoch = 1;
bool g_streamBindActive = false;

void SweepStreamHeld(bool keepUsed)
{
    size_t kept = 0;
    for (const StreamHeldItem& it : g_streamHeld)
    {
        if (it.hold->streamBinds > 0 || (keepUsed && it.hold->streamEpoch == g_streamEpoch))
        {
            g_streamHeld[kept++] = it;
            continue;
        }
        it.hold->streamHeld = false;
        it.unknown->Release();
    }
    g_streamHeld.resize(kept);
    g_streamEpoch++;
}

template <class I>
class Child : public I, public StreamHold
{
public:
    Child() : m_id(g_nextId.fetch_add(1, std::memory_order_relaxed)) {}
    virtual ~Child() = default;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out)
            return E_POINTER;
        if (Supports(riid))
        {
            this->AddRef();
            *out = static_cast<I*>(this);
            return S_OK;
        }
        *out = nullptr;
        LogGuid("device child", riid);
        return E_NOINTERFACE;
    }

    // The memory of a released object (memcheck.inc: kept and filled in a poison test).
    static void operator delete(void* p, size_t n)
    {
        ObjectDelete(p, n);
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return m_refs.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG refs = m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (refs == 0)
            Destroy();
        return refs;
    }

    void STDMETHODCALLTYPE GetDevice(ID3D10Device** out) override
    {
        if (out)
            *out = DeviceInterface();
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override
    {
        return PrivateGet(this, guid, size, data);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT size, const void* data) override
    {
        m_private = true;
        return PrivateSet(this, guid, size, data, nullptr);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* data) override
    {
        m_private = true;
        return PrivateSet(this, guid, 0, nullptr, data);
    }

    // For the creation caches: takes a reference unless the object is already being destroyed.
    bool TryAddRef()
    {
        ULONG refs = m_refs.load(std::memory_order_relaxed);
        while (refs)
            if (m_refs.compare_exchange_weak(refs, refs + 1, std::memory_order_relaxed))
                return true;
        return false;
    }

    uint32_t Id() const
    {
        return m_id;
    }

protected:
    virtual bool Supports(REFIID riid) const
    {
        return IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(ID3D10DeviceChild)) || IsEqualIID(riid, __uuidof(I));
    }

    virtual void Destroy()
    {
        if (m_private)
            PrivateErase(this);
        delete this;
    }

    std::atomic<ULONG> m_refs{1};
    uint32_t m_id;
    bool m_private = false;
};

// What views, copies and the state tracker need from any resource.
struct ResourceInfo
{
    bool buffer = false;
    ID3D12Resource* res = nullptr;                             // textures; staging buffers
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON; // textures
    int outputBound = 0;                                       // bound as a render target or depth stencil now
    uint64_t gpuWriteSerial = 0, gpuReadSerial = 0;            // staging: last main lists copying into / out of it
    uint8_t* stagingCpu = nullptr;
    bool envCube = false; // a material's environment cube map (see IsEnvCube)
    std::atomic<ID3D10ShaderResourceView*> pbrView{nullptr}; // .pbr companion view (_ra.dds) for direct lookup (Illum)
    std::atomic<ID3D10ShaderResourceView*> pbrSkinView{nullptr}; // .pbr companion view for HumanSkin
    std::atomic<ID3D10ShaderResourceView*> pbrGlassView{nullptr}; // .pbr companion view for Glass
    std::atomic<float> pbrStockBrightness{0.5f};
    std::atomic<float> pbrSkinStockBrightness{0.5f};
    std::atomic<float> pbrGlassStockBrightness{0.5f};
    std::atomic<ID3D10ShaderResourceView*> pbrHqView{nullptr}; // optional BC7 hqAlbedo / hqSpecular override (sbx-pbr v2)
    struct PbrEmisBinding;
    std::atomic<const PbrEmisBinding*> pbrEmis{nullptr}; // .pbr emissive binding (_emis.dds / scalar + 1x1 metadata)
};

ResourceInfo* Info(ID3D10Resource* r);
uint32_t EnvTestColour(); // CRYMT_ENVTEST (see IsEnvCube)
void UnregisterPbrTexture(ResourceInfo* key);

// Resources only water and see-through surfaces read: their environment maps stay the game's. Water.cfx, WaterOcean.cfx
// and WaterVortex.cfx read envMapSamplerRefl/Refr, but the compiled WaterSurface.cfx / WaterVols.cfx variants of some
// rivers (river_village.mtl, river_harbor.mtl) bind only envMapSamplerCUBE next to the screen, foam or gloss maps, and
// took CryMT's voxel cube (the user, 2026-11-11: the rivers of village and harbor overbright). screenMapSampler (the
// screen behind) is also read by glass, ice and Methagen, which keep their maps as well.
bool IsRefractiveResource(const char* name)
{
    static const char* const kNames[] = {"envMapSamplerRefl", "envMapSamplerRefr", "screenMapSampler", "foamSampler", "foamSamplerSec",
                                         "waterGlossMapSampler", "waterVolumeHeightSampler", "waveSampler", "waveBumpSampler",
                                         "fftTexSampler", "oceanBumpMapSampler"};
    for (const char* n : kNames)
        if (strcmp(name, n) == 0)
            return true;
    return false;
}
// The .pbr companions (Pbr.cpp, CryMT.cpp's PbrRegisterMaterials): Textures/CryMT/pbr.dds (see IsPbrPlaceholder) stands for
// a material's _ra.dds; the draws whose diffuse texture is registered here get that view in its place (Illum's
// CryMT_PbrSampler). The views are ID3D10ShaderResourceView* made by Dx12PbrLoadDds (Srv12 underneath).
const ResourceInfo* g_pbrPlaceholder;
const ResourceInfo* g_paramsPlaceholder; // Textures/CryMT/params.dds, see IsParamsPlaceholder
const void* g_texture2DVtable; // our ID3D10Texture2D's vtable (the placeholder's): what Dx12PbrRegister checks a pointer by
std::mutex g_pbrLock;
std::unordered_map<const ResourceInfo*, ID3D10ShaderResourceView*> g_pbrViews;
std::unordered_map<const ResourceInfo*, ID3D10ShaderResourceView*> g_pbrSkinViews;
std::unordered_map<const ResourceInfo*, ID3D10ShaderResourceView*> g_pbrGlassViews;
std::unordered_map<const ResourceInfo*, ID3D10ShaderResourceView*> g_pbrHqViews;
// Bumped under g_pbrLock when g_pbrViews changes: the stream thread copies the map then and looks up its copy without the
// lock (a lock per new texture table cost ~0.8 ms a frame on miami, 2026-11-27).
std::atomic<uint32_t> g_pbrSerial{0};
ID3D10ShaderResourceView* g_pbrDebugView; // 4x4 RGBA8 (R 10 = roughness 0.04, G 0 = AO 0, A 255): pbrfiles 2
std::atomic<int> g_pbrCount{0};
std::atomic<int> g_pbrHqCount{0};
uint64_t g_pbrBinds = 0; // draws that took a material's _ra.dds (stream thread)

struct ResourceInfo::PbrEmisBinding
{
    ID3D10ShaderResourceView* srcView = nullptr; // _emis.dds (AddRef'd) or nullptr for scalar emissive
    float rawRgb[3] = {};                        // color[i] * intensity (nits)
    float stockBrightness = 0.5f;                // .mtl Diffuse / Specular multiplier stored in .a
    bool hasMap = false;
    // Owned exclusively by the D3D12 command stream thread (Device::UpdatePbrParams).
    ID3D12Resource* bakedRes = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE bakedSrv{};
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> bakedUavs;
    D3D12_RESOURCE_STATES bakedState = D3D12_RESOURCE_STATE_COMMON;
    float bakedScale = -1.0f;
};
using PbrEmisBinding = ResourceInfo::PbrEmisBinding;
std::unordered_map<const ResourceInfo*, std::unique_ptr<PbrEmisBinding>> g_pbrEmisBindings;
std::vector<std::unique_ptr<PbrEmisBinding>> g_pbrEmisRetired; // kept for session so lock-free stream readers never chase freed pointers
std::atomic<int> g_pbrEmisCount{0};
std::atomic<uint32_t> g_pbrEmisSerial{0};
uint64_t g_pbrEmisBinds = 0;

// Called from Texture12::Destroy under g_pbrLock so freed texture addresses cannot retain stale views.
void UnregisterPbrTexture(ResourceInfo* key)
{
    if (!key)
        return;
    key->pbrView.store(nullptr, std::memory_order_release);
    key->pbrSkinView.store(nullptr, std::memory_order_release);
    key->pbrGlassView.store(nullptr, std::memory_order_release);
    key->pbrHqView.store(nullptr, std::memory_order_release);
    key->pbrEmis.store(nullptr, std::memory_order_release);
    std::lock_guard<std::mutex> guard(g_pbrLock);
    const auto it = g_pbrViews.find(key);
    if (it != g_pbrViews.end())
    {
        it->second->Release();
        g_pbrViews.erase(it);
        g_pbrSerial.fetch_add(1, std::memory_order_release);
        g_pbrCount.store(static_cast<int>(g_pbrViews.size()));
    }
    const auto sit = g_pbrSkinViews.find(key);
    if (sit != g_pbrSkinViews.end())
    {
        sit->second->Release();
        g_pbrSkinViews.erase(sit);
    }
    const auto git = g_pbrGlassViews.find(key);
    if (git != g_pbrGlassViews.end())
    {
        git->second->Release();
        g_pbrGlassViews.erase(git);
        g_pbrSerial.fetch_add(1, std::memory_order_release);
    }
    const auto hit = g_pbrHqViews.find(key);
    if (hit != g_pbrHqViews.end())
    {
        hit->second->Release();
        g_pbrHqViews.erase(hit);
        g_pbrHqCount.store(static_cast<int>(g_pbrHqViews.size()));
    }
    const auto eit = g_pbrEmisBindings.find(key);
    if (eit != g_pbrEmisBindings.end())
    {
        g_pbrEmisRetired.push_back(std::move(eit->second));
        g_pbrEmisBindings.erase(eit);
        g_pbrEmisCount.store(static_cast<int>(g_pbrEmisBindings.size()));
        g_pbrEmisSerial.fetch_add(1, std::memory_order_release);
    }
}
const ResourceInfo* g_giPlaceholder; // Textures/CryMT/gi.dds, see IsGiPlaceholder
const ResourceInfo* g_jitterPlaceholder; // Textures/CryMT/jitter.dds, see IsJitterPlaceholder
const ResourceInfo* g_foliagePlaceholder; // Textures/CryMT/foliage.dds, see IsFoliagePlaceholder
const ResourceInfo* g_pvolPlaceholder;    // Textures/CryMT/pvol.dds, see IsPvolPlaceholder
const ResourceInfo* g_fplusPlaceholder;   // Textures/CryMT/fplus.dds, see IsFPlusPlaceholder
const ResourceInfo* g_sssPlaceholder;     // Textures/CryMT/sss.dds (ShadowMaskGen's CryMT_SSSSampler), see IsSssPlaceholder
const ResourceInfo* g_envPlaceholder;     // Textures/CryMT/env.dds (fragLib's CryMT_EnvSampler), see IsEnvPlaceholder
const ResourceInfo* g_waterEnvPlaceholder; // Textures/CryMT/waterenv.dds (Water.cfx's CryMT_WaterEnvSampler), see IsWaterEnvPlaceholder
const ResourceInfo* g_hizPlaceholder;      // Textures/CryMT/hiz.dds (Water.cfx's CryMT_HiZSampler), see IsHizPlaceholder
const ResourceInfo* g_ssrPrevPlaceholder;  // Textures/CryMT/ssrprev.dds (Water.cfx's CryMT_WaterPrevSampler), see IsSsrPrevPlaceholder
const ResourceInfo* g_ssrPartPlaceholder;  // Textures/CryMT/ssrpart.dds (Water.cfx's CryMT_WaterPartSampler), see IsSsrPartPlaceholder
const ResourceInfo* g_ssrBlurPlaceholder;  // Textures/CryMT/ssrblur.dds (Water.cfx's CryMT_WaterBlurSampler), see IsSsrBlurPlaceholder
const ResourceInfo* g_vfogPlaceholder;     // Textures/CryMT/vfog.dds (PostProcess.cfx's CryMT_VFogSampler), see IsVfogPlaceholder

// The 2D environment map from the engine's cube (Device::RunEnv2D; the first-person weapons' Metal reads its own 2D map
// by reflection.xy, not a cube: in the engine cube mode it kept the game's static map while the voxel mode replaced it,
// the user 2026-11-15). As the voxel pass's square 6: a texel at f stands for the upward directions (xy, sqrt(1 - xy.xy))
// with xy = f and f - 1 per axis (the map wraps), the four averaged; from the materials' cube (GGX by level, the panel's
// strength in) at level `lod`. Constants: the map's size, the level.
const char* const kEnv2DShader =
#include "shaders/env2d.hlsl"
    ;

const char* const kPbrEmisBakeShader =
#include "shaders/pbr_emis_bake.hlsl"
    ;

const char* const kThumbDownscaleShader =
#include "shaders/thumb.hlsl"
    ;

// Volumetric fog, stage 1: the GI in the fog (Device::RunVfog, 2026-11-14). The engine's fog (PostProcess.cfx FogPass)
// lights all air alike, so it glowed in dark rooms and in the shade. Per screen tile (a thread) the ray from the camera
// through the tile's centre, slices to `reach` metres (slice k ends at reach ((k + 1) / n)^2): each slice's share of the
// fog's light by the engine's own formula (ComputeVolumetricFog with its vfParams: what the slice adds to the fog seen
// through it, T(start) - T(end)) and the light's visibility at its middle from the particles' GI volumes (pvolume: the
// ambient's share lost, tinted; the voxels' sun indoors, the engine's outdoors). Out per slice: 1 - the visibility
// averaged from the camera to the slice's end with those shares (rgb the ambient part, a the sun's part); the patched
// FogPass darkens the fog's colour by it up to `reach` and leaves the rest. Constants: the view to the world (rows, w the
// eye), the engine's vfParams, the grid (tiles across, down, slices, reach), the projection, the GI's strength in the fog
// and the mode (1 on, 2 zeros: the engine's fog, a check).
const char* const kVfogShader =
#include "shaders/vfog.hlsl"
    ;

const char* const kWaterShadowShader =
#include "shaders/watershadow.hlsl"
    ;

const char* const kOptic1pShader =
#include "shaders/optic1p.hlsl"
    ;

const char* const kWaterFluidShader =
#include "shaders/waterfluid.hlsl"
    ;

const char* const kRiverFluidShader =
#include "shaders/riverfluid.hlsl"
    ;

// The depth pyramid for screen-space reflections (RunHiz): level 0 = near / view depth from the z-prepass's linear depth
// (w / far), 0 for the sky and the first-person view (the hardware depth under 0.1: rays pass it); each further level the
// largest of 2x2 (inverted depth: the nearest). Constants: x, y the level's size, z, w the source level's size, near / far,
// 1 with the hardware depth.
const char* const kHizShader =
#include "shaders/hiz.hlsl"
    ;

// Screen-space reflections on the materials (Device::RunMatSsr; d3d12/matssr.inc): see the shader's header.
const char* const kMatSsrShader =
#include "shaders/matssr.hlsl"
    ;

// ... the previous frame's scene halved level by level for their rough reflections (Device::RunSsrBlur).
const char* const kSsrBlurShader =
#include "shaders/ssrblur.hlsl"
    ;

// SMAA 1x on the finished frame (Device::RunSmaa, d3d12/smaa.inc): CryMT's settings, SMAA itself (MIT), CryMT's passes.
const char* const kSmaaShader =
#include "shaders/smaa_pre.hlsl"
#include "shaders/smaa_lib.hlsl"
#include "shaders/smaa.hlsl"
    ;
constexpr UINT kSmaaSrvs = 8;              // t0..t7 (shaders/smaa.hlsl)
constexpr UINT kSmaaTable = kSmaaSrvs + 3; // plus u0..u2

// CryMT's TAA (Device::RunTaa, d3d12/taa.inc).
const char* const kTaaShader =
#include "shaders/taa.hlsl"
    ;

// The glow's halos resolved over time (Device::RunGlow, d3d12/glow.inc).
const char* const kGlowShader =
#include "shaders/glow.hlsl"
    ;

// Screen Space Multiple Scattering (after OCASM/SSMS: Device::RunSsms, d3d12/ssms.inc).
const char* const kSsmsShader =
#include "shaders/ssms.hlsl"
    ;

// 2-pass Separable Screen-Space SSS for HumanSkin (Device::RunSkinSsss, d3d12/skin_ssss.inc).
const char* const kSkinSsssShader =
#include "shaders/skin_ssss.hlsl"
    ;

// FSR's depth input copied into R32F (Device::RunFsr, d3d12/fsr.inc).
const char* const kFsrDepthShader =
#include "shaders/fsr.hlsl"
    ;
// ... its lookup textures (SMAA's own headers, MIT).
#include "third_party/smaa/AreaTex.h"
#include "third_party/smaa/SearchTex.h"

// The engine's environment cube as the back end keeps it (Device::RunCubeUpdate): HDR, in D3D's cube layout, with all its
// mip levels. cubeDecode: one face from the engine's RGBK cube (rgb a 16), flipped vertically (the engine's face images
// are), mixed into the old content by `blend` (1 replaces); cubeDown: the next level of all six faces, each texel the
// level above looked up as a cube by the texel's direction (bilinear at the corner of 2x2: their mean; across the faces'
// edges the hardware's cube filtering takes the neighbour's texels, so the faces meet at every level: per-face 2x2 means
// left seams on far water). Constants: the written level's size, the face, the blend.
const char* const kCubeShader =
#include "shaders/cube.hlsl"
    ;
SerializeRootSignatureFn g_serializeRoot;

// CryMT GI compute pass (Device::RunGi). Root constants b0 (kGiConstants floats), t0 scene depth, t1 previous HDR colour,
// t2 previous GI, u0 new GI, u1/u2 this and the previous frame's distances; a second table t3 the voxel grid with its
// mips (kVoxShader); s0 point clamp, s1 linear clamp, s2 linear wrap (the grid is toroidal).
constexpr UINT kGiConstants = 62; // with the two tables 64 DWORDs, the root signature's limit
constexpr UINT kEnvSize = 64; // the environment maps' size (kGiShader envmap)
constexpr UINT kPvolX = 64, kPvolY = 64, kPvolZ = 32, kPvolTiles = 8; // the particles' occlusion volumes (two: 1024 x 257 atlas)
// The editor draws a viewport's scene into a colour target smaller than its depth target (the window's): the GI takes
// that viewport's depth resampled to the colour's size (SceneDepth). After a contributor's patch (support editor.patch,
// 2026-11-08).
const char* const kDepthAlignShader =
#include "shaders/depth_align.hlsl"
    ;

const char* const kGiShader =
#include "shaders/gi.hlsl"
    ;

// CryMT GI step 2, voxel grid (Device::RunVoxelUpdate / RunVoxelView; CRYMT_GI_VOXELS, CRYMT_GI_VOXELVIEW). A grid of
// N^3 cells of voxelSize metres around the camera, addressed toroidally (cell mod N), so moving the camera only resets
// the cells that entered the grid. Each frame every cell is projected onto the screen: in front of the visible surface it
// is empty space, at the surface it takes the lit colour seen there (the previous frame's HDR colour: albedo times all
// light, the GI included, which gives further bounces), behind it it keeps what it had. rgb lit colour, a opacity.
// Root constants b0 (kVoxConstants floats); t0 depth, t1 colour (view: the GI), t2 the finished frame, u0 the grid, u1
// the debug view; s0 point clamp, s1 linear clamp.
constexpr UINT kVoxConstants = 60;
constexpr int kVoxN = 128;
constexpr UINT kVoxMips = 5; // 128 .. 8
constexpr int kVoxLevels = 4;  // cells of voxelSize (0.25 m), 2, 4 and 8 times that: 32, 64, 128 and 256 m around the camera
// The GI root's second table (kGiShader t3..t45): per level the grid, per-axis opacity, L1 and six directions (9), the
// VisAreas, the roof, the probes' atlases (t41 light and states, t42 distances), foliage (t43), bend (t44), prev obj MV (t45).
constexpr UINT kGiVoxTable = 9 * kVoxLevels + 7; // ... t41, t42 the probes' atlases, t43 foliage, t44 bend, t45 prev object MV
constexpr UINT kProbeCascades = 5; // GI v2's probe cascades (kGiShader's kProbeCascades: 0.5 .. 8 m apart)
constexpr UINT kVoxUavBase = 21; // descriptors per table: t0..t20 (21 SRVs), then u0..u22 (23 UAVs)
constexpr UINT kVoxTable = kVoxUavBase + 23; // u6/u7 L1, u8..u19 six dirs, u20..u22 geom normals + accumulators
const char* const kVoxShader =
#include "shaders/vox.hlsl"
    ;
const char* const kProbeViewShader =
#include "shaders/probeview.hlsl"
    ;

// GI geometry (Device::RunVoxelGeometry): the frame's z-prepass draws again, with their own vertex shaders and inputs,
// but the camera's view-projection in their constant buffer replaced by an orthographic projection of the level-0 grid
// along one axis (x, y, z in turn, one a frame): the viewport is the grid's N x N face, depth runs through its N cells.
// This pixel shader stamps every cell a fragment falls into (toroidal, as the grid) with the frame and an opacity:
// stamp * 256 + opacity * 255. Foliage is drawn without its alpha test (whole leaf cards), so its cells count as mostly
// open (CRYMT_GI_FOLIAGE, as Crytek's VegetationMaxOpacity). Root: the main signature plus u0 (table, parameter kVoxGeomUav) and b13 (constants,
// kVoxGeomConstants).
constexpr UINT kVoxGeomUav = 26, kVoxGeomConstants = 27;
constexpr int kVoxGeomLevels = 3; // grid levels that get geometry (0.25, 0.5, 1 m cells: 32, 64, 128 m)
const char* const kVoxGeomShader =
#include "shaders/vox_geom.hlsl"
    ;

// The GI geometry pass with materials (Device::MaterialPs builds the input struct per vertex shader): as kVoxGeomShader,
// plus the material's texture: alpha-tested materials (job.w) leave texels under 0.5 out (leaves by their shape), and the
// texture's colour goes to the cell's albedo (u1) for the light pass.
const char* const kVoxMaterialHead = R"(
cbuffer VoxGeom : register(b13)
{
    float4 grid; // xyz the grid's first cell, w cells per axis
    float4 job;  // x axis, y frame stamp, z opacity, w >0: alpha test, w -1/-2: signed face normal
};
RWTexture3D<uint> occupancy : register(u0);
RWTexture3D<unorm float4> albedo : register(u1);
RWTexture3D<uint> normAccPos : register(u2);
RWTexture3D<uint> normAccNeg : register(u3);
SamplerState linearWrap : register(s15);
)";
const char* const kVoxMaterialBody1 = R"(
void voxelize(In i, bool isFront : SV_IsFrontFace)
{
    float4 pos = )";
const char* const kVoxMaterialBody2 = R"(;
    int n = (int)grid.w;
    int axis = (int)job.x;
    float3 p3 = axis == 0 ? float3(pos.z * n, pos.x, pos.y) : axis == 1 ? float3(pos.x, pos.z * n, pos.y) : float3(pos.x, pos.y, pos.z * n);
    float3 nRaw = cross(ddx(p3), ddy(p3));
    float4 c = material.Sample(linearWrap, )";
const char* const kVoxMaterialBody3 = R"();
    if (job.w > 0.5 && c.a < 0.5)
        return;
    int3 uvw = int3((int)pos.x, (int)pos.y, (int)(pos.z * n));
    // The first and last slice along the projection are left out: vertex shaders that pin depth to a plane (far
    // geometry and sky at the far plane, shadow pancaking at the near) put whole faces there, a wall of cells at the
    // grid's edge (the user: a cube like a sky dome around the camera in the Num2 view, walls at the voxels' reach).
    if (any(uvw < 0) || any(uvw >= n) || uvw.z == 0 || uvw.z == n - 1)
        return;
    int3 local = axis == 0 ? int3(uvw.z, uvw.x, uvw.y) : axis == 1 ? int3(uvw.x, uvw.z, uvw.y) : uvw;
    int3 t = ((int3)grid.xyz + local) % n;
    t = (t + n) % n;
    uint old;
    InterlockedMax(occupancy[t], (uint)job.y * 256 + (uint)(saturate(job.z) * 255), old);
    albedo[t] = float4(saturate(c.rgb), 1);
    if (job.w < -0.5 && dot(nRaw, nRaw) > 1e-10)
    {
        float normalSign = job.w < -1.5 ? -1.0 : 1.0;
        float3 N = normalize(nRaw) * (isFront ? 1.0 : -1.0) * normalSign;
        uint3 q = (uint3)round(saturate(N * 0.5 + 0.5) * 254.0) + 1u;
        uint packed = (((uint)job.y & 255u) << 24) | (q.x << 16) | (q.y << 8) | q.z;
        if (dot(N, float3(0.612, 0.517, 0.598)) >= 0)
            InterlockedMax(normAccPos[t], packed, old);
        else
            InterlockedMax(normAccNeg[t], packed, old);
    }
}
)";

bool BlockCompressed(DXGI_FORMAT f);

#include "d3d12/resources.inc"
#include "d3d12/pipelines.inc"

constexpr int kQuerySlots = 4096;
constexpr int kFramesInFlight = 3;
std::atomic<uint32_t> g_screenWidth, g_screenHeight; // the back buffer, for the camera jitter

class SwapChain12;

class Device final : public ID3D10Device1
{
public:
    explicit Device(UINT flags) : m_creationFlags(flags) {}

    bool Init();
    void ClearSsrPrev(ID3D12Resource* onlyIfMatches = nullptr)
    {
        if (onlyIfMatches && m_ssrPrevRes != onlyIfMatches)
            return;
        m_ssrPrevOn = false;
        m_ssrPrevRes = nullptr;
        if (m_ssrPrevSrv.ptr && g_nullSrv.ptr)
        {
            g.dev->CopyDescriptorsSimple(1, m_ssrPrevSrv, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g_srvCpuEpoch.fetch_add(1, std::memory_order_relaxed);
        }
    }
    void OnMainResize(UINT width, UINT height)
    {
        const bool changed = width != m_giFullW || height != m_giFullH || width != m_dlssWidth || height != m_dlssHeight;
        if (!changed)
            return;
        m_giReset = true;
        ClearSsrPrev();
        m_giColorFrame = ~0ull;
        m_sceneCopyFrame = ~0ull;
        m_opticCopyFrame = ~0ull;
        m_optic1pDepthClearedFrame = m_optic1pColorClearedFrame = m_optic1pZPassFrame = m_optic1pLitFrame = m_optic1pHasDrawsFrame = m_optic1pCompositedFrame = ~0ull;
        m_optic1pReflClearedFrame = m_optic1pReflHasDrawsFrame = m_optic1pReflAppliedFrame = ~0ull;
        m_ssrBlurFrame = ~0ull;
        m_ssrHistFrame = ~0ull;
        m_zMaxW = m_zMaxH = m_zPrevW = m_zPrevH = 0;
        m_zMaxFrame = ~0ull;
        m_zTarget = nullptr;
        m_zTargetFrame = ~0ull;
        m_hizFrame = ~0ull;
        m_hizTriedFrame = ~0ull;
        m_sssFrame = ~0ull;
        m_sssTriedFrame = ~0ull;
        m_cloudCameraValid = false;
        m_cloudMaskFrame = ~0ull;
        DeferRelease(m_dlssOut);
        DeferRelease(m_dlssMvec);
        DeferRelease(m_dlssIn);
        DeferRelease(m_dlssOut2);
        DeferRelease(m_dlssSkinBias);
        m_dlssOut = m_dlssMvec = m_dlssIn = m_dlssOut2 = m_dlssSkinBias = nullptr;
        m_dlssWidth = m_dlssHeight = 0;
        m_dlssFormat = DXGI_FORMAT_UNKNOWN;
    }

    // ---- IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out)
            return E_POINTER;
        if (IsEqualIID(riid, __uuidof(ID3D10Device)) || IsEqualIID(riid, __uuidof(ID3D10Device1)) || IsEqualIID(riid, __uuidof(IUnknown)))
        {
            AddRef();
            *out = static_cast<ID3D10Device1*>(this);
            return S_OK;
        }
        *out = nullptr;
        LogGuid("device", riid);
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return m_refs.fetch_add(1) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG refs = m_refs.fetch_sub(1) - 1;
        if (refs == 0)
            Log("device released by the renderer (kept until exit)");
        return refs;
    }

    // ---- shader stage bindings
    void SetConstantBuffers(Stage s, UINT start, UINT n, ID3D10Buffer* const* buffers)
    {
        for (UINT i = 0; i < n && start + i < D3D10_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT; i++)
            Bind(m_stage[s].cb[start + i], buffers ? static_cast<Buffer12*>(buffers[i]) : nullptr);
    }

    uint64_t m_envBinds = 0; // environment cube maps bound (per frame in the heap line)
    uint64_t m_env2DBinds = 0; // ... of them 2D maps (the weapons' Metal and every other material with $Env)
    Srv12* m_envTestCube = nullptr;
    Srv12* m_envTest2D = nullptr;
    bool m_envTestTried = false;

#include "d3d12/env.inc"
#include "d3d12/api.inc"
#include "d3d12/copies.inc"
#include "d3d12/gi_settings.inc"
#include "d3d12/targets.inc"
#include "d3d12/clouds.inc"
#include "d3d12/frame.inc"
#include "d3d12/gi_setup.inc"
#include "d3d12/sss.inc"
#include "d3d12/hiz.inc"
#include "d3d12/matssr.inc"
#include "d3d12/skin_ssss.inc"
#include "d3d12/smaa.inc"
#include "d3d12/fsr.inc"
#include "d3d12/taa.inc"
#include "d3d12/fog.inc"
#include "d3d12/watershadow.inc"
#include "d3d12/waterfluid.inc"
#include "d3d12/cube.inc"
#include "d3d12/gi.inc"
#include "d3d12/vox.inc"
#include "d3d12/probeview.inc"
#include "d3d12/panel.inc"

    // At present: the voxel debug view (CRYMT_GI_VOXELVIEW or Num2) and the GI test keys' panel, drawn into the finished
    // frame before captures see it.
    void RunVoxelView(TextureCore* backbuffer)
    {
        const GiSettings& s = Gi();
        const DXGI_FORMAT f = VoxViewFormat(backbuffer->format);
        const bool panel = UpdatePanel(backbuffer->width, backbuffer->height) && m_panelState == kSrvState;
        const float mode = s.voxelView > 0 && m_voxValid ? s.voxelView : 0.0f;
        if ((mode <= 0 && !panel) || f == DXGI_FORMAT_UNKNOWN || !EnsureVox())
            return;
        if (!m_voxView || m_voxViewW != backbuffer->width || m_voxViewH != backbuffer->height || m_voxViewFormat != f)
        {
            DeferRelease(m_voxView);
            m_voxView = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = backbuffer->width;
            d.Height = backbuffer->height;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = f;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource),
                                                      reinterpret_cast<void**>(&m_voxView))))
                return;
            m_voxViewW = backbuffer->width;
            m_voxViewH = backbuffer->height;
            m_voxViewFormat = f;
        }
        Require(backbuffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        FlushBarriers();
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        VoxTable(cpu, gpu);
        const auto at = [&](int i) { return D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + i * g.srvInc}; };
        if (panel)
            g.dev->CreateShaderResourceView(m_panelTex, nullptr, at(0));
        else
            NullSrv(at(0));
        if (m_giFull)
            g.dev->CreateShaderResourceView(m_giFull, nullptr, at(1));
        else
            NullSrv(at(1));
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = f;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g.dev->CreateShaderResourceView(backbuffer->res, &sd, at(2));
        ClearVoxExtraSrvs([&](int idx) { return at(idx); });
        VoxUav(at(kVoxUavBase + 0), 0, 0);
        g.dev->CreateUnorderedAccessView(m_voxView, nullptr, nullptr, at(kVoxUavBase + 1));
        VoxUav(at(kVoxUavBase + 2), -1);
        VoxUav(at(kVoxUavBase + 3), 0, 1);
        VoxUav(at(kVoxUavBase + 4), 0, 2);
        VoxUav(at(kVoxUavBase + 5), 0, 3);
        L1Uav(at(kVoxUavBase + 6), -1);
        L1Uav(at(kVoxUavBase + 7), -1);
        for (int f = 0; f < 12; f++)
            SixUav(at(kVoxUavBase + 8 + f), f % 6, -1);
        VoxNormUav(at(kVoxUavBase + 20), -1);
        NormAccUav(at(kVoxUavBase + 21), 0, -1);
        NormAccUav(at(kVoxUavBase + 22), 1, -1);
        float toWorld[16];
        RigidInverse(m_giView, toWorld);
        float c[kVoxConstants] = {};
        VoxConstants(c, toWorld, backbuffer->width, backbuffer->height, mode);
        for (int l = 1; l < kVoxLevels; l++) // levels 1..3: their first cells in worldToPrevClip rows 1..3
            for (int i = 0; i < 3; i++)
                c[16 + l * 4 + i] = static_cast<float>(m_voxGrid[l][i]);
        if (panel) // left, centred in height
        {
            c[16] = static_cast<float>(backbuffer->height / 60 + 8);
            c[17] = static_cast<float>((static_cast<int>(backbuffer->height) - static_cast<int>(m_panelH)) / 2);
            c[18] = static_cast<float>(m_panelW);
            c[19] = static_cast<float>(m_panelH);
        }
        m_list->SetComputeRootSignature(m_voxRoot);
        m_list->SetComputeRoot32BitConstant(3, 0, 0);
        m_list->SetComputeRoot32BitConstants(0, kVoxConstants, c, 0);
        m_list->SetPipelineState(m_voxPsoView);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->Dispatch((backbuffer->width + 7) / 8, (backbuffer->height + 7) / 8, 1);
        D3D12_RESOURCE_BARRIER toCopy = Transition(m_voxView, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        m_list->ResourceBarrier(1, &toCopy);
        Require(backbuffer, D3D12_RESOURCE_STATE_COPY_DEST);
        FlushBarriers();
        m_list->CopyResource(backbuffer->res, m_voxView);
        m_barriers.push_back(Transition(m_voxView, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        RestoreListState();
    }

#include "d3d12/glow.inc"
#include "d3d12/ssms.inc"

    void SceneDone(const DlssSceneInfo* info)
    {
        if (m_matSsrTriedFrame != m_frame && m_reflFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
            m_rtv[0]->info == m_reflScene && SkinSsssActive() && m_reflRtv[0] && m_reflRtv[1])
        {
            m_matSsrTriedFrame = m_frame;
            PassName("CryMT Skin SSSS (SceneDone)");
            RunSkinSsss(false, nullptr, nullptr, nullptr, {}, {}, m_reflRtv[0]->cpu, m_reflRtv[1]->cpu, nullptr, {}, MatSsrMode() > 0);
            PassNameEnd();
            static const FLOAT kZero[4] = {};
            ClearRenderTargetView(m_reflRtv[0], kZero);
            ClearRenderTargetView(m_reflRtv[1], kZero);
        }
        if (m_reflLateFrame == m_frame && m_matSsrLateFrame != m_frame && m_rtv[0] && m_rtv[0]->info == m_reflScene &&
            !m_engineCubePass && (MatSsrMode() > 0 || SkinSsssActive()))
        {
            m_matSsrLateFrame = m_frame;
            if (SkinSsssActive() && m_reflRtv[0] && m_reflRtv[1])
            {
                TextureCore* hwTex = (m_dsv && m_dsv->info && !m_dsv->info->buffer) ? static_cast<TextureCore*>(m_dsv->info) : m_sssHwTex;
                PassName("CryMT Skin SSSS (late)");
                RunSkinSsss(true, nullptr, nullptr, nullptr, {}, {}, m_reflRtv[0]->cpu, m_reflRtv[1]->cpu, hwTex, {}, MatSsrMode() > 0);
                PassNameEnd();
            }
            if (MatSsrMode() > 0)
            {
                PassName("CryMT materials SSR (late)");
                RunMatSsr(false, true);
                PassNameEnd();
            }
        }
        const UINT expectW = info && info->sceneVp[2] > 0 ? static_cast<UINT>(info->sceneVp[2]) : m_sceneExpectW;
        const UINT expectH = info && info->sceneVp[3] > 0 ? static_cast<UINT>(info->sceneVp[3]) : m_sceneExpectH;
        auto* curColor = m_rtv[0] && m_rtv[0]->info && !m_rtv[0]->info->buffer ? static_cast<TextureCore*>(m_rtv[0]->info) : nullptr;
        auto* curDepth = m_dsv && m_dsv->info && !m_dsv->info->buffer ? static_cast<TextureCore*>(m_dsv->info) : nullptr;
        TextureCore* sceneColor = curColor;
        TextureCore* sceneDepth = curDepth;
        if (!IsMainSceneHdrTarget(curColor, curDepth, expectW, expectH) && m_sceneCurFrame == m_frame &&
            m_sceneColorRtv && m_sceneDepthDsv && m_sceneColorRtv->info && m_sceneDepthDsv->info &&
            !m_sceneColorRtv->info->buffer && !m_sceneDepthDsv->info->buffer)
        {
            auto* trackedColor = static_cast<TextureCore*>(m_sceneColorRtv->info);
            auto* trackedDepth = static_cast<TextureCore*>(m_sceneDepthDsv->info);
            if (IsMainSceneHdrTarget(trackedColor, trackedDepth, expectW, expectH))
            {
                sceneColor = trackedColor;
                sceneDepth = trackedDepth;
                m_stats.aaFallbackTarget++;
                LogLimited("dlssfallback", "scene done: using tracked scene %ux%u (cur %ux%u fmt %d / depth %ux%u)",
                           sceneColor->width, sceneColor->height,
                           curColor ? curColor->width : 0, curColor ? curColor->height : 0,
                           curColor ? static_cast<int>(curColor->format) : -1,
                           curDepth ? curDepth->width : 0, curDepth ? curDepth->height : 0);
            }
        }
        if (m_optic1pHasDrawsFrame == m_frame && m_optic1pCompositedFrame != m_frame)
        {
            Rtv12* target = (m_rtv[0] && m_rtv[0]->info == sceneColor) ? m_rtv[0] : m_sceneColorRtv;
            Dsv12* targetDsv = (m_dsv && m_dsv->info == sceneDepth) ? m_dsv : m_sceneDepthDsv;
            if (target)
                CompositeOptic1P(target, targetDsv);
        }
        m_stats.scenes++;
        if (m_postLog)
            PostLogText("--- scene done", sceneColor ? sceneColor : (m_rtv[0] ? m_rtv[0]->info : nullptr),
                        sceneDepth ? sceneDepth : (m_dsv ? m_dsv->info : nullptr));
        m_pastScene = true;
        m_sceneForPresent = true;
        m_doneColour = sceneColor ? static_cast<const ResourceInfo*>(sceneColor) : (m_rtv[0] ? m_rtv[0]->info : nullptr);
        m_doneWidth = 0;
        if (m_doneColour && !m_doneColour->buffer)
        {
            const auto* t = static_cast<const TextureCore*>(m_doneColour);
            m_doneWidth = t->width;
            m_doneHeight = t->height;
            m_doneFormat = t->format;
        }
        if (CopyLog())
            m_handOverPass = CurrentPass();
        if (info)
        {
            m_note.jx = info->jitterX;
            m_note.jy = info->jitterY;
        }
        GiSceneDone(info, sceneColor, sceneDepth);
        GiCamera(info);
        m_giInScene = false; // until the next frame's camera
        if (::CryMTIsEditor() && sceneColor && (sceneColor->width < 640 || sceneColor->height < 360))
        {
            if (SsmsOn() && sceneDepth)
                RunSsms(sceneColor, sceneDepth);
            return;
        }
        // CRYMT_DLSS_NOEVAL: jitter alone, to check it; "after:N" from N seconds after start (a reference in the same run).
        static const DWORD noEvalTick = [] {
            wchar_t text[32] = {};
            if (!GetEnvironmentVariableW(L"CRYMT_DLSS_NOEVAL", text, 32))
                return DWORD(0);
            return wcsncmp(text, L"after:", 6) == 0 ? GetTickCount() + static_cast<DWORD>(_wtoi(text + 6)) * 1000 : DWORD(1);
        }();
        const bool noEval = noEvalTick && GetTickCount() >= noEvalTick;
        // DLAA and FSR only in their anti-aliasing modes (the panel switches them live); back on, each starts a new history.
        static bool dlaaPaused, fsrPaused;
        const int aaMode = Dx12AaMode();
        const bool dlaa = aaMode == kAaDlaa && dlss::Active();
        const bool useFsr = aaMode == kAaFsr && fsr::Available();
        const bool smaaT2x = aaMode == kAaSmaaT2x; // only the motion vectors here (RunSmaa uses them at the HUD / present)
        const bool taa = aaMode == kAaTaa || aaMode == kAaTaaDebug;
        if (!dlaa)
            dlaaPaused = true;
        else if (dlaaPaused)
        {
            dlaaPaused = false;
            dlss::ForgetHistory();
        }
        if (!useFsr)
            fsrPaused = true;
        else if (fsrPaused)
        {
            fsrPaused = false;
            fsr::ForgetHistory();
        }
        const int aaDebug = g_giControl.aaDebug; // the panel's temporal AA debug (GiControl.h)
        if (!(dlaa || useFsr || smaaT2x || taa) || !info || !info->valid || noEval || aaDebug == 4)
        {
            if ((dlaa || useFsr || smaaT2x || taa) && !noEval && aaDebug != 4 && (!info || !info->valid))
                m_stats.aaSkipInvalid++;
            if (SsmsOn() && sceneColor && sceneDepth)
                RunSsms(sceneColor, sceneDepth);
            return;
        }
        if (!sceneColor || !sceneDepth)
        {
            m_stats.aaSkipNoBind++;
            LogLimited("dlssbind", "scene: no render target or depth bound, DLSS skipped");
            return;
        }
        auto* color = sceneColor;
        auto* depth = sceneDepth;
        // The editor draws a viewport's scene into a colour target smaller than its depth target (the window's): the
        // viewport's depth cut out at the colour's size (SceneDepth, R32F, as the GI's) serves the motion vectors and the
        // temporal anti-aliasing (2026-11-20; before, they were skipped there and the jitter alone shook the picture).
        if (aaDebug != 3 && color->samples == 1 && (color->width != depth->width || color->height != depth->height))
            if (TextureCore* aligned = SceneDepth(depth, color->width, color->height, info))
                depth = aligned;
        if (color->width != depth->width || color->height != depth->height || color->samples != 1)
        {
            m_stats.aaSkipSize++;
            LogLimited("dlsssize", "scene: color %ux%u and depth %ux%u differ, DLSS skipped", color->width, color->height, depth->width, depth->height);
            return;
        }
        if (!EnsureDlssTargets(color->width, color->height, color->format))
            return;
        const bool motion = aaDebug != 2 && RunMotion(*info, color, depth);
        if (smaaT2x)
        {
            m_smaaMotionFrame = motion ? m_frame : ~0ull;
            m_smaaJitterX = info->jitterX;
            RunSsms(color, depth);
            return;
        }
        const bool exposure = RunExposure(color, info->reset);
        const bool sanitized = RunSanitize(color);
        int dumpsLeft = g_sceneDumpFrames.load();
        while (dumpsLeft > 0 && !g_sceneDumpFrames.compare_exchange_weak(dumpsLeft, dumpsLeft - 1))
        {
        }
        const bool dumpScene = dumpsLeft > 0;
        if (dumpScene)
        {
            // One frame: next_dlss_in / next_mvec. A sequence (CRYMT_MVSEQ): mvNN_in, mvNN_mvec, mvNN_omb (the engine's motion
            // blur target, raw), mvNN_foliage, NN counting the frames of this capture.
            const bool seq = MvSequence();
            const int index = seq ? m_sceneDumpIndex++ : 0;
            m_seqDumpIndex = seq ? index : -1;
            char name[32];
            const auto named = [&](const char* what) {
                snprintf(name, sizeof(name), "mv%02d_%s", index, what);
                return name;
            };
            if (seq)
            {
                // <tag>_mvinfo.txt: per captured frame the jitter DLSS is told, the reset flag, the projection's offset
                // terms (0 without jitter) and the camera's place, for tools\prof\dlaa_seq.py.
                char path[MAX_PATH];
                snprintf(path, sizeof(path), "%s%s_mvinfo.txt", CryMTCapture("").c_str(), m_dumpTag.c_str());
                FILE* f = nullptr;
                if (fopen_s(&f, path, index == 0 ? "w" : "a") == 0 && f)
                {
                    float toWorld[16];
                    RigidInverse(info->view, toWorld);
                    fprintf(f, "%d jitter %.5f %.5f reset %d proj8 %.7f proj9 %.7f cam %.4f %.4f %.4f fwd %.5f %.5f %.5f time %.5f\n", index, info->jitterX,
                            info->jitterY, info->reset ? 1 : 0, info->proj[8], info->proj[9], toWorld[12], toWorld[13], toWorld[14], -toWorld[8], -toWorld[9],
                            -toWorld[10], info->time);
                    // The matrices themselves (tools: which view explains the picture's move).
                    const auto put = [&](const char* name, const float* m) {
                        fprintf(f, "%d %s", index, name);
                        for (int i = 0; i < 16; i++)
                            fprintf(f, " %.9g", m[i]);
                        fprintf(f, "\n");
                    };
                    put("view", info->view);
                    put("proj", info->proj);
                    put("viewLate", info->viewLate);
                    put("viewPrevLate", info->viewPrevLate);
                    put("viewStackLate", info->viewStackLate);
                    fprintf(f, "%d camPos %.6f %.6f %.6f %.1f\n", index, info->camPos[0], info->camPos[1], info->camPos[2], info->camPos[3]);
                    fclose(f);
                }
            }
            Require(color, D3D12_RESOURCE_STATE_COPY_SOURCE);
            FlushBarriers();
            RecordDump(color->res, seq ? named("in") : "next_dlss_in", 0);
            D3D12_RESOURCE_BARRIER b = Transition(m_dlssMvec, kSrvState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            m_list->ResourceBarrier(1, &b);
            RecordDump(m_dlssMvec, seq ? named("mvec") : "next_mvec", 3);
            m_barriers.push_back(Transition(m_dlssMvec, D3D12_RESOURCE_STATE_COPY_SOURCE, kSrvState));
            if (seq && MvSequenceLevel() != 2)
            {
                const bool lite3 = MvSequenceLevel() == 3;
                if (!lite3 && !MvSeqExt() && m_ombCopyFrame == m_frame && m_ombCopy.res)
                {
                    Require(&m_ombCopy, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    FlushBarriers();
                    RecordDump(m_ombCopy.res, named("omb"), 7);
                }
                if (m_objMvSrv && m_objMvFrame == m_frame && m_objMvSrv->info)
                {
                    Require(m_objMvSrv->info, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    FlushBarriers();
                    RecordDump(m_objMvSrv->info->res, named("objmv"), 7);
                }
                if (m_foliageSrv && m_foliageFrame == m_frame && m_foliageSrv->info)
                {
                    Require(m_foliageSrv->info, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    FlushBarriers();
                    RecordDump(m_foliageSrv->info->res, named("foliage"), 4);
                }
                if (!lite3 && m_biasSrv && m_biasFrame == m_frame && m_biasSrv->info)
                {
                    Require(m_biasSrv->info, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    FlushBarriers();
                    RecordDump(m_biasSrv->info->res, named("bias"), 9);
                }
                if (!lite3 && m_bendSrv && m_bendFrame == m_frame && m_bendSrv->info)
                {
                    Require(m_bendSrv->info, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    FlushBarriers();
                    RecordDump(m_bendSrv->info->res, named("bend"), 3);
                }
                if (MvSeqExt() || lite3)
                {
                    if (depth && depth->res && depth->samples == 1)
                        RecordDepthDump(depth, named("depth"));
                    if (!lite3 && m_sss.res && m_sssFrame == m_frame)
                    {
                        const D3D12_RESOURCE_STATES prevSt = m_sss.state;
                        Require(&m_sss, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        FlushBarriers();
                        RecordDump(m_sss.res, named("sss"), 12);
                        Require(&m_sss, prevSt);
                        FlushBarriers();
                    }
                }
            }
        }
        FlushBarriers();
        // DLSS's bias mask, when water or particles wrote it this frame (BindBiasMask); CRYMT_DLSS_BIAS=0 keeps it from DLSS.
        static const bool biasOn = [] {
            wchar_t v[8] = {};
            return !(GetEnvironmentVariableW(L"CRYMT_DLSS_BIAS", v, 8) && _wtoi(v) == 0);
        }();
        Srv12* bias = biasOn && m_biasSrv && m_biasFrame == m_frame && m_biasW == color->width && m_biasH == color->height ? m_biasSrv : nullptr;
        ID3D12Resource* skinBiasRes = (motion && biasOn && (dlaa || useFsr || taa))
                                          ? RunSkinBias1P(depth, bias, *info, color->width, color->height)
                                          : nullptr;
        ID3D12Resource* biasRes = skinBiasRes ? skinBiasRes : (bias ? bias->info->res : nullptr);
        if (dumpScene && skinBiasRes)
        {
            const bool seq = MvSequence();
            if (seq && MvSequenceLevel() != 2 && MvSequenceLevel() != 3)
            {
                char name[32];
                snprintf(name, sizeof(name), "mv%02d_skinbias", m_seqDumpIndex);
                FlushBarriers();
                D3D12_RESOURCE_BARRIER bb = Transition(skinBiasRes, kSrvState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                m_list->ResourceBarrier(1, &bb);
                RecordDump(skinBiasRes, name, 9);
                D3D12_RESOURCE_BARRIER ba = Transition(skinBiasRes, D3D12_RESOURCE_STATE_COPY_SOURCE, kSrvState);
                m_list->ResourceBarrier(1, &ba);
            }
        }
        if (bias && !skinBiasRes)
        {
            Require(bias->info, kSrvState);
            FlushBarriers();
            m_stats.biasGiven++;
        }
        else if (skinBiasRes)
        {
            FlushBarriers();
            m_stats.biasGiven++;
        }
        // The model comparison (panel: Engine > Compare DLAA models): a second DLSS with the other model into m_dlssOut2,
        // its right half put over the main output below.
        const bool compare = dlaa && g_giControl.dlssCompare >= 0;
        if (compare && !m_dlssOut2)
        {
            D3D12_RESOURCE_DESC d = m_dlssOut->GetDesc();
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource),
                                                      reinterpret_cast<void**>(&m_dlssOut2))))
                m_dlssOut2 = nullptr;
        }
        else if (!compare && m_dlssOut2)
        {
            DeferRelease(m_dlssOut2);
            m_dlssOut2 = nullptr;
        }
        const dlss::Images images{sanitized ? m_dlssIn : color->res, sanitized ? kSrvState : color->state, depth->res, depth->state, m_dlssMvec, kSrvState,
                                  m_dlssOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, color->width, color->height, motion,
                                  exposure ? m_dlssExposure : nullptr, kSrvState, biasRes, kSrvState,
                                  compare ? m_dlssOut2 : nullptr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        bool done;
        if (taa)
        {
            if (!sanitized)
            {
                Require(color, kSrvState);
                FlushBarriers();
            }
            done = RunTaa(sanitized ? m_dlssIn : color->res, color->format, depth, biasRes, *info);
        }
        else if (useFsr)
        {
            if (!sanitized)
            {
                Require(color, kSrvState);
                FlushBarriers();
            }
            done = RunFsr(sanitized ? m_dlssIn : color->res, depth, exposure, biasRes, *info);
        }
        else
        {
            if (dlss::NeedsRecreate(images))
            {
                FlushBarriers();
                Submit();
            }
            PassName("CryMT DLAA");
            done = dlss::Evaluate(m_list, images, *info);
            PassNameEnd();
            RestoreListState();
        }
        if (exposure)
            m_barriers.push_back(Transition(m_dlssExposure, kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        if (skinBiasRes)
            m_barriers.push_back(Transition(m_dlssSkinBias, kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        if (sanitized)
            m_barriers.push_back(Transition(m_dlssIn, kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        if (!done)
        {
            m_stats.aaSkipEvalFail++;
            return;
        }
        if (compare && m_dlssOut2)
        {
            // The right half from the comparison's DLSS; the halves meet at the screen's middle.
            D3D12_RESOURCE_BARRIER cb[2] = {Transition(m_dlssOut2, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                            Transition(m_dlssOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST)};
            m_list->ResourceBarrier(2, cb);
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = m_dlssOut;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = m_dlssOut2;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            const UINT half = color->width / 2;
            const D3D12_BOX box{half, 0, 0, color->width, color->height, 1};
            m_list->CopyTextureRegion(&dst, half, 0, 0, &src, &box);
            cb[0] = Transition(m_dlssOut2, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cb[1] = Transition(m_dlssOut, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            m_list->ResourceBarrier(2, cb);
            // A light 2-pixel line where the halves meet (the same scene on both sides hides the seam otherwise).
            D3D12_CPU_DESCRIPTOR_HANDLE rcpu;
            D3D12_GPU_DESCRIPTOR_HANDLE rgpu;
            if (m_srvRing.TryAlloc(1, rcpu, rgpu))
            {
                const D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_srvCpu.Alloc();
                g.dev->CreateUnorderedAccessView(m_dlssOut, nullptr, nullptr, cpu);
                g.dev->CreateUnorderedAccessView(m_dlssOut, nullptr, nullptr, rcpu);
                const FLOAT light[4] = {3.0f, 3.0f, 3.0f, 1.0f};
                const D3D12_RECT line{static_cast<LONG>(half) - 1, 0, static_cast<LONG>(half) + 1, static_cast<LONG>(color->height)};
                m_list->ClearUnorderedAccessViewFloat(rgpu, cpu, m_dlssOut, light, 1, &line);
                g_srvCpu.Free(cpu); // read when the clear was recorded
            }
            m_stats.dlssCompares++;
        }
        RunSanitizeOut(color->width, color->height);
        Require(color, D3D12_RESOURCE_STATE_COPY_DEST);
        m_barriers.push_back(Transition(m_dlssOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE));
        FlushBarriers();
        m_list->CopyResource(color->res, m_dlssOut);
        m_note.dlss = 1;
        // The copies of the scene this frame made before DLSS (jittered) get DLSS's picture too (key "]"): the game's post
        // read them after DLSS (2 copies, 3 reads a frame in the user's shaking frames: the jitter was back in the picture,
        // the image moved by minus the jitter's change each frame; gone with this).
        if (g_giControl.fixCopies)
            for (uint32_t i = 0; i < m_preCopyCount; i++)
            {
                auto* t = const_cast<TextureCore*>(static_cast<const TextureCore*>(m_preCopies[i]));
                if (t == color || t->width != color->width || t->height != color->height || t->format != color->format || t->samples != 1)
                    continue;
                Require(t, D3D12_RESOURCE_STATE_COPY_DEST);
                FlushBarriers();
                m_list->CopyResource(t->res, m_dlssOut);
                m_note.fixed++;
            }
        if (dumpScene && MvSequenceLevel() != 3)
        {
            char name[32];
            snprintf(name, sizeof(name), "mv%02d_out", m_seqDumpIndex);
            RecordDump(m_dlssOut, m_seqDumpIndex >= 0 ? name : "next_dlss_out", 0);
        }
        m_barriers.push_back(Transition(m_dlssOut, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        m_stats.dlssFrames++;
        RunSsms(color, depth, true);
        RunGlow(*info, color->width, color->height, motion);
    }
#include "d3d12/dumps.inc"
#include "d3d12/dlss.inc"

    Stats m_stats{};

private:
    struct StageState
    {
        Buffer12* cb[D3D10_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};
        Srv12* srv[D3D10_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
        Sampler12* sampler[D3D10_COMMONSHADER_SAMPLER_SLOT_COUNT] = {};
        UINT srvEnd = 0; // highest slot ever set + 1, for hazard scans
        uint32_t srvBoundMask = 0; // non-null slots in [0, kTableSrvs)
        D3D12_GPU_VIRTUAL_ADDRESS cbApplied[8] = {};
        bool srvDirty = true, samplerDirty = true;
        bool envAllBound = false, envSub0Bound = false, truePbrHdrBound = false;
        uint8_t waterFluidState = 0; // bit 0: waterFluidActiveNow, bit 1: riverFluidActiveNow
        UINT srvApplied = 0, samplerApplied = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE srvTable{}; // the table last set (the GI geometry pass reuses the PS's)
        D3D12_CPU_DESCRIPTOR_HANDLE srvTableSrc[kTableSrvs] = {};
        uint64_t srvTableEpoch = 0;
        bool srvTableValid = false;
    };
    struct VertexBinding
    {
        Buffer12* buffer = nullptr;
        UINT stride = 0, offset = 0;
    };

    std::atomic<ULONG> m_refs{1};
    UINT m_creationFlags;
    UINT m_exceptionMode = 0;
    UINT m_textFilter[2] = {};

    StageState m_stage[kStages];
    VS12* m_vs = nullptr;
    GS12* m_gs = nullptr;
    PS12* m_ps = nullptr;
    Layout12* m_layout = nullptr;
    VertexBinding m_vb[16];
    D3D12_VERTEX_BUFFER_VIEW m_vbApplied[16] = {};
    UINT m_vbAppliedEnd = 0;
    Buffer12* m_ib = nullptr;
    DXGI_FORMAT m_ibFormat = DXGI_FORMAT_R16_UINT;
    UINT m_ibOffset = 0;
    D3D12_INDEX_BUFFER_VIEW m_ibApplied{};
    D3D10_PRIMITIVE_TOPOLOGY m_topology = D3D10_PRIMITIVE_TOPOLOGY_UNDEFINED;
    Rtv12* m_rtv[8] = {};
    Dsv12* m_dsv = nullptr;
    Blend12* m_blend = nullptr;
    float m_blendFactor[4] = {1, 1, 1, 1};
    UINT m_sampleMask = 0xFFFFFFFF;
    Depth12* m_depth = nullptr;
    UINT m_stencilRef = 0;
    Raster12* m_raster = nullptr;
    D3D10_VIEWPORT m_vp10[16] = {};
    D3D12_VIEWPORT m_viewports[16] = {};
    UINT m_numViewports = 0;
    D3D10_RECT m_scissors[16] = {};
    UINT m_numScissors = 0;
    bool m_psoPending = false; // the last Pso() found its pipeline being created in the background
    bool m_psoDirty = true, m_psoValid = false, m_topologyDirty = true, m_omDirty = true, m_viewportDirty = true, m_scissorDirty = true;
    bool m_blendFactorDirty = true, m_stencilRefDirty = true;
    ID3D12PipelineState* m_psoApplied = nullptr;

    ID3D12GraphicsCommandList* m_list = nullptr;
    ID3D12CommandAllocator* m_alloc = nullptr;
    AllocatorPool m_allocs;
    std::vector<D3D12_RESOURCE_BARRIER> m_barriers;
    UploadRing m_frameRing;
    DescriptorRing m_srvRing;
    DescriptorRing m_samplerHeap; // used linearly; sampler tables are cached
    std::unordered_map<SamplerKey, D3D12_GPU_DESCRIPTOR_HANDLE, BytesHash> m_samplerTables;
    std::unordered_map<PsoKey, ID3D12PipelineState*, BytesHash> m_psos;
    static constexpr size_t kPsoFastSlots = 2048;
    struct PsoFastEntry
    {
        uint32_t epoch = ~0u;
        PsoKey key{};
        ID3D12PipelineState* pso = nullptr;
    };
    PsoFastEntry m_psoFast[kPsoFastSlots];
    static constexpr size_t kSrvCacheSlots = 1024;
    struct SrvCacheTag
    {
        uint64_t stamp = 0;
        uint64_t hash = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    };
    SrvCacheTag m_srvCacheTags[kSrvCacheSlots];
    D3D12_CPU_DESCRIPTOR_HANDLE m_srvCacheKeys[kSrvCacheSlots][kTableSrvs] = {};
    uint32_t m_srvCacheSerial = 1;
    uint32_t m_psoEpoch = 0; // g_psoEpoch the map was made under
    void SyncStreamBindMode(bool want);
    ID3D12Resource* m_zeroCb = nullptr;
    Srv12* m_giSrv = nullptr;          // CRYMT_GITEST texture
    D3D12_CPU_DESCRIPTOR_HANDLE m_giCpu{}; // the view pixel shaders see in place of the placeholder (none: the placeholder)
    ID3D12Resource* m_fplusTex = nullptr;     // 1024x128 RGBA32F: the Forward+ test's lamps and tile lists (UpdateFPlus)
    D3D12_CPU_DESCRIPTOR_HANDLE m_fplusCpu{}; // its view, in place of the Forward+ placeholder
    std::vector<float> m_fplusData, m_fplusLast;
    std::vector<uint32_t> m_fplusCount, m_fplusStart;
    struct FPlusStats
    {
        uint32_t lamps = 0, onScreen = 0, litTiles = 0, maxPerTile = 0, indices = 0;
        uint64_t uploads = 0;
    } m_fplusStats;
    ID3D12Resource* m_jitterTex = nullptr;    // 8x1 RGBA32F: the frame texture for the shadow mask (UpdateFrameTexture)
    D3D12_CPU_DESCRIPTOR_HANDLE m_jitterCpu{}; // its view, in place of the jitter placeholder
    // The foliage mask (R8, the scene's size): the patched z-prepass's SV_Target1, 1 on alpha-tested surfaces; cleared
    // at the frame's first z-prepass draw (BindFoliageMask). Read by the contact shadows (in place of the foliage
    // placeholder) and GTAO.
    ID3D10Texture2D* m_foliageTex = nullptr;
    Rtv12* m_foliageRtv = nullptr;
    Rtv12* m_shadowMaskRtv = nullptr; // the deferred shadow pass's target (the sun's shadow in red), for GTAO
    Rtv12* m_sceneColorRtv = nullptr; // main HDR scene color target tracked during the frame
    Dsv12* m_sceneDepthDsv = nullptr; // main scene depth buffer tracked alongside m_sceneColorRtv
    D3D10_VIEWPORT m_sceneVpCur{};
    bool m_sceneVpCurValid = false;
    uint64_t m_sceneCurFrame = ~0ull;
    uint32_t m_sceneExpectW = 0, m_sceneExpectH = 0;
    static bool IsMainSceneHdrTarget(const TextureCore* c, const TextureCore* d, UINT expectW, UINT expectH)
    {
        if (!c || !d || c->buffer || d->buffer || c->samples != 1 || d->samples != 1 || c->depthOrArray != 1 || c->mips != 1)
            return false;
        if (c->format != DXGI_FORMAT_R16G16B16A16_FLOAT && c->format != DXGI_FORMAT_R16G16B16A16_TYPELESS)
            return false;
        if (c->width < 64 || c->height < 64 || d->width < c->width || d->height < c->height)
            return false;
        if (expectW && expectH && (c->width != expectW || c->height != expectH))
            return false;
        return true;
    }
    float m_ssaoParams[4] = {1, 0, 2, 2};  // the engine's SSAO pass's constants (NoteSsaoParams) and the last frame it drew
    uint64_t m_ssaoFrame = ~0ull;
    uint64_t m_maskSunFrame = ~0ull;  // the last frame it drew the sun (else its red is a lamp's)
    uint64_t m_giRunFrame = ~0ull;      // m_frame of the last GI pass: the shaders get the GI texture up to 2 frames later
    uint32_t m_giBindStale = 0;         // draws since the last GI pass left without the GI texture (the GI log)
    // Per frame, for the capture key's log (the DLAA shake): DLSS and GI done, after the scene's hand-over the number of
    // reads of the DLSS'd colour, draws into it (with depth: 3D content after DLSS), the jitter DLSS was told.
    struct FrameNote
    {
        uint64_t frame;
        uint32_t dlss, gi, colourReads, lateDraws, late3D;
        uint32_t copies, copyReads; // copies of the scene colour made before DLSS (copy calls, full-size draws reading it), their reads after
        uint32_t fixed;             // of them given DLSS's picture (key "]")
        float jx, jy;
    };
    const ResourceInfo* m_preCopies[8] = {};
    uint32_t m_preCopyCount = 0;
    // CRYMT_COPYLOG=1 with CRYMT_MARKERS=1 (diagnosis, 2026-11-13: which of the engine's passes copy the jittered scene
    // before DLSS and which read the copies after it - the "]" fix's clean form): per copy the pass and how it was made,
    // per read after the hand-over the pass and the pixel shader; logged every 600 frames.
    std::string m_preCopyWhere[8];
    std::string m_handOverPass;
    std::string m_preCopyReads[8];
    std::string CurrentPass() const
    {
        return m_passNames.empty() ? std::string("(no pass)") : std::string(m_passNames.back().begin(), m_passNames.back().end());
    }
    static bool CopyLog()
    {
        static const bool on = GetEnvironmentVariableW(L"CRYMT_COPYLOG", nullptr, 0) != 0;
        return on;
    }
    // A texture of the scene colour's size and format (the last hand-over's).
    bool LikeSceneColour(const ResourceInfo* info) const
    {
        if (!info || !m_doneColour || info->buffer || !m_doneWidth)
            return false;
        const auto* a = static_cast<const TextureCore*>(info);
        return a->width == m_doneWidth && a->height == m_doneHeight && a->format == m_doneFormat;
    }
    void NotePreCopy(const ResourceInfo* dst, const char* how = "copy")
    {
        for (uint32_t i = 0; i < m_preCopyCount; i++)
            if (m_preCopies[i] == dst)
                return;
        if (m_preCopyCount < 8)
        {
            if (CopyLog())
            {
                char text[160];
                snprintf(text, sizeof(text), "%s in [%s] ps %016llx", how, CurrentPass().c_str(),
                         static_cast<unsigned long long>(m_ps ? m_ps->contentHash : 0));
                m_preCopyWhere[m_preCopyCount] = text;
                m_preCopyReads[m_preCopyCount].clear();
            }
            m_preCopies[m_preCopyCount++] = dst;
        }
        m_note.copies++;
    }
    FrameNote m_note{};
    FrameNote m_notes[16]{};
    const ResourceInfo* m_doneColour = nullptr; // compared only: the engine may have let it go since
    UINT m_doneWidth = 0, m_doneHeight = 0;     // its size (0: a buffer) and format
    DXGI_FORMAT m_doneFormat = DXGI_FORMAT_UNKNOWN;
    bool m_pastScene = false;
    // The swap chain that presents the scene (the first present after a scene's hand-over, SceneDone): the panel and the
    // voxel view are drawn on its presents only. The editor's other windows present through the same device (Sandbox X's
    // asset browser preview showed the panel, the user 2026-11-19); without hand-overs (no GI, no DLAA) on every present.
    bool m_sceneForPresent = false;
    const void* m_panelChain = nullptr;
    Srv12* m_foliageSrv = nullptr;
    UINT m_foliageW = 0, m_foliageH = 0;
    uint64_t m_foliageFrame = ~0ull;
    ID3D10Texture2D* m_biasTex = nullptr; // BindBiasMask
    Rtv12* m_biasRtv = nullptr;
    Srv12* m_biasSrv = nullptr;
    UINT m_biasW = 0, m_biasH = 0;
    uint64_t m_biasFrame = ~0ull;
    ID3D10Texture2D* m_partTex[2] = {}; // BindParticleLayer
    Rtv12* m_partRtv[2] = {};
    Srv12* m_partSrv[2] = {};
    UINT m_partW = 0, m_partH = 0;
    uint64_t m_partFrame[2] = {~0ull, ~0ull};
    // The materials' SSR (d3d12/matssr.inc): their two targets (k and roughness, the direction), the pass.
    ID3D10Texture2D* m_reflTex[2] = {};
    Rtv12* m_reflRtv[2] = {};
    Srv12* m_reflSrv[2] = {};
    UINT m_reflW = 0, m_reflH = 0;
    uint64_t m_reflFrame = ~0ull, m_matSsrTriedFrame = ~0ull, m_reflDraws = 0;
    ID3D12RootSignature* m_matSsrRoot = nullptr;
    ID3D12PipelineState* m_matSsrPso = nullptr;
    ID3D12PipelineState* m_matSsrCs[4] = {}; // trace, resolve, temporal, voxSpec
    TextureCore m_ssrHit[2]{};               // trace/resolve results
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssrHitSrv[2]{}, m_ssrHitUav[2]{};
    TextureCore m_ssrVox{};                  // half-res voxel specular cone result (RGBA16F)
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssrVoxSrv{}, m_ssrVoxUav{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssrNull3d[4]{}; // RGBA16F, RGBA8_UNORM, R8G8B8A8_SNORM, R11G11B10_FLOAT
    TextureCore m_ssrDist{};                 // normalized hit distance for contact hardening
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssrDistSrv{}, m_ssrDistUav{};
    TextureCore m_ssrHitHist[2]{};           // temporal history (RGBA16F)
    TextureCore m_ssrMetaHist[2]{};          // temporal metadata: wP, oct(R), hitDist
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssrHitHistSrv[2]{}, m_ssrHitHistUav[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssrMetaHistSrv[2]{}, m_ssrMetaHistUav[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssrNullUav{}, m_ssrNullDistUav{};
    int m_ssrHistCur = 0;
    uint64_t m_ssrHistFrame = ~0ull;
    float m_ssrPrevTime = 0.0f;
    bool m_ssrHavePrevTime = false;
    float m_ssrFrameDt = 1.0f / 60.0f;
    float m_ssrCamSpeed = 0.0f;
    bool m_ssrCamCut = true;
    bool m_matSsrFailed = false;
    const void* m_reflScene = nullptr;   // the scene target the materials drew into with them (the passes draw there)
    uint64_t m_reflLateFrame = ~0ull, m_matSsrLateFrame = ~0ull; // materials drawn after the main pass (the weapon): its late pass
    // The previous frame's scene halved level by level (RunSsrBlur): rough reflections.
    static constexpr UINT kSsrBlurLevels = 6;
    TextureCore m_ssrBlur{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssrBlurSrv{}, m_ssrBlurMipSrv[kSsrBlurLevels]{}, m_ssrBlurUav[kSsrBlurLevels]{};
    ID3D12RootSignature* m_ssrBlurRoot = nullptr;
    ID3D12PipelineState* m_ssrBlurPso[3] = {};
    bool m_ssrBlurFailed = false;
    uint64_t m_ssrBlurFrame = ~0ull;
    uint64_t m_partDraws = 0;
    ID3D10Texture2D* m_bendTex = nullptr; // BindBendVelocity
    Rtv12* m_bendRtv = nullptr;
    Srv12* m_bendSrv = nullptr;
    UINT m_bendW = 0, m_bendH = 0;
    uint64_t m_bendFrame = ~0ull;
    int m_seqDumpIndex = -1;               // the CRYMT_MVSEQ frame being dumped (-1: a single capture-key frame)
    ID3D10Texture2D* m_objMvTex = nullptr; // BindObjectMotion
    Rtv12* m_objMvRtv = nullptr;
    Srv12* m_objMvSrv = nullptr;
    UINT m_objMvW = 0, m_objMvH = 0;
    uint64_t m_objMvFrame = ~0ull;
    float m_objMvShutter = 1.0f;
    bool m_giPrevObjMvOk = false;
    float m_mvPrevTime = 0;
    bool m_mvHavePrevTime = false;
    float m_bendScale = 1.0f; // the bent vegetation's move per 1/60 s to the frame's (the motion pass's, for GTAO's history)
    bool m_giBendOk = false;  // t44 holds this frame's bent vegetation's move (GTAO's history follows it)
    float m_frameLast[64] = {1e9f};             // the frame texture's last data
    // The water's SSR on the previous frame's scene (WaterPrevFrame): the GI's colour copy and its frame, its view, the
    // previous main camera (view, projection, place, jitter) and its frame.
    uint64_t m_giColorFrame = ~0ull, m_ssrPrevCamFrame = ~0ull;
    bool m_ssrPrevOn = false;
    uint64_t m_ssrPrevBinds = 0;
    ID3D12Resource* m_ssrPrevRes = nullptr;
    ID3D12Resource* m_sceneCopy = nullptr; // the previous frame's scene without the GI (SceneCopyDone)
    D3D12_CPU_DESCRIPTOR_HANDLE m_sceneCopyUav{};
    UINT m_sceneCopyW = 0, m_sceneCopyH = 0;
    DXGI_FORMAT m_sceneCopyFormat{};
    uint64_t m_sceneCopyFrame = ~0ull;
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssrPrevSrv{};
    float m_ssrPrevView[16] = {}, m_ssrPrevProj[16] = {}, m_ssrPrevCamPos[4] = {}, m_ssrPrevShift[2] = {};
    float m_ssrCurView[16] = {}, m_ssrCurProj[16] = {}, m_ssrCurCamPos[4] = {}, m_ssrCurShift[2] = {};
    uint64_t m_ssrCurFrame = ~0ull;
    ID3D12Resource* m_giColor = nullptr;   // previous frame's HDR scene colour
    D3D12_CPU_DESCRIPTOR_HANDLE m_giColorUav{};
    bool m_giColorHasUav = false;
    ID3D12Resource* m_giHist[2] = {};      // half-resolution GI, ping-pong
    D3D12_CPU_DESCRIPTOR_HANDLE m_giHistSrv[2] = {};
    D3D12_RESOURCE_STATES m_giHistState[2] = {};
    ID3D12RootSignature* m_giRoot = nullptr;
    ID3D12RootSignature* m_depthAlignRoot = nullptr; // SceneDepth (the editor's viewports)
    ID3D12PipelineState* m_depthAlignPso = nullptr;
    bool m_depthAlignFailed = false;
    TextureCore m_depthAligned{};
    float m_depthAlignRect[4] = {};
    // Bend's screen-space shadows (RunSss): R8 occlusion at the z-prepass target's size (unordered access, then read by
    // the deferred shadow pass in place of the sss placeholder) and its view; the pipeline; the frames they were tried and
    // made in; the sun's clip position with the frame's jitter and the far plane (UpdateFrameTexture); the z-prepass
    // target the frame's z-prepass draws wrote (BindFoliageMask).
    TextureCore m_sss{}, m_sssTmp{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_sssSrv{}, m_sssTmpSrv{};
    ID3D12RootSignature* m_sssRoot = nullptr;
    ID3D12PipelineState* m_sssPso = nullptr;
    ID3D12PipelineState* m_sssPsoFirst = nullptr; // the first-person view's pass
    ID3D12PipelineState* m_sssSkinBlurPso = nullptr; // 2-px cross-bilateral filter on skin pixels
    int m_sssCount[2] = {};                       // their samples
    bool m_sssFailed = false;
    uint64_t m_sssTriedFrame = ~0ull, m_sssFrame = ~0ull;
    float m_sssClip[4] = {};
    float m_sssFar = 0;
    bool m_sssSun = false;
    float m_sssTan[2] = {1, 1}; // the view's half angles' tangents
    // NearCS (near_sss.hlsl): 1P weapon projection, temporal reprojection matrices & denoiser resources.
    float m_sssWeaponProj[4] = {};
    bool m_sssWeaponProjValid = false;
    float m_sssShift[2] = {}, m_sssPrevShift[2] = {};
    float m_sssSunWorld[3] = {};
    float m_sssView[16] = {}, m_sssProj[16] = {}, m_sssCamPos[4] = {};
    float m_sssPrevView[16] = {}, m_sssPrevProj[16] = {}, m_sssPrevCamPos[4] = {};
    bool m_sssHavePrev = false;
    ID3D12RootSignature* m_nearSssRoot = nullptr;
    // 2-pass Separable Screen-Space SSS (d3d12/skin_ssss.inc).
    ID3D12RootSignature* m_skinSsssRoot = nullptr;
    ID3D12PipelineState* m_skinSsssHorizPso = nullptr;
    ID3D12PipelineState* m_skinSsssVertPso = nullptr;
    ID3D12PipelineState* m_skinSsssClearPso = nullptr;
    DXGI_FORMAT m_skinSsssVertFmt = DXGI_FORMAT_UNKNOWN;
    bool m_skinSsssFailed = false;
    TextureCore m_skinSsssPing{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_skinSsssPingSrv{}, m_skinSsssPingUav{}, m_skinSsssNullUav{};
    ID3D12PipelineState* m_nearTracePso = nullptr;
    ID3D12PipelineState* m_nearTempPso = nullptr;
    ID3D12PipelineState* m_nearAtrousPso = nullptr;
    bool m_nearSssFailed = false;
    TextureCore m_nearRaw{}, m_nearHist[2]{}, m_nearPing[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_nearRawSrv{}, m_nearRawUav{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_nearHistSrv[2]{}, m_nearHistUav[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_nearPingSrv[2]{}, m_nearPingUav[2]{};
    int m_nearHistIdx = 0;
    bool m_nearHistValid = false;
    TextureCore* m_zTarget = nullptr;
    uint64_t m_zTargetFrame = ~0ull;
    UINT m_zMaxW = 0, m_zMaxH = 0, m_zPrevW = 0, m_zPrevH = 0; // BindFoliageMask: this frame's largest z-prepass, the last one's
    uint64_t m_zMaxFrame = ~0ull;
    // The depth pyramid for the water's SSR (RunHiz): the texture with all levels, its view, a UAV per level, the
    // pipelines, the frames it was tried and made in, near / far from the frame's camera.
    static constexpr UINT kHizLevels = 7;
    TextureCore m_hiz{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_hizSrv{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_hizUav[kHizLevels] = {};
    ID3D12RootSignature* m_hizRoot = nullptr;
    ID3D12PipelineState* m_hizInitPso = nullptr;
    ID3D12PipelineState* m_hizDownPso = nullptr;
    bool m_hizFailed = false;
    uint64_t m_hizTriedFrame = ~0ull, m_hizFrame = ~0ull;
    float m_hizNearOverFar = 0;
    // Volumetric fog, stage 1 (RunVfog): the volume over the screen (RGBA16F, 16-pixel tiles x kVfogSlices), its views,
    // the pipeline, the frames it was tried and made in, the scene target it was made for (only its fog pass reads it:
    // reflections and cube faces keep the engine's fog), the last fog constants read (vfParams, vfFogColor, Mie, Rayleigh).
    static constexpr UINT kVfogSlices = 64;
    static constexpr float kVfogReach = 128.0f; // metres; the patched FogPass has the same (CryMT_VFog). 64 m held only
                                                // ~40% of island's fog (2026-11-14), the sun's cascades reach ~160 m
    TextureCore m_vfog{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_vfogSrv{}, m_vfogUav{};
    TextureCore m_vfogLocal{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_vfogLocalSrv{}, m_vfogLocalUav{};
    TextureCore m_fogRays{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_fogRaysSrv{}, m_fogRaysUav{};
    ID3D12RootSignature* m_fogRaysRoot = nullptr;
    ID3D12PipelineState* m_fogRaysPso = nullptr;
    bool m_fogRaysFailed = false, m_fogRaysActive = false;
    TextureCore m_fogRaysScratch{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_fogRaysScratchSrv{}, m_fogRaysScratchUav{};
    ID3D12RootSignature* m_fogRaysBlurRoot = nullptr;
    ID3D12PipelineState* m_fogRaysBlurPso = nullptr;
    bool m_fogRaysBlurFailed = false;
    TextureCore m_globalFogRays{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_globalFogRaysSrv{}, m_globalFogRaysUav{};
    TextureCore m_globalFogRaysScratch{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_globalFogRaysScratchSrv{}, m_globalFogRaysScratchUav{};
    ID3D12RootSignature* m_globalFogRaysRoot = nullptr;
    ID3D12PipelineState* m_globalFogRaysPso = nullptr;
    ID3D12RootSignature* m_globalFogRaysBlurRoot = nullptr;
    ID3D12PipelineState* m_globalFogRaysBlurPso = nullptr;
    bool m_globalFogRaysFailed = false, m_globalFogRaysBlurFailed = false;
    uint64_t m_globalFogRaysFrame = ~0ull;
    TextureCore m_vfogParam{}; // the fog pass's parameters (4x1 RGBA32F: the near air, fogVol strength, mark, sun), written by the pass
    D3D12_CPU_DESCRIPTOR_HANDLE m_vfogParamSrv{}, m_vfogParamUav{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_vfogNull3d{}; // a null 3D view: the volume's slot when there is none (reads zero)
    // The final HDR pass's parameters (UpdatePostParams; the patched HDRFinalScenePS, Settings.cpp kTonemapDecl): 4x1
    // RGBA32F: [0] tonemap (mode, exp, ownCurve, 4242), [1] (deband, visorWet, rainTime, 1), [2] (visorSpawn, frameSeed, invW, invH).
    ID3D12Resource* m_postParam = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE m_postParamSrv{};
    float m_postParamLast[16] = {-1};
    // Stage 2: dynamic rain state, eye-under-roof readback, and optional 1P Weapon DOF resources.
    ID3D12Resource* m_eyeRoofRb[3] = {};
    int m_eyeRoofSlot = 0;
    bool m_eyeRoofReady[3] = {};
    float m_eyeUnderRoof = 0.0f;
    float m_rainWet = 0.0f;
    float m_visorWet = 0.0f;
    float m_visorSpawn = 0.0f;
    double m_rainTimeSec = 0.0;
    LARGE_INTEGER m_rainLastTick{};
    ID3D12Resource* m_paramsTex = nullptr;   // 16x1 RGBA32F structured runtime flags/params (UpdateParamsTexture)
    D3D12_CPU_DESCRIPTOR_HANDLE m_paramsCpu{};
    float m_paramsLast[64] = {};
    bool m_paramsValid = false;
    bool m_paramsTruePbr = false;
    uint64_t m_paramsFrame = ~0ull;
    TextureCore* m_sssHwTex = nullptr;
    uint64_t m_sssHwFrame = ~0ull;
    TextureCore m_wpnDofTex{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_wpnDofSrv{}, m_wpnDofUav{};
    ID3D12RootSignature* m_wpnDofRoot = nullptr;
    ID3D12PipelineState* m_wpnDofPso = nullptr;
    bool m_wpnDofFailed = false;
    uint64_t m_wpnDofFrame = ~0ull;
    TextureCore* m_wpnDofSrc = nullptr;
    // Illum's .pbr emissive pre-baking state (UpdatePbrParams; Settings.cpp CryMT_PbrEmisTex).
    float m_pbrEmisScaleLast = -1.0f;
    uint32_t m_pbrEmisSerialLast = ~0u;
    ID3D12RootSignature* m_pbrEmisRoot = nullptr;
    ID3D12PipelineState* m_pbrEmisPso = nullptr;
    bool m_pbrEmisFailed = false;
    std::unordered_map<int, Srv12*> m_pbrStockBrSrvs; // 1x1 RGBA32F {0,0,0,stockBr} for .pbr materials without emissive
    bool m_truePbrLast = true;
    // Pre-integrated skin scattering 2D LUT (256x256 RGBA16F; Penner & Borshukov 2011).
    Srv12* m_skinLutView = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE m_skinLutSrv{};
    bool m_skinLutTried = false;
    // Asynchronous savegame thumbnail capture (CRYMT_ASYNCSAVE_THUMB, default on).
    static constexpr UINT kThumbW = 256, kThumbH = 144, kThumbRowPitch = 1024, kThumbBytes = kThumbRowPitch * kThumbH;
    static constexpr int kThumbSlots = 3;
    ID3D12RootSignature* m_thumbRoot = nullptr;
    ID3D12PipelineState* m_thumbPso = nullptr;
    bool m_thumbFailed = false;
    ID3D12Resource* m_thumbTex = nullptr;
    D3D12_RESOURCE_STATES m_thumbTexState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_CPU_DESCRIPTOR_HANDLE m_thumbUav{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_thumbBackSrv{};
    ID3D12Resource* m_thumbReadback[kThumbSlots]{};
    uint8_t* m_thumbCpu[kThumbSlots]{};
    uint64_t m_thumbFence[kThumbSlots]{};
    int m_thumbWriteSlot = -1;
    int m_thumbReadySlot = -1;
    uint64_t m_thumbReadyFence = 0;
    SRWLOCK m_thumbLock = SRWLOCK_INIT;
    ID3D12RootSignature* m_vfogRoot = nullptr;
    ID3D12PipelineState* m_vfogPso = nullptr;
    bool m_vfogFailed = false;
    uint64_t m_vfogTriedFrame = ~0ull, m_vfogFrame = ~0ull, m_vfogLocalFrame = ~0ull;
    const ResourceInfo* m_vfogTarget = nullptr;
    const ResourceInfo* m_vfogLocalTarget = nullptr;
    float m_vfogConstants[4][4] = {};
    // Stage 2, the sun's shadows in the fog: the sun's shadow maps seen drawn (NoteSunMap), kept by map so the cached
    // cascades (e_gsm_cache: not redrawn every frame) stay known; cleared with a reset (level load, camera cut). Per map
    // its light matrix (world positions, row vectors), the light's far distance, the frame it was last drawn in. A map
    // reused for another light leaves the table. The map's depth view is held (it keeps the texture): by a bare pointer
    // the fog read a texture the engine had let go (2026-11-25, Sandbox X: a barrier on freed memory, the device removed).
    struct SunMap
    {
        Dsv12* view = nullptr;
        float mv[16] = {};
        float lightFar = 0;
        uint64_t frame = 0;
    };
    static constexpr int kSunMaps = 6, kVfogCascades = 4;
    SunMap m_sunMaps[kSunMaps];
    static void DropSunMap(SunMap& s)
    {
        Bind(s.view, static_cast<Dsv12*>(nullptr));
        s = SunMap{};
    }
    bool m_vfogShadowPending = false, m_vfogPendingSun = false; // PassMatrices: a shadow map's matrix, the sun's
    float m_vfogPendingMv[16] = {};
    uint32_t m_vfogCascadesUsed = 0; // the last fog pass's cascades (for the log)
    TextureCore m_waterShadow{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_waterShadowSrv{}, m_waterShadowUav{};
    ID3D12RootSignature* m_waterShadowRoot = nullptr;
    ID3D12PipelineState* m_waterShadowPso = nullptr;
    bool m_waterShadowFailed = false;
    uint64_t m_waterShadowTriedFrame = ~0ull, m_waterShadowFrame = ~0ull;
    const ResourceInfo* m_waterShadowTarget = nullptr;
    uint32_t m_waterShadowCascadesUsed = 0;
    // OpticScope world-only HDR scene copy + separated 1P viewmodel buffers (active only when OpticScope was drawn in last 2 frames).
    TextureCore m_opticWorldTex{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_opticWorldSrv{};
    TextureCore m_optic1pColor{}, m_optic1pDepth{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_optic1pColorRtv{}, m_optic1pColorSrv{}, m_optic1pDepthDsv{}, m_optic1pDepthSrv{};
    TextureCore m_optic1pGi{}, m_optic1pShadow{}, m_optic1pSss{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_optic1pGiSrv{}, m_optic1pGiUav{}, m_optic1pShadowSrv{}, m_optic1pShadowUav{}, m_optic1pSssSrv{}, m_optic1pSssUav{};
    TextureCore m_optic1pNearHist[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_optic1pNearHistSrv[2]{}, m_optic1pNearHistUav[2]{};
    int m_optic1pNearHistIdx = 0;
    uint64_t m_optic1pNearHistFrame = ~0ull;
    float m_optic1pNearPrevView[16] = {}, m_optic1pNearPrevCamPos[4] = {}, m_optic1pNearPrevShift[2] = {};
    TextureCore m_optic1pRefl[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_optic1pReflRtv[2]{}, m_optic1pReflSrv[2]{};
    uint64_t m_optic1pReflClearedFrame = ~0ull, m_optic1pReflHasDrawsFrame = ~0ull, m_optic1pReflAppliedFrame = ~0ull;
    DXGI_FORMAT m_optic1pDsvFmt = DXGI_FORMAT_UNKNOWN;
    ID3D12RootSignature* m_opticCompRoot = nullptr;
    ID3D12PipelineState* m_opticCompPso = nullptr;
    DXGI_FORMAT m_opticCompFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT m_opticCompDsvFmt = DXGI_FORMAT_UNKNOWN;
    bool m_opticCompFailed = false;
    ID3D12RootSignature* m_opticLitRoot = nullptr;
    ID3D12PipelineState* m_opticLitPso = nullptr;
    bool m_opticLitFailed = false;
    uint64_t m_opticLastSeenFrame = ~0ull, m_opticCopyFrame = ~0ull;
    uint64_t m_optic1pDepthClearedFrame = ~0ull, m_optic1pColorClearedFrame = ~0ull;
    uint64_t m_optic1pZPassFrame = ~0ull, m_optic1pLitFrame = ~0ull;
    uint64_t m_optic1pHasDrawsFrame = ~0ull, m_optic1pCompositedFrame = ~0ull;
    uint8_t m_opticOmMode = 0, m_opticOmApplied = 0, m_opticDepthMode = 0, m_opticDepthApplied = 0;
    bool m_optic1pLitApplied = false;
    const ResourceInfo* m_opticCopySrc = nullptr;
    bool m_opticSeen1P = false, m_opticLastWas1P = false;
    bool m_opticFogBefore1P = false, m_opticFogAfter1P = false;
    bool m_opticMatSsrBefore1P = false, m_opticEngineCopyBefore1P = false;
    bool m_opticTraceActive = false;
    uint32_t m_opticWorldBefore1P = 0, m_optic1PDraws = 0;
    uint32_t m_opticWorldOpaqueAfter1P = 0, m_opticWorldTranspAfter1P = 0;
    uint32_t m_opticTransitions = 0, m_opticScopeDrawsFrame = 0, m_opticScopeSubstFrame = 0;
    uint32_t m_opticZPassSkipped = 0, m_opticZPassRedir = 0, m_opticLitRunsFrame = 0;
    uint32_t m_optic1pRedirDraws = 0, m_optic1pPostDraws = 0, m_opticCompositesFrame = 0;
    uint32_t m_opticDetailLogs = 0, m_opticFrameLogs = 0;
    uint64_t m_opticLastSummaryFrame = ~0ull;
    bool m_opticInterleaveLogged = false;
    std::string m_opticTrace;
    static DXGI_FORMAT DepthTypelessFormat(DXGI_FORMAT f)
    {
        switch (f)
        {
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24G8_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32G8X24_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_TYPELESS;
        default: return DXGI_FORMAT_UNKNOWN;
        }
    }
    static bool DepthHasStencil(DXGI_FORMAT f)
    {
        return f == DXGI_FORMAT_D24_UNORM_S8_UINT || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    }
    bool OpticSepActive() const
    {
        return g_giControl.opticCopy.load(std::memory_order_relaxed) != 0 &&
               m_opticLastSeenFrame != ~0ull && m_frame <= m_opticLastSeenFrame + 2 &&
               !m_engineCubePass && !m_pastScene && !m_glowList && !(m_vs && m_vs->motionBlur);
    }
    bool EnsureOptic1pDepth(UINT w, UINT h, DXGI_FORMAT dsvFmt)
    {
        const DXGI_FORMAT typeless = DepthTypelessFormat(dsvFmt);
        if (!w || !h || typeless == DXGI_FORMAT_UNKNOWN)
            return false;
        const bool depthNeed = !m_optic1pDepth.res || m_optic1pDepth.width != w ||
                               m_optic1pDepth.height != h || m_optic1pDsvFmt != dsvFmt;
        if (depthNeed)
        {
            DeferRelease(m_optic1pDepth.res);
            m_optic1pDepth.res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = w;
            d.Height = h;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = typeless;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            D3D12_CLEAR_VALUE cv{};
            cv.Format = dsvFmt;
            cv.DepthStencil.Depth = 1.0f;
            cv.DepthStencil.Stencil = 0;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_optic1pDepth.res))))
            {
                m_optic1pDepth.res = nullptr;
                LogLimited("optic1pdepfail", "optic 1P depth target %ux%u dsvFmt %d creation failed", w, h, static_cast<int>(dsvFmt));
                return false;
            }
            m_optic1pDepth.dim = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
            m_optic1pDepth.width = w;
            m_optic1pDepth.height = h;
            m_optic1pDepth.depthOrArray = 1;
            m_optic1pDepth.format = typeless;
            m_optic1pDepth.samples = 1;
            m_optic1pDepth.mips = 1;
            m_optic1pDepth.state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            m_optic1pDsvFmt = dsvFmt;
            if (!m_optic1pDepthDsv.ptr)
                m_optic1pDepthDsv = g_dsvCpu.Alloc();
            if (!m_optic1pDepthSrv.ptr)
                m_optic1pDepthSrv = g_srvCpu.Alloc();
            D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
            dd.Format = dsvFmt;
            dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            g.dev->CreateDepthStencilView(m_optic1pDepth.res, &dd, m_optic1pDepthDsv);
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DepthSrvFormat(dsvFmt);
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            g.dev->CreateShaderResourceView(m_optic1pDepth.res, &sd, m_optic1pDepthSrv);
            g_srvCpuEpoch.fetch_add(1, std::memory_order_relaxed);
            Log("optic 1P depth target: %ux%u typeless %d dsv %d srv %d", w, h,
                static_cast<int>(typeless), static_cast<int>(dsvFmt), static_cast<int>(sd.Format));
        }
        return m_optic1pDepth.res != nullptr;
    }
    bool EnsureOptic1pColor(const TextureCore* rt)
    {
        if (!rt || !rt->res || rt->buffer || rt->samples != 1)
            return false;
        const bool colorNeed = !m_optic1pColor.res || m_optic1pColor.width != rt->width ||
                               m_optic1pColor.height != rt->height || m_optic1pColor.format != rt->format;
        if (colorNeed)
        {
            DeferRelease(m_optic1pColor.res);
            m_optic1pColor.res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = rt->width;
            d.Height = rt->height;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = rt->format;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            D3D12_CLEAR_VALUE cv{};
            cv.Format = rt->format;
            cv.Color[0] = 0.0f;
            cv.Color[1] = 0.0f;
            cv.Color[2] = 0.0f;
            cv.Color[3] = -1.0f;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_optic1pColor.res))))
            {
                m_optic1pColor.res = nullptr;
                LogLimited("optic1pcolfail", "optic 1P color target %ux%u fmt %d creation failed", rt->width, rt->height, static_cast<int>(rt->format));
                return false;
            }
            m_optic1pColor.dim = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
            m_optic1pColor.width = rt->width;
            m_optic1pColor.height = rt->height;
            m_optic1pColor.depthOrArray = 1;
            m_optic1pColor.format = rt->format;
            m_optic1pColor.samples = 1;
            m_optic1pColor.mips = 1;
            m_optic1pColor.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (!m_optic1pColorRtv.ptr)
                m_optic1pColorRtv = g_rtvCpu.Alloc();
            if (!m_optic1pColorSrv.ptr)
                m_optic1pColorSrv = g_srvCpu.Alloc();
            g.dev->CreateRenderTargetView(m_optic1pColor.res, nullptr, m_optic1pColorRtv);
            g.dev->CreateShaderResourceView(m_optic1pColor.res, nullptr, m_optic1pColorSrv);
            g_srvCpuEpoch.fetch_add(1, std::memory_order_relaxed);
            Log("optic 1P color target: %ux%u fmt %d", rt->width, rt->height, static_cast<int>(rt->format));
        }
        return m_optic1pColor.res != nullptr;
    }
    void ClearOptic1pDepthIfNeeded(UINT w, UINT h, DXGI_FORMAT dsvFmt)
    {
        if (m_optic1pDepthClearedFrame == m_frame && m_optic1pDepth.res &&
            m_optic1pDepth.width == w && m_optic1pDepth.height == h && m_optic1pDsvFmt == dsvFmt)
            return;
        if (!EnsureOptic1pDepth(w, h, dsvFmt))
            return;
        Require(&m_optic1pDepth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        FlushBarriers();
        const D3D12_CLEAR_FLAGS flags = D3D12_CLEAR_FLAG_DEPTH | (DepthHasStencil(dsvFmt) ? D3D12_CLEAR_FLAG_STENCIL : static_cast<D3D12_CLEAR_FLAGS>(0));
        m_list->ClearDepthStencilView(m_optic1pDepthDsv, flags, 1.0f, 0, 0, nullptr);
        m_optic1pDepthClearedFrame = m_frame;
    }
    void ClearOptic1pColorIfNeeded(const TextureCore* rt)
    {
        if (m_optic1pColorClearedFrame == m_frame && m_optic1pColor.res &&
            m_optic1pColor.width == rt->width && m_optic1pColor.height == rt->height &&
            m_optic1pColor.format == rt->format)
            return;
        if (!EnsureOptic1pColor(rt))
            return;
        Require(&m_optic1pColor, D3D12_RESOURCE_STATE_RENDER_TARGET);
        FlushBarriers();
        static const FLOAT kClear[4] = {0.0f, 0.0f, 0.0f, -1.0f};
        m_list->ClearRenderTargetView(m_optic1pColorRtv, kClear, 0, nullptr);
        m_optic1pColorClearedFrame = m_frame;
    }
    bool EnsureOptic1pRefl(const TextureCore* rt)
    {
        if (!rt || !rt->res || rt->buffer || rt->samples != 1)
            return false;
        for (int i = 0; i < 2; i++)
        {
            TextureCore& t = m_optic1pRefl[i];
            if (t.res && t.width == rt->width && t.height == rt->height && t.format == DXGI_FORMAT_R16G16B16A16_FLOAT)
                continue;
            DeferRelease(t.res);
            t.res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = rt->width;
            d.Height = rt->height;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            D3D12_CLEAR_VALUE cv{};
            cv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&t.res))))
            {
                t.res = nullptr;
                LogLimited("optic1preflfail", "optic 1P refl target %d %ux%u creation failed", i, rt->width, rt->height);
                return false;
            }
            t.dim = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
            t.width = rt->width;
            t.height = rt->height;
            t.depthOrArray = 1;
            t.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            t.samples = 1;
            t.mips = 1;
            t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (!m_optic1pReflRtv[i].ptr)
                m_optic1pReflRtv[i] = g_rtvCpu.Alloc();
            if (!m_optic1pReflSrv[i].ptr)
                m_optic1pReflSrv[i] = g_srvCpu.Alloc();
            g.dev->CreateRenderTargetView(t.res, nullptr, m_optic1pReflRtv[i]);
            g.dev->CreateShaderResourceView(t.res, nullptr, m_optic1pReflSrv[i]);
            g_srvCpuEpoch.fetch_add(1, std::memory_order_relaxed);
        }
        return m_optic1pRefl[0].res && m_optic1pRefl[1].res;
    }
    void ClearOptic1pReflIfNeeded(const TextureCore* rt)
    {
        if (m_optic1pReflClearedFrame == m_frame && m_optic1pRefl[0].res && m_optic1pRefl[1].res &&
            m_optic1pRefl[0].width == rt->width && m_optic1pRefl[0].height == rt->height)
            return;
        if (!EnsureOptic1pRefl(rt))
            return;
        Require(&m_optic1pRefl[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
        Require(&m_optic1pRefl[1], D3D12_RESOURCE_STATE_RENDER_TARGET);
        FlushBarriers();
        static const FLOAT kZero[4] = {};
        m_list->ClearRenderTargetView(m_optic1pReflRtv[0], kZero, 0, nullptr);
        m_list->ClearRenderTargetView(m_optic1pReflRtv[1], kZero, 0, nullptr);
        m_optic1pReflClearedFrame = m_frame;
    }
    bool EnsureOptic1pLitTargets(UINT w, UINT h)
    {
        if (!w || !h)
            return false;
        const auto ensureOne = [&](TextureCore& t, D3D12_CPU_DESCRIPTOR_HANDLE& srv, D3D12_CPU_DESCRIPTOR_HANDLE& uav,
                                   DXGI_FORMAT fmt, const char* label) -> bool {
            if (t.res && t.width == w && t.height == h && t.format == fmt)
                return true;
            DeferRelease(t.res);
            t.res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = w;
            d.Height = h;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = fmt;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&t.res))))
            {
                t.res = nullptr;
                LogLimited(label, "%s %ux%u fmt %d creation failed", label, w, h, static_cast<int>(fmt));
                return false;
            }
            t.dim = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
            t.width = w;
            t.height = h;
            t.depthOrArray = 1;
            t.format = fmt;
            t.samples = 1;
            t.mips = 1;
            t.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (!srv.ptr)
                srv = g_srvCpu.Alloc();
            if (!uav.ptr)
                uav = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(t.res, nullptr, srv);
            g.dev->CreateUnorderedAccessView(t.res, nullptr, nullptr, uav);
            g_srvCpuEpoch.fetch_add(1, std::memory_order_relaxed);
            return true;
        };
        return ensureOne(m_optic1pGi, m_optic1pGiSrv, m_optic1pGiUav, DXGI_FORMAT_R16G16B16A16_FLOAT, "optic1pgi") &&
               ensureOne(m_optic1pShadow, m_optic1pShadowSrv, m_optic1pShadowUav, DXGI_FORMAT_R8G8B8A8_UNORM, "optic1pshad") &&
               ensureOne(m_optic1pSss, m_optic1pSssSrv, m_optic1pSssUav, DXGI_FORMAT_R8G8B8A8_UNORM, "optic1psss");
    }
    bool EnsureOpticLitPipeline()
    {
        if (m_opticLitPso)
            return true;
        if (m_opticLitFailed)
            return false;
        m_opticLitFailed = true;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
            return false;
        ID3DBlob* cs = nullptr;
        ID3DBlob* err = nullptr;
        if (FAILED(compile(kOptic1pShader, strlen(kOptic1pShader), "CryMT_Optic1pLit", nullptr, nullptr, "optic1pLighting", "cs_5_0", 1 << 15, 0, &cs, &err)))
        {
            Log("optic 1P lighting cs: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "failed");
            if (err) err->Release();
            return false;
        }
        if (err) err->Release();
        D3D12_DESCRIPTOR_RANGE ranges[2] = {
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 3}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 24;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = params;
        ID3DBlob* blob = nullptr;
        ID3DBlob* rerr = nullptr;
        HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rerr);
        if (SUCCEEDED(hr))
            hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                            reinterpret_cast<void**>(&m_opticLitRoot));
        if (blob) blob->Release();
        if (rerr) rerr->Release();
        if (SUCCEEDED(hr) && m_opticLitRoot)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_opticLitRoot;
            pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_opticLitPso));
        }
        cs->Release();
        if (FAILED(hr) || !m_opticLitPso)
        {
            Log("optic 1P lighting PSO failed: 0x%08x", static_cast<unsigned>(hr));
            m_opticLitPso = nullptr;
            return false;
        }
        m_opticLitFailed = false;
        return true;
    }
    bool RunOptic1pLighting()
    {
        if (!m_optic1pDepth.res || !m_optic1pDepthSrv.ptr || !m_giHaveCamera || m_engineCubePass)
            return false;
        // Checkpoint #2: ensure sun shadow cascade atlas is built for this frame before 1P shading starts.
        if (m_waterShadowTriedFrame != m_frame && !m_engineCubePass)
        {
            PassName("CryMT WaterShadow (1P)");
            RunWaterShadow();
            PassNameEnd();
        }
        const UINT w = m_optic1pDepth.width, h = m_optic1pDepth.height;
        if (!EnsureOptic1pLitTargets(w, h) || !EnsureOpticLitPipeline())
            return false;
        const bool giOk = (m_giRunFrame == m_frame && m_giCam != nullptr);
        const bool wsOk = (m_waterShadowFrame == m_frame && m_waterShadow.res && m_waterShadowSrv.ptr);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(6, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        g.dev->CopyDescriptorsSimple(1, cpu, m_optic1pDepthSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (giOk)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC cd{};
            cd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            cd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            cd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            cd.Texture2D.MipLevels = 1;
            g.dev->CreateShaderResourceView(m_giCam, &cd, {cpu.ptr + g.srvInc});
        }
        else
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + g.srvInc}, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 2 * g.srvInc}, wsOk ? m_waterShadowSrv : g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 3 * g.srvInc}, m_optic1pGiUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 4 * g.srvInc}, m_optic1pShadowUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 5 * g.srvInc}, m_optic1pSssUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        // Flush pending barriers (e.g. m_giCam back to UAV at end of RunGi) before transitioning m_giCam for SRV read.
        FlushBarriers();
        Require(&m_optic1pDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (wsOk)
            Require(&m_waterShadow, kSrvState);
        Require(&m_optic1pGi, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&m_optic1pShadow, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&m_optic1pSss, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (giOk)
            m_barriers.push_back(Transition(m_giCam, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
        FlushBarriers();
        const GiSettings& s = Gi();
        const int r1pMm = g_giControl.gtao1pRadius.load();
        const float gtao1pR = std::min(std::max(r1pMm > 0 ? r1pMm * 0.001f : s.gtao1pRadius, 0.01f), 0.25f);
        const int s1pPct = g_giControl.gtao1pStr.load();
        const float gtao1pS = std::min(std::max(s1pPct >= 0 ? s1pPct * 0.01f : 0.95f, 0.0f), 1.5f);
        const uint32_t mask = (s.replaceSsao ? 1u : 0u) | static_cast<uint32_t>(s.bakedOff & 30);
        float c[24] = {};
        c[0] = static_cast<float>(w);
        c[1] = static_cast<float>(h);
        c[2] = 1.0f / m_giProj[0];
        c[3] = 1.0f / m_giProj[5];
        c[4] = m_giProj[10];
        c[5] = m_giProj[14];
        c[6] = gtao1pR;
        c[7] = gtao1pS;
        c[8] = s.gtao * GtaoAmount();
        c[9] = (s.replaceSsao && s.gtao > 0) ? 1.0f : 0.0f;
        c[10] = (giOk && s.weaponGi) ? 1.0f : 0.0f;
        c[11] = mask ? 2.0f : 0.0f;
        float toWorld[16];
        RigidInverse(m_giView, toWorld);
        for (int j = 0; j < 3; j++)
            for (int i = 0; i < 4; i++)
                c[12 + j * 4 + i] = toWorld[i * 4 + j];
        m_list->SetComputeRootSignature(m_opticLitRoot);
        m_list->SetPipelineState(m_opticLitPso);
        m_list->SetComputeRoot32BitConstants(0, 24, c, 0);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        if (giOk)
            m_barriers.push_back(Transition(m_giCam, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        const int nearCsMode = NearCsMode();
        const bool sunCs1p = s.contactShadows && s.sss && m_sssSun && nearCsMode > 0;
        const bool localCs1p = LocalCsOn();
        if (sunCs1p || localCs1p)
        {
            PassName("CryMT Optic1P NearCS");
            RunNearSss(nullptr, nullptr, &m_optic1pDepth, &m_optic1pSss, w, h, nearCsMode > 0 ? nearCsMode : 1, sunCs1p, true);
            PassNameEnd();
        }
        Require(&m_optic1pGi, kSrvState);
        Require(&m_optic1pShadow, kSrvState);
        Require(&m_optic1pSss, kSrvState);
        FlushBarriers();
        RestoreListState();
        m_optic1pLitFrame = m_frame;
        m_opticLitRunsFrame++;
        return true;
    }
    bool EnsureOpticCompPipeline(DXGI_FORMAT rtFmt, DXGI_FORMAT dsvFmt)
    {
        if (m_opticCompPso && m_opticCompFmt == rtFmt && m_opticCompDsvFmt == dsvFmt)
            return true;
        if (m_opticCompFailed)
            return false;
        if (!m_opticCompRoot)
        {
            D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
            D3D12_ROOT_PARAMETER param{};
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            param.DescriptorTable = {1, &range};
            D3D12_ROOT_SIGNATURE_DESC rd{};
            rd.NumParameters = 1;
            rd.pParameters = &param;
            ID3DBlob* blob = nullptr;
            ID3DBlob* err = nullptr;
            HRESULT hr = g_serializeRoot ? g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err) : E_FAIL;
            if (SUCCEEDED(hr))
                hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                reinterpret_cast<void**>(&m_opticCompRoot));
            if (blob)
                blob->Release();
            if (err)
                err->Release();
            if (FAILED(hr) || !m_opticCompRoot)
            {
                m_opticCompFailed = true;
                Log("optic 1P composite root signature failed: 0x%08x", static_cast<unsigned>(hr));
                return false;
            }
        }
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile)
        {
            m_opticCompFailed = true;
            return false;
        }
        ID3DBlob* vs = nullptr;
        ID3DBlob* ps = nullptr;
        ID3DBlob* err = nullptr;
        if (FAILED(compile(kOptic1pShader, strlen(kOptic1pShader), "CryMT_Optic1p", nullptr, nullptr, "vsMain", "vs_5_0", 1 << 15, 0, &vs, &err)))
        {
            Log("optic 1P composite vs: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "failed");
            if (err) err->Release();
            m_opticCompFailed = true;
            return false;
        }
        if (err) { err->Release(); err = nullptr; }
        if (FAILED(compile(kOptic1pShader, strlen(kOptic1pShader), "CryMT_Optic1p", nullptr, nullptr, "psMain", "ps_5_0", 1 << 15, 0, &ps, &err)))
        {
            Log("optic 1P composite ps: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "failed");
            if (err) err->Release();
            vs->Release();
            m_opticCompFailed = true;
            return false;
        }
        if (err) err->Release();
        if (m_opticCompPso)
        {
            DeferRelease(m_opticCompPso);
            m_opticCompPso = nullptr;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = m_opticCompRoot;
        pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = rtFmt;
        pd.DSVFormat = dsvFmt;
        if (dsvFmt != DXGI_FORMAT_UNKNOWN)
        {
            pd.DepthStencilState.DepthEnable = TRUE;
            pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        }
        pd.SampleDesc.Count = 1;
        const HRESULT hr = g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_opticCompPso));
        vs->Release();
        ps->Release();
        if (FAILED(hr) || !m_opticCompPso)
        {
            m_opticCompFailed = true;
            Log("optic 1P composite PSO failed: 0x%08x", static_cast<unsigned>(hr));
            return false;
        }
        m_opticCompFmt = rtFmt;
        m_opticCompDsvFmt = dsvFmt;
        return true;
    }
    bool CompositeOptic1P(Rtv12* targetRtv, Dsv12* targetDsv)
    {
        if (!targetRtv || !targetRtv->info || targetRtv->info->buffer || !m_optic1pColor.res || !m_optic1pDepth.res ||
            !m_optic1pColorSrv.ptr || !m_optic1pDepthSrv.ptr ||
            m_optic1pColorClearedFrame != m_frame || m_optic1pDepthClearedFrame != m_frame)
            return false;
        const auto* rt = static_cast<const TextureCore*>(targetRtv->info);
        if (rt->width != m_optic1pColor.width || rt->height != m_optic1pColor.height || rt->samples != 1)
            return false;
        if (targetDsv && (!targetDsv->info || targetDsv->info->buffer || !targetDsv->info->res ||
                          static_cast<const TextureCore*>(targetDsv->info)->width != rt->width ||
                          static_cast<const TextureCore*>(targetDsv->info)->height != rt->height ||
                          targetDsv->samples != 1))
            targetDsv = nullptr;
        const DXGI_FORMAT dsvFmt = targetDsv ? targetDsv->format : DXGI_FORMAT_UNKNOWN;
        if (!EnsureOpticCompPipeline(targetRtv->format, dsvFmt))
            return false;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(2, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        g.dev->CopyDescriptorsSimple(1, cpu, m_optic1pColorSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + g.srvInc}, m_optic1pDepthSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        Require(&m_optic1pColor, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Require(&m_optic1pDepth, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Require(targetRtv->info, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (targetDsv)
            Require(targetDsv->info, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        FlushBarriers();
        m_list->SetGraphicsRootSignature(m_opticCompRoot);
        m_list->SetPipelineState(m_opticCompPso);
        m_list->SetGraphicsRootDescriptorTable(0, gpu);
        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(rt->width), static_cast<float>(rt->height), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, static_cast<LONG>(rt->width), static_cast<LONG>(rt->height)};
        m_list->RSSetViewports(1, &vp);
        m_list->RSSetScissorRects(1, &sc);
        m_list->OMSetRenderTargets(1, &targetRtv->cpu, FALSE, targetDsv ? &targetDsv->cpu : nullptr);
        m_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_list->DrawInstanced(3, 1, 0, 0);
        RestoreListState();
        m_optic1pCompositedFrame = m_frame;
        m_opticCompositesFrame++;
        m_stats.optic1pComposites++;
        if (m_optic1pReflHasDrawsFrame == m_frame && m_optic1pReflAppliedFrame != m_frame &&
            (MatSsrMode() > 0 || SkinSsssActive()) && m_optic1pRefl[0].res && m_optic1pRefl[1].res &&
            m_optic1pReflSrv[0].ptr && m_optic1pReflSrv[1].ptr)
        {
            m_optic1pReflAppliedFrame = m_frame;
            if (SkinSsssActive())
            {
                PassName("CryMT Optic1P Skin SSSS");
                RunSkinSsss(true, targetRtv, &m_optic1pRefl[0], &m_optic1pRefl[1],
                            m_optic1pReflSrv[0], m_optic1pReflSrv[1],
                            m_optic1pReflRtv[0], m_optic1pReflRtv[1],
                            &m_optic1pDepth, m_optic1pDepthSrv, MatSsrMode() > 0);
                PassNameEnd();
            }
            if (MatSsrMode() > 0)
            {
                PassName("CryMT Optic1P MatSSR");
                RunMatSsr(true, true, targetRtv, &m_optic1pRefl[0], &m_optic1pRefl[1], m_optic1pReflSrv[0], m_optic1pReflSrv[1]);
                PassNameEnd();
            }
        }
        return true;
    }
    bool CaptureOpticWorldCopy(TextureCore* rt)
    {
        if (!rt || !rt->res || rt->buffer || rt->samples != 1)
            return false;
        if (m_opticWorldTex.res && (m_opticWorldTex.width != rt->width || m_opticWorldTex.height != rt->height || m_opticWorldTex.format != rt->format))
        {
            DeferRelease(m_opticWorldTex.res);
            m_opticWorldTex.res = nullptr;
        }
        if (!m_opticWorldTex.res)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = rt->width;
            d.Height = rt->height;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = rt->format;
            d.SampleDesc.Count = 1;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_opticWorldTex.res))))
            {
                m_opticWorldTex.res = nullptr;
                LogLimited("opticcopyfail", "optic world copy target %ux%u fmt %d creation failed", rt->width, rt->height, static_cast<int>(rt->format));
                return false;
            }
            m_opticWorldTex.dim = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
            m_opticWorldTex.width = rt->width;
            m_opticWorldTex.height = rt->height;
            m_opticWorldTex.depthOrArray = 1;
            m_opticWorldTex.format = rt->format;
            m_opticWorldTex.samples = 1;
            m_opticWorldTex.mips = 1;
            m_opticWorldTex.state = D3D12_RESOURCE_STATE_COPY_DEST;
            if (!m_opticWorldSrv.ptr)
                m_opticWorldSrv = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_opticWorldTex.res, nullptr, m_opticWorldSrv);
            g_srvCpuEpoch.fetch_add(1, std::memory_order_relaxed);
            Log("optic world copy target: %ux%u fmt %d", rt->width, rt->height, static_cast<int>(rt->format));
        }
        Require(rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Require(&m_opticWorldTex, D3D12_RESOURCE_STATE_COPY_DEST);
        FlushBarriers();
        m_list->CopyResource(m_opticWorldTex.res, rt->res);
        Require(&m_opticWorldTex, kSrvState);
        m_opticCopyFrame = m_frame;
        m_opticCopySrc = rt;
        m_stats.opticWorldCopies++;
        return true;
    }
    float m_giOceanLevel = -1e9f, m_giFrameTime = 0.0f, m_giTime = 0.0f, m_giFarZ = 2000.0f;
    float m_giShift[2] = {};
    float m_giPrevShift[2] = {};
    float m_giOceanParams0[4] = {}, m_giOceanParams1[4] = {};
    uint32_t m_giOceanParamsValid = 0, m_giSplashCount = 0;
    float m_giSplashes[8][4] = {};
    float m_giSplashZ[8] = {};
    float m_giNearWaterZ = -1e9f, m_giNearWaterFlow[2] = {};
    bool m_giNearWaterValid = false;
    float m_giActorPos[3] = {};
    bool m_giActorPosValid = false;
    double m_waterFluidPrevActor[2] = {}, m_riverFluidPrevActor[2] = {};
    bool m_waterFluidPrevActorValid = false, m_riverFluidPrevActorValid = false;
    uint64_t m_waterSplashConsumedFrame = ~0ull, m_riverSplashConsumedFrame = ~0ull;
    TextureCore m_waterFluid[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_waterFluidSrv[2]{}, m_waterFluidUav[2]{};
    TextureCore m_waterVel[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_waterVelSrv[2]{}, m_waterVelUav[2]{};
    TextureCore m_waterExtra[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_waterExtraSrv[2]{}, m_waterExtraUav[2]{};
    TextureCore m_waterJfa[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_waterJfaSrv[2]{}, m_waterJfaUav[2]{};
    TextureCore m_waterSdf{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_waterSdfSrv{}, m_waterSdfUav{};
    TextureCore m_waterFlow[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_waterFlowSrv[2]{}, m_waterFlowUav[2]{};
    TextureCore m_waterPress[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_waterPressSrv[2]{}, m_waterPressUav[2]{};
    TextureCore m_waterFoamTmp{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_waterFoamTmpSrv{}, m_waterFoamTmpUav{};
    TextureCore m_waterTerrain{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_waterTerrainSrv{};
    TextureCore m_waterFluidOut{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_waterFluidOutSrv{}, m_waterFluidOutUav{}, m_waterFluidNullUav{}, m_waterFluidNullVoxSrv{};
    ID3D12RootSignature* m_waterFluidRoot = nullptr;
    ID3D12PipelineState* m_waterFluidInitPso = nullptr;
    ID3D12PipelineState* m_waterFluidFluxPso = nullptr;
    ID3D12PipelineState* m_waterFluidHeightPso = nullptr;
    ID3D12PipelineState* m_waterFluidFoamPso = nullptr;
    ID3D12PipelineState* m_waterFluidBuildPso = nullptr;
    ID3D12PipelineState* m_waterFluidJfaSeedPso = nullptr;
    ID3D12PipelineState* m_waterFluidJfaStepPso = nullptr;
    ID3D12PipelineState* m_waterFluidJfaResolvePso = nullptr;
    ID3D12PipelineState* m_waterFluidJfaNormPso = nullptr;
    ID3D12PipelineState* m_waterFluidNsStepPso = nullptr;
    ID3D12PipelineState* m_waterFluidNsDivPso = nullptr;
    ID3D12PipelineState* m_waterFluidNsJacobiPso = nullptr;
    ID3D12PipelineState* m_waterFluidNsProjPso = nullptr;
    ID3D12PipelineState* m_waterFluidFoamFwdPso = nullptr;
    bool m_waterFluidFailed = false, m_waterFluidValid = false, m_waterTerrainReady = false, m_waterSdfValid = false;
    int m_waterFluidCur = 0, m_waterFluidVelCur = 0, m_waterFluidExtraCur = 0, m_waterFluidWarmup = 0;
    int m_waterFlowCur = 0, m_waterPressCur = 0;
    uint32_t m_waterSdfAge = 0;
    int m_waterFluidGrid[2] = {};
    int m_waterTerrainOrigin[2] = {};
    int m_waterSdfOrigin[2] = {};
    int m_waterJfaOrigin[2] = {};
    int m_waterJfaStepIdx = 0;
    int m_waterJfaCur = 0;
    bool m_waterJfaPending = false;
    int m_wfTickPhase = 0;
    int m_wfTickGrid[2] = {};
    float m_wfTickSimTime = 0.0f, m_wfTickWarmup = 0.0f;
    uint32_t m_waterTerrainSerial = ~0u;
    uint64_t m_waterTerrainUploads = 0;
    float m_waterTerrainMinD = 0.0f, m_waterTerrainMaxD = 0.0f;
    double m_waterFluidPrevEye[2] = {};
    float m_waterFluidPrevLevel = -1e9f, m_waterFluidPrevRange = 0.0f;
    float m_waterFluidAccum = 0.0f, m_waterFluidSimTime = 0.0f;
    UINT m_waterFluidRtW = 0, m_waterFluidRtH = 0;
    uint64_t m_waterFluidTriedFrame = ~0ull, m_waterFluidFrame = ~0ull, m_rainSeenFrame = ~0ull;
    const ResourceInfo* m_waterFluidTarget = nullptr;
    ID3D12Resource* m_waterMeshVb = nullptr;
    ID3D12Resource* m_waterMeshIb = nullptr;
    D3D12_VERTEX_BUFFER_VIEW m_waterMeshVbView{};
    D3D12_INDEX_BUFFER_VIEW m_waterMeshIbView{};
    UINT m_waterMeshIndexCount = 0;
    bool m_waterMeshFailed = false;
    uint64_t m_waterMeshDraws = 0;
    TextureCore m_riverFluid[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_riverFluidSrv[2]{}, m_riverFluidUav[2]{};
    TextureCore m_riverVel[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_riverVelSrv[2]{}, m_riverVelUav[2]{};
    TextureCore m_riverField{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_riverFieldSrv{};
    TextureCore m_riverPress[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_riverPressSrv[2]{}, m_riverPressUav[2]{};
    TextureCore m_riverFoamTmp{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_riverFoamTmpSrv{}, m_riverFoamTmpUav{};
    TextureCore m_riverJfa[2]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_riverJfaSrv[2]{}, m_riverJfaUav[2]{};
    TextureCore m_riverObsSdf{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_riverObsSdfSrv{}, m_riverObsSdfUav{};
    TextureCore m_riverFluidOut{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_riverFluidOutSrv{}, m_riverFluidOutUav{};
    ID3D12PipelineState* m_riverInitPso = nullptr;
    ID3D12PipelineState* m_riverFluxPso = nullptr;
    ID3D12PipelineState* m_riverHeightPso = nullptr;
    ID3D12PipelineState* m_riverNsDivPso = nullptr;
    ID3D12PipelineState* m_riverNsJacobiPso = nullptr;
    ID3D12PipelineState* m_riverNsProjPso = nullptr;
    ID3D12PipelineState* m_riverFoamFwdPso = nullptr;
    ID3D12PipelineState* m_riverFoamStepPso = nullptr;
    ID3D12PipelineState* m_riverBuildPso = nullptr;
    ID3D12PipelineState* m_riverJfaSeedPso = nullptr;
    ID3D12PipelineState* m_riverJfaStepPso = nullptr;
    ID3D12PipelineState* m_riverJfaResolvePso = nullptr;
    bool m_riverFluidFailed = false, m_riverFluidValid = false, m_riverFieldReady = false, m_riverObsSdfValid = false;
    int m_riverFluidCur = 0, m_riverFluidVelCur = 0, m_riverPressCur = 0, m_riverFluidWarmup = 0;
    uint32_t m_riverObsSdfAge = 0;
    int m_riverFieldLastWet = -1, m_riverFieldLastSlope = -1;
    int m_riverFluidGrid[2] = {}, m_riverFieldOrigin[2] = {};
    uint32_t m_riverFieldSerial = ~0u;
    double m_riverFluidPrevEye[2] = {};
    float m_riverFluidPrevLevel = -1e9f;
    float m_riverFluidAccum = 0.0f, m_riverFluidSimTime = 0.0f;
    UINT m_riverFluidRtW = 0, m_riverFluidRtH = 0;
    uint64_t m_riverFluidTriedFrame = ~0ull, m_riverFluidFrame = ~0ull;
    const ResourceInfo* m_riverFluidTarget = nullptr;
    uint64_t m_riverFluidRuns = 0, m_riverFluidDraws = 0;
    ID3D12RootSignature* m_riverStencilRoot = nullptr;
    ID3D12PipelineState* m_riverStencilPso = nullptr;
    DXGI_FORMAT m_riverStencilDsvFmt = DXGI_FORMAT_UNKNOWN;
    bool m_riverStencilFailed = false;
    uint64_t m_riverStencilClearFrame = ~0ull;
    const ResourceInfo* m_riverStencilClearDsv = nullptr;
    ID3D12PipelineState* m_giPso = nullptr;       // trace
    ID3D12PipelineState* m_giPsoFilter = nullptr; // blur + temporal blend
    ID3D12Resource* m_giRaw = nullptr;            // traced result before the filter (unordered access between passes)
    ID3D12PipelineState* m_giPsoUpsample = nullptr; // full-size GI by distance
    ID3D12PipelineState* m_giPsoCamera = nullptr;   // the first-person view's GI value
    ID3D12Resource* m_giCam = nullptr;              // its 1x1 texture
    ID3D12PipelineState* m_giPsoProbes = nullptr;   // GI v2: the probes' rays and atlas (kGiShader "probes")
    ID3D12Resource* m_probeAtlas[2] = {};           // their atlases, written in turn (1024 x kProbeCascades by 1152 RGBA16F: tiles, states)
    ID3D12Resource* m_probeMatch = nullptr;         // GI v2: the cones' light matched to the probes' (kGiShader probeMatch, 16 uints)
    ID3D12Resource* m_probeDepth[2] = {};           // their distances (1024 x kProbeCascades by 1024 RGBA16F: moments, short-term luminance, its variance; tiles as the light's), with the atlas of the same index
    D3D12_RESOURCE_STATES m_probeAtlasState[2] = {D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    int m_probeCur = 0;                             // the one written next
    bool m_probeFailed = false;
    int m_probeWakeFrames = 0;                      // frames to keep probes awake after a sun / time-of-day shift
    int m_probeOrigin[5][3]{};
    bool m_probeOriginValid = false;
    ID3D12RootSignature* m_probeViewRoot = nullptr;
    ID3D12PipelineState* m_probeViewPso = nullptr;
    ID3D12PipelineState* m_probeLinePso = nullptr;
    DXGI_FORMAT m_probeViewFormat = DXGI_FORMAT_UNKNOWN;
    bool m_probeViewFailed = false;
    D3D12_CPU_DESCRIPTOR_HANDLE m_probeRtvCpu{};
    ID3D12Resource* m_probeDsvRes = nullptr;
    UINT m_probeDsvW = 0, m_probeDsvH = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE m_probeDsvCpu{};
    int m_voxPrevDirLight = -1;
    float m_voxSunRef[7] = {};
    bool m_voxSunRefValid = false;
    uint32_t m_voxRelightMask = 0;
    bool m_voxRelightDarker = false;
    ID3D12Resource* m_vox[kVoxLevels] = {};       // voxel grid levels (kVoxShader), unordered access but in the GI passes
    ID3D12Resource* m_voxDir[kVoxLevels] = {};    // their opacity per axis, RGBA8 at grid mips 1..4 (CRYMT_GI_MIPOPACITY=4)
    ID3D12Resource* m_voxL1[kVoxLevels] = {};     // their light's direction, RGBA8 SNORM with the grid's mips (CRYMT_GI_DIRLIGHT 1)
    ID3D12Resource* m_voxSix[kVoxLevels][6] = {}; // their light per direction (CRYMT_GI_DIRLIGHT 2, EnsureVoxSix)
    bool m_voxSixReady = false, m_voxSixFailed = false;
    ID3D12Resource* m_voxView = nullptr;          // its debug view, the back buffer's size and format
    UINT m_voxViewW = 0, m_voxViewH = 0;
    DXGI_FORMAT m_voxViewFormat = DXGI_FORMAT_UNKNOWN;
    ID3D12RootSignature* m_voxRoot = nullptr;
    ID3D12PipelineState* m_voxPsoUpdate = nullptr;
    ID3D12PipelineState* m_voxPsoView = nullptr;
    ID3D12PipelineState* m_voxPsoDown = nullptr;
    ID3D12PipelineState* m_voxPsoLight = nullptr; // sunlight for geometry cells (kVoxShader "light")
    ID3D12PipelineState* m_voxPsoRoof = nullptr;  // cover above (kVoxShader "roof")
    ID3D12PipelineState* m_voxPsoInject = nullptr; // the engine cube's face into the levels (kVoxShader "inject")
    ID3D12Resource* m_voxRoof = nullptr;          // its texture, R8 at half level 0's resolution
    float m_giSun[8] = {};                        // the last scene's sun (DlssSceneInfo::sun): towards it, valid, colour
    float m_giSkyColor[3] = {};                   // g_PS_SkyColor read from scene shader constants for voxel sky lighting
    bool m_giSkyValid = false;
    int m_prevVoxSky = -1, m_prevVoxSun = -1, m_prevVoxBounce = -1, m_prevVoxNormals = -1, m_prevProbeHiRes0 = -1, m_prevVoxCascFix = -1, m_prevVoxTerrain = -1, m_prevVoxProbes = -1; // live switch tracking for auto voxel relight
    TextureCore m_giTerrain{};
    bool m_giTerrainReady = false;
    float m_giTerrainOrigin[2] = {};
    float m_giTerrainCamZ = 0.0f;
    bool m_giTerrainCamValid = false;
    uint32_t m_giTerrainSerial = ~0u;
    uint64_t m_giTerrainUploads = 0;
    float m_giLamps[kGiLamps][12] = {};                  // and its lamps (DlssSceneInfo::lamps)
    uint32_t m_giLampCount = 0;
    float m_giVisAreas[16][40] = {};              // and the VisAreas near the camera (DlssSceneInfo::visAreas)
    uint32_t m_giVisAreaCount = 0;
    ID3D12Resource* m_panelTex = nullptr; // GI test keys' panel (UpdatePanel)
    UINT m_panelW = 0, m_panelH = 0;
    D3D12_RESOURCE_STATES m_panelState = D3D12_RESOURCE_STATE_COPY_DEST;
    std::wstring m_panelText;
    bool m_voxFailed = false, m_voxValid = false;
    int m_voxGrid[kVoxLevels][3] = {}, m_voxPrevGrid[kVoxLevels][3] = {}; // per level: first cell now, at its last update
    // GI geometry (RunVoxelGeometry): this frame's z-prepass draws, where each vertex shader reads the camera matrices,
    // the camera buffers' contents, the occupancy grid (R32_UINT frame stamps, unordered access), the pass's signature,
    // pixel shader and pipelines (by vertex shader, layout and topology type).
    std::vector<VoxDraw> m_voxDraws;
    std::unordered_map<uint64_t, std::vector<VoxCameraPatch>> m_voxCamera;  // by vertex shader content hash
    std::unordered_map<D3D12_GPU_VIRTUAL_ADDRESS, VoxCameraCopy> m_voxCameraCopies; // this frame's, by address
    // The same for the shadow map draws (PassMatrices: the frame's job), their own matrices by vertex shader.
    std::vector<VoxDraw> m_shadowDraws;
    std::unordered_map<uint64_t, std::vector<VoxCameraPatch>> m_shadowCamera;
    std::unordered_map<D3D12_GPU_VIRTUAL_ADDRESS, VoxCameraCopy> m_shadowCopies;
    // The same for the engine cube's face draws (CubeRecording; the face camera from the renderer's matrices): solid
    // ones once per key, stamped as the cube's (RunVoxelGeometry) into the cells the camera does not see.
    std::vector<VoxDraw> m_cubeDraws;
    std::unordered_map<uint64_t, std::vector<VoxCameraPatch>> m_cubeCamera;
    std::unordered_map<D3D12_GPU_VIRTUAL_ADDRESS, VoxCameraCopy> m_cubeCopies;
    std::unordered_set<uint64_t> m_cubeKeys;
    uint64_t m_cubeDrawsFrame = ~0ull; // the frame (g_presented) whose face draws m_cubeDraws holds
    uint64_t m_cubeTurn = 0;           // cube jobs run (their axis turns)
    float m_cubeToWorld[16] = {};      // the face camera's inverse view at its first recorded draw
    // The face being drawn, for the inject pass (CRYMT_GI_CUBEINJECT): its depth and HDR colour targets and its camera.
    bool m_cubeFaceNoted = false;
    ResourceInfo* m_cubeFaceDepth = nullptr;
    ResourceInfo* m_cubeFaceColour = nullptr;
    DXGI_FORMAT m_cubeFaceDepthFormat = DXGI_FORMAT_UNKNOWN; // its depth view's (D24_UNORM_S8_UINT...)
    float m_cubeFaceVp[16] = {}, m_cubeFaceProj[16] = {};
    float m_passMv[16] = {}, m_passProj[16] = {}; // the renderer's matrices now (stream order, kOpMatrices)
    float m_shadowMv[16] = {};                    // the light matrix of the current shadow map
    bool m_shadowRecording = false;               // the current shadow map's draws are this frame's job
    int m_shadowCurrent = -1;                     // the map being drawn (stats), -1 none
    uint64_t m_shadowFrame = ~0ull;               // m_giFrame of the maps counted below
    int m_shadowMaps = 0, m_shadowLastMaps = 0, m_shadowPick = -1, m_shadowLevel = 0, m_shadowAxis = 0;
    float m_shadowCover[8] = {}, m_shadowLastCover[8] = {};
    ID3D12Resource* m_voxOcc[kVoxGeomLevels] = {};
    ID3D12Resource* m_voxSeen[kVoxGeomLevels] = {}; // R8_UINT: the screen coloured the cell (the light pass skips it)
    ID3D12Resource* m_voxAlbedo[kVoxGeomLevels] = {}; // RGBA8: the material colour the geometry pass sampled (a 1 when set)
    ID3D12Resource* m_voxNorm[kVoxGeomLevels] = {}; // RGBA8_SNORM: persistent geometric normal (.xyz) + type (.w > 0 one-sided, < 0 thin plate)
    ID3D12Resource* m_voxNormAccPos[kVoxGeomLevels] = {}; // R32_UINT: atomic geometric normal accumulator (+)
    ID3D12Resource* m_voxNormAccNeg[kVoxGeomLevels] = {}; // R32_UINT: atomic geometric normal accumulator (-)
    std::unordered_map<uint64_t, ID3DBlob*> m_voxMaterialPs; // by vertex shader outputs and texture slot (null: failed)
    void* m_voxCompile = nullptr; // D3DCompile
    ID3D12RootSignature* m_voxGeomRoot = nullptr;
    ID3DBlob* m_voxGeomPs = nullptr;
    std::unordered_map<uint64_t, ID3D12PipelineState*> m_voxGeomPsos;
    bool m_voxGeomFailed = false;
    ID3D12Resource* m_giFull = nullptr;           // full-size GI the engine's shaders read
    D3D12_CPU_DESCRIPTOR_HANDLE m_giFullSrv{};
    bool m_giFullZeroed = false;
    DXGI_FORMAT m_giColorFormat = DXGI_FORMAT_UNKNOWN;
    UINT m_giW = 0, m_giH = 0, m_giFullW = 0, m_giFullH = 0;
    int m_giCur = 0;
    float m_giView[16] = {}, m_giProj[16] = {}; // the frame's main camera (GiCamera)
    float m_giCamPos[4] = {}, m_giPrevCamPos[4] = {}; // its place (DlssSceneInfo::camPos), and the previous GI pass's
    float m_giPrevView[16] = {}, m_giPrevProj[16] = {}, m_giPrevToWorld[16] = {}; // the last GI pass's camera
    float m_giNearZ = 0.25f;
    bool m_giHaveCamera = false;
    // The object motion blur pass's target this frame (r_MotionBlur 3, Very High): RGBA16F, full size, drawn before
    // the scene is done: (now - before) * a distance fade in screen units, distance / far, object id.
    TextureCore* m_ombTarget = nullptr;
    TextureCore m_ombCopy{};          // KeepObjectMotion: the motion blur target right after its pass
    uint64_t m_ombCopyFrame = ~0ull;
    bool m_ombPending = false;
    struct OmbDiag
    {
        TextureCore* target;
        uint64_t vs, ps;
    };
    OmbDiag m_ombDiag[8] = {};
    uint32_t m_ombDiagCount = 0, m_ombDiagLogged = 0;
    uint64_t m_ombDiagFrame = ~0ull;
    uint64_t m_ombFrame = ~0ull;
    float m_mvPrevView[16] = {}, m_mvPrevProj[16] = {}, m_mvPrevToWorld[16] = {}; // the last motion pass's camera
    float m_mvPrevCamPos[4] = {};                                                  // its place (DlssSceneInfo::camPos)
    bool m_mvHavePrev = false;
    ID3D12Resource* m_giDist[2] = {};
    ID3D12PipelineState* m_mvPso = nullptr;
    ID3D12PipelineState* m_expPso = nullptr;
    ID3D12PipelineState* m_sanPso = nullptr;
    ID3D12PipelineState* m_sanOutPso = nullptr;
    ID3D12PipelineState* m_skinBiasPso = nullptr;
    ID3D12PipelineState* m_aoPso = nullptr;      // GTAO passes (gtao, gtaoBlur, gtaoApply)
    ID3D12PipelineState* m_aoBlurPso = nullptr;
    ID3D12PipelineState* m_aoApplyPso = nullptr;
    ID3D12PipelineState* m_pvolPso = nullptr; // the particles' occlusion volume (pvolume)
    ID3D12PipelineState* m_envPso = nullptr;  // environment maps from the voxel grid (envmap)
    ID3D12Resource* m_envAtlas[2] = {};       // its output (13 squares of kEnvSize) and the previous run's: the one written
    int m_envCur = 0;                         // next is UNORDERED_ACCESS, the other NON_PIXEL_SHADER_RESOURCE
    Srv12* m_envCube = nullptr;               // the cube and the 2D map the materials get (EnvSubstitute)
    Srv12* m_env2D = nullptr;
    Srv12* m_envCubeAll = nullptr;            // the cube for fragLib's reflection on every material
    Srv12* m_engineCube = nullptr;            // the engine-captured cube (EngineCube), RGBK
    ID3D10Resource* m_engineCubeRes = nullptr; // its texture (the view keeps it)
    ID3D10Resource* m_engineCubeDrawRes = nullptr; // active RTV resource captured during "CryMT engine cube" draws
    uint32_t m_engineCubeSerial = ~0u;          // g_engineCubeSerial when EngineCube last took the lock
    UINT m_drawsThisFrame = 0, m_drawsLastFrame = 0; // the engine's draws a frame (the automatic submit size)
    std::unordered_map<const ResourceInfo*, ID3D10ShaderResourceView*> m_pbrViews; // g_pbrViews as of m_pbrViewsSerial
    std::unordered_map<const ResourceInfo*, ID3D10ShaderResourceView*> m_pbrGlassViews; // g_pbrGlassViews as of m_pbrViewsSerial
    uint32_t m_pbrViewsSerial = ~0u;
    uint64_t m_engineCubeViews = 0;
    // The engine's cube kept in HDR with its mips (RunCubeUpdate, kCubeShader): what the water reads once all six faces
    // came; each face is decoded, turned to D3D's layout and mixed in when the engine has drawn it.
    TextureCore m_hdrCube{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_hdrCubeSrv{}, m_hdrCubeUav[12]{};
    TextureCore m_rawPool{}, m_hdrPool{}, m_ldrPool{}, m_ldrPoolOwn{}, m_hdrPrefPool{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_hdrPoolSrv{}, m_hdrPoolUav[kEnvPoolSlots][12]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_ldrPoolSrv{}, m_ldrPoolOwnSrv{}, m_ldrPoolUav[kEnvPoolSlots][12]{}, m_ldrPoolOwnUav[kEnvPoolSlots][12]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_hdrPrefPoolSrv{}, m_hdrPrefPoolUav[kEnvPoolSlots][12]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_nullSrv2DArr{}, m_nullSrvCube{}, m_nullSrvCubeArr{};
    TextureCore m_cubeGi, m_cubeGiMean; // the cube faces' GI texture, the main view's mean GI (RunCubeGi)
    D3D12_CPU_DESCRIPTOR_HANDLE m_cubeGiSrv{};
    ID3D12PipelineState* m_cubeGiPso[2] = {};
    ID3D12PipelineState* m_cubeGiProbePso = nullptr;
    uint64_t m_cubeGiFrame = ~0ull;
    double m_cubeGiTime = 0;
    ID3D12RootSignature* m_cubeRoot = nullptr;
    ID3D12PipelineState* m_cubeDecodePso = nullptr;
    ID3D12PipelineState* m_cubeDownPso = nullptr;
    ID3D12PipelineState* m_cubeEncodePso = nullptr;
    ID3D12PipelineState* m_cubeDataPso = nullptr; // the box projection's data in the materials' cubes' last levels (RunCubeBoxData)
    // The materials' copies of it (cubePrefilter: GGX by level, encoded as the voxel cube, 1 - exp(-0.5 x)): every
    // material's (fragLib's CryMT_EnvSampler; the panel's "every material" scale) and their own maps' (its "own map" scale).
    TextureCore m_ldrCube{}, m_ldrCubeOwn{}, m_hdrPrefCube{};
    // The 2D environment map from the engine's cube (RunEnv2D, for the first-person weapons' Metal), 64x64 RGBA16F, its
    // views, the pipeline; ready once made from the materials' cube.
    TextureCore m_ldr2D{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_ldr2DSrv{}, m_ldr2DUav{};
    ID3D12RootSignature* m_env2DRoot = nullptr;
    ID3D12PipelineState* m_env2DPso = nullptr;
    bool m_env2DFailed = false, m_ldr2DReady = false;
    D3D12_CPU_DESCRIPTOR_HANDLE m_ldrCubeSrv{}, m_ldrCubeUav[12]{}, m_ldrCubeOwnSrv{}, m_ldrCubeOwnUav[12]{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_hdrPrefCubeSrv{}, m_hdrPrefCubeUav[12]{};
    bool m_ldrCubeReady = false;
    bool m_ldrPoolReady = false;
    bool m_hdrPrefCubeReady = false;
    bool m_hdrPrefPoolReady = false;
    bool m_hdrPrefSlotValid[kEnvPoolSlots] = {};
    EnvPoolPacket m_envPoolPkt{};
    uint32_t m_envPoolEpoch = 0;
    int m_activeFwdSlot = 0;
    EnvCubeDrawInfo m_cubeDrawInfo{};
    uint32_t m_poolSlotGen[kEnvPoolSlots] = {};
    uint8_t m_rawFaceMask[kEnvPoolSlots] = {};
    bool m_poolFaceValid[kEnvPoolSlots][6] = {};
    bool m_poolSlotReady[kEnvPoolSlots] = {};
    float m_giEye[3] = {};
    float m_matSsrBoxH[16] = {};  // ... the materials' SSR's way from a pixel to its point (WaterPrevFrame; matssr.hlsl boxH)
    bool m_cubeFailed = false;
    bool m_hdrFaceValid[6] = {};
    int m_engineCubeLastFace = -1; // the face drawn in this cube render (AfterDraw)
    bool m_engineCubeFresh = false; // this render's face replaces the old one (after a jump, a change of the time of day)
    uint64_t m_hdrCubeRuns = 0;
    bool m_engineCubeDumpWanted = false;
    D3D12_CPU_DESCRIPTOR_HANDLE m_trilinearClamp{}; // the water's sampler for CryMT's cube
    D3D12_CPU_DESCRIPTOR_HANDLE m_trilinearWrap{};  // trilinear wrap for runtime water foam textures
    ID3D10ShaderResourceView* m_waterFoamLaceView = nullptr;
    ID3D10ShaderResourceView* m_waterFoamBubblesView = nullptr;
    bool m_waterFoamTried = false;
    bool m_engineCubePass = false; // between CryMT's "CryMT engine cube" marks (PassName), stream order
    int m_engineCubeFace = -1;     // the engine's face being drawn (the start mark's " f<n>"), -1 not told
    bool m_envReady = false, m_envFailed = false;
    ID3D12Resource* m_pvol = nullptr;         // its atlas: 1024 x 513 RGBA32F (fine, coarse; shares, place row, tints), pvol.dds
    D3D12_CPU_DESCRIPTOR_HANDLE m_pvolCpu{};  // its view for the pixel shaders
    bool m_pvolBuilt = false;                 // written by a GI pass (else the placeholder: no change)
    uint64_t m_pvolFrame = ~0ull;             // the frame (m_frame) it was last written in
    ID3D12Resource* m_aoRaw = nullptr;  // half-size occlusion, raw (R16F, unordered access between frames)
    ID3D12Resource* m_aoBlur = nullptr; // (unused since the history)
    ID3D12Resource* m_aoHist[2] = {};   // half-size occlusion accumulated (R16G16F: occlusion, distance), ping-pong
    D3D12_RESOURCE_STATES m_aoHistState[2] = {D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    int m_aoCur = 0;
    ID3D12Resource* m_dlssIn = nullptr; // CRYMT_DLSS_CLAMP: the sanitized colour (unordered access between frames)
    ID3D12Resource* m_dlssExposure = nullptr; // 1x1 R32F, unordered access between frames
    ID3D12Resource* m_dlssSkinBias = nullptr; // R16F eroded 1P skin bias hint for DLSS
    uint64_t m_giFrame = 0, m_giLastRun = 0;
    bool m_giInScene = false; // between the frame's camera (kOpCamera) and SceneDone
    const ResourceInfo* m_giSceneDepth = nullptr; // the depth buffer bound at the last SceneDone (the scene's)
    const ResourceInfo* m_giSceneColor = nullptr; // and the colour target (a reflection may share the depth buffer)
    const ResourceInfo* m_giSceneColorPrev = nullptr; // the one before it, when the scene's target changed
    // One of the scene's own colour targets: the engine may draw the scene into either of two HDR targets by turns (seen
    // with r_MotionBlur 0: the GI ran every second frame, the others showed the GI of two frames before as a ghost). Any
    // target of the scene's size and format let the GI run in other passes too (objects flickered frame to frame).
    bool SceneColourLike(const ResourceInfo* info) const
    {
        return info && (info == m_giSceneColor || info == m_giSceneColorPrev);
    }
    bool SyncMainSceneForEffect(const TextureCore* rt)
    {
        if (!rt || rt->buffer || rt->samples != 1 || m_engineCubePass)
            return false;
        if (rt->width == m_giFullW && rt->height == m_giFullH && SceneColourLike(rt))
            return true;
        if (::CryMTIsEditor() && g_screenWidth.load() >= 640 && g_screenHeight.load() >= 360 &&
            (rt->width < 640 || rt->height < 360))
            return false;
        auto* ds = m_dsv && m_dsv->info && !m_dsv->info->buffer ? static_cast<TextureCore*>(m_dsv->info) : nullptr;
        if (Gi().on && GiSolidFill() && ds && IsMainSceneHdrTarget(rt, ds, m_sceneExpectW, m_sceneExpectH))
        {
            if (EnsureGi(rt->width, rt->height, rt->format))
            {
                m_giSceneDepth = ds;
                if (rt != m_giSceneColor)
                {
                    m_giSceneColorPrev = m_giSceneColor;
                    m_giSceneColor = rt;
                }
                return true;
            }
        }
        return false;
    }
    bool m_giReset = true, m_giFailed = false;
    UINT m_drawsSinceSubmit = 0;

    ID3D12QueryHeap* m_occlusionHeap = nullptr;
    ID3D12QueryHeap* m_timestampHeap = nullptr;
    ID3D12Resource* m_queryReadback = nullptr;
    const uint64_t* m_queryCpu = nullptr;
    std::vector<int> m_freeOcclusion, m_freeTimestamp;
    std::mutex m_queryLock;

    uint64_t m_frameFences[kFramesInFlight] = {};
    uint64_t m_previewFences[kFramesInFlight] = {};
    uint64_t m_previewFrame = 0;
    uint64_t m_frame = 0;
    bool m_removedLogged = false;
    bool m_passNamesOn = rdoc::Requested() || GetEnvironmentVariableW(L"CRYMT_MARKERS", nullptr, 0) != 0;
    std::vector<std::wstring> m_passNames;
    D3D12_CPU_DESCRIPTOR_HANDLE m_nullRtv{}; // for gaps between bound render targets
    size_t m_activeQueries = 0;              // occlusion queries begun and not ended
    ID3D12Resource* m_dlssOut = nullptr;
    ID3D12Resource* m_dlssOut2 = nullptr; // the model comparison's second DLSS output (GiControl::dlssCompare)
    ID3D12Resource* m_dlssMvec = nullptr;
    int m_sceneDumpIndex = 0; // the frame number of a motion vector sequence dump (CRYMT_MVSEQ)
    UINT m_dlssWidth = 0, m_dlssHeight = 0;
    DXGI_FORMAT m_dlssFormat = DXGI_FORMAT_UNKNOWN;
    ID3D12QueryHeap* m_listStampHeap = nullptr;
    // GI pass timers: kGiStamps timestamps a GI run (start, trace, filter, upsample, voxel geometry, voxel update), in a
    // ring of kGiStampRuns runs; a slot is read back when it comes round again (long done).
    static constexpr UINT kGiStamps = 6, kGiStampRuns = 16;
    ID3D12QueryHeap* m_giStampHeap = nullptr;
    ID3D12Resource* m_giStampReadback = nullptr;
    const uint64_t* m_giStamps = nullptr;
    uint64_t m_giStampRun = 0;
    void GiStamp(UINT i)
    {
        if (m_giStamps)
            m_list->EndQuery(m_giStampHeap, D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(m_giStampRun % kGiStampRuns) * kGiStamps + i);
    }
    ID3D12Resource* m_listStampReadback = nullptr;
    const uint64_t* m_listStamps = nullptr;
    uint64_t m_stampedSerial = 0; // main lists up to this one are counted in gpuTicks

public:
    void ClearPbrCaches()
    {
        m_pbrViews.clear();
        m_pbrGlassViews.clear();
        m_pbrViewsSerial = ~0u;
        m_pbrEmisScaleLast = -1.0f;
        m_pbrEmisSerialLast = ~0u;
    }
    ~Device()
    {
        for (auto& side : m_cloudPair)
            side.Drop();
        if (m_cloudParams)
        {
            m_cloudParams->Release();
            m_cloudParams = nullptr;
        }
        if (m_cloudCubeParams)
        {
            m_cloudCubeParams->Release();
            m_cloudCubeParams = nullptr;
        }
        if (m_cloudNoiseView)
        {
            m_cloudNoiseView->Release();
            m_cloudNoiseView = nullptr;
        }
        Bind(m_cloudSceneRtv, static_cast<Rtv12*>(nullptr));
        if (m_waterFoamLaceView)
        {
            m_waterFoamLaceView->Release();
            m_waterFoamLaceView = nullptr;
        }
        if (m_waterFoamBubblesView)
        {
            m_waterFoamBubblesView->Release();
            m_waterFoamBubblesView = nullptr;
        }
        if (m_paramsTex)
        {
            m_paramsTex->Release();
            m_paramsTex = nullptr;
        }
        ReleaseRiverJfaAndResources();
        ReleaseThumbResources();
        auto releaseRes = [](ID3D12Resource*& r) { if (r) { r->Release(); r = nullptr; } };
        auto releaseRoot = [](ID3D12RootSignature*& r) { if (r) { r->Release(); r = nullptr; } };
        auto releasePso = [](ID3D12PipelineState*& p) { if (p) { p->Release(); p = nullptr; } };
        releaseRes(m_fogRays.res);
        releasePso(m_fogRaysPso);
        releaseRoot(m_fogRaysRoot);
        releaseRes(m_fogRaysScratch.res);
        releasePso(m_fogRaysBlurPso);
        releaseRoot(m_fogRaysBlurRoot);
        releaseRes(m_globalFogRays.res);
        releaseRes(m_globalFogRaysScratch.res);
        releasePso(m_globalFogRaysPso);
        releaseRoot(m_globalFogRaysRoot);
        releasePso(m_globalFogRaysBlurPso);
        releaseRoot(m_globalFogRaysBlurRoot);
        releaseRes(m_opticWorldTex.res);
        releaseRes(m_optic1pColor.res);
        releaseRes(m_optic1pDepth.res);
        releaseRes(m_optic1pGi.res);
        releaseRes(m_optic1pShadow.res);
        releaseRes(m_optic1pSss.res);
        releaseRes(m_optic1pNearHist[0].res);
        releaseRes(m_optic1pNearHist[1].res);
        releaseRes(m_optic1pRefl[0].res);
        releaseRes(m_optic1pRefl[1].res);
        releasePso(m_opticCompPso);
        releaseRoot(m_opticCompRoot);
        releasePso(m_opticLitPso);
        releaseRoot(m_opticLitRoot);
    }
    static bool ThumbAsyncOn()
    {
        if (::CryMTIsEditor())
            return false;
        static const bool on = [] {
            wchar_t v[8] = {};
            return !(GetEnvironmentVariableW(L"CRYMT_ASYNCSAVE_THUMB", v, 8) && wcscmp(v, L"0") == 0);
        }();
        return on;
    }
    void ReleaseThumbResources()
    {
        AcquireSRWLockExclusive(&m_thumbLock);
        m_thumbReadySlot = -1;
        m_thumbReadyFence = 0;
        for (int i = 0; i < kThumbSlots; i++)
        {
            if (m_thumbReadback[i])
            {
                if (m_thumbCpu[i])
                {
                    m_thumbReadback[i]->Unmap(0, nullptr);
                    m_thumbCpu[i] = nullptr;
                }
                m_thumbReadback[i]->Release();
                m_thumbReadback[i] = nullptr;
            }
            m_thumbFence[i] = 0;
        }
        ReleaseSRWLockExclusive(&m_thumbLock);
        if (m_thumbTex)
        {
            m_thumbTex->Release();
            m_thumbTex = nullptr;
        }
        if (m_thumbPso)
        {
            m_thumbPso->Release();
            m_thumbPso = nullptr;
        }
        if (m_thumbRoot)
        {
            m_thumbRoot->Release();
            m_thumbRoot = nullptr;
        }
    }
    bool EnsureThumbResources()
    {
        if (m_thumbPso)
            return true;
        if (m_thumbFailed)
            return false;
        m_thumbFailed = true;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        ID3DBlob* code = nullptr;
        ID3DBlob* errors = nullptr;
        HRESULT hr = E_FAIL;
        if (compile && g_serializeRoot &&
            SUCCEEDED(compile(kThumbDownscaleShader, strlen(kThumbDownscaleShader), "CryMT_ThumbDownscale", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0,
                              &code, &errors)))
        {
            D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = 8;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = {2, ranges};
            D3D12_STATIC_SAMPLER_DESC samp{};
            samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            samp.MaxLOD = D3D12_FLOAT32_MAX;
            samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_ROOT_SIGNATURE_DESC rd{};
            rd.NumParameters = 2;
            rd.pParameters = params;
            rd.NumStaticSamplers = 1;
            rd.pStaticSamplers = &samp;
            ID3DBlob* blob = nullptr;
            hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
            if (SUCCEEDED(hr))
                hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                reinterpret_cast<void**>(&m_thumbRoot));
            if (blob)
                blob->Release();
            if (SUCCEEDED(hr))
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_thumbRoot;
                pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
                hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_thumbPso));
            }
            if (SUCCEEDED(hr))
            {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC td{};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                td.Width = kThumbW;
                td.Height = kThumbH;
                td.DepthOrArraySize = 1;
                td.MipLevels = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                hr = g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                    __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_thumbTex));
                if (SUCCEEDED(hr))
                {
                    m_thumbTexState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    m_thumbUav = g_srvCpu.Alloc();
                    m_thumbBackSrv = g_srvCpu.Alloc();
                    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                    ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    g.dev->CreateUnorderedAccessView(m_thumbTex, nullptr, &ud, m_thumbUav);
                }
            }
            for (int i = 0; i < kThumbSlots && SUCCEEDED(hr); i++)
            {
                m_thumbReadback[i] = CreateBufferResource(D3D12_HEAP_TYPE_READBACK, kThumbBytes, D3D12_RESOURCE_STATE_COPY_DEST);
                if (!m_thumbReadback[i])
                {
                    hr = E_OUTOFMEMORY;
                    break;
                }
                void* p = nullptr;
                D3D12_RANGE readRange{0, kThumbBytes};
                hr = m_thumbReadback[i]->Map(0, &readRange, &p);
                if (SUCCEEDED(hr))
                    m_thumbCpu[i] = static_cast<uint8_t*>(p);
            }
        }
        if (code)
            code->Release();
        if (errors)
        {
            if (FAILED(hr))
                Log("thumb shader: %s", static_cast<const char*>(errors->GetBufferPointer()));
            errors->Release();
        }
        if (FAILED(hr))
        {
            Log("thumb resources failed: 0x%08x", static_cast<unsigned>(hr));
            ReleaseThumbResources();
            return false;
        }
        m_thumbFailed = false;
        return true;
    }
    void PollThumbReadback()
    {
        if (!g.fence)
            return;
        const uint64_t done = g.fence->GetCompletedValue();
        int bestSlot = -1;
        uint64_t bestFence = m_thumbReadyFence;
        for (int i = 0; i < kThumbSlots; i++)
        {
            if (m_thumbFence[i] && done >= m_thumbFence[i] && m_thumbFence[i] > bestFence)
            {
                bestFence = m_thumbFence[i];
                bestSlot = i;
            }
        }
        if (bestSlot >= 0)
        {
            AcquireSRWLockExclusive(&m_thumbLock);
            if (bestFence > m_thumbReadyFence)
            {
                m_thumbReadySlot = bestSlot;
                m_thumbReadyFence = bestFence;
            }
            ReleaseSRWLockExclusive(&m_thumbLock);
        }
    }
    void RecordThumbCapture(TextureCore* backbuffer, bool captureBusy)
    {
        PollThumbReadback();
        m_thumbWriteSlot = -1;
        if (!ThumbAsyncOn() || captureBusy || !backbuffer || !backbuffer->res || backbuffer->width < 64 || backbuffer->height < 64)
            return;
        if (m_frame >= 16 && (m_frame & 3) != 0)
            return;
        const DXGI_FORMAT fmt = backbuffer->Desc12().Format;
        DXGI_FORMAT srvFmt = DXGI_FORMAT_UNKNOWN;
        if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS)
            srvFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        else if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS)
            srvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        else
            return;

        const uint64_t done = g.fence ? g.fence->GetCompletedValue() : 0;
        int slot = -1;
        for (int i = 0; i < kThumbSlots; i++)
        {
            if (i == m_thumbReadySlot)
                continue;
            if (m_thumbFence[i] == 0 || done >= m_thumbFence[i])
            {
                slot = i;
                break;
            }
        }
        if (slot < 0 || !EnsureThumbResources())
            return;

        D3D12_CPU_DESCRIPTOR_HANDLE cpu0{};
        D3D12_GPU_DESCRIPTOR_HANDLE gpu0{};
        if (!m_srvRing.TryAlloc(2, cpu0, gpu0))
            return;

        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = srvFmt;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g.dev->CreateShaderResourceView(backbuffer->res, &sd, m_thumbBackSrv);
        g.dev->CopyDescriptorsSimple(1, cpu0, m_thumbBackSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu0.ptr + g.srvInc}, m_thumbUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        Require(backbuffer, kSrvState);
        if (m_thumbTexState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        {
            m_barriers.push_back(Transition(m_thumbTex, m_thumbTexState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            m_thumbTexState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        FlushBarriers();

        ID3D12DescriptorHeap* heaps[] = {m_srvRing.heap, m_samplerHeap.heap};
        m_list->SetDescriptorHeaps(2, heaps);
        m_list->SetComputeRootSignature(m_thumbRoot);
        m_list->SetPipelineState(m_thumbPso);
        uint32_t cb[8] = {};
        cb[0] = kThumbW;
        cb[1] = kThumbH;
        const float invW = 1.0f / static_cast<float>(kThumbW);
        const float invH = 1.0f / static_cast<float>(kThumbH);
        memcpy(cb + 2, &invW, 4);
        memcpy(cb + 3, &invH, 4);
        m_list->SetComputeRoot32BitConstants(0, 8, cb, 0);
        m_list->SetComputeRootDescriptorTable(1, gpu0);
        m_list->Dispatch(kThumbW / 8, kThumbH / 8, 1);

        m_barriers.push_back(Transition(m_thumbTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE));
        m_thumbTexState = D3D12_RESOURCE_STATE_COPY_SOURCE;
        FlushBarriers();

        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = m_thumbReadback[slot];
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kThumbW, kThumbH, 1, kThumbRowPitch};
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = m_thumbTex;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        NoteCopy("thumb", dst, 0, 0, 0, src, nullptr);
        m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

        m_barriers.push_back(Transition(m_thumbTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        m_thumbTexState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        FlushBarriers();
        RestoreListState();
        m_thumbWriteSlot = slot;
    }
    bool ReadThumbnail(uint8_t* pDst, int stridePx, int dstW, int dstH, bool bRGBA)
    {
        if (!ThumbAsyncOn() || !pDst || stridePx <= 0 || dstW <= 0 || dstH <= 0 || dstW > stridePx)
            return false;
        AcquireSRWLockShared(&m_thumbLock);
        const int slot = m_thumbReadySlot;
        const uint8_t* const srcCpu = (slot >= 0 && slot < kThumbSlots) ? m_thumbCpu[slot] : nullptr;
        if (!srcCpu)
        {
            ReleaseSRWLockShared(&m_thumbLock);
            return false;
        }
        const int dstBpp = bRGBA ? 4 : 3;
        const int dstRowBytes = stridePx * dstBpp;
        if (dstW == static_cast<int>(kThumbW) && dstH == static_cast<int>(kThumbH))
        {
            for (int y = 0; y < static_cast<int>(kThumbH); y++)
            {
                const uint8_t* s = srcCpu + static_cast<size_t>(y) * kThumbRowPitch;
                uint8_t* d = pDst + static_cast<size_t>(dstH - 1 - y) * dstRowBytes;
                for (int x = 0; x < static_cast<int>(kThumbW); x++, s += 4, d += dstBpp)
                {
                    d[0] = s[2];
                    d[1] = s[1];
                    d[2] = s[0];
                    if (bRGBA)
                        d[3] = 0xFF;
                }
            }
        }
        else
        {
            for (int y = 0; y < dstH; y++)
            {
                const float fy = (static_cast<float>(y) + 0.5f) * static_cast<float>(kThumbH) / static_cast<float>(dstH) - 0.5f;
                const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, static_cast<int>(kThumbH) - 1);
                const int y1 = std::min(y0 + 1, static_cast<int>(kThumbH) - 1);
                const float wy = std::clamp(fy - static_cast<float>(y0), 0.0f, 1.0f);
                const uint8_t* r0 = srcCpu + static_cast<size_t>(y0) * kThumbRowPitch;
                const uint8_t* r1 = srcCpu + static_cast<size_t>(y1) * kThumbRowPitch;
                uint8_t* d = pDst + static_cast<size_t>(dstH - 1 - y) * dstRowBytes;
                for (int x = 0; x < dstW; x++, d += dstBpp)
                {
                    const float fx = (static_cast<float>(x) + 0.5f) * static_cast<float>(kThumbW) / static_cast<float>(dstW) - 0.5f;
                    const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, static_cast<int>(kThumbW) - 1);
                    const int x1 = std::min(x0 + 1, static_cast<int>(kThumbW) - 1);
                    const float wx = std::clamp(fx - static_cast<float>(x0), 0.0f, 1.0f);
                    const uint8_t* p00 = r0 + x0 * 4;
                    const uint8_t* p10 = r0 + x1 * 4;
                    const uint8_t* p01 = r1 + x0 * 4;
                    const uint8_t* p11 = r1 + x1 * 4;
                    auto sample = [&](int c) -> uint8_t {
                        const float v0 = static_cast<float>(p00[c]) * (1.0f - wx) + static_cast<float>(p10[c]) * wx;
                        const float v1 = static_cast<float>(p01[c]) * (1.0f - wx) + static_cast<float>(p11[c]) * wx;
                        return static_cast<uint8_t>(std::clamp(static_cast<int>(v0 * (1.0f - wy) + v1 * wy + 0.5f), 0, 255));
                    };
                    d[0] = sample(2);
                    d[1] = sample(1);
                    d[2] = sample(0);
                    if (bRGBA)
                        d[3] = 0xFF;
                }
            }
        }
        ReleaseSRWLockShared(&m_thumbLock);
        return true;
    }
    void ReleaseRiverJfaAndResources()
    {
        for (int i = 0; i < 2; i++)
        {
            if (m_riverJfa[i].res)
            {
                m_riverJfa[i].res->Release();
                m_riverJfa[i].res = nullptr;
                m_riverJfa[i].state = D3D12_RESOURCE_STATE_COMMON;
            }
            m_riverJfaSrv[i] = {};
            m_riverJfaUav[i] = {};
        }
        if (m_riverObsSdf.res)
        {
            m_riverObsSdf.res->Release();
            m_riverObsSdf.res = nullptr;
            m_riverObsSdf.state = D3D12_RESOURCE_STATE_COMMON;
        }
        m_riverObsSdfSrv = {};
        m_riverObsSdfUav = {};
        for (ID3D12PipelineState** p : {&m_riverJfaSeedPso, &m_riverJfaStepPso, &m_riverJfaResolvePso})
        {
            if (*p)
            {
                (*p)->Release();
                *p = nullptr;
            }
        }
        m_riverObsSdfValid = false;
        m_riverObsSdfAge = 0;
        auto relObj = [](auto*& p) {
            if (p)
            {
                p->Release();
                p = nullptr;
            }
        };
        relObj(m_nearRaw.res);
        for (int i = 0; i < 2; i++)
        {
            relObj(m_nearHist[i].res);
            relObj(m_nearPing[i].res);
        }
        relObj(m_nearTracePso);
        relObj(m_nearTempPso);
        relObj(m_nearAtrousPso);
        relObj(m_nearSssRoot);
        relObj(m_skinSsssPing.res);
        relObj(m_skinSsssHorizPso);
        relObj(m_skinSsssVertPso);
        relObj(m_skinSsssClearPso);
        relObj(m_skinSsssRoot);
        for (int i = 0; i < 3; i++)
            relObj(m_eyeRoofRb[i]);
        relObj(m_wpnDofTex.res);
        relObj(m_wpnDofPso);
        relObj(m_wpnDofRoot);
        if (m_giTerrain.res)
        {
            m_giTerrain.res->Release();
            m_giTerrain.res = nullptr;
            m_giTerrain.state = D3D12_RESOURCE_STATE_COMMON;
        }
        m_giTerrainReady = false;
        m_giTerrainSerial = ~0u;
    }
    bool HasRiverStats() const { return m_riverFluidRuns != 0 || m_riverFluidDraws != 0; }
    uint32_t WaterShadowCascadesUsed() const { return m_waterShadowCascadesUsed; }
    void WriteWaterFluidStats(FILE* f, const Stats& s) const
    {
        int wetC = 0, physC = 0, slopeC = 0;
        float avgSpd = 0.0f;
        CryMTGetRiverFieldStats(wetC, physC, slopeC, avgSpd);
        fprintf(f, "  water fluid: runs %llu, draws %llu, meshDraws %llu (oceanAnim=%u wind=%.1f ws=%.2f wa=%.2f sz=%.2f dir=%.2f,%.2f rainFrame=%lld terr=(ready=%d uploads=%llu depth=%.1f..%.1f) diag=(earlyZ=%llu nullBinds=%llu srvWaits=%llu resets=%llu softPause=%llu)); river fluid: runs %llu, draws %llu (nearValid=%d nearZ=%.2f flow=%.2f,%.2f field=(wet=%d phys=%d slope=%d avgSpd=%.2f))\n",
                static_cast<unsigned long long>(s.waterFluidRuns), static_cast<unsigned long long>(s.waterFluidDraws),
                static_cast<unsigned long long>(m_waterMeshDraws),
                m_giOceanParamsValid, m_giOceanParams0[1], m_giOceanParams0[2], m_giOceanParams0[3], m_giOceanParams1[0],
                m_giOceanParams1[1], m_giOceanParams1[2],
                m_rainSeenFrame == ~0ull ? -1LL : static_cast<long long>(m_rainSeenFrame),
                m_waterTerrainReady ? 1 : 0, static_cast<unsigned long long>(m_waterTerrainUploads),
                m_waterTerrainMinD, m_waterTerrainMaxD,
                static_cast<unsigned long long>(s.waterFluidEarlyZ), static_cast<unsigned long long>(s.waterFluidNullBinds),
                static_cast<unsigned long long>(s.waterFluidSrvWaits), static_cast<unsigned long long>(s.waterFluidResets),
                static_cast<unsigned long long>(s.waterFluidSoftPauses),
                static_cast<unsigned long long>(m_riverFluidRuns), static_cast<unsigned long long>(m_riverFluidDraws),
                m_giNearWaterValid ? 1 : 0, m_giNearWaterZ, m_giNearWaterFlow[0], m_giNearWaterFlow[1],
                wetC, physC, slopeC, avgSpd);
    }
    // GPU time per pass (CRYMT_GPUPASSES=1 with CRYMT_MARKERS): a timestamp at the start and end of every main list and at
    // every pass name boundary; each span counts for the innermost open name, or "after <last closed name>" between
    // names, so the spans add up to the GPU busy time.
    static constexpr UINT kPassStamps = 2048; // per list
    static constexpr UINT kPassRing = 8;      // lists that may be in flight
    bool m_passStampsOn = false;
    ID3D12QueryHeap* m_passStampHeap = nullptr;
    ID3D12Resource* m_passStampReadback = nullptr;
    const uint64_t* m_passStampCpu = nullptr;
    struct PassStampList
    {
        uint64_t serial = 0;
        std::vector<uint16_t> labels;
    };
    PassStampList m_passLists[kPassRing];
    std::vector<uint16_t> m_passLabels; // the list being recorded
    std::vector<std::string> m_passLabelNames;
    std::unordered_map<std::string, uint16_t> m_passLabelIds;
    std::vector<uint64_t> m_passTicks;
    std::string m_passLastEnded;
    uint64_t m_passStampedSerial = 0;
    uint64_t m_passStampsDropped = 0;

    std::string PassLabel() const
    {
        if (m_passNames.empty())
            return "after " + (m_passLastEnded.empty() ? std::string("list start") : m_passLastEnded);
        const std::wstring& w = m_passNames.back();
        return std::string(w.begin(), w.end());
    }

    void PassStamp(const std::string& label)
    {
        if (!m_passStampsOn)
            return;
        if (m_passLabels.size() >= kPassStamps)
        {
            m_passStampsDropped++;
            return;
        }
        auto it = m_passLabelIds.find(label);
        if (it == m_passLabelIds.end())
        {
            if (m_passLabelNames.size() >= 65535)
                return;
            it = m_passLabelIds.emplace(label, static_cast<uint16_t>(m_passLabelNames.size())).first;
            m_passLabelNames.push_back(label);
            m_passTicks.push_back(0);
        }
        const UINT index = static_cast<UINT>(g_mainSerial % kPassRing) * kPassStamps + static_cast<UINT>(m_passLabels.size());
        m_list->EndQuery(m_passStampHeap, D3D12_QUERY_TYPE_TIMESTAMP, index);
        m_passLabels.push_back(it->second);
    }

    void PassStampsSubmit() // before Close
    {
        if (!m_passStampsOn)
            return;
        PassStamp("(list end)");
        const UINT base = static_cast<UINT>(g_mainSerial % kPassRing) * kPassStamps;
        const UINT count = static_cast<UINT>(m_passLabels.size());
        if (count)
            m_list->ResolveQueryData(m_passStampHeap, D3D12_QUERY_TYPE_TIMESTAMP, base, count, m_passStampReadback, base * sizeof(uint64_t));
        PassStampList& l = m_passLists[g_mainSerial % kPassRing];
        l.serial = g_mainSerial;
        l.labels.swap(m_passLabels);
        m_passLabels.clear();
    }

    void PassStampsRead() // after Retire
    {
        if (!m_passStampsOn)
            return;
        const uint64_t done = g_doneSerial.load(std::memory_order_acquire);
        for (; m_passStampedSerial < done; m_passStampedSerial++)
        {
            const uint64_t serial = m_passStampedSerial + 1;
            const PassStampList& l = m_passLists[serial % kPassRing];
            if (l.serial != serial || l.labels.size() < 2)
                continue;
            const uint64_t* s = m_passStampCpu + (serial % kPassRing) * kPassStamps;
            for (size_t i = 0; i + 1 < l.labels.size(); i++)
                if (s[i + 1] > s[i])
                    m_passTicks[l.labels[i]] += s[i + 1] - s[i];
        }
    }

private:

    void SplitQueries(bool end);
};

#include "d3d12/device.inc"
#include "d3d12/create.inc"
#include "d3d12/queries.inc"
#include "d3d12/present.inc"
HRESULT Dx12QueryPoll(ID3D10Asynchronous* query, void* data, UINT size, UINT flags, uint64_t* flushSerial)
{
    *flushSerial = 0;
    return dx12::g_device ? dx12::g_device->QueryPeek(static_cast<dx12::Query12*>(static_cast<ID3D10Query*>(query)), data, size, flags, flushSerial) : S_FALSE;
}

void Dx12QueryFlush(uint64_t serial)
{
    if (dx12::g_device && serial >= dx12::g_mainSerial)
        dx12::g_device->Submit();
}

bool Dx12IsDynamicBuffer(ID3D10Buffer* buffer)
{
    return dx12::IsDynamicBuffer(buffer);
}

bool Dx12DiscardNow(ID3D10Buffer* buffer, Dx12Discard* out)
{
    return dx12::DiscardNow(buffer, out);
}

void* Dx12ProducerMemory(ID3D10Buffer* buffer)
{
    return dx12::ProducerMemory(buffer);
}

void Dx12ApplyDiscard(ID3D10Buffer* buffer, const uint64_t* words)
{
    dx12::ApplyDiscard(buffer, words);
}

void Dx12DirectMapStats(uint64_t* discards, uint64_t* bytes)
{
    dx12::DirectMapStats(discards, bytes);
}

ID3D10Device* Dx12CreateDevice(IDXGIAdapter* adapter, UINT flags)
{
    using namespace dx12;
    if (!InitCore(adapter))
        return nullptr;
    auto* device = new Device(flags);
    g_device = device;
    if (!device->Init())
    {
        Log("device init failed");
        g_device = nullptr;
        return nullptr;
    }
    return device;
}

// Pure Win32 I/O + DDS header/mip validation (thread-safe, touches neither D3D12 nor the engine).
// Formats: BC1 (DXT1, sRGB when asked), BC3 (DXT5), BC5 (ATI2 / BC5U), DX10 header format, or 32-bit BGRA.
bool Dx12PbrReadDdsFile(const wchar_t* path, bool srgb, PbrDdsData& out)
{
    out = PbrDdsData{};
    if (!path || !*path)
        return false;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(h, &fileSize) || fileSize.QuadPart < 128 || fileSize.QuadPart >= (256LL << 20))
    {
        CloseHandle(h);
        return false;
    }
    const size_t totalBytes = static_cast<size_t>(fileSize.QuadPart);
    try
    {
        out.bytes.resize(totalBytes);
    }
    catch (const std::bad_alloc&)
    {
        CloseHandle(h);
        return false;
    }
    size_t readTotal = 0;
    while (readTotal < totalBytes)
    {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(totalBytes - readTotal, 16u << 20));
        DWORD got = 0;
        if (!ReadFile(h, out.bytes.data() + readTotal, chunk, &got, nullptr) || got == 0)
        {
            CloseHandle(h);
            out = PbrDdsData{};
            return false;
        }
        readTotal += got;
    }
    CloseHandle(h);

    const auto& file = out.bytes;
    if (memcmp(file.data(), "DDS ", 4) != 0)
    {
        out = PbrDdsData{};
        return false;
    }
    const auto u32 = [&file](size_t at) { uint32_t v; memcpy(&v, &file[at], 4); return v; };
    const UINT height = u32(12), width = u32(16), mips = std::max(u32(28), 1u);
    const uint32_t pfFlags = u32(80), fourCC = u32(84), bits = u32(88);
    size_t data = 128;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    const auto cc = [](const char* s) { return static_cast<uint32_t>(s[0]) | (static_cast<uint32_t>(s[1]) << 8) | (static_cast<uint32_t>(s[2]) << 16) | (static_cast<uint32_t>(s[3]) << 24); };
    if (pfFlags & 4) // DDPF_FOURCC
    {
        if (fourCC == cc("DXT1"))
            format = srgb ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM;
        else if (fourCC == cc("DXT5"))
            format = srgb ? DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM;
        else if (fourCC == cc("ATI2") || fourCC == cc("BC5U"))
            format = DXGI_FORMAT_BC5_UNORM;
        else if (fourCC == cc("DX10") && file.size() >= 148)
        {
            format = static_cast<DXGI_FORMAT>(u32(128));
            data = 148;
        }
    }
    else if (bits == 32)
        format = srgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
    const bool bc1 = format == DXGI_FORMAT_BC1_UNORM || format == DXGI_FORMAT_BC1_UNORM_SRGB || format == DXGI_FORMAT_BC4_UNORM;
    const bool bc = bc1 || (format >= DXGI_FORMAT_BC2_TYPELESS && format <= DXGI_FORMAT_BC5_SNORM) || (format >= DXGI_FORMAT_BC6H_TYPELESS && format <= DXGI_FORMAT_BC7_UNORM_SRGB);
    if (format == DXGI_FORMAT_UNKNOWN || !width || !height || width > 16384 || height > 16384 || mips > 16)
    {
        out = PbrDdsData{};
        return false;
    }
    out.subresources.resize(mips);
    size_t at = data;
    for (UINT m = 0; m < mips; m++)
    {
        const UINT w = std::max(width >> m, 1u), hgt = std::max(height >> m, 1u);
        const UINT pitch = bc ? std::max((w + 3) / 4, 1u) * (bc1 ? 8 : 16) : w * 4;
        const UINT rows = bc ? std::max((hgt + 3) / 4, 1u) : hgt;
        if (at + static_cast<size_t>(pitch) * rows > file.size())
        {
            out = PbrDdsData{};
            return false;
        }
        out.subresources[m] = {at, pitch};
        at += static_cast<size_t>(pitch) * rows;
    }
    out.width = width;
    out.height = height;
    out.mips = mips;
    out.dxgiFormat = static_cast<uint32_t>(format);
    return true;
}

// D3D12-only texture + SRV creation from pre-read DDS bytes (called on the main thread).
ID3D10ShaderResourceView* Dx12PbrCreateDdsFromData(const PbrDdsData& dds)
{
    using namespace dx12;
    if (!g_device || dds.bytes.empty() || !dds.width || !dds.height || !dds.mips || dds.subresources.size() != dds.mips)
        return nullptr;
    const DXGI_FORMAT format = static_cast<DXGI_FORMAT>(dds.dxgiFormat);
    std::vector<D3D10_SUBRESOURCE_DATA> init(dds.mips);
    for (UINT m = 0; m < dds.mips; m++)
        init[m] = {dds.bytes.data() + dds.subresources[m].offset, dds.subresources[m].pitch, 0};
    D3D10_TEXTURE2D_DESC d{dds.width, dds.height, dds.mips, 1, format, {1, 0}, D3D10_USAGE_IMMUTABLE, D3D10_BIND_SHADER_RESOURCE, 0, 0};
    ID3D10Texture2D* tex = nullptr;
    ID3D10ShaderResourceView* view = nullptr;
    if (FAILED(g_device->CreateTexture2D(&d, init.data(), &tex)) || !tex)
        return nullptr;
    g_device->CreateShaderResourceView(tex, nullptr, &view);
    tex->Release(); // the view keeps it
    return view;
}

// A DDS file as a shader resource view of this device (the .pbr companions' _ra.dds / _emis.dds / water fluid maps).
ID3D10ShaderResourceView* Dx12PbrLoadDds(const wchar_t* path, bool srgb)
{
    PbrDdsData dds;
    return Dx12PbrReadDdsFile(path, srgb, dds) ? Dx12PbrCreateDdsFromData(dds) : nullptr;
}

// Constant 4x4 RGBA8 _ra view for .pbr materials specifying roughness {"value": r} without _ra.dds.
ID3D10ShaderResourceView* Dx12PbrCreateConstRA(float rough, float ao)
{
    using namespace dx12;
    if (!g_device)
        return nullptr;
    const uint32_t r = static_cast<uint32_t>(std::min(std::max(static_cast<int>(lroundf(rough * 255.0f)), 0), 255));
    const uint32_t g = static_cast<uint32_t>(std::min(std::max(static_cast<int>(lroundf(ao * 255.0f)), 0), 255));
    const uint32_t texel = 0xFF000000u | (g << 8) | r;
    uint32_t texels[16];
    for (uint32_t& t : texels)
        t = texel;
    D3D10_TEXTURE2D_DESC d{4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D10_USAGE_IMMUTABLE, D3D10_BIND_SHADER_RESOURCE, 0, 0};
    D3D10_SUBRESOURCE_DATA init{texels, 16, 0};
    ID3D10Texture2D* tex = nullptr;
    ID3D10ShaderResourceView* view = nullptr;
    if (FAILED(g_device->CreateTexture2D(&d, &init, &tex)) || !tex)
        return nullptr;
    g_device->CreateShaderResourceView(tex, nullptr, &view);
    tex->Release();
    return view;
}

// Optional BC7 hqAlbedo / hqSpecular override registered on an engine texture (sbx-pbr v2).
bool Dx12PbrRegisterHq(ID3D10Resource* baseTex, ID3D10ShaderResourceView* hqView)
{
    using namespace dx12;
    if (!baseTex || !g_texture2DVtable || *reinterpret_cast<void* const*>(baseTex) != g_texture2DVtable)
        return false;
    ResourceInfo* key = Info(baseTex);
    if (!key)
        return false;
    if (!hqView)
    {
        key->pbrHqView.store(nullptr, std::memory_order_release);
        std::lock_guard<std::mutex> guard(g_pbrLock);
        const auto it = g_pbrHqViews.find(key);
        if (it != g_pbrHqViews.end())
        {
            it->second->Release();
            g_pbrHqViews.erase(it);
            g_pbrHqCount.store(static_cast<int>(g_pbrHqViews.size()));
        }
        return true;
    }
    key->pbrHqView.store(hqView, std::memory_order_release);
    std::lock_guard<std::mutex> guard(g_pbrLock);
    auto& slot = g_pbrHqViews[key];
    if (slot != hqView)
    {
        hqView->AddRef();
        if (slot)
            slot->Release();
        slot = hqView;
    }
    g_pbrHqCount.store(static_cast<int>(g_pbrHqViews.size()));
    return true;
}

// The engine's texture (a material's diffuse: its CTexture's device texture) draws with this .pbr view from now on. False
// when the pointer is not one of this device's 2D textures (or before the placeholder came).
bool Dx12PbrRegister(ID3D10Resource* diffuse, ID3D10ShaderResourceView* view, uint8_t shaderKind, float stockBrightness)
{
    using namespace dx12;
    if (!diffuse || !g_texture2DVtable || *reinterpret_cast<void* const*>(diffuse) != g_texture2DVtable)
        return false;
    ResourceInfo* key = Info(diffuse);
    if (!key)
        return false;
    if (!view)
    {
        if (shaderKind == 1)
        {
            key->pbrSkinView.store(nullptr, std::memory_order_release);
            std::lock_guard<std::mutex> guard(g_pbrLock);
            const auto sit = g_pbrSkinViews.find(key);
            if (sit != g_pbrSkinViews.end())
            {
                sit->second->Release();
                g_pbrSkinViews.erase(sit);
            }
            return true;
        }
        if (shaderKind == 2)
        {
            key->pbrGlassView.store(nullptr, std::memory_order_release);
            std::lock_guard<std::mutex> guard(g_pbrLock);
            const auto git = g_pbrGlassViews.find(key);
            if (git != g_pbrGlassViews.end())
            {
                git->second->Release();
                g_pbrGlassViews.erase(git);
                g_pbrSerial.fetch_add(1, std::memory_order_release);
            }
            return true;
        }
        key->pbrView.store(nullptr, std::memory_order_release);
        std::lock_guard<std::mutex> guard(g_pbrLock);
        const auto it = g_pbrViews.find(key);
        if (it != g_pbrViews.end())
        {
            it->second->Release(); // g_pbrViewByPath still holds its own ref >= 1 for the run
            g_pbrViews.erase(it);
            g_pbrSerial.fetch_add(1, std::memory_order_release);
            g_pbrCount.store(static_cast<int>(g_pbrViews.size()));
        }
        return true;
    }
    if (!g_pbrDebugView && g_device)
    {
        uint32_t texels[16];
        for (uint32_t& t : texels)
            t = 0xFF00000Au; // R 10, G 0, B 0, A 255 (R8G8B8A8)
        D3D10_TEXTURE2D_DESC d{4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D10_USAGE_IMMUTABLE, D3D10_BIND_SHADER_RESOURCE, 0, 0};
        D3D10_SUBRESOURCE_DATA init{texels, 16, 0};
        ID3D10Texture2D* tex = nullptr;
        if (SUCCEEDED(g_device->CreateTexture2D(&d, &init, &tex)) && tex)
        {
            g_device->CreateShaderResourceView(tex, nullptr, &g_pbrDebugView);
            tex->Release();
        }
    }
    const float sb = std::min(std::max(stockBrightness, 0.05f), 2.0f);
    if (shaderKind == 1)
    {
        key->pbrSkinStockBrightness.store(sb, std::memory_order_release);
        key->pbrSkinView.store(view, std::memory_order_release);
        std::lock_guard<std::mutex> guard(g_pbrLock);
        auto& slot = g_pbrSkinViews[key];
        if (slot != view)
        {
            view->AddRef();
            if (slot)
                slot->Release();
            slot = view;
        }
        return true;
    }
    if (shaderKind == 2)
    {
        key->pbrGlassStockBrightness.store(sb, std::memory_order_release);
        key->pbrGlassView.store(view, std::memory_order_release);
        std::lock_guard<std::mutex> guard(g_pbrLock);
        auto& slot = g_pbrGlassViews[key];
        if (slot != view)
        {
            view->AddRef();
            if (slot)
                slot->Release();
            slot = view;
            g_pbrSerial.fetch_add(1, std::memory_order_release);
        }
        return true;
    }
    key->pbrStockBrightness.store(sb, std::memory_order_release);
    key->pbrView.store(view, std::memory_order_release);
    std::lock_guard<std::mutex> guard(g_pbrLock);
    auto& slot = g_pbrViews[key];
    if (slot != view)
    {
        if (view)
            view->AddRef();
        if (slot)
            slot->Release();
        slot = view;
        g_pbrSerial.fetch_add(1, std::memory_order_release);
    }
    g_pbrCount.store(static_cast<int>(g_pbrViews.size()));
    return true;
}

// Registers (or clears when color == null / intensity <= 0) the emissive map and tint*nits for a diffuse texture.
bool Dx12PbrRegisterEmissive(ID3D10Resource* diffuse, ID3D10ShaderResourceView* emisTex, const float color[3], float intensity, bool hasMap, float stockBrightness)
{
    using namespace dx12;
    if (!diffuse || !g_texture2DVtable || *reinterpret_cast<void* const*>(diffuse) != g_texture2DVtable)
        return false;
    ResourceInfo* key = Info(diffuse);
    if (!key)
        return false;
    if (!color || intensity <= 0.0f || (hasMap && !emisTex))
    {
        key->pbrEmis.store(nullptr, std::memory_order_release);
        std::lock_guard<std::mutex> guard(g_pbrLock);
        const auto it = g_pbrEmisBindings.find(key);
        if (it != g_pbrEmisBindings.end())
        {
            g_pbrEmisRetired.push_back(std::move(it->second));
            g_pbrEmisBindings.erase(it);
            g_pbrEmisCount.store(static_cast<int>(g_pbrEmisBindings.size()));
            g_pbrEmisSerial.fetch_add(1, std::memory_order_release);
        }
        return true;
    }
    const float rawRgb[3] = {color[0] * intensity, color[1] * intensity, color[2] * intensity};
    const float sb = std::min(std::max(stockBrightness, 0.05f), 2.0f);
    ID3D10ShaderResourceView* srcView = hasMap ? emisTex : nullptr;
    std::lock_guard<std::mutex> guard(g_pbrLock);
    const auto existing = g_pbrEmisBindings.find(key);
    if (existing != g_pbrEmisBindings.end() && existing->second->srcView == srcView && existing->second->hasMap == hasMap &&
        existing->second->stockBrightness == sb && memcmp(existing->second->rawRgb, rawRgb, sizeof(rawRgb)) == 0)
        return true;
    auto bind = std::make_unique<PbrEmisBinding>();
    bind->srcView = srcView;
    memcpy(bind->rawRgb, rawRgb, sizeof(rawRgb));
    bind->stockBrightness = sb;
    bind->hasMap = hasMap;
    if (srcView)
        srcView->AddRef();
    const PbrEmisBinding* raw = bind.get();
    if (existing != g_pbrEmisBindings.end())
        g_pbrEmisRetired.push_back(std::move(existing->second));
    g_pbrEmisBindings[key] = std::move(bind);
    g_pbrEmisCount.store(static_cast<int>(g_pbrEmisBindings.size()));
    g_pbrEmisSerial.fetch_add(1, std::memory_order_release);
    key->pbrEmis.store(raw, std::memory_order_release);
    return true;
}

// Frees all PBR D3D12 registrations, retired emissive bindings, and caller-owned PBR SRVs while stream & GPU are idle.
void Dx12PbrClearAll(ID3D10ShaderResourceView* const* extraViews, size_t extraViewCount)
{
    using namespace dx12;
    auto queryLocalVramMb = []() -> double {
        if (!g.factory || !g.dev)
            return 0.0;
        IDXGIAdapter3* a3 = nullptr;
        if (FAILED(g.factory->EnumAdapterByLuid(g.dev->GetAdapterLuid(), __uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&a3))) || !a3)
            return 0.0;
        DXGI_QUERY_VIDEO_MEMORY_INFO local{};
        const HRESULT hr = a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
        a3->Release();
        return SUCCEEDED(hr) ? local.CurrentUsage / 1048576.0 : 0.0;
    };
    auto freeEmis = [](PbrEmisBinding& b) {
        if (b.srcView)
        {
            b.srcView->Release();
            b.srcView = nullptr;
        }
        if (b.bakedRes)
        {
            b.bakedRes->Release();
            b.bakedRes = nullptr;
        }
        if (b.bakedSrv.ptr)
        {
            g_srvCpu.Free(b.bakedSrv);
            b.bakedSrv = {};
        }
        for (D3D12_CPU_DESCRIPTOR_HANDLE h : b.bakedUavs)
            if (h.ptr)
                g_srvCpu.Free(h);
        b.bakedUavs.clear();
    };

    ::D3DLayerExclusiveGuard excl;
    const double vramBefore = queryLocalVramMb();
    if (g_device)
    {
        g_device->WaitIdle();
        g_device->ClearPbrCaches();
    }

    size_t nRa = 0, nSkin = 0, nGlass = 0, nHq = 0, nEmis = 0, nRet = 0;
    {
        std::lock_guard<std::mutex> guard(g_pbrLock);
        nRa = g_pbrViews.size();
        nSkin = g_pbrSkinViews.size();
        nGlass = g_pbrGlassViews.size();
        nHq = g_pbrHqViews.size();
        nEmis = g_pbrEmisBindings.size();
        nRet = g_pbrEmisRetired.size();

        for (auto& kv : g_pbrViews)
        {
            const_cast<ResourceInfo*>(kv.first)->pbrView.store(nullptr, std::memory_order_release);
            kv.second->Release();
        }
        g_pbrViews.clear();
        for (auto& kv : g_pbrSkinViews)
        {
            const_cast<ResourceInfo*>(kv.first)->pbrSkinView.store(nullptr, std::memory_order_release);
            kv.second->Release();
        }
        g_pbrSkinViews.clear();
        for (auto& kv : g_pbrGlassViews)
        {
            const_cast<ResourceInfo*>(kv.first)->pbrGlassView.store(nullptr, std::memory_order_release);
            kv.second->Release();
        }
        g_pbrGlassViews.clear();
        for (auto& kv : g_pbrHqViews)
        {
            const_cast<ResourceInfo*>(kv.first)->pbrHqView.store(nullptr, std::memory_order_release);
            kv.second->Release();
        }
        g_pbrHqViews.clear();
        for (auto& kv : g_pbrEmisBindings)
        {
            const_cast<ResourceInfo*>(kv.first)->pbrEmis.store(nullptr, std::memory_order_release);
            freeEmis(*kv.second);
        }
        g_pbrEmisBindings.clear();
        for (auto& p : g_pbrEmisRetired)
            if (p)
                freeEmis(*p);
        g_pbrEmisRetired.clear();

        g_pbrCount.store(0);
        g_pbrHqCount.store(0);
        g_pbrEmisCount.store(0);
        g_pbrSerial.fetch_add(1, std::memory_order_release);
        g_pbrEmisSerial.fetch_add(1, std::memory_order_release);
    }

    for (size_t i = 0; i < extraViewCount; i++)
        if (extraViews[i])
            extraViews[i]->Release();

    if (g_device)
        g_device->WaitIdle(); // flush DeferRelease/DeferCall so VRAM is returned before the next level loads

    const double vramAfter = queryLocalVramMb();
    if (nRa + nSkin + nGlass + nHq + nEmis + nRet + extraViewCount > 0)
        Log("pbr level unload: cleared %zu ra, %zu skin, %zu glass, %zu hq, %zu emis (+%zu retired), released %zu cached views; VRAM %.0f -> %.0f MB",
            nRa, nSkin, nGlass, nHq, nEmis, nRet, extraViewCount, vramBefore, vramAfter);
}

// How many draws took a .pbr view, and how many materials are registered (crymt_stats).
void Dx12PbrStats(uint64_t* binds, int* materials)
{
    *binds = dx12::g_pbrBinds;
    *materials = dx12::g_pbrCount.load();
}

void Dx12PbrEmisStats(uint64_t* binds, int* materials)
{
    *binds = dx12::g_pbrEmisBinds;
    *materials = dx12::g_pbrEmisCount.load();
}

void Dx12SceneDone(const DlssSceneInfo* info)
{
    if (dx12::g_device)
        dx12::g_device->SceneDone(info);
}

void Dx12GetAaDiag(Dx12AaDiag* out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (!dx12::g_device)
        return;
    const dx12::Stats& s = dx12::g_device->m_stats;
    out->scenes = s.scenes;
    out->applied = s.dlssFrames + s.smaaT2x;
    out->skipNoBind = s.aaSkipNoBind;
    out->skipSize = s.aaSkipSize;
    out->skipInvalid = s.aaSkipInvalid;
    out->skipEvalFail = s.aaSkipEvalFail;
    out->fallbackTarget = s.aaFallbackTarget;
    out->targetResets = s.aaTargetResets;
    out->depthVpFix = s.aaDepthVpFix;
}

void Dx12Camera(const DlssSceneInfo* info)
{
    if (dx12::g_device)
        dx12::g_device->GiFrameCamera(info);
}

void Dx12PanelKey(int action)
{
    dx12::Device::PanelKey(action);
}

void Dx12PassMatrices(const float* matrices)
{
    if (dx12::g_device)
        dx12::g_device->PassMatrices(matrices);
}

void Dx12PassName(const char* text)
{
    if (!dx12::g_device)
        return;
    if (text && *text)
        dx12::g_device->PassName(text);
    else
        dx12::g_device->PassNameEnd();
}

bool Dx12WantsPassMatrices()
{
    return dx12::g_wantPassMatrices.load(std::memory_order_relaxed);
}

void Dx12SetObjectMotion(bool on)
{
    dx12::g_objectMotion = on;
}

void Dx12CaptureNow(int frames, int flags)
{
    dx12::g_captureKeyFlags.store(flags);
    dx12::g_captureKeyFrames.store(frames);
}

void Dx12DrawPacket(const uint8_t* packet)
{
    if (dx12::g_device)
        dx12::g_device->DrawIndexedWithConstants(packet);
}

void Dx12VoxBounds(const float* box)
{
    if (dx12::g_device)
        dx12::g_device->SetVoxBounds(box);
}

void Dx12EngineEnvCubeFov(float tanHalf)
{
    dx12::g_engineCubeTanHalf = tanHalf;
}

void Dx12VoxSnap(const char* name)
{
    {
        std::lock_guard<std::mutex> guard(dx12::g_voxSnapLock);
        dx12::g_voxSnapName = name ? name : "";
    }
    dx12::g_voxSnapWanted = true;
}

void Dx12DumpEngineCube()
{
    dx12::g_cubeDumpWanted = true;
}

void Dx12PipelinesForLevel(const char* folder)
{
    dx12::PipelinesForLevel(folder);
}

void Dx12SetCloudLevel(const char* folder)
{
    dx12::Device::SetCloudLevelName(folder);
}

bool Dx12ShouldHideVanillaClouds()
{
    return dx12::g_device && dx12::Device::ShouldHideVanillaClouds();
}

bool Dx12WaterReplacesPlanar()
{
    return dx12::g_device && dx12::Device::WaterCubeOn();
}

bool Dx12WantsEngineEnvCube()
{
    return dx12::g_device && ((dx12::Device::WaterCubeOn() && dx12::Device::EngineCubeOn()) || dx12::Device::EnvEngineOn());
}

void Dx12EngineEnvCube(ID3D10Resource* cube)
{
    std::lock_guard<std::mutex> guard(dx12::g_engineCubeLock);
    if (cube == dx12::g_engineCubePending)
        return;
    if (cube)
        cube->AddRef();
    if (dx12::g_engineCubePending)
        dx12::g_engineCubePending->Release();
    dx12::g_engineCubePending = cube;
    dx12::g_engineCubeSerial.fetch_add(1, std::memory_order_release);
}

// The GI is on with GTAO in place of the engine's SSAO (by the settings: an editor draws no frames while idle, a load none
// for seconds; a test on GTAO's last pass turned r_SSAO over and over there, 141 times in one Sandbox X session).
bool Dx12GtaoConfigured()
{
    if (!dx12::g_device)
        return false;
    const auto& s = dx12::Device::Gi();
    return s.on && s.replaceSsao && s.gtao > 0;
}

bool Dx12DlssActive()
{
    return dx12::g_device && dx12::g_screenWidth.load() != 0 && AaTemporal(Dx12AaMode());
}

int Dx12AaDefault()
{
    static const bool smaa = [] {
        wchar_t v[8] = {};
        return !(GetEnvironmentVariableW(L"CRYMT_SMAA", v, 8) && wcscmp(v, L"0") == 0);
    }();
    // The launcher's choice (Anti-aliasing: CRYMT_AA in CryMT.ini [Env]) where it can run; "auto" or none: as below.
    static const int chosen = [] {
        char v[16] = {};
        if (!GetEnvironmentVariableA("CRYMT_AA", v, sizeof(v)))
            return -1;
        static const struct
        {
            const char* name;
            int mode;
        } names[] = {{"off", kAaOff}, {"smaa", kAaSmaa}, {"edge", kAaEdge}, {"smaaedge", kAaSmaaEdge}, {"dlaa", kAaDlaa},
                     {"fsr", kAaFsr}, {"smaat2x", kAaSmaaT2x}, {"t2x", kAaSmaaT2x}, {"taa", kAaTaa}};
        for (const auto& n : names)
            if (_stricmp(v, n.name) == 0)
                return n.mode;
        return -1;
    }();
    if (chosen >= 0 && Dx12AaAvailable(chosen))
        return chosen;
    // Auto priority: DLAA (RTX) -> FSR Native AA -> TAA (SMAA T2x remains manual).
    // Wait for the first handed-over scene before calling fsr::Available() (same rule as Dx12AaAvailable(kAaFsr)):
    // returning kAaTaa before m_stats.scenes > 0 keeps AaTemporal() true for jitter/OMB without loading FidelityFX during startup.
    if (dlss::Active())
        return kAaDlaa;
    if (!smaa)
        return kAaEdge;
    return Dx12AaAvailable(kAaFsr) ? kAaFsr : kAaTaa;
}

bool Dx12AaAvailable(int mode)
{
    if (mode == kAaDlaa)
        return dlss::Active();
    if (mode == kAaFsr) // the scene is handed over (DLSS or GI on); loads its DLLs the first time it is asked for
        return dx12::g_device && dx12::g_device->m_stats.scenes > 0 && fsr::Available();
    if (mode == kAaSmaaT2x || mode == kAaTaa || mode == kAaTaaDebug) // the scene's hand-over makes their motion vectors
        return dx12::g_device && dx12::g_device->m_stats.scenes > 0;
    return mode >= 0 && mode < kAaModes;
}

int Dx12AaMode()
{
    const int live = g_giControl.aa;
    if (live < 0 || live >= kAaModes)
        return Dx12AaDefault();
    return Dx12AaAvailable(live) ? live : Dx12AaDefault(); // DLSS did not start, FSR's DLLs missing: the default
}

bool Dx12ScreenSize(uint32_t* width, uint32_t* height)
{
    *width = dx12::g_screenWidth.load();
    *height = dx12::g_screenHeight.load();
    return *width && *height;
}

bool Dx12ReadThumbnail(uint8_t* pDst, int stridePx, int dstW, int dstH, bool bRGBA)
{
    return dx12::g_device && dx12::g_device->ReadThumbnail(pDst, stridePx, dstW, dstH, bRGBA);
}

bool Dx12OwnsDevice(IUnknown* device)
{
    return dx12::g_device && static_cast<void*>(device) == static_cast<void*>(static_cast<ID3D10Device1*>(dx12::g_device));
}

HRESULT Dx12CreateSwapChain(IUnknown*, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out)
{
    using namespace dx12;
    if (!desc || !out)
        return E_INVALIDARG;
    DXGI_SWAP_CHAIN_DESC1 d1{};
    d1.Width = desc->BufferDesc.Width;
    d1.Height = desc->BufferDesc.Height;
    d1.Format = SwapFormat(desc->BufferDesc.Format);
    d1.SampleDesc = {1, 0};
    d1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d1.BufferCount = kSwapBuffers;
    d1.Scaling = DXGI_SCALING_STRETCH;
    d1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    d1.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    d1.Flags = (desc->Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) | (g.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs{};
    fs.RefreshRate = desc->BufferDesc.RefreshRate;
    fs.ScanlineOrdering = desc->BufferDesc.ScanlineOrdering;
    fs.Scaling = desc->BufferDesc.Scaling;
    fs.Windowed = desc->Windowed;
    const bool borderless = BorderlessOn();
    if (borderless)
        fs.Windowed = TRUE;
    // Wrap non-preview swap chains in Streamline's proxy after creation (manual hooking), bypassing small child preview
    // swap chains (< 640x360) in editors so they never trigger notifyAfterPresent spam or claim Streamline's active slot.
    uint32_t effW = d1.Width, effH = d1.Height;
    if ((!effW || !effH) && desc->OutputWindow)
    {
        RECT rc{};
        if (GetClientRect(desc->OutputWindow, &rc))
        {
            if (!effW && rc.right > rc.left)
                effW = static_cast<uint32_t>(rc.right - rc.left);
            if (!effH && rc.bottom > rc.top)
                effH = static_cast<uint32_t>(rc.bottom - rc.top);
        }
    }
    const bool editorPreview = ::CryMTIsEditor() && effW > 0 && effH > 0 && (effW < 640 || effH < 360);
    IDXGISwapChain1* sc1 = nullptr;
    HRESULT hr = S_OK;
    auto* s = new SwapChain12;
    {
        ::D3DLayerExclusiveGuard excl;
        if (g_device)
            g_device->WaitIdle();
        hr = g.factory->CreateSwapChainForHwnd(g.queue, desc->OutputWindow, &d1, &fs, nullptr, &sc1);
        if (FAILED(hr) && !fs.Windowed)
        {
            Log("fullscreen swap chain failed %08lx, creating windowed", static_cast<unsigned long>(hr));
            fs.Windowed = TRUE;
            hr = g.factory->CreateSwapChainForHwnd(g.queue, desc->OutputWindow, &d1, &fs, nullptr, &sc1);
        }
        if (FAILED(hr))
        {
            delete s;
            Log("CreateSwapChainForHwnd failed %08lx", static_cast<unsigned long>(hr));
            return hr;
        }
        g.factory->MakeWindowAssociation(desc->OutputWindow, DXGI_MWA_NO_ALT_ENTER);
        sc1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&s->chain));
        sc1->Release();
        const bool bypassSl = s->chain && dlss::Active() ? (editorPreview ? true : !dlss::UpgradeSwapChain(s->chain)) : false;
        s->desc = *desc;
        s->flags = d1.Flags;
        s->windowed = fs.Windowed != FALSE;
        s->borderless = borderless;
        s->bypassSl = bypassSl;
        s->fsDesc = fs;
        if (borderless)
            BorderlessSetFullscreen(desc->OutputWindow, !desc->Windowed);
        if (!s->chain || !s->CreateBuffers())
        {
            s->ReleaseBuffers();
            if (s->chain)
                s->chain->Release();
            delete s;
            Log("swap chain buffers failed");
            return E_FAIL;
        }
    }
    Log("swap chain: %ux%u fmt %d, %u buffers, windowed %d, flags 0x%x%s", s->desc.BufferDesc.Width, s->desc.BufferDesc.Height, d1.Format, kSwapBuffers,
        s->windowed, d1.Flags, s->bypassSl ? " (editor preview, native)" : "");
    *out = s;
    return S_OK;
}

void Dx12ResetStats()
{
    dx12::g_statsResetAsked = true;
}

void Dx12WriteStats(FILE* f, double frames)
{
    using namespace dx12;
    if (!g_device)
        return;
    const Stats& s = g_device->m_stats;
    fprintf(f, "D3D12 back end, per frame: draws %.1f (packets %.1f, skipped %.1f), submissions %.2f, barriers %.1f in %.1f calls, pipeline switches %.1f, srv tables %.1f (reused %.1f, same %.1f), "
               "sampler tables %.2f, splits %.2f\n",
            s.draws / frames, s.packets / frames, s.skippedDraws / frames, s.submissions / frames, s.barriers / frames, s.barrierCalls / frames,
            s.psoSwitches / frames,
            s.srvTables / frames, s.srvTablesReused / frames, s.srvTablesSame / frames, s.samplerTables / frames, s.splits / frames);
    UINT64 frequency = 1;
    g.queue->GetTimestampFrequency(&frequency);
    fprintf(f, "  GPU busy %.3f ms/frame (%llu lists timed), depth to SRV %.2f, clears RT %.1f DS %.1f per frame\n",
            s.gpuTicks * 1000.0 / static_cast<double>(frequency) / std::max<double>(1.0, static_cast<double>(s.frames)), static_cast<unsigned long long>(s.gpuLists),
            s.depthToSrv / frames, s.rtClears / frames, s.dsClears / frames);
    fprintf(f, "  texture copies with an empty box skipped: %llu; staging-to-staging copies as buffer rows: %llu rows\n",
            static_cast<unsigned long long>(g_emptyCopies), static_cast<unsigned long long>(g_stagingRowCopies));
    if (!g_zDrawLog.empty())
        if (FILE* z = fopen(CryMTLog("crymt_zdraws.txt").c_str(), "w"))
        {
            for (const auto& [frame, draws] : g_zDrawLog)
                fprintf(z, "%u %u\n", frame, draws);
            fclose(z);
        }
    if (g_device->m_passStampsOn)
    {
        const auto& d = *g_device;
        std::vector<size_t> order(d.m_passTicks.size());
        for (size_t i = 0; i < order.size(); i++)
            order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t c) { return d.m_passTicks[a] > d.m_passTicks[c]; });
        uint64_t sum = 0;
        for (uint64_t t : d.m_passTicks)
            sum += t;
        const double perFrame = 1000.0 / static_cast<double>(frequency) / std::max<double>(1.0, static_cast<double>(s.frames));
        fprintf(f, "  GPU time per pass (%.3f ms/frame in all, %llu stamps dropped):\n", sum * perFrame, static_cast<unsigned long long>(d.m_passStampsDropped));
        for (size_t k = 0; k < order.size() && k < 60; k++)
            fprintf(f, "    %7.3f  %s\n", d.m_passTicks[order[k]] * perFrame, d.m_passLabelNames[order[k]].c_str());
    }
    fprintf(f, "  pipeline states %llu (failed %llu, %.1f ms on the context thread), sampler heap resets %llu, presented frames %llu\n",
            static_cast<unsigned long long>(s.psoCreated), static_cast<unsigned long long>(s.psoFailed), s.psoMs, static_cast<unsigned long long>(s.samplerResets),
            static_cast<unsigned long long>(s.frames));
    {
        std::lock_guard<std::mutex> guard(g_pipes.lock);
        fprintf(f, "  pipelines ahead: %llu recipes on disk, %llu created by %d workers (%.1f ms), %llu taken ready, %llu waited for (%.1f ms), %llu claimed "
                   "from the queue, %llu created at draw (%llu failed), %zu still queued; created in the background at draw %llu, waited ready %llu (%.1f ms), draws skipped meanwhile %llu\n",
                static_cast<unsigned long long>(g_pipes.onDisk), static_cast<unsigned long long>(g_pipes.precreated), g_pipes.workers, g_pipes.workerMs,
                static_cast<unsigned long long>(g_pipes.taken), static_cast<unsigned long long>(g_pipes.waited), g_pipes.waitMs,
                static_cast<unsigned long long>(g_pipes.claimed), static_cast<unsigned long long>(g_pipes.created), static_cast<unsigned long long>(g_pipes.failed),
                g_pipes.queue.size(), static_cast<unsigned long long>(g_pipes.deferred), static_cast<unsigned long long>(g_pipes.asyncWaitedReady), g_pipes.asyncWaitMs, static_cast<unsigned long long>(g_pipes.deferredDraws));
        fprintf(f, "  pipelines by level: session %u, %llu queued ahead (menus + %llu level loads), %zu (pipeline, level) uses noted\n", g_pipes.session,
                static_cast<unsigned long long>(g_pipes.queuedAhead), static_cast<unsigned long long>(g_pipes.levelSets), g_pipes.usedNow.size());
        fprintf(f, "  CryMT's shaders: %u from the disk cache, %u compiled\n", g_shaderCacheHits.load(), g_shaderCacheMisses.load());
    }
    dlss::WriteStats(f);
    fsr::WriteStats(f);
    fprintf(f, "  object motion: the motion blur target copied after its pass %llu times; bent vegetation's motion in %llu motion passes\n",
            static_cast<unsigned long long>(s.objectMotionCopies), static_cast<unsigned long long>(s.bendMotionPasses));
    fprintf(f, "  DLSS bias mask (water, particles): frames %llu, draws %llu, given to DLSS %llu\n", static_cast<unsigned long long>(s.biasFrames),
            static_cast<unsigned long long>(s.biasDraws), static_cast<unsigned long long>(s.biasGiven));
    fprintf(f, "  glow: frames with glow lists %u, its halos resolved over time %llu (without history %llu)\n", dx12::g_device->m_glowFrames,
            static_cast<unsigned long long>(s.glowRuns), static_cast<unsigned long long>(s.glowResets));
    fprintf(f, "  anti-aliasing: mode %d at the end; SMAA frames %llu, before the HUD %llu, T2x %llu (mixed with the frame before %llu); FSR frames %llu; "
               "TAA frames %llu (without history %llu)\n",
            Dx12AaMode(), static_cast<unsigned long long>(s.smaaRuns), static_cast<unsigned long long>(s.smaaAtHud), static_cast<unsigned long long>(s.smaaT2x),
            static_cast<unsigned long long>(s.smaaT2xResolved), static_cast<unsigned long long>(s.fsrFrames), static_cast<unsigned long long>(s.taaFrames),
            static_cast<unsigned long long>(s.taaResets));
    fprintf(f, "  exact object motion (the patched motion blur pass): frames %llu, draws %llu, read by the motion pass %llu\n",
            static_cast<unsigned long long>(s.objectMotionExactFrames), static_cast<unsigned long long>(s.objectMotionExactDraws),
            static_cast<unsigned long long>(s.objectMotionExactPasses));
    fprintf(f, "  scenes %llu, DLSS applied %llu, motion vectors %llu (with object velocities %llu), GI %llu (ctrlUpdates %llu), voxel updates %llu, GI reads after the scene %llu, with another depth or target %llu\n", static_cast<unsigned long long>(s.scenes),
            static_cast<unsigned long long>(s.dlssFrames), static_cast<unsigned long long>(s.motionPasses), static_cast<unsigned long long>(s.objectMotionPasses),
            static_cast<unsigned long long>(s.giPasses), static_cast<unsigned long long>(s.giCtrlUpdates), static_cast<unsigned long long>(s.voxPasses), static_cast<unsigned long long>(s.giLateReads),
            static_cast<unsigned long long>(s.giOtherDepth));
    fprintf(f, "  AA diag: skip noBind %llu size %llu invalid %llu evalFail %llu; fallbackTarget %llu, targetResets %llu, depthVpFix %llu\n",
            static_cast<unsigned long long>(s.aaSkipNoBind), static_cast<unsigned long long>(s.aaSkipSize),
            static_cast<unsigned long long>(s.aaSkipInvalid), static_cast<unsigned long long>(s.aaSkipEvalFail),
            static_cast<unsigned long long>(s.aaFallbackTarget), static_cast<unsigned long long>(s.aaTargetResets),
            static_cast<unsigned long long>(s.aaDepthVpFix));
    fprintf(f, "  GI geometry: z-prepass draws voxelized %.1f per frame (with their material %.1f), foliage left out %.1f, skipped without the camera matrix %.1f, other %.1f, without a pipeline %.1f; pipelines %llu\n",
            s.voxGeomDraws / frames, s.voxGeomMaterial / frames, s.voxGeomFoliage / frames, s.voxGeomNoCamera / frames, s.voxGeomSkipped / frames, s.voxGeomNoPso / frames, static_cast<unsigned long long>(s.voxGeomPsos));
    fprintf(f, "  GI geometry, z-prepass draws by their pixel shader: plain %.1f, diffuse map only %.1f, discard only (LOD dissolve) %.1f, discard and diffuse map (alpha test: foliage) %.1f per frame\n",
            s.voxClass[0] / frames, s.voxClass[1] / frames, s.voxClass[2] / frames, s.voxClass[3] / frames);
    fprintf(f, "  GI geometry: solid draws voxelized into level 0 %.1f per frame; replays skipped as their list was done %.1f per frame (%llu in all)\n",
            s.voxGeomSolid / frames, s.voxGeomStale / frames, static_cast<unsigned long long>(s.voxGeomStale));
    fprintf(f, "  GI geometry: lists between a frame's first draw kept and their replay %.1f on average, %llu at most (their memory held until it is done)\n",
            g_replayFrames ? static_cast<double>(g_replayLists) / g_replayFrames : 0.0, static_cast<unsigned long long>(g_replayMost));
    MemCheckWrite(f);
    fprintf(f, "  GI geometry cache: animated %.1f, new %.1f per frame; level draws left to their turn %.1f per frame\n",
            s.voxGeomAnimated / frames, s.voxGeomFresh / frames, s.voxGeomInTurn / frames);
    fprintf(f, "  GI geometry cache, animated because: layout (bones or per-instance) %.1f, dynamic vertex buffer %.1f, no object buffer %.1f, its matrix not known %.1f per frame\n",
            s.voxAnimatedWhy[0] / frames, s.voxAnimatedWhy[1] / frames, s.voxAnimatedWhy[2] / frames, s.voxAnimatedWhy[3] / frames);
    fprintf(f, "  GI geometry, solid z-prepass draws by their camera matrix: none %.1f, absolute %.1f, absolute transposed %.1f, relative %.1f, relative transposed %.1f per frame\n",
            s.voxPatch[0] / frames, s.voxPatch[1] / frames, s.voxPatch[2] / frames, s.voxPatch[3] / frames, s.voxPatch[4] / frames);
    fprintf(f, "  GI geometry replays per frame by level (32/64/128 m): drawn %.1f / %.1f / %.1f; with a world box %.1f / %.1f / %.1f, of them outside the level %.1f / %.1f / %.1f (left out: %s)\n",
            s.voxReplays[0] / frames, s.voxReplays[1] / frames, s.voxReplays[2] / frames, s.voxBoxed[0] / frames, s.voxBoxed[1] / frames,
            s.voxBoxed[2] / frames, s.voxCulled[0] / frames, s.voxCulled[1] / frames, s.voxCulled[2] / frames, dx12::Device::VoxCullOn() ? "yes" : "no");
    fprintf(f, "  drawn: %.2f M vertices/indices per frame (all passes; triangle lists: / 3)\n", s.vertices / frames / 1e6);
    fprintf(f, "  foliage mask: written in %llu frames; R32F draws with depth %.1f per frame, with SV_Target1 %.1f\n", static_cast<unsigned long long>(s.foliageFrames),
            s.zpassDraws / frames, s.zpassTarget1 / frames);
    fprintf(f, "  water SSR: depth pyramid built in %llu frames\n", static_cast<unsigned long long>(s.hizRuns));
    fprintf(f, "  materials SSR: %llu passes, %llu skipped (noPrev %llu, noCube %llu, noHiz %llu, noRefl %llu); late (the weapon): %llu draws, %llu passes\n",
            static_cast<unsigned long long>(s.matSsrRuns), static_cast<unsigned long long>(s.matSsrSkipped),
            static_cast<unsigned long long>(s.matSsrSkipNoPrev), static_cast<unsigned long long>(s.matSsrSkipNoCube),
            static_cast<unsigned long long>(s.matSsrSkipNoHiz), static_cast<unsigned long long>(s.matSsrSkipNoRefl),
            static_cast<unsigned long long>(s.reflLateDraws), static_cast<unsigned long long>(s.matSsrLateRuns));
    fprintf(f, "  volumetric fog (GI in the fog): made in %llu frames; left to the engine: no GI volumes %llu, no fog constants %llu, other target %llu\n",
            static_cast<unsigned long long>(s.vfogRuns), static_cast<unsigned long long>(s.vfogNoVolume), static_cast<unsigned long long>(s.vfogNoConstants),
            static_cast<unsigned long long>(s.vfogOtherTarget));
    fprintf(f, "  volumetric fog sun shadows: frames with the sun's cascades %llu, %.2f cascades a frame; half-res rays: global %llu, FogVolume %llu\n",
            static_cast<unsigned long long>(s.vfogCascadeFrames),
            s.vfogCascadeFrames ? static_cast<double>(s.vfogCascadeSum) / static_cast<double>(s.vfogCascadeFrames) : 0.0,
            static_cast<unsigned long long>(s.globalFogRaysRuns), static_cast<unsigned long long>(s.fogRaysRuns));
    if (s.vfogVolDraws || s.vfogLocalRuns || s.ssmsRuns)
        fprintf(f, "  fog volumes & SSMS: FogVolume draws %llu, local-only runs %llu, SSMS frames %llu\n",
                static_cast<unsigned long long>(s.vfogVolDraws), static_cast<unsigned long long>(s.vfogLocalRuns),
                static_cast<unsigned long long>(s.ssmsRuns));
    if (s.waterShadowDraws || s.waterShadowRuns)
        fprintf(f, "  water shadow: runs %llu, draws %llu, cascades %u\n",
                static_cast<unsigned long long>(s.waterShadowRuns), static_cast<unsigned long long>(s.waterShadowDraws),
                g_device ? g_device->WaterShadowCascadesUsed() : 0u);
    if (s.waterFluidDraws || s.waterFluidRuns || (g_device && g_device->HasRiverStats()))
    {
        if (g_device)
            g_device->WriteWaterFluidStats(f, s);
        else
            fprintf(f, "  water fluid: runs %llu, draws %llu\n",
                    static_cast<unsigned long long>(s.waterFluidRuns), static_cast<unsigned long long>(s.waterFluidDraws));
    }
    fprintf(f, "  engine cube: the slice each face number of the start mark ends in (0-5): %d %d %d %d %d %d (changed %llu times)\n", g_cubeSliceOfMark[0],
            g_cubeSliceOfMark[1], g_cubeSliceOfMark[2], g_cubeSliceOfMark[3], g_cubeSliceOfMark[4], g_cubeSliceOfMark[5],
            static_cast<unsigned long long>(g_cubeSliceLearned));
    fprintf(f, "  engine environment cube: %llu draws into it (faces %llu %llu %llu %llu %llu %llu), its source let go as a target %llu times; HDR copy updates %llu; True PBR HDR cube draws %llu (glass %llu)\n",
            static_cast<unsigned long long>(s.engineCubeDraws), static_cast<unsigned long long>(s.engineCubeFaces[0]),
            static_cast<unsigned long long>(s.engineCubeFaces[1]), static_cast<unsigned long long>(s.engineCubeFaces[2]),
            static_cast<unsigned long long>(s.engineCubeFaces[3]), static_cast<unsigned long long>(s.engineCubeFaces[4]),
            static_cast<unsigned long long>(s.engineCubeFaces[5]), static_cast<unsigned long long>(s.engineCubeUnbinds),
            static_cast<unsigned long long>(s.engineCubeHdrRuns), static_cast<unsigned long long>(s.truePbrHdrCubeDraws),
            static_cast<unsigned long long>(s.glassTruePbrDraws));
    if (s.opticScopeDraws || s.opticWorldCopies || s.opticZPassSkipped || s.optic1pComposites)
        fprintf(f, "  optic scope: draws %llu, world copies %llu, zoomSampler subst %llu, interleave frames %llu, zpassSkip %llu, 1pComp %llu\n",
                static_cast<unsigned long long>(s.opticScopeDraws), static_cast<unsigned long long>(s.opticWorldCopies),
                static_cast<unsigned long long>(s.opticScopeSubst), static_cast<unsigned long long>(s.opticInterleaveFrames),
                static_cast<unsigned long long>(s.opticZPassSkipped), static_cast<unsigned long long>(s.optic1pComposites));
    if (g_device->m_cloudDraws || g_device->m_cloudCubeDraws || g_device->m_cloudDistSkipped)
        fprintf(f, "  volumetric clouds (SkyHDR): main draws %llu, cube draws %llu, DistanceClouds skipped %llu\n",
                static_cast<unsigned long long>(g_device->m_cloudDraws), static_cast<unsigned long long>(g_device->m_cloudCubeDraws),
                static_cast<unsigned long long>(g_device->m_cloudDistSkipped));
    fprintf(f, "  box projection: marks %llu (data written over %llu), written into the materials' cubes %llu, cubes without a free level %llu\n",
            static_cast<unsigned long long>(s.envBoxMarks), static_cast<unsigned long long>(s.envBoxLost),
            static_cast<unsigned long long>(s.envBoxWrites), static_cast<unsigned long long>(s.envBoxNoLevel));
    fprintf(f, "  screen-space shadows (Bend): made in %llu frames, %.2f dispatches each; frames without the z-prepass target %llu; NearCS runs %llu\n",
            static_cast<unsigned long long>(s.sssRuns), s.sssRuns ? static_cast<double>(s.sssDispatches) / s.sssRuns : 0.0,
            static_cast<unsigned long long>(s.sssNoDepth), static_cast<unsigned long long>(s.nearSssRuns));
    fprintf(f, "  GI geometry: first-person draws (weapon, hands) left out %.1f per frame\n", s.voxGeomWeapon / frames);
    if (s.voxInjectRuns || s.voxInjectSkipped)
        fprintf(f, "  GI cells from the engine cube's faces (inject): faces %llu (%.2f per frame), skipped (depth and colour sizes differ) %llu\n",
                static_cast<unsigned long long>(s.voxInjectRuns), s.voxInjectRuns / frames, static_cast<unsigned long long>(s.voxInjectSkipped));
    if (s.voxCubeSeen)
        fprintf(f, "  GI geometry from the engine cube's faces: draws seen %.1f per frame, recorded %.1f, without the face camera %.1f, "
                   "foliage left out %.1f, repeats %.1f; jobs %llu, voxelized %.1f per frame\n",
                s.voxCubeSeen / frames, s.voxCubeRecorded / frames, s.voxCubeNoCamera / frames, s.voxCubeFoliage / frames,
                s.voxCubeRepeat / frames, static_cast<unsigned long long>(s.voxCubeJobs), s.voxCubeDraws / frames);
    if (s.voxShadowJobs)
    {
        fprintf(f, "  GI geometry from shadow maps: maps %.2f per frame, jobs %llu (level covered %llu), draws recorded %.1f, voxelized %.1f, without the light matrix %.1f; last frame's maps cover",
                s.voxShadowMaps / frames, static_cast<unsigned long long>(s.voxShadowJobs), static_cast<unsigned long long>(s.voxShadowCovered),
                s.voxShadowRecorded / frames, s.voxShadowDraws / frames, s.voxShadowNoCamera / frames);
        for (uint32_t i = 0; i < s.voxShadowCoverCount && i < 8; i++)
            fprintf(f, " %.1f", s.voxShadowCover[i]);
        fprintf(f, " m\n   per map (draws a frame drawn, mean cover m):");
        for (int i = 0; i < 8; i++)
            if (s.voxShadowMapSeen[i])
                fprintf(f, " %d: %.1f, %.1f;", i, static_cast<double>(s.voxShadowMapDraws[i]) / static_cast<double>(s.voxShadowMapSeen[i]),
                        s.voxShadowMapCover[i] / static_cast<double>(s.voxShadowMapSeen[i]));
        fprintf(f, "\n");
    }
    if (s.giStampRuns)
    {
        const double ms = 1000.0 / static_cast<double>(frequency) / static_cast<double>(s.giStampRuns);
        fprintf(f, "  GI passes, GPU ms a run (%llu runs): trace %.3f, filter %.3f, upsample %.3f, voxel geometry %.3f, voxel update %.3f\n",
                static_cast<unsigned long long>(s.giStampRuns), s.giStampTicks[0] * ms, s.giStampTicks[1] * ms, s.giStampTicks[2] * ms,
                s.giStampTicks[3] * ms, s.giStampTicks[4] * ms);
        if (s.giProbeRuns)
            fprintf(f, "  GI v2 probes: %llu runs (their pass is inside the trace's time)\n", static_cast<unsigned long long>(s.giProbeRuns));
    }
    if (!g_device->m_clears.empty())
    {
        fprintf(f, "  clears per frame:\n");
        for (const auto& [key, count] : g_device->m_clears)
            if (count / frames >= 0.05)
                fprintf(f, "    %6.2f  %s\n", count / frames, key.c_str());
    }
    fprintf(f, "  Map(DISCARD) per frame: constant buffers %.0f (%.2f MB), vertex/index buffers %.0f (%.2f MB), other %.0f (%.2f MB)\n", g_renames[0] / frames,
            g_renameBytes[0] / frames / 1048576.0, g_renames[1] / frames, g_renameBytes[1] / frames / 1048576.0, g_renames[2] / frames,
            g_renameBytes[2] / frames / 1048576.0);
    if (!g_device->m_barrierKinds.empty())
    {
        fprintf(f, "  barriers per frame:\n");
        for (const auto& [key, count] : g_device->m_barrierKinds)
            if (count / frames >= 0.05)
                fprintf(f, "    %6.2f  %s\n", count / frames, key.c_str());
    }
    fprintf(f, "  memory: upload slice pages %llu (+%llu dedicated), default buffer pages %llu (+%llu dedicated), creation uploads %.1f MB in %llu upload lists\n",
            static_cast<unsigned long long>(g_slices.pages), static_cast<unsigned long long>(g_slices.dedicated), static_cast<unsigned long long>(g_blocks.pages),
            static_cast<unsigned long long>(g_blocks.dedicated), g_uploadBytes / 1048576.0, static_cast<unsigned long long>(g_uploadSubmits));
}
