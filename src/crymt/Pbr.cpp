// PBR companions (<name>.pbr next to a .mtl, written by Sandbox X's importer since its dcf7c08; the format agreed
// 2026-11-19, "sbx-pbr" version 1): what CryMT's Full preset takes from them that the stock .mtl cannot carry - roughness at
// full precision (the gloss alpha x Shininess stops at r ~0.21), ambient occlusion for the indirect light, emissive in
// nits. Values are physical; the .mtl's albedo and F0 maps stay the ones the engine draws with (the .pbr's albedo / f0
// entries are informational), so a material is found by its diffuse texture: the .pbr's albedo map is the same file.
//   {"format": "sbx-pbr", "version": 1, "mtl": "Objects/.../x.mtl", "stockBrightness": 0.5,
//    "materials": [{"name": "...", "albedo": {"map": "..."}, "roughness": {"map": "..._ra.dds", "channel": "r"} | {"value": r},
//                   "ao": {"map": "..._ra.dds", "channel": "g"}, "emissive": {"map": "..._emis.dds"} | {"value": [r,g,b]},
//                   "intensity": nits}]}
// Unknown fields are skipped. Paths are relative to Game\ (the game's or the active mod's, -mod <name>).
#include "Pbr.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Paths.h"

void CryMTSetupLog(const char* text); // CryMT.cpp

namespace
{
// A small JSON reader: objects, arrays, strings (UTF-8 \uXXXX and surrogate pairs decoded), numbers, true / false / null.
inline bool ParseHex4(const char* q, uint32_t& out)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++)
    {
        const unsigned char c = static_cast<unsigned char>(q[i]);
        v <<= 4;
        if (c >= '0' && c <= '9')
            v |= c - '0';
        else if (c >= 'a' && c <= 'f')
            v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            v |= c - 'A' + 10;
        else
            return false;
    }
    out = v;
    return true;
}

inline void AppendUtf8(std::string& s, uint32_t cp)
{
    if (cp <= 0x7Fu)
        s += static_cast<char>(cp);
    else if (cp <= 0x7FFu)
    {
        s += static_cast<char>(0xC0u | (cp >> 6));
        s += static_cast<char>(0x80u | (cp & 0x3Fu));
    }
    else if (cp <= 0xFFFFu)
    {
        s += static_cast<char>(0xE0u | (cp >> 12));
        s += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
        s += static_cast<char>(0x80u | (cp & 0x3Fu));
    }
    else if (cp <= 0x10FFFFu)
    {
        s += static_cast<char>(0xF0u | (cp >> 18));
        s += static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
        s += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
        s += static_cast<char>(0x80u | (cp & 0x3Fu));
    }
}

struct Json
{
    enum Kind { kNull, kBool, kNumber, kString, kArray, kObject } kind = kNull;
    double number = 0;
    bool flag = false;
    std::string text;
    std::vector<Json> items;
    std::vector<std::pair<std::string, Json>> fields;

    const Json* Get(const char* key) const
    {
        for (const auto& f : fields)
            if (f.first == key)
                return &f.second;
        return nullptr;
    }
    std::string Str(const char* key) const
    {
        const Json* j = Get(key);
        return j && j->kind == kString ? j->text : std::string();
    }
    double Num(const char* key, double fallback) const
    {
        const Json* j = Get(key);
        return j && j->kind == kNumber ? j->number : fallback;
    }
};

struct JsonReader
{
    const char* p;
    const char* end;
    bool ok = true;

    void Skip()
    {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
            p++;
    }
    bool Eat(char c)
    {
        Skip();
        if (p < end && *p == c)
        {
            p++;
            return true;
        }
        return false;
    }
    std::string String()
    {
        std::string s;
        if (!Eat('"'))
        {
            ok = false;
            return s;
        }
        while (p < end && *p != '"')
        {
            char c = *p++;
            if (c == '\\' && p < end)
            {
                const char e = *p++;
                if (e == 'u')
                {
                    uint32_t hi = 0;
                    if (end - p < 4 || !ParseHex4(p, hi))
                    {
                        ok = false;
                        break;
                    }
                    p += 4;
                    uint32_t cp = hi;
                    if (hi >= 0xD800u && hi <= 0xDBFFu)
                    {
                        uint32_t lo = 0;
                        if (end - p >= 6 && p[0] == '\\' && p[1] == 'u' && ParseHex4(p + 2, lo) && lo >= 0xDC00u && lo <= 0xDFFFu)
                        {
                            p += 6;
                            cp = 0x10000u + ((hi - 0xD800u) << 10) + (lo - 0xDC00u);
                        }
                        else
                        {
                            ok = false;
                            break;
                        }
                    }
                    AppendUtf8(s, cp);
                    continue;
                }
                c = e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e == 'b' ? '\b' : e == 'f' ? '\f' : e;
            }
            s += c;
        }
        if (p < end)
            p++;
        else
            ok = false;
        return s;
    }
    Json Value(int depth = 0)
    {
        Json j;
        Skip();
        if (p >= end || depth > 32)
        {
            ok = false;
            return j;
        }
        if (*p == '{')
        {
            p++;
            j.kind = Json::kObject;
            if (Eat('}'))
                return j;
            do
            {
                std::string key = String();
                if (!Eat(':'))
                {
                    ok = false;
                    return j;
                }
                j.fields.emplace_back(std::move(key), Value(depth + 1));
            } while (ok && Eat(','));
            if (!Eat('}'))
                ok = false;
        }
        else if (*p == '[')
        {
            p++;
            j.kind = Json::kArray;
            if (Eat(']'))
                return j;
            do
                j.items.push_back(Value(depth + 1));
            while (ok && Eat(','));
            if (!Eat(']'))
                ok = false;
        }
        else if (*p == '"')
        {
            j.kind = Json::kString;
            j.text = String();
        }
        else if (end - p >= 4 && strncmp(p, "true", 4) == 0)
        {
            j.kind = Json::kBool;
            j.flag = true;
            p += 4;
        }
        else if (end - p >= 5 && strncmp(p, "false", 5) == 0)
        {
            j.kind = Json::kBool;
            p += 5;
        }
        else if (end - p >= 4 && strncmp(p, "null", 4) == 0)
            p += 4;
        else
        {
            char* stop = nullptr;
            const std::string tail(p, std::min<size_t>(end - p, 64));
            j.number = strtod(tail.c_str(), &stop);
            if (stop == tail.c_str())
                ok = false;
            j.kind = Json::kNumber;
            p += stop - tail.c_str();
        }
        return j;
    }
};

// A game path as a key: lower case, '/' separators, no leading "./" or '/', no extension.
std::string PathKey(const char* path)
{
    std::string k;
    for (const char* c = path; *c; c++)
        k += *c == '\\' ? '/' : static_cast<char>(tolower(static_cast<unsigned char>(*c)));
    while (k.size() > 1 && (k[0] == '/' || (k[0] == '.' && k[1] == '/')))
        k.erase(0, k[0] == '/' ? 1 : 2);
    const size_t slash = k.find_last_of('/');
    const size_t dot = k.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
        k.resize(dot);
    return k;
}

using PbrTableKey = std::pair<std::string, uint8_t>; // (albedoKey, shaderKind: 0=Illum, 1=HumanSkin, 2=Glass)
using PbrTable = std::map<PbrTableKey, PbrMaterial>;

struct PbrFileEntry
{
    std::wstring path;
    uint64_t mtime = 0;
    uint64_t size = 0;
};

struct CachedPbrFile
{
    uint64_t mtime = 0;
    uint64_t size = 0;
    bool valid = false;
    int skipped = 0;
    int nonIllum = 0;
    std::string error;
    std::vector<PbrMaterial> materials;
};

// Heap-allocated singleton so process exit / DLL_PROCESS_DETACH never destroys locks or shared_ptr
// while the background scan worker may still be alive or frozen by ExitProcess.
struct PbrGlobalState
{
    SRWLOCK lock = SRWLOCK_INIT;
    CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
    SRWLOCK scanExecLock = SRWLOCK_INIT; // serializes fileCache access between worker and direct PbrScan()

    std::shared_ptr<const PbrTable> table;
    std::wstring gameDir;
    std::wstring modDir;
    int scanSerial = 0;
    bool scanRequested = false;
    bool scanning = false;
    bool everStarted = false;
    HANDLE worker = nullptr;

    // Protected by scanExecLock only.
    std::unordered_map<std::wstring, CachedPbrFile> fileCache;
};

PbrGlobalState& PbrState()
{
    static PbrGlobalState* s = new PbrGlobalState();
    return *s;
}

inline uint64_t FileTimeToTicks(const FILETIME& ft)
{
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

inline float FiniteOr(double v, float fallback)
{
    return std::isfinite(v) ? static_cast<float>(v) : fallback;
}

void FindPbrFiles(const std::wstring& dir, std::vector<PbrFileEntry>& out, int depth = 0)
{
    if (depth > 24)
        return;
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW((dir + L"*").c_str(), &f);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do
    {
        const std::wstring name = f.cFileName;
        if (name == L"." || name == L"..")
            continue;
        if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (!(f.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                FindPbrFiles(dir + name + L"\\", out, depth + 1);
        }
        else if (name.size() > 4 && _wcsicmp(name.c_str() + name.size() - 4, L".pbr") == 0)
        {
            PbrFileEntry e;
            e.path = dir + name;
            e.mtime = FileTimeToTicks(f.ftLastWriteTime);
            e.size = (static_cast<uint64_t>(f.nFileSizeHigh) << 32) | f.nFileSizeLow;
            out.push_back(std::move(e));
        }
    } while (FindNextFileW(h, &f));
    FindClose(h);
}

// The active mod's Game folder, or empty: -mod <name> on the command line (the name possibly quoted); else CRYMT_MOD=<name>
// (a host that hands -mod to the engine itself: SandboxX.exe's own command line has none, 2026-11-26); else Sandbox X's
// own mod (CRYMT_HOST=SandboxX, Mods\SandboxX\Game) when that folder is there. modSource says which.
std::wstring ModGameDirFromCommandLine(const std::wstring& gameRoot);
std::wstring ModGameDir(const std::wstring& gameRoot, const char*& modSource)
{
    std::wstring dir = ModGameDirFromCommandLine(gameRoot);
    if (!dir.empty())
    {
        modSource = "-mod";
        return dir;
    }
    wchar_t name[128] = {};
    if (GetEnvironmentVariableW(L"CRYMT_MOD", name, 128) > 0 && name[0])
    {
        modSource = "CRYMT_MOD";
        return gameRoot + L"Mods\\" + name + L"\\Game\\";
    }
    wchar_t host[64] = {};
    if (GetEnvironmentVariableW(L"CRYMT_HOST", host, 64) > 0 && _wcsicmp(host, L"SandboxX") == 0)
    {
        dir = gameRoot + L"Mods\\SandboxX\\Game\\";
        if (GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            modSource = "Sandbox X's mod";
            return dir;
        }
    }
    modSource = "none";
    return std::wstring();
}

std::wstring ModGameDirFromCommandLine(const std::wstring& gameRoot)
{
    const std::wstring line = GetCommandLineW();
    std::vector<std::wstring> args;
    for (size_t i = 0; i < line.size();)
    {
        while (i < line.size() && line[i] == L' ')
            i++;
        std::wstring a;
        bool quoted = false;
        while (i < line.size() && (quoted || line[i] != L' '))
        {
            if (line[i] == L'"')
                quoted = !quoted;
            else
                a += line[i];
            i++;
        }
        if (!a.empty())
            args.push_back(a);
    }
    for (size_t i = 1; i + 1 < args.size(); i++)
        if (_wcsicmp(args[i].c_str(), L"-mod") == 0)
            return gameRoot + L"Mods\\" + args[i + 1] + L"\\Game\\";
    return std::wstring();
}

// A map entry's game path ("map": "..."), or the value as a number / colour.
std::string MapOf(const Json* j)
{
    return j && j->kind == Json::kObject ? j->Str("map") : std::string();
}

void ParsePbrFileToCache(const PbrFileEntry& entry, CachedPbrFile& out)
{
    out = CachedPbrFile{};
    out.mtime = entry.mtime;
    out.size = entry.size;
    char file[MAX_PATH] = {};
    WideCharToMultiByte(CP_UTF8, 0, entry.path.c_str(), -1, file, MAX_PATH, nullptr, nullptr);
    std::string text;
    Json root;
    bool parsedOk = false;
    bool openFailed = false;
    for (int attempt = 0; attempt < 3; attempt++)
    {
        HANDLE h = CreateFileW(entry.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            if (GetLastError() == ERROR_SHARING_VIOLATION && attempt < 2)
            {
                Sleep(15);
                continue;
            }
            openFailed = true;
            break;
        }
        text.clear();
        LARGE_INTEGER sizeEx{};
        DWORD got = 0;
        if (GetFileSizeEx(h, &sizeEx) && sizeEx.QuadPart > 0 && sizeEx.QuadPart < (4LL << 20))
        {
            const DWORD size = static_cast<DWORD>(sizeEx.QuadPart);
            text.resize(size);
            if (!ReadFile(h, &text[0], size, &got, nullptr) || got != size)
                text.clear();
        }
        CloseHandle(h);
        if (text.empty())
        {
            if (attempt < 2)
            {
                Sleep(15);
                continue;
            }
            break;
        }
        JsonReader r{text.data(), text.data() + text.size()};
        root = r.Value();
        if (r.ok && root.kind == Json::kObject)
        {
            parsedOk = true;
            break;
        }
        if (attempt < 2)
            Sleep(15);
    }
    if (openFailed)
    {
        out.error = std::string(file) + ": cannot open";
        return;
    }
    if (!parsedOk || root.Str("format") != "sbx-pbr" || root.Num("version", 0) < 1)
    {
        out.error = std::string(file) + (parsedOk ? ": not an sbx-pbr file" : ": JSON error");
        return;
    }
    out.valid = true;
    const double stockBrightness = root.Num("stockBrightness", 0.5);
    const std::string mtl = root.Str("mtl");
    const Json* list = root.Get("materials");
    for (size_t i = 0; list && list->kind == Json::kArray && i < list->items.size(); i++)
    {
        const Json& m = list->items[i];
        const std::string shader = m.Str("shader");
        const bool isIllum = shader.empty() || _stricmp(shader.c_str(), "illum") == 0;
        const bool isSkin = _stricmp(shader.c_str(), "humanskin") == 0;
        const bool isGlass = _stricmp(shader.c_str(), "glass") == 0;
        if (!isIllum && !isSkin && !isGlass)
        {
            out.nonIllum++; // Hair, Eye, Scopes, etc. keep their own look and must not overwrite Illum sharing albedo.map
            continue;
        }
        const std::string albedo = MapOf(m.Get("albedo"));
        if (albedo.empty())
        {
            out.skipped++; // found by its diffuse texture: a material without one is not found (yet)
            continue;
        }
        PbrMaterial e;
        e.file = file;
        e.mtl = mtl;
        e.albedo = albedo;
        e.albedoKey = PathKey(albedo.c_str());
        e.material = m.Str("name");
        e.stockBrightness = FiniteOr(m.Num("stockBrightness", stockBrightness), 0.5f);
        e.shader = shader;
        e.alphaMode = m.Str("alphaMode");
        e.isSkin = isSkin;
        e.isGlass = isGlass;
        e.shaderKind = isSkin ? 1 : (isGlass ? 2 : 0);
        e.f0Map = MapOf(m.Get("f0"));
        if (const Json* aj = m.Get("albedo"); aj && aj->kind == Json::kObject)
            e.hqAlbedo = aj->Str("hqMap");
        if (e.hqAlbedo.empty())
            e.hqAlbedo = m.Str("hqAlbedo");
        if (const Json* fj = m.Get("f0"); fj && fj->kind == Json::kObject)
            e.hqSpecular = fj->Str("hqMap");
        if (e.hqSpecular.empty())
            e.hqSpecular = m.Str("hqSpecular");
        if (const Json* rough = m.Get("roughness"))
        {
            e.roughnessMap = rough->Str("map");
            e.roughness = FiniteOr(rough->Num("value", -1), -1.0f);
        }
        if (const Json* ao = m.Get("ao"))
            e.aoMap = ao->Str("map");
        if (const Json* em = m.Get("emissive"))
        {
            e.emissiveMap = em->Str("map");
            const Json* v = em->Get("value");
            if (v && v->kind == Json::kArray && v->items.size() >= 3)
            {
                for (int k = 0; k < 3; k++)
                    e.emissive[k] = FiniteOr(v->items[k].number, 0.0f);
            }
            else if (!e.emissiveMap.empty())
            {
                e.emissive[0] = e.emissive[1] = e.emissive[2] = 1.0f;
            }
            const bool hasIntensity = em->Get("intensity") != nullptr || m.Get("intensity") != nullptr;
            if (hasIntensity)
                e.intensity = FiniteOr(em->Num("intensity", m.Num("intensity", 0)), 0.0f);
            else if (!e.emissiveMap.empty() || e.emissive[0] > 0.0f || e.emissive[1] > 0.0f || e.emissive[2] > 0.0f)
                e.intensity = 100.0f;
        }
        out.materials.push_back(std::move(e));
    }
}

void RunPbrScanSync()
{
    PbrGlobalState& s = PbrState();
    AcquireSRWLockExclusive(&s.scanExecLock);

    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    std::wstring root = CryMTDirW(); // <game>\CryMT\ -> <game>\ .
    const size_t up = root.size() > 1 ? root.find_last_of(L'\\', root.size() - 2) : std::wstring::npos;
    if (up == std::wstring::npos)
    {
        ReleaseSRWLockExclusive(&s.scanExecLock);
        return;
    }
    root.resize(up + 1);
    const char* modSource = "none";
    const std::wstring mod = ModGameDir(root, modSource);
    {
        AcquireSRWLockExclusive(&s.lock);
        s.gameDir = root + L"Game\\";
        s.modDir = mod;
        ReleaseSRWLockExclusive(&s.lock);
    }
    std::vector<PbrFileEntry> entries;
    for (const std::wstring& dir : {
             root + L"Game\\Objects\\",
             root + L"Game\\Materials\\",
             mod.empty() ? std::wstring() : mod + L"Objects\\",
             mod.empty() ? std::wstring() : mod + L"Materials\\",
         })
        if (!dir.empty())
            FindPbrFiles(dir, entries);

    std::unordered_set<std::wstring> seen;
    seen.reserve(entries.size() * 2 + 1);
    auto table = std::make_shared<PbrTable>();
    int files = 0, cachedCount = 0, parsedCount = 0, materials = 0, skipped = 0, nonIllum = 0;
    std::string firstError;

    for (const auto& entry : entries)
    {
        seen.insert(entry.path);
        auto it = s.fileCache.find(entry.path);
        if (it != s.fileCache.end() && it->second.mtime == entry.mtime && it->second.size == entry.size)
        {
            cachedCount++;
        }
        else
        {
            CachedPbrFile parsed;
            ParsePbrFileToCache(entry, parsed);
            it = s.fileCache.insert_or_assign(entry.path, std::move(parsed)).first;
            parsedCount++;
        }
        const CachedPbrFile& cf = it->second;
        if (!cf.valid)
        {
            if (firstError.empty() && !cf.error.empty())
                firstError = cf.error;
            continue;
        }
        files++;
        skipped += cf.skipped;
        nonIllum += cf.nonIllum;
        for (const auto& e : cf.materials)
        {
            const PbrTableKey key{e.albedoKey, e.shaderKind};
            const auto existing = table->find(key);
            const bool hasData = PbrHasSurface(e) || PbrHasEmissive(e);
            if (existing != table->end() && !hasData && (PbrHasSurface(existing->second) || PbrHasEmissive(existing->second)))
            {
                materials++;
                continue;
            }
            (*table)[key] = e;
            materials++;
        }
    }
    for (auto it = s.fileCache.begin(); it != s.fileCache.end();)
    {
        if (seen.find(it->first) == seen.end())
            it = s.fileCache.erase(it);
        else
            ++it;
    }

    int roughMaps = 0, aoMaps = 0, emissive = 0, glassCount = 0;
    for (const auto& kv : *table)
    {
        roughMaps += !kv.second.roughnessMap.empty();
        aoMaps += !kv.second.aoMap.empty();
        emissive += !kv.second.emissiveMap.empty() || kv.second.intensity > 0;
        glassCount += kv.second.isGlass;
    }
    std::shared_ptr<const PbrTable> oldTable;
    {
        AcquireSRWLockExclusive(&s.lock);
        oldTable = std::move(s.table);
        s.table = std::move(table);
        s.scanSerial++;
        s.everStarted = true;
        ReleaseSRWLockExclusive(&s.lock);
    }
    oldTable.reset(); // free 7.6k map nodes & strings outside s.lock so main's PbrGetSnapshot never stalls

    QueryPerformanceCounter(&t1);
    const double ms = freq.QuadPart > 0 ? static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart) : 0.0;

    char line[512];
    snprintf(line, sizeof(line),
             "pbr: %d of %zu .pbr files read (%d cached, %d parsed, %.0f ms, %s, mod by %s), %d materials (roughness maps %d, AO %d, emissive %d, glass %d), %d without a diffuse map, %d non-Illum%s%s",
             files, entries.size(), cachedCount, parsedCount, ms, mod.empty() ? "game" : "game + mod", modSource, materials, roughMaps, aoMaps, emissive,
             glassCount, skipped, nonIllum, firstError.empty() ? "" : "; first unread: ", firstError.empty() ? "" : firstError.c_str());
    CryMTSetupLog(line);

    ReleaseSRWLockExclusive(&s.scanExecLock);
}

DWORD WINAPI PbrScanWorkerMain(void*)
{
    PbrGlobalState& s = PbrState();
    for (;;)
    {
        AcquireSRWLockExclusive(&s.lock);
        while (!s.scanRequested)
            SleepConditionVariableSRW(&s.cv, &s.lock, INFINITE, 0);
        s.scanRequested = false;
        s.scanning = true;
        ReleaseSRWLockExclusive(&s.lock);

        RunPbrScanSync();

        AcquireSRWLockExclusive(&s.lock);
        s.scanning = false;
        ReleaseSRWLockExclusive(&s.lock);
    }
}
} // namespace

std::string PbrTextureKey(const char* name)
{
    return PathKey(name ? name : "");
}

void PbrScan()
{
    RunPbrScanSync();
}

void PbrScanAsync()
{
    PbrGlobalState& s = PbrState();
    AcquireSRWLockExclusive(&s.lock);
    s.scanRequested = true;
    s.everStarted = true;
    if (!s.worker)
    {
        HANDLE h = CreateThread(nullptr, 256 * 1024, PbrScanWorkerMain, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (h)
        {
            SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
            s.worker = h;
        }
        else
        {
            // Failed to spawn worker: do not strand callers thinking a scan is queued.
            s.scanRequested = false;
            ReleaseSRWLockExclusive(&s.lock);
            CryMTSetupLog("pbr: async scan thread creation failed");
            return;
        }
    }
    ReleaseSRWLockExclusive(&s.lock);
    WakeConditionVariable(&s.cv);
}

bool PbrScanBusy()
{
    PbrGlobalState& s = PbrState();
    AcquireSRWLockShared(&s.lock);
    const bool busy = s.scanRequested || s.scanning;
    ReleaseSRWLockShared(&s.lock);
    return busy;
}

const PbrMaterial* PbrSnapshot::Find(const char* name, uint8_t shaderKind) const
{
    if (!owner || !name || !*name)
        return nullptr;
    const auto* table = static_cast<const PbrTable*>(owner.get());
    const auto it = table->find(PbrTableKey{PathKey(name), shaderKind});
    return it == table->end() ? nullptr : &it->second;
}

size_t PbrMaterialCount()
{
    PbrGlobalState& s = PbrState();
    AcquireSRWLockShared(&s.lock);
    const size_t n = s.table ? s.table->size() : 0;
    ReleaseSRWLockShared(&s.lock);
    return n;
}

PbrSnapshot PbrGetSnapshot()
{
    PbrGlobalState& s = PbrState();
    bool needStart = false;
    PbrSnapshot snap;
    std::shared_ptr<const PbrTable> table;
    AcquireSRWLockShared(&s.lock);
    needStart = !s.everStarted;
    snap.serial = s.scanSerial;
    table = s.table;
    ReleaseSRWLockShared(&s.lock);
    if (needStart)
        PbrScanAsync();
    if (table)
    {
        snap.list.reserve(table->size());
        for (const auto& kv : *table)
            snap.list.push_back(&kv.second);
        snap.owner = std::move(table);
    }
    return snap;
}

std::wstring PbrFilePath(const std::string& gamePath)
{
    if (gamePath.empty())
        return std::wstring();
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, gamePath.data(), static_cast<int>(gamePath.size()), nullptr, 0);
    UINT cp = CP_UTF8;
    if (wlen <= 0)
    {
        cp = CP_ACP;
        wlen = MultiByteToWideChar(cp, 0, gamePath.data(), static_cast<int>(gamePath.size()), nullptr, 0);
    }
    std::wstring rel;
    if (wlen > 0)
    {
        rel.resize(static_cast<size_t>(wlen));
        MultiByteToWideChar(cp, 0, gamePath.data(), static_cast<int>(gamePath.size()), &rel[0], wlen);
        for (wchar_t& c : rel)
            if (c == L'/')
                c = L'\\';
    }
    std::wstring game, mod;
    PbrGlobalState& s = PbrState();
    AcquireSRWLockShared(&s.lock);
    game = s.gameDir;
    mod = s.modDir;
    ReleaseSRWLockShared(&s.lock);
    for (const std::wstring& dir : {mod, game})
        if (!dir.empty() && GetFileAttributesW((dir + rel).c_str()) != INVALID_FILE_ATTRIBUTES)
            return dir + rel;
    return std::wstring();
}
