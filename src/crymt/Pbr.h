// PBR companions (.pbr, Sandbox X's importer): see Pbr.cpp.
#pragma once
#include <string>

struct PbrMaterial
{
    std::string file, material;          // the .pbr file and the sub-material's name
    std::string roughnessMap, aoMap;     // game paths (the _ra.dds: R = roughness r, G = AO), empty when none
    float roughness = -1;                // a constant r when there is no map, else -1
    std::string emissiveMap;             // _emis.dds (sRGB), empty when none
    float emissive[3] = {0, 0, 0};       // a constant colour (linear) when there is no map
    float intensity = 0;                 // nits of a white texel (the importer's setting x the source's strength)
    float stockBrightness = 0.5f;        // the .mtl's Diffuse / Specular multiplier the importer wrote
};

// Finds the .pbr files under Game\Objects and the active mod's Game\Objects and replaces the table. Called at a level load
// and by crymt_pbrscan (an editor import while it runs); the first lookup scans when nothing has.
void PbrScan();
// The .pbr material whose albedo map is this texture (a game path in any case, slashes and extension), or null. The
// pointer stays valid for the run (replaced tables are kept).
const PbrMaterial* PbrForTexture(const char* name);
size_t PbrMaterialCount();
