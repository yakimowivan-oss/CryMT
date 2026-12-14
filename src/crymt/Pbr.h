// PBR companions (.pbr, Sandbox X's importer): see Pbr.cpp.
#pragma once
#include <string>
#include <vector>

struct PbrMaterial
{
    std::string file, material;          // the .pbr file and the sub-material's name
    std::string mtl;                     // the .mtl's game path (the .pbr's "mtl")
    std::string albedo;                  // the albedo map's game path as written (the .mtl's diffuse texture)
    std::string roughnessMap, aoMap;     // game paths (the _ra.dds: R = roughness r, G = AO), empty when none
    float roughness = -1;                // a constant r when there is no map, else -1
    std::string emissiveMap;             // _emis.dds (sRGB), empty when none
    float emissive[3] = {0, 0, 0};       // a constant colour (linear) when there is no map
    float intensity = 0;                 // nits of a white texel (the importer's setting x the source's strength)
    float stockBrightness = 0.5f;        // the .mtl's Diffuse / Specular multiplier the importer wrote
    std::string shader, alphaMode;       // "Illum" (or empty in older files), "Glass", "HumanSkin", ...; "opaque" | "mask" | "blend"
    bool isSkin = false;                 // shader == "HumanSkin"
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

// Finds the .pbr files under Game\Objects and the active mod's Game\Objects and replaces the table. Called at a level load
// and by crymt_pbrscan (an editor import while it runs); the first lookup scans when nothing has.
void PbrScan();
// The .pbr material whose albedo map is this texture (a game path in any case, slashes and extension), or null. The
// pointer stays valid for the run (replaced tables are kept).
const PbrMaterial* PbrForTexture(const char* name, bool skin = false);
size_t PbrMaterialCount();
// Every material of the current table (pointers valid for the run), and a serial that changes at each scan.
std::vector<const PbrMaterial*> PbrMaterialList(int* serial);
// A game path of a .pbr (its maps) as a file: the active mod's Game folder first, then the game's; empty when neither has it.
std::wstring PbrFilePath(const std::string& gamePath);
