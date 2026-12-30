// PBR companions (.pbr, Sandbox X's importer): see Pbr.cpp.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct PbrMaterial
{
    std::string file, material;          // the .pbr file and the sub-material's name
    std::string mtl;                     // the .mtl's game path (the .pbr's "mtl")
    std::string albedo;                  // the albedo map's game path as written (the .mtl's diffuse texture)
    std::string albedoKey;               // precomputed PbrTextureKey(albedo)
    std::string roughnessMap, aoMap;     // game paths (the _ra.dds: R = roughness r, G = AO), empty when none
    float roughness = -1;                // a constant r when there is no map, else -1
    std::string emissiveMap;             // _emis.dds (sRGB), empty when none
    float emissive[3] = {0, 0, 0};       // a constant colour (linear) when there is no map
    float intensity = 0;                 // nits of a white texel (the importer's setting x the source's strength)
    float stockBrightness = 0.5f;        // the .mtl's Diffuse / Specular multiplier the importer wrote
    std::string shader, alphaMode;       // "Illum" (or empty in older files), "Glass", "HumanSkin", ...; "opaque" | "mask" | "blend"
    bool isSkin = false;                 // shader == "HumanSkin"
    bool isGlass = false;                // shader == "Glass"
    uint8_t shaderKind = 0;              // 0=Illum, 1=HumanSkin, 2=Glass
    std::string f0Map, hqAlbedo, hqSpecular; // optional sbx-pbr v2 fields (BC7 high-quality maps)
};

inline bool PbrHasRA(const PbrMaterial& m)
{
    return !m.roughnessMap.empty() || !m.aoMap.empty();
}

inline bool PbrHasSurface(const PbrMaterial& m)
{
    return PbrHasRA(m) || m.roughness >= 0.0f;
}

inline bool PbrHasEmissive(const PbrMaterial& m)
{
    return m.intensity > 0.0f &&
           (!m.emissiveMap.empty() || m.emissive[0] > 0.0f || m.emissive[1] > 0.0f || m.emissive[2] > 0.0f);
}

// Canonical lookup key for a game texture path (lower case, '/' slashes, no leading "./" or '/', no extension).
std::string PbrTextureKey(const char* name);

// RAII snapshot of the current .pbr table; keeps the backing table alive until destroyed (no unbounded g_oldTables leak).
struct PbrSnapshot
{
    std::shared_ptr<const void> owner;
    std::vector<const PbrMaterial*> list;
    int serial = 0;
    const PbrMaterial* Find(const char* name, uint8_t shaderKind = 0) const;
};

// Parsed DDS payload decoded on a background worker and uploaded to D3D12 on the main thread.
struct PbrDdsMip
{
    size_t offset = 0;
    uint32_t pitch = 0;
};
struct PbrDdsData
{
    std::vector<uint8_t> bytes;
    uint32_t width = 0, height = 0, mips = 0;
    uint32_t dxgiFormat = 0; // DXGI_FORMAT
    std::vector<PbrDdsMip> subresources;
};

struct ID3D10ShaderResourceView;
bool Dx12PbrReadDdsFile(const wchar_t* path, bool srgb, PbrDdsData& out);
ID3D10ShaderResourceView* Dx12PbrCreateDdsFromData(const PbrDdsData& dds);
// Clears all D3D12 PBR registrations/caches, releases caller-owned PBR SRVs while stream & GPU are idle,
// and flushes deferred releases so VRAM is returned before the next level loads.
void Dx12PbrClearAll(ID3D10ShaderResourceView* const* extraViews, size_t extraViewCount);

// Finds the .pbr files under Game\Objects, Game\Materials and the active mod's matching folders and replaces the table.
// PbrScanAsync runs in a background thread with coalescing; PbrScan runs synchronously.
void PbrScan();
void PbrScanAsync();
bool PbrScanBusy();
size_t PbrMaterialCount();
// Returns a thread-safe snapshot of the current table and a serial that changes at each scan.
// Starts an asynchronous scan when none has been triggered yet (never blocks the caller).
PbrSnapshot PbrGetSnapshot();
// A game path of a .pbr (its maps) as a file: the active mod's Game folder first, then the game's; empty when neither has it.
std::wstring PbrFilePath(const std::string& gamePath);
