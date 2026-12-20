#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <windows.h>

// Shared version and integrity check for Game\zzCryMT.pak (Settings.cpp writes CryMT_PakVersion.txt, CryMT.cpp checks it).
constexpr uint32_t kCrymtPakVersion = 24;
inline constexpr const char* kCrymtPakManifestName = "CryMT_PakVersion.txt";

inline uint64_t CrymtFnv1a64(const void* data, size_t len, uint64_t seed = 14695981039346656037ull)
{
    uint64_t h = seed;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; i++)
    {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

inline uint64_t CrymtHashPakEntries(const std::vector<std::pair<std::string, std::string>>& entries)
{
    std::vector<size_t> order;
    order.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); i++)
    {
        if (_stricmp(entries[i].first.c_str(), kCrymtPakManifestName) == 0)
            continue;
        order.push_back(i);
    }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return entries[a].first < entries[b].first; });
    uint64_t h = 14695981039346656037ull;
    const char zero = 0;
    for (size_t idx : order)
    {
        const auto& e = entries[idx];
        h = CrymtFnv1a64(e.first.data(), e.first.size(), h);
        h = CrymtFnv1a64(&zero, 1, h);
        h = CrymtFnv1a64(e.second.data(), e.second.size(), h);
        h = CrymtFnv1a64(&zero, 1, h);
    }
    return h;
}

inline std::string CrymtFormatPakManifest(const char* kind, uint64_t hash)
{
    char buf[160];
    snprintf(buf, sizeof(buf), "version=%u\r\nkind=%s\r\nhash=%016llx\r\n",
             static_cast<unsigned>(kCrymtPakVersion), kind ? kind : "full", static_cast<unsigned long long>(hash));
    return buf;
}

struct PakCheckResult
{
    bool ok = false;
    bool missing = false;
    bool versionMismatch = false;
    bool kindMismatch = false;
    bool hashMismatch = false;
    uint32_t foundVersion = 0;
    char foundKind[24] = {};
    char foundHash[24] = {};
    char actualHash[24] = {};
    char message[256] = {};
};

inline PakCheckResult CrymtCheckStoredZipPak(const std::wstring& path, const char* wantKind)
{
    PakCheckResult r{};
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
    {
        r.missing = true;
        snprintf(r.message, sizeof(r.message), "Game\\zzCryMT.pak missing (run CryMTLauncher.exe --gi-install)");
        return r;
    }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 22 || sz.QuadPart > (64ll << 20))
    {
        CloseHandle(f);
        snprintf(r.message, sizeof(r.message), "Game\\zzCryMT.pak invalid size (run CryMTLauncher.exe --gi-install)");
        return r;
    }
    std::string buf(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD got = 0;
    const bool readOk = ReadFile(f, &buf[0], static_cast<DWORD>(buf.size()), &got, nullptr) && got == buf.size();
    CloseHandle(f);
    if (!readOk)
    {
        snprintf(r.message, sizeof(r.message), "Game\\zzCryMT.pak unreadable (run CryMTLauncher.exe --gi-install)");
        return r;
    }

    const auto u16 = [&](size_t off) -> uint16_t {
        uint16_t v = 0;
        memcpy(&v, buf.data() + off, 2);
        return v;
    };
    const auto u32 = [&](size_t off) -> uint32_t {
        uint32_t v = 0;
        memcpy(&v, buf.data() + off, 4);
        return v;
    };

    struct EntryView { std::string name; size_t off; size_t len; };
    std::vector<EntryView> entries;
    std::string manifest;
    size_t pos = 0;
    while (pos + 30 <= buf.size())
    {
        const uint32_t sig = u32(pos);
        if (sig != 0x04034B50u)
            break;
        const uint16_t method = u16(pos + 8);
        const uint32_t compSize = u32(pos + 18);
        const uint16_t nameLen = u16(pos + 26);
        const uint16_t extraLen = u16(pos + 28);
        const size_t nameOff = pos + 30;
        const size_t dataOff = nameOff + nameLen + extraLen;
        if (dataOff > buf.size() || compSize > buf.size() - dataOff || method != 0)
        {
            snprintf(r.message, sizeof(r.message), "Game\\zzCryMT.pak corrupted or compressed (run CryMTLauncher.exe --gi-install)");
            return r;
        }
        std::string name(buf.data() + nameOff, nameLen);
        if (_stricmp(name.c_str(), kCrymtPakManifestName) == 0)
            manifest.assign(buf.data() + dataOff, compSize);
        else
            entries.push_back({std::move(name), dataOff, compSize});
        pos = dataOff + compSize;
    }

    if (manifest.empty())
    {
        r.versionMismatch = true;
        snprintf(r.message, sizeof(r.message), "Game\\zzCryMT.pak has no %s (old pak: run CryMTLauncher.exe --gi-install)", kCrymtPakManifestName);
        return r;
    }

    size_t lp = 0;
    while (lp < manifest.size())
    {
        size_t nl = manifest.find_first_of("\r\n", lp);
        const std::string line = manifest.substr(lp, nl == std::string::npos ? manifest.size() - lp : nl - lp);
        if (line.rfind("version=", 0) == 0)
            r.foundVersion = static_cast<uint32_t>(strtoul(line.c_str() + 8, nullptr, 10));
        else if (line.rfind("kind=", 0) == 0)
            snprintf(r.foundKind, sizeof(r.foundKind), "%s", line.c_str() + 5);
        else if (line.rfind("hash=", 0) == 0)
            snprintf(r.foundHash, sizeof(r.foundHash), "%s", line.c_str() + 5);
        if (nl == std::string::npos)
            break;
        lp = manifest.find_first_not_of("\r\n", nl);
        if (lp == std::string::npos)
            break;
    }

    std::sort(entries.begin(), entries.end(), [](const EntryView& a, const EntryView& b) { return a.name < b.name; });
    uint64_t h = 14695981039346656037ull;
    const char zero = 0;
    for (const EntryView& e : entries)
    {
        h = CrymtFnv1a64(e.name.data(), e.name.size(), h);
        h = CrymtFnv1a64(&zero, 1, h);
        h = CrymtFnv1a64(buf.data() + e.off, e.len, h);
        h = CrymtFnv1a64(&zero, 1, h);
    }
    snprintf(r.actualHash, sizeof(r.actualHash), "%016llx", static_cast<unsigned long long>(h));

    r.versionMismatch = (r.foundVersion != kCrymtPakVersion);
    r.hashMismatch = (_stricmp(r.foundHash, r.actualHash) != 0);
    if (wantKind && wantKind[0])
    {
        // Full pak is accepted when only DLAA pak was requested (loader falls back to full when zzCryMT_dlaa.pak is absent).
        if (strcmp(wantKind, "dlaa") == 0)
            r.kindMismatch = !(strcmp(r.foundKind, "dlaa") == 0 || strcmp(r.foundKind, "full") == 0);
        else
            r.kindMismatch = (strcmp(r.foundKind, wantKind) != 0);
    }

    if (r.versionMismatch)
        snprintf(r.message, sizeof(r.message), "zzCryMT.pak version %u != DLL v%u (run CryMTLauncher.exe --gi-install)", r.foundVersion, kCrymtPakVersion);
    else if (r.kindMismatch)
        snprintf(r.message, sizeof(r.message), "zzCryMT.pak kind '%s' != '%s' (run CryMTLauncher.exe --gi-install)", r.foundKind, wantKind);
    else if (r.hashMismatch)
        snprintf(r.message, sizeof(r.message), "zzCryMT.pak hash mismatch (%s != %s; run CryMTLauncher.exe --gi-install)", r.foundHash, r.actualHash);
    else
    {
        r.ok = true;
        snprintf(r.message, sizeof(r.message), "v%u (%s, hash %s) OK", r.foundVersion, r.foundKind, r.actualHash);
    }
    return r;
}
