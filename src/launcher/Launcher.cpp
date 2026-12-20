// CryMTLauncher.exe: the CryMT launcher's window. A window without the system frame (the page draws the title bar, its
// minimise / close buttons and moves the window by its header) holding the HTML UI (ui\index.html) in WebView2.
// Lives in <game>\CryMT; the page does the settings, this file only touches files and processes for it:
//   page -> window (strings): load | save\n<CryMT.ini text> | play\n<gi 0|1>\n<arguments>\n<minimize|close|stay> |
//                             editor\n<gi 0|1>\n<crymt 0|1>\n<arguments>\n<minimize|close|stay> |
//                             drag | min | max | close | resize\n<n|s|e|w|ne|nw|se|sw> | open\n<game|crymt|logs|mods>
//                             fetch\n<id>\n<url> | update-manifest\n<url>\n<signature url> | update-install\n<zip url> |
//                             rollback | verify | restart | compat-fix
//   window -> page (JSON):    {type: state, ini, exists, reason, status{...}} | {type: saved, ini} | {type: played, ok, error}
//                             {type: compat, ok, error}
//                             {type: window, max}
//                             {type: fetched, id, ok, status, body} | {type: manifest, ok, error, text} |
//                             {type: progress, stage, done, total} | {type: installed | rolledback, ok, error, restart} |
//                             {type: verified, ok, checked, wrong, bad[]}
// Updates (see ParseManifest below): the page finds the release on GitHub, the window downloads its manifest and checks
// the signature against the key compiled in (UpdateKey.h, ECDSA P-256), then the package's files against the manifest.
// Command line: --ui=<folder> (default <exe folder>\ui; for working on the page in place), --game=<folder> (default the
// exe folder's parent), --dev (F5, F12 and the context menu work).
#define _WIN32_WINNT 0x0A00 // Windows 10: per-monitor DPI
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <winhttp.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <functional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#ifndef DECLSPEC_XFGVIRT
#define DECLSPEC_XFGVIRT(base, func)
#endif
#include "WebView2.h"
#include "UpdateKey.h"
#include "ShaderPatcher.h"
#include "../crymt/PakVersion.h"

namespace
{
const wchar_t* const kClass = L"CryMTLauncher";
const int kWidth = 1440, kHeight = 900;       // the first start, at 96 DPI (at most 92% of the screen); then the last size
const int kMinWidth = 1100, kMinHeight = 680; // smaller cuts the page
const COLORREF kBack = RGB(3, 7, 6);    // the page's --bg0, shown before it paints
const UINT WM_HOSTJSON = WM_APP + 1;    // lParam: std::wstring* JSON for the page, from a worker thread

HWND g_wnd;
ICoreWebView2Controller* g_ctrl;
ICoreWebView2* g_view;
std::wstring g_dir, g_game, g_ui; // with trailing backslashes
std::wstring g_page;               // --page=<suffix>: appended to the page's address (tests: #news?auto=update)
bool g_dev;
bool g_backedUp;
bool g_en = PRIMARYLANGID(GetUserDefaultUILanguage()) != LANG_RUSSIAN; // set by the page ('lang')
const wchar_t* T(const wchar_t* ru, const wchar_t* en) { return g_en ? en : ru; }
HANDLE g_once;                 // the one-launcher mutex (released before a restart)
std::mutex g_workLock;         // updates, rollbacks, checks and downloads: a queue for one worker thread
std::deque<std::function<void()>> g_work;
bool g_workerRuns;
std::mutex g_manifestLock;
std::string g_manifest;        // the last manifest whose signature checked out
FILETIME g_iniTime; // CryMT.ini's write time when the page last read or wrote it

// COM handler for WebView2's callbacks: one Invoke from a lambda.
template <class I, class... A>
class Handler final : public I
{
    const IID& m_iid;
    std::function<HRESULT(A...)> m_fn;
    LONG m_ref = 1;

public:
    Handler(const IID& iid, std::function<HRESULT(A...)> fn) : m_iid(iid), m_fn(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, m_iid))
        {
            *out = static_cast<I*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const LONG r = InterlockedDecrement(&m_ref);
        if (!r)
            delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(A... a) override { return m_fn(a...); }
};

std::wstring Utf16(const std::string& s)
{
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), static_cast<int>(w.size()));
    return w;
}
std::string Utf8(const std::wstring& w)
{
    std::string s(WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), static_cast<int>(s.size()), nullptr, nullptr);
    return s;
}
bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }
std::string ReadAll(const std::wstring& path)
{
    std::string data;
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return data;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    data.resize(static_cast<size_t>(size.QuadPart));
    DWORD got = 0;
    if (!data.empty() && !ReadFile(f, data.data(), static_cast<DWORD>(data.size()), &got, nullptr))
        got = 0;
    data.resize(got);
    CloseHandle(f);
    return data;
}
bool WriteAll(const std::wstring& path, const std::string& data)
{
    const std::wstring tmp = path + L".tmp";
    const HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    DWORD put = 0;
    const bool ok = WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &put, nullptr) && put == data.size();
    CloseHandle(f);
    return ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}
FILETIME WriteTime(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA a{};
    GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a);
    return a.ftLastWriteTime;
}
bool SameTime(const FILETIME& a, const FILETIME& b) { return a.dwLowDateTime == b.dwLowDateTime && a.dwHighDateTime == b.dwHighDateTime; }

std::wstring Json(const std::wstring& s)
{
    std::wstring o = L"\"";
    for (const wchar_t c : s)
    {
        if (c == L'"' || c == L'\\')
            o += L'\\', o += c;
        else if (c == L'\n')
            o += L"\\n";
        else if (c == L'\r')
            o += L"\\r";
        else if (c == L'\t')
            o += L"\\t";
        else if (c < 0x20)
        {
            wchar_t b[8];
            swprintf(b, 8, L"\\u%04x", c);
            o += b;
        }
        else
            o += c;
    }
    return o + L"\"";
}
const wchar_t* Bool(bool b) { return b ? L"true" : L"false"; }

void Send(const std::wstring& json)
{
    if (g_view)
        g_view->PostWebMessageAsJson(json.c_str());
}
// From a worker thread: hand the JSON to the window's thread.
void SendLater(const std::wstring& json) { PostMessageW(g_wnd, WM_HOSTJSON, 0, reinterpret_cast<LPARAM>(new std::wstring(json))); }

std::wstring IniPath() { return g_dir + L"CryMT.ini"; }

bool InstalledInfo(std::string& version, std::string& date); // CryMT\version.txt (below, with the updates)

// Crysis Wars 6729 (2026-11-18): its dedicated server sits in Bin64; CryMT runs it with CryMT_Wars.dll (the loader).
bool GameIsWars()
{
    return Exists(g_game + L"Bin64\\CrysisWarsDedicatedServer.exe");
}

// The game's MSAA setting (Options > Graphics > Anti-aliasing quality) as the profiles keep it: Documents\My Games\
// Crysis (Crysis Wars)\Profiles\<profile>\attributes.xml, <Attr name="Option.fsaa_mode" value="..."/>; empty: off.
std::wstring GameMsaa()
{
    PWSTR docs = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)))
        return {};
    const std::wstring profiles = std::wstring(docs) + (GameIsWars() ? L"\\My Games\\Crysis Wars\\Profiles\\" : L"\\My Games\\Crysis\\Profiles\\");
    CoTaskMemFree(docs);
    WIN32_FIND_DATAW f;
    const HANDLE h = FindFirstFileW((profiles + L"*").c_str(), &f);
    std::wstring found;
    if (h == INVALID_HANDLE_VALUE)
        return found;
    do
    {
        if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || f.cFileName[0] == L'.')
            continue;
        const std::string xml = ReadAll(profiles + f.cFileName + L"\\attributes.xml");
        const size_t at = xml.find("name=\"Option.fsaa_mode\"");
        const size_t v = at == std::string::npos ? at : xml.find("value=\"", at);
        if (v == std::string::npos)
            continue;
        const size_t end = xml.find('"', v + 7);
        const std::string value = xml.substr(v + 7, end == std::string::npos ? 0 : end - v - 7);
        if (!value.empty() && value != "0")
            found = Utf16(value);
    } while (found.empty() && FindNextFileW(h, &f));
    FindClose(h);
    return found;
}

// The game's state for the status bar: build, c1-launcher, the proxy, why CryMT stayed off last time.
std::wstring Backslashes(std::wstring w);

// Reads central directory entries of a pak (zip) as lower-case forward-slash path -> {crc32, uncompSize}.
void PakScanDir(const std::wstring& pak, const std::function<bool(const std::string& name, uint32_t crc, uint32_t uncompSize)>& onEntry)
{
    const HANDLE f = CreateFileW(pak.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return;
    const auto readAt = [f](uint64_t at, std::string& out, size_t n) {
        out.resize(n);
        LARGE_INTEGER pos;
        pos.QuadPart = static_cast<LONGLONG>(at);
        DWORD got = 0;
        return SetFilePointerEx(f, pos, nullptr, FILE_BEGIN) && ReadFile(f, out.data(), static_cast<DWORD>(n), &got, nullptr) && got == n;
    };
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    const uint64_t total = static_cast<uint64_t>(size.QuadPart);
    std::string tail, dir;
    const size_t tailSize = static_cast<size_t>(std::min<uint64_t>(total, 22 + 65535));
    if (tailSize >= 22 && readAt(total - tailSize, tail, tailSize))
    {
        const auto u16 = [](const std::string& b, size_t at) { return static_cast<uint32_t>(static_cast<uint8_t>(b[at]) | static_cast<uint8_t>(b[at + 1]) << 8); };
        const auto u32 = [&](const std::string& b, size_t at) { return u16(b, at) | u16(b, at + 2) << 16; };
        for (size_t at = tailSize - 22; at != static_cast<size_t>(-1); at--)
        {
            if (u32(tail, at) != 0x06054B50)
                continue;
            const uint32_t dirSize = u32(tail, at + 12), dirAt = u32(tail, at + 16);
            if (dirAt + static_cast<uint64_t>(dirSize) <= total && dirSize < (64u << 20) && readAt(dirAt, dir, dirSize))
                for (size_t e = 0; e + 46 <= dir.size() && u32(dir, e) == 0x02014B50;)
                {
                    const size_t len = u16(dir, e + 28), extra = u16(dir, e + 30), comment = u16(dir, e + 32);
                    if (e + 46 + len > dir.size())
                        break;
                    std::string name = dir.substr(e + 46, len);
                    for (char& c : name)
                        c = c == '\\' ? '/' : static_cast<char>(tolower(static_cast<unsigned char>(c)));
                    if (!onEntry(name, u32(dir, e + 16), u32(dir, e + 24)))
                        break;
                    e += 46 + len + extra + comment;
                }
            break;
        }
    }
    CloseHandle(f);
}

using PakIndex = std::unordered_map<std::string, std::pair<uint32_t, uint32_t>>;

PakIndex PakReadIndex(const std::wstring& pak)
{
    PakIndex idx;
    PakScanDir(pak, [&](const std::string& name, uint32_t crc, uint32_t uncompSize) {
        idx[name] = {crc, uncompSize};
        return true;
    });
    return idx;
}

bool Crc32File(const std::wstring& path, uint32_t& crcOut, uint32_t& sizeOut)
{
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(f, &size) || size.QuadPart < 0 || size.QuadPart > 64ll * 1024 * 1024)
    {
        CloseHandle(f);
        return false;
    }
    static uint32_t table[256];
    static bool ready = false;
    if (!ready)
    {
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    uint8_t buf[16384];
    DWORD got = 0;
    while (ReadFile(f, buf, sizeof(buf), &got, nullptr) && got > 0)
        for (DWORD i = 0; i < got; i++)
            crc = table[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
    CloseHandle(f);
    crcOut = crc ^ 0xFFFFFFFFu;
    sizeOut = static_cast<uint32_t>(size.QuadPart);
    return true;
}

// A pak (a zip) has one of these files differing from the stock pak (or when stock is unavailable).
bool PakHasAny(const std::wstring& pak, const std::vector<std::string>& names, const PakIndex& stock, bool& anyShader)
{
    bool found = false;
    PakScanDir(pak, [&](const std::string& name, uint32_t crc, uint32_t uncompSize) {
        anyShader = anyShader || name.rfind("shaders/", 0) == 0;
        if (std::find(names.begin(), names.end(), name) != names.end())
        {
            const auto it = stock.find(name);
            if (it == stock.end() || it->second.first != crc || it->second.second != uncompSize)
            {
                found = true;
                return false;
            }
        }
        return true;
    });
    return found;
}

// The mods of <game>\Mods (folders with Game or Bin64), each as {name, dll, dll32, shaders, gi}: dll - its own 64-bit
// game DLL (Bin64\<name>.dll as mods name it, or CryGame.dll), dll32 - only a 32-bit one (its code does not load in the
// 64-bit game), shaders - it brings shaders, gi - among them the files CryMT's GI patches (Game\zzCryMT.pak), so with
// this mod the GI would run on the mod's versions: the page starts it with -crymt-gi=0 then.
std::wstring ModsJson()
{
    static const std::vector<std::string> giFiles = {
        "shaders/hwscripts/cryfx/fraglib.cfi",
        "shaders/hwscripts/cryfx/terrain.cfx",
        "shaders/hwscripts/cryfx/shadowmaskgen.cfx",
        "shaders/hwscripts/cryfx/commonzpass.cfi",
        "shaders/hwscripts/cryfx/particles.cfi",
        "shaders/hwscripts/cryfx/metal.cfx",
        "shaders/hwscripts/cryfx/vegetation.cfx",
        "shaders/hwscripts/cryfx/water.cfx",
        "shaders/hwscripts/cryfx/watervols.cfx",
        "shaders/hwscripts/cryfx/modificatorvt.cfi",
        "shaders/hwscripts/cryfx/commonmotionblurpass.cfi",
        "shaders/hwscripts/cryfx/postprocess.cfx",
        "shaders/hwscripts/cryfx/humanskin.cfx",
        "shaders/hwscripts/cryfx/eye.cfx",
        "shaders/hwscripts/cryfx/watersurface.cfx",
        "shaders/hwscripts/cryfx/shadelib.cfi",
        "shaders/hwscripts/cryfx/illum.cfx",
        "shaders/hwscripts/cryfx/cloth.cfx",
        "shaders/hwscripts/cryfx/wetlayer.cfx",
        "shaders/hwscripts/cryfx/commonrainpass.cfi",
        "shaders/hwscripts/cryfx/ambientocclusion.cfx",
        "shaders/hwscripts/cryfx/fogvolume.cfx",
        "shaders/hwscripts/cryfx/watervolume.cfx",
        "shaders/hwscripts/cryfx/commoncausticspass.cfi",
    };
    const PakIndex stock = PakReadIndex(g_game + L"Game\\Shaders.pak");
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW f;
    const HANDLE h = FindFirstFileW((g_game + L"Mods\\*").c_str(), &f);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
            if ((f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcscmp(f.cFileName, L".") && wcscmp(f.cFileName, L".."))
                names.push_back(f.cFileName);
        while (FindNextFileW(h, &f));
        FindClose(h);
    }
    std::sort(names.begin(), names.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    std::wstring json = L"[";
    for (const std::wstring& name : names)
    {
        const std::wstring dir = g_game + L"Mods\\" + name + L"\\";
        if (!Exists(dir + L"Game") && !Exists(dir + L"Bin64"))
            continue;
        bool shaders = Exists(dir + L"Game\\Shaders"), gi = false;
        for (const std::string& file : giFiles)
        {
            const std::wstring path = dir + L"Game\\" + Backslashes(Utf16(file));
            if (!Exists(path))
                continue;
            const auto it = stock.find(file);
            uint32_t crc = 0, sz = 0;
            if (it == stock.end() || !Crc32File(path, crc, sz) || it->second.first != crc || it->second.second != sz)
            {
                gi = true;
                break;
            }
        }
        const HANDLE p = FindFirstFileW((dir + L"Game\\*.pak").c_str(), &f);
        if (p != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (_wcsicmp(f.cFileName, L"zzCryMT_sdk.pak") == 0)
                    continue;
                gi = PakHasAny(dir + L"Game\\" + f.cFileName, giFiles, stock, shaders) || gi;
            }
            while (FindNextFileW(p, &f));
            FindClose(p);
        }
        const std::wstring manifest = dir + L"crymt_mod.ini";
        const bool sdk = Exists(manifest) && GetPrivateProfileIntW(L"CryMTMod", L"ShaderAPI", 0, manifest.c_str()) >= 1;
        std::wstring off;
        if (Exists(manifest))
        {
            static const wchar_t* const kSubsystems[] = {L"GI", L"ContactShadows", L"WaterFluid", L"TruePBR", L"SkinPBR", L"VolumetricFog", L"MatSSR", L"ToneMap"};
            for (const wchar_t* key : kSubsystems)
                if (GetPrivateProfileIntW(L"CryMTMod", key, 1, manifest.c_str()) == 0)
                    off += (off.empty() ? L"" : L",") + Json(key);
        }
        const bool dll = Exists(dir + L"Bin64\\" + name + L".dll") || Exists(dir + L"Bin64\\CryGame.dll");
        const bool dll32 = Exists(dir + L"Bin32\\" + name + L".dll") || Exists(dir + L"Bin32\\CryGame.dll");
        const bool conflict = gi;
        json += std::wstring(json.size() > 1 ? L"," : L"") + L"{\"name\":" + Json(name) + L",\"dll\":" + Bool(dll) + L",\"dll32\":" +
                Bool(!dll && dll32) + L",\"shaders\":" + Bool(shaders || conflict) + L",\"sdk\":" + Bool(sdk) +
                L",\"shaderConflict\":" + Bool(conflict) + L",\"gi\":" + Bool(conflict && !sdk) + L",\"off\":[" + off + L"]}";
    }
    return json + L"]";
}

// The graphics card for the page: the NVIDIA RTX one if there is one (DLSS, so DLAA, needs Turing or newer, and all of
// those are named RTX), else the one with the most video memory.
std::wstring GpuJson()
{
    static std::wstring name;
    static bool rtx, done;
    if (!done)
    {
        done = true;
        using Create = HRESULT(WINAPI*)(REFIID, void**);
        const HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
        const auto create = dxgi ? reinterpret_cast<Create>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
        IDXGIFactory1* factory = nullptr;
        if (create && SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
        {
            SIZE_T best = 0;
            IDXGIAdapter1* a = nullptr;
            for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++)
            {
                DXGI_ADAPTER_DESC1 d;
                if (SUCCEEDED(a->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
                {
                    const bool isRtx = d.VendorId == 0x10DE && wcsstr(d.Description, L"RTX");
                    if ((isRtx && !rtx) || (isRtx == rtx && d.DedicatedVideoMemory > best))
                    {
                        name = d.Description;
                        best = d.DedicatedVideoMemory;
                    }
                    rtx = rtx || isRtx;
                }
                a->Release();
            }
            factory->Release();
        }
    }
    return L"\"gpu\":" + Json(name) + L",\"dlss\":" + Bool(rtx);
}

// Windows compatibility mode on Bin64\Crysis.exe (Properties > Compatibility, or GOG's installer, which writes
// "DISABLETHEMES DISABLEDWM HIGHDPIAWARE VISTASP2" machine-wide): an older-Windows layer brings AcLayers' heap shim, which
// cost CryMT's D3D12 thread ~5 ms a frame on a heavy level (miami, 2026-11-27: -8 % frame time without it). The page offers
// to drop just those layers; the others (DPI, admin, themes) stay. Value names are paths as Windows saw them: case differs.
const wchar_t* const kLayersKey = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers";
bool IsOsLayer(const std::wstring& t)
{
    static const wchar_t* const os[] = {L"WIN95", L"WIN98", L"NT4SP5", L"WIN2000", L"WINXP", L"WINXPSP2", L"WINXPSP3", L"WINSRV03SP1",
                                        L"WINSRV08SP1", L"VISTARTM", L"VISTASP1", L"VISTASP2", L"WIN7RTM", L"WIN8RTM", L"WIN81RTM"};
    for (const wchar_t* o : os)
        if (_wcsicmp(t.c_str(), o) == 0)
            return true;
    return false;
}
// The Layers value of exe in root (HKCU or HKLM, the 64-bit view): its stored name and data; false when there is none.
bool FindLayers(HKEY root, const std::wstring& exe, std::wstring& name, std::wstring& data)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, kLayersKey, 0, KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS)
        return false;
    bool found = false;
    for (DWORD i = 0; !found; i++)
    {
        wchar_t vn[1024], vd[1024];
        DWORD vnLen = 1024, vdSize = sizeof(vd) - sizeof(wchar_t), type = 0;
        const LONG r = RegEnumValueW(key, i, vn, &vnLen, nullptr, &type, reinterpret_cast<BYTE*>(vd), &vdSize);
        if (r == ERROR_NO_MORE_ITEMS)
            break;
        if (r != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || _wcsicmp(vn, exe.c_str()) != 0)
            continue;
        vd[vdSize / sizeof(wchar_t)] = 0;
        name = vn;
        data = vd;
        found = true;
    }
    RegCloseKey(key);
    return found;
}
// The older-Windows layers of a Layers value ("~ VISTASP2 HIGHDPIAWARE" -> "VISTASP2"), or the value without them
// ("~ HIGHDPIAWARE"; empty when only "~" or nothing is left).
std::wstring SplitLayers(const std::wstring& data, bool osOnes)
{
    std::wstring out, rest;
    for (size_t at = 0; at < data.size();)
    {
        const size_t end = std::min(data.find(L' ', at), data.size());
        const std::wstring t = data.substr(at, end - at);
        at = end + 1;
        if (t.empty())
            continue;
        std::wstring& to = IsOsLayer(t) == osOnes ? out : rest;
        to += (to.empty() ? L"" : L" ") + t;
    }
    return osOnes || out != L"~" ? out : L"";
}
std::wstring CompatJson()
{
    const std::wstring exe = g_game + L"Bin64\\Crysis.exe";
    std::wstring name, data, layers;
    bool user = false, machine = false;
    if (FindLayers(HKEY_CURRENT_USER, exe, name, data) && !SplitLayers(data, true).empty())
    {
        user = true;
        layers = SplitLayers(data, true);
    }
    if (FindLayers(HKEY_LOCAL_MACHINE, exe, name, data) && !SplitLayers(data, true).empty())
    {
        machine = true;
        if (layers.find(SplitLayers(data, true)) == std::wstring::npos)
            layers += (layers.empty() ? L"" : L" ") + SplitLayers(data, true);
    }
    if (!user && !machine)
        return L"null";
    return L"{\"layers\":" + Json(layers) + L",\"user\":" + Bool(user) + L",\"machine\":" + Bool(machine) + L"}";
}
// Drops the older-Windows layers of Bin64\Crysis.exe: the user's own value directly, the machine-wide one through reg.exe
// run as administrator (Windows asks). On a thread: the window keeps drawing while the UAC prompt is up.
void FixCompat()
{
    std::thread([] {
        const std::wstring exe = g_game + L"Bin64\\Crysis.exe";
        std::wstring name, data, error;
        if (FindLayers(HKEY_CURRENT_USER, exe, name, data) && !SplitLayers(data, true).empty())
        {
            HKEY key = nullptr;
            LONG r = RegOpenKeyExW(HKEY_CURRENT_USER, kLayersKey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key);
            if (r == ERROR_SUCCESS)
            {
                const std::wstring rest = SplitLayers(data, false);
                r = rest.empty() ? RegDeleteValueW(key, name.c_str())
                                 : RegSetValueExW(key, name.c_str(), 0, REG_SZ, reinterpret_cast<const BYTE*>(rest.c_str()),
                                                  static_cast<DWORD>((rest.size() + 1) * sizeof(wchar_t)));
                RegCloseKey(key);
            }
            if (r != ERROR_SUCCESS)
                error = T(L"HKCU: ошибка ", L"HKCU: error ") + std::to_wstring(r);
        }
        if (FindLayers(HKEY_LOCAL_MACHINE, exe, name, data) && !SplitLayers(data, true).empty())
        {
            const std::wstring rest = SplitLayers(data, false);
            const std::wstring key = L"\"HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers\"";
            const std::wstring args = rest.empty() ? L"delete " + key + L" /v \"" + name + L"\" /f /reg:64"
                                                   : L"add " + key + L" /v \"" + name + L"\" /t REG_SZ /d \"" + rest + L"\" /f /reg:64";
            SHELLEXECUTEINFOW sei{sizeof(sei)};
            sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
            sei.lpVerb = L"runas";
            sei.lpFile = L"reg.exe";
            sei.lpParameters = args.c_str();
            sei.nShow = SW_HIDE;
            if (!ShellExecuteExW(&sei) || !sei.hProcess)
                error += (error.empty() ? L"" : L"; ") +
                         (GetLastError() == ERROR_CANCELLED ? T(L"права администратора не даны", L"administrator rights were not given")
                                                            : T(L"reg.exe не запустился: ", L"reg.exe did not start: ") + std::to_wstring(GetLastError()));
            else
            {
                WaitForSingleObject(sei.hProcess, 30000);
                DWORD code = 1;
                GetExitCodeProcess(sei.hProcess, &code);
                CloseHandle(sei.hProcess);
                if (code != 0)
                    error += std::wstring(error.empty() ? L"" : L"; ") + T(L"reg.exe вернул ", L"reg.exe returned ") + std::to_wstring(code);
            }
        }
        if (error.empty() && CompatJson() != L"null")
            error = T(L"флаги остались", L"the flags are still there");
        SendLater(L"{\"type\":\"compat\",\"ok\":" + std::wstring(Bool(error.empty())) + L",\"error\":" + Json(error) + L"}");
    }).detach();
}

std::wstring Status()
{
    std::wstring build = L"?", launcher = T(L"Crysis.exe без c1-launcher (не проверялся)", L"Crysis.exe without c1-launcher (untested)");
    bool buildOk = false, launcherOk = false, launcherWarn = false;
    DWORD dummy = 0;
    const std::wstring sys = g_game + L"Bin64\\CrySystem.dll";
    if (const DWORD size = GetFileVersionInfoSizeW(sys.c_str(), &dummy))
    {
        std::vector<BYTE> info(size);
        VS_FIXEDFILEINFO* fixed = nullptr;
        UINT len = 0;
        if (GetFileVersionInfoW(sys.c_str(), 0, size, info.data()) && VerQueryValueW(info.data(), L"\\", reinterpret_cast<void**>(&fixed), &len) && fixed)
        {
            build = std::to_wstring(LOWORD(fixed->dwFileVersionLS)); // 6156 = patch 1.2.1 (the files say 1.1.1.6156)
            buildOk = LOWORD(fixed->dwFileVersionLS) == (GameIsWars() ? 6729 : 6156); // Wars: 1.5 (6729)
        }
    }
    const std::wstring exe = g_game + L"Bin64\\Crysis.exe";
    if (const DWORD size = GetFileVersionInfoSizeW(exe.c_str(), &dummy))
    {
        std::vector<BYTE> info(size);
        wchar_t* product = nullptr;
        wchar_t* version = nullptr;
        UINT len = 0;
        WORD* lang = nullptr;
        if (GetFileVersionInfoW(exe.c_str(), 0, size, info.data()) &&
            VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&lang), &len) && len >= 4)
        {
            wchar_t key[64];
            swprintf(key, 64, L"\\StringFileInfo\\%04x%04x\\ProductName", lang[0], lang[1]);
            VerQueryValueW(info.data(), key, reinterpret_cast<void**>(&product), &len);
            swprintf(key, 64, L"\\StringFileInfo\\%04x%04x\\FileVersion", lang[0], lang[1]);
            VerQueryValueW(info.data(), key, reinterpret_cast<void**>(&version), &len);
        }
        if (product && wcsstr(product, L"C1-Launcher"))
        {
            // v8 brings the 64-bit memory fix itself; with an older one (GOG's v7) CryMT adds its own (MemoryFix.cpp).
            launcher = std::wstring(L"c1-launcher ") + (version ? version : L"");
            launcherOk = true;
            launcherWarn = !(version && (wcsstr(version, L"v8") || wcsstr(version, L"v9")));
            if (launcherWarn)
                launcher += T(L" + исправление памяти CryMT (меньше проверено, лучше v8)", L" + CryMT's memory fix (less tested, v8 recommended)");
        }
    }
    const std::string off = ReadAll(g_dir + L"logs\\mt\\crymt_off.txt");
    std::string version, date;
    InstalledInfo(version, date);
    const bool editor = Exists(g_game + L"Bin64\\Editor.exe");
    return std::wstring(L"{\"wars\":") + Bool(GameIsWars()) + L",\"warsDll\":" + Bool(Exists(g_dir + L"CryMT_Wars.dll")) + L",\"msaa\":" + Json(GameMsaa()) + L",\"mods\":" + ModsJson() + L"," + GpuJson() + L",\"editor\":" + Bool(editor) + L",\"max\":" + Bool(g_wnd && IsZoomed(g_wnd)) + L",\"installed\":" + Json(Utf16(version)) + L",\"installedDate\":" + Json(Utf16(date)) +
           L",\"game\":" + Json(g_game) + L",\"build\":" + Json(build) + L",\"buildOk\":" + Bool(buildOk) + L",\"launcher\":" + Json(launcher) +
           L",\"launcherOk\":" + Bool(launcherOk) + L",\"launcherWarn\":" + Bool(launcherWarn) + L",\"proxy\":" + Bool(Exists(g_game + L"Bin64\\dbghelp.dll")) + L",\"lastOff\":" + Json(Utf16(off)) + L",\"compat\":" + CompatJson() + L"}";
}

void SendState(const wchar_t* reason)
{
    const std::wstring ini = IniPath();
    const bool exists = Exists(ini);
    g_iniTime = WriteTime(ini);
    Send(L"{\"type\":\"state\",\"ini\":" + Json(Utf16(ReadAll(ini))) + L",\"exists\":" + Bool(exists) + L",\"reason\":" + Json(reason) +
         L",\"status\":" + Status() + L"}");
}

void Save(const std::wstring& text)
{
    const std::wstring ini = IniPath();
    // Edited by hand (or by another tool) since the page read it: the page reads it again instead of overwriting.
    if (Exists(ini) && !SameTime(WriteTime(ini), g_iniTime))
    {
        SendState(L"external");
        return;
    }
    const std::string data = Utf8(text);
    if (data == ReadAll(ini))
        return;
    if (!g_backedUp && Exists(ini)) // the file as it was before this launcher session first changed it
        g_backedUp = CopyFileW(ini.c_str(), (g_dir + L"cache\\CryMT.ini.bak").c_str(), FALSE) || true;
    if (!WriteAll(ini, data))
    {
        Send(L"{\"type\":\"error\",\"error\":" + Json(T(L"не удалось записать ", L"could not write ") + ini) + L"}");
        return;
    }
    g_iniTime = WriteTime(ini);
    Send(L"{\"type\":\"saved\",\"ini\":" + Json(text) + L"}");
}

DWORD RunWait(std::wstring cmd)
{
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, g_dir.c_str(), &si, &pi))
        return GetLastError() | 0x80000000u;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

bool SamePakBytes(const std::wstring& a, const std::wstring& b)
{
    WIN32_FILE_ATTRIBUTE_DATA fa{}, fb{};
    if (!GetFileAttributesExW(a.c_str(), GetFileExInfoStandard, &fa) || !GetFileAttributesExW(b.c_str(), GetFileExInfoStandard, &fb) ||
        fa.nFileSizeLow != fb.nFileSizeLow || fa.nFileSizeHigh != fb.nFileSizeHigh || fa.nFileSizeHigh)
        return false;
    return ReadAll(a) == ReadAll(b);
}

// pakMode: 0 = stock shaders (keep CryMT\paks\* cache intact), 1 = full GI pak, 2 = small AA pak (DLAA/FSR/TAA/SMAA T2x).
std::wstring EnsureShadersForMode(int pakMode, bool ru)
{
    if (pakMode == 0)
    {
        CryMTRemoveGiShaders(g_dir, g_game, false);
        return {};
    }
    const std::wstring paksDir = g_dir + L"paks\\";
    const std::wstring fullPak = paksDir + L"zzCryMT.pak";
    const std::wstring dlaaPak = paksDir + L"zzCryMT_dlaa.pak";
    const std::wstring livePak = g_game + L"Game\\zzCryMT.pak";
    if (pakMode == 2)
    {
        if (!CrymtCheckStoredZipPak(dlaaPak, "dlaa").ok)
        {
            const std::wstring err = CryMTInstallGiShaders(g_dir, g_game, ru);
            if (!err.empty())
                return err;
        }
        const std::wstring& src = Exists(dlaaPak) ? dlaaPak : fullPak;
        if (Exists(src) && (!Exists(livePak) || !SamePakBytes(livePak, src)))
        {
            if (!CopyFileW(src.c_str(), livePak.c_str(), FALSE))
                return T(L"не удалось скопировать ", L"could not copy ") + livePak;
        }
        return {};
    }
    return CryMTInstallGiShaders(g_dir, g_game, ru);
}

void RebuildPaksAfterUpdate(bool launcherChanged)
{
    const std::wstring livePak = g_game + L"Game\\zzCryMT.pak";
    const std::wstring paksDir = g_dir + L"paks\\";
    const std::wstring fullPak = paksDir + L"zzCryMT.pak";
    const std::wstring dlaaPak = paksDir + L"zzCryMT_dlaa.pak";
    const std::wstring sdkPak = paksDir + L"zzCryMT_sdk.pak";
    const bool hadLive = Exists(livePak);
    const bool hadDlaaLive = hadLive && strcmp(CrymtCheckStoredZipPak(livePak, "dlaa").foundKind, "dlaa") == 0;
    const bool hadAny = hadLive || Exists(fullPak) || Exists(dlaaPak) || Exists(sdkPak);
    if (!hadAny)
        return;
    DeleteFileW(livePak.c_str());
    DeleteFileW(fullPak.c_str());
    DeleteFileW(dlaaPak.c_str());
    DeleteFileW(sdkPak.c_str());
    if (launcherChanged)
        RunWait(L"\"" + g_dir + L"CryMTLauncher.exe\" --gi-install");
    else
        CryMTInstallGiShaders(g_dir, g_game, !g_en);
    if (!hadLive)
        DeleteFileW(livePak.c_str());
    else if (hadDlaaLive && Exists(dlaaPak))
        CopyFileW(dlaaPak.c_str(), livePak.c_str(), FALSE);
}

// Shaders (in-process GI/AA pak install or live removal preserving cache; unchanged pak is not rewritten), then the game.
void Play(int pakMode, const std::wstring& args, const std::wstring& after)
{
    const bool ru = !g_en;
    std::thread([pakMode, ru, args, after] {
        std::wstring error = EnsureShadersForMode(pakMode, ru);
        if (error.empty())
        {
            const std::wstring bin = g_game + L"Bin64";
            const auto r = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", (bin + L"\\Crysis.exe").c_str(), args.c_str(), bin.c_str(), SW_SHOWNORMAL));
            if (r <= 32)
                error = T(L"Bin64\\Crysis.exe не запустился (", L"Bin64\\Crysis.exe did not start (") + std::to_wstring(r) + L")";
        }
        SendLater(L"{\"type\":\"played\",\"ok\":" + std::wstring(Bool(error.empty())) + L",\"error\":" + Json(error) + L",\"after\":" +
                  Json(error.empty() ? after : L"stay") + L"}");
    }).detach();
}

// This process's environment plus one variable, as a block for CreateProcess (CREATE_UNICODE_ENVIRONMENT): the marker
// reaches only that child. After a contributor's patch (support editor.patch, 2026-11-08).
std::vector<wchar_t> ChildEnvironment(const std::wstring& name, const std::wstring& value)
{
    std::vector<std::wstring> entries;
    if (LPWCH current = GetEnvironmentStringsW())
    {
        for (const wchar_t* p = current; *p; p += wcslen(p) + 1)
        {
            const std::wstring entry = p;
            const size_t eq = entry.find(L'=', 1); // entries like "=C:=C:\" start with '='
            if (eq == std::wstring::npos || _wcsicmp(entry.substr(0, eq).c_str(), name.c_str()) != 0)
                entries.push_back(entry);
        }
        FreeEnvironmentStringsW(current);
    }
    entries.push_back(name + L"=" + value);
    std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    std::vector<wchar_t> block;
    for (const std::wstring& e : entries)
    {
        block.insert(block.end(), e.begin(), e.end());
        block.push_back(0);
    }
    block.push_back(0);
    return block;
}

// LoadLibraryW(path) in a suspended child, before its own code runs.
bool LoadInto(HANDLE process, const std::wstring& path, std::wstring& error)
{
    const SIZE_T bytes = (path.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    SIZE_T written = 0;
    if (!remote || !WriteProcessMemory(process, remote, path.c_str(), bytes, &written) || written != bytes)
    {
        error = T(L"не удалось передать редактору путь к загрузчику CryMT (", L"could not pass the CryMT loader's path to the editor (") + std::to_wstring(GetLastError()) + L")";
        if (remote)
            VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }
    const auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, remote, 0, nullptr);
    DWORD loaded = 0;
    if (thread)
    {
        WaitForSingleObject(thread, 30000);
        GetExitCodeThread(thread, &loaded);
        CloseHandle(thread);
    }
    VirtualFreeEx(process, remote, 0, MEM_RELEASE);
    if (!loaded)
        error = T(L"редактор не загрузил Bin64\\dbghelp.dll (загрузчик CryMT)", L"the editor did not load Bin64\\dbghelp.dll (the CryMT loader)");
    return loaded != 0;
}

// The Sandbox Editor of the Mod SDK (Bin64\Editor.exe), through c1-launcher's EditorLauncher.exe when it is there (its
// memory fixes), with the chosen mod. With CryMT (the "Editor with CryMT" option and a CryMT mode): shaders as for the
// game, then the editor starts suspended with CRYMT_EDITOR=1 in its environment and gets Bin64\dbghelp.dll loaded
// before it runs (EditorLauncher does not load it from Bin64 itself); the loader then starts CryMT with the editor's
// settings (no pause on focus loss, no save hooks, no borderless window). Ordinary starts of the editor stay stock.
void Editor(int pakMode, bool crymt, const std::wstring& args, const std::wstring& after)
{
    const bool ru = !g_en;
    std::thread([pakMode, ru, crymt, args, after] {
        std::wstring error;
        const std::wstring bin = g_game + L"Bin64";
        const std::wstring exe = bin + (Exists(bin + L"\\EditorLauncher.exe") ? L"\\EditorLauncher.exe" : L"\\Editor.exe");
        if (!Exists(bin + L"\\Editor.exe"))
            error = T(L"нет Bin64\\Editor.exe (редактор ставится с Crysis Mod SDK)", L"no Bin64\\Editor.exe (the editor comes with the Crysis Mod SDK)");
        else if (crymt && !Exists(bin + L"\\dbghelp.dll"))
            error = T(L"нет Bin64\\dbghelp.dll (загрузчик CryMT)", L"no Bin64\\dbghelp.dll (the CryMT loader)");
        else
            error = EnsureShadersForMode(crymt ? pakMode : 0, ru);
        if (error.empty())
        {
            if (!crymt)
            {
                const auto r = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", exe.c_str(), args.c_str(), bin.c_str(), SW_SHOWNORMAL));
                if (r <= 32)
                    error = exe.substr(g_game.size()) + T(L" не запустился (", L" did not start (") + std::to_wstring(r) + L")";
            }
            else
            {
                std::wstring command = L"\"" + exe + L"\"" + (args.empty() ? L"" : L" " + args);
                std::vector<wchar_t> environment = ChildEnvironment(L"CRYMT_EDITOR", L"1");
                STARTUPINFOW si{sizeof(si)};
                PROCESS_INFORMATION pi{};
                if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT, environment.data(),
                                    bin.c_str(), &si, &pi))
                    error = exe.substr(g_game.size()) + T(L" не запустился (", L" did not start (") + std::to_wstring(GetLastError()) + L")";
                else
                {
                    if (!LoadInto(pi.hProcess, bin + L"\\dbghelp.dll", error) || ResumeThread(pi.hThread) == static_cast<DWORD>(-1))
                    {
                        if (error.empty())
                            error = exe.substr(g_game.size()) + T(L" не продолжил запуск (", L" did not resume (") + std::to_wstring(GetLastError()) + L")";
                        TerminateProcess(pi.hProcess, 1);
                    }
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                }
            }
        }
        SendLater(L"{\"type\":\"played\",\"ok\":" + std::wstring(Bool(error.empty())) + L",\"error\":" + Json(error) + L",\"after\":" +
                  Json(error.empty() ? after : L"stay") + L",\"editor\":true}");
    }).detach();
}

// ---------------------------------------------------------------------------------------------------------------------
// Updates. A release (GitHub, CryMT-Releases) carries CryMT-v<N>.zip, manifest.txt and manifest.sig:
//   CryMT <version>
//   date <yyyy-mm-dd>
//   file <path from the game folder, '/'> <size> <sha256>     replaced by an update
//   keep <path> <size> <sha256>                               installed only when missing (the player's own copy stays)
// manifest.sig = ECDSA P-256 over the manifest's SHA-256 (CryMTSign). The installed manifest is CryMT\version.txt.
// Before files are replaced the old ones go to CryMT\backup\<version>\ (files.txt lists them and the new ones), so one
// step back is possible. CryMT.ini is never in a package: the player's settings stay.
// ---------------------------------------------------------------------------------------------------------------------
struct ManifestFile
{
    bool keep = false;
    std::string path;
    uint64_t size = 0;
    std::string sha;
};
struct Manifest
{
    std::string version, date;
    std::vector<ManifestFile> files;
};

bool ParseManifest(const std::string& text, Manifest& m)
{
    size_t at = 0;
    bool first = true;
    while (at < text.size())
    {
        const size_t end = text.find('\n', at);
        std::string line = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
        at = end == std::string::npos ? text.size() : end + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty())
            continue;
        char a[64] = {}, b[512] = {}, c[512] = {};
        unsigned long long size = 0;
        if (first)
        {
            if (sscanf(line.c_str(), "%63s %63s", a, c) != 2 || strcmp(a, "CryMT") != 0)
                return false;
            m.version = c;
            first = false;
        }
        else if (sscanf(line.c_str(), "date %63s", a) == 1)
            m.date = a;
        else if (sscanf(line.c_str(), "%63s %511s %llu %511s", a, b, &size, c) == 4 && (!strcmp(a, "file") || !strcmp(a, "keep")))
        {
            const std::string path = b;
            if (path.find("..") != std::string::npos || path.find(':') != std::string::npos || path[0] == '/' || path[0] == '\\' || strlen(c) != 64)
                return false;
            m.files.push_back({!strcmp(a, "keep"), path, size, c});
        }
    }
    return !first && !m.files.empty();
}

std::wstring Backslashes(std::wstring w)
{
    for (wchar_t& c : w)
        if (c == L'/')
            c = L'\\';
    return w;
}

std::wstring GamePath(const std::string& path) { return Backslashes(g_game + Utf16(path)); }

std::string Sha256Hex(const std::string& data)
{
    unsigned char hash[32];
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        return {};
    const bool ok = BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), static_cast<ULONG>(data.size()), hash, 32) == 0;
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok)
        return {};
    std::string hex;
    char two[3];
    for (const unsigned char x : hash)
    {
        snprintf(two, 3, "%02x", x);
        hex += two;
    }
    return hex;
}

bool SignatureOk(const std::string& data, const std::string& sig)
{
    if (sig.size() != 64)
        return false;
    unsigned char hash[32];
    BCRYPT_ALG_HANDLE sha = nullptr, ecdsa = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    const bool ok = BCryptOpenAlgorithmProvider(&sha, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
                    BCryptHash(sha, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), static_cast<ULONG>(data.size()), hash, 32) == 0 &&
                    BCryptOpenAlgorithmProvider(&ecdsa, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) == 0 &&
                    BCryptImportKeyPair(ecdsa, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key, const_cast<PUCHAR>(kUpdateKey), sizeof(kUpdateKey), 0) == 0 &&
                    BCryptVerifySignature(key, nullptr, hash, 32, reinterpret_cast<PUCHAR>(const_cast<char*>(sig.data())), 64, 0) == 0;
    if (key)
        BCryptDestroyKey(key);
    if (ecdsa)
        BCryptCloseAlgorithmProvider(ecdsa, 0);
    if (sha)
        BCryptCloseAlgorithmProvider(sha, 0);
    return ok;
}

// HTTPS GET with WinHTTP (redirects followed: GitHub's asset links go to its file storage).
bool HttpGet(const std::wstring& url, std::string& body, DWORD& status, std::wstring& error,
             const std::function<void(uint64_t, uint64_t)>& progress = {})
{
    status = 0;
    body.clear();
    wchar_t host[256] = {}, path[4096] = {}, extra[4096] = {};
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 4096;
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 4096;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS)
    {
        error = T(L"не https-адрес", L"not an https address");
        return false;
    }
    const HINTERNET session = WinHttpOpen(L"CryMT-Launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session)
    {
        error = T(L"WinHTTP не запустился", L"WinHTTP did not start");
        return false;
    }
    WinHttpSetTimeouts(session, 15000, 15000, 30000, 60000);
    const HINTERNET connect = WinHttpConnect(session, host, uc.nPort, 0);
    const HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", (std::wstring(path) + extra).c_str(), nullptr, WINHTTP_NO_REFERER,
                                                           WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                      : nullptr;
    bool ok = request && WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(request, nullptr);
    if (ok)
    {
        DWORD size = sizeof(status);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
        uint64_t total = 0;
        wchar_t length[32] = {};
        size = sizeof(length);
        if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, length, &size, WINHTTP_NO_HEADER_INDEX))
            total = _wcstoui64(length, nullptr, 10);
        uint64_t lastReport = 0;
        for (;;)
        {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(request, &avail))
            {
                ok = false;
                break;
            }
            if (!avail)
                break;
            const size_t at = body.size();
            body.resize(at + avail);
            DWORD got = 0;
            if (!WinHttpReadData(request, &body[at], avail, &got))
            {
                ok = false;
                break;
            }
            body.resize(at + got);
            if (progress && body.size() - lastReport >= (1u << 20))
            {
                lastReport = body.size();
                progress(body.size(), total);
            }
        }
        if (progress)
            progress(body.size(), total);
    }
    if (!ok)
        error = T(L"сеть: ошибка ", L"network error ") + std::to_wstring(GetLastError());
    else if (status != 200)
    {
        error = T(L"сервер ответил ", L"the server answered ") + std::to_wstring(status);
        ok = false;
    }
    if (request)
        WinHttpCloseHandle(request);
    if (connect)
        WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}

// Crysis.exe running from this game folder (its files cannot be replaced then).
bool GameRunning()
{
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool running = false;
    for (BOOL more = Process32FirstW(snap, &pe); more && !running; more = Process32NextW(snap, &pe))
    {
        if (_wcsicmp(pe.szExeFile, L"Crysis.exe") != 0)
            continue;
        if (const HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID))
        {
            wchar_t image[MAX_PATH];
            DWORD n = MAX_PATH;
            if (QueryFullProcessImageNameW(p, 0, image, &n) && _wcsnicmp(image, g_game.c_str(), g_game.size()) == 0)
                running = true;
            CloseHandle(p);
        }
    }
    CloseHandle(snap);
    return running;
}

bool MakeDirFor(const std::wstring& file)
{
    const std::wstring dir = file.substr(0, file.find_last_of(L'\\'));
    const int r = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return r == ERROR_SUCCESS || r == ERROR_ALREADY_EXISTS || r == ERROR_FILE_EXISTS;
}

// A file in use (this launcher, its WebView2Loader.dll) is renamed to .old first; the next start deletes it.
bool PutFile(const std::wstring& from, const std::wstring& to)
{
    if (!MakeDirFor(to))
        return false;
    if (CopyFileW(from.c_str(), to.c_str(), FALSE))
        return true;
    const std::wstring old = to + L".old";
    DeleteFileW(old.c_str());
    return MoveFileExW(to.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING) && CopyFileW(from.c_str(), to.c_str(), FALSE);
}

// The launcher's own files: the running window and page stay the old ones until it starts again.
bool LauncherFile(const std::string& path)
{
    return _stricmp(path.c_str(), "CryMT/CryMTLauncher.exe") == 0 || _stricmp(path.c_str(), "CryMT/WebView2Loader.dll") == 0 ||
           _strnicmp(path.c_str(), "CryMT/ui/", 9) == 0;
}

bool InstalledInfo(std::string& version, std::string& date)
{
    Manifest m;
    if (!ParseManifest(ReadAll(g_dir + L"version.txt"), m))
        return false;
    version = m.version;
    date = m.date;
    return true;
}

std::string InstalledVersion()
{
    Manifest m;
    return ParseManifest(ReadAll(g_dir + L"version.txt"), m) ? m.version : std::string();
}

void RemoveTree(const std::wstring& dir)
{
    WIN32_FIND_DATAW f;
    const HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &f);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L".."))
                continue;
            const std::wstring p = dir + L"\\" + f.cFileName;
            if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                RemoveTree(p);
            else
            {
                SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(p.c_str());
            }
        } while (FindNextFileW(h, &f));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

DWORD RunWait(std::wstring cmd);

// On one worker thread, in the order asked: a check pressed while the start-up check still runs waits for it instead
// of failing.
void StartWork(std::function<void()> work)
{
    std::lock_guard<std::mutex> guard(g_workLock);
    g_work.push_back(std::move(work));
    if (g_workerRuns)
        return;
    g_workerRuns = true;
    std::thread([] {
        for (;;)
        {
            std::function<void()> next;
            {
                std::lock_guard<std::mutex> guard(g_workLock);
                if (g_work.empty())
                {
                    g_workerRuns = false;
                    return;
                }
                next = std::move(g_work.front());
                g_work.pop_front();
            }
            next();
        }
    }).detach();
}

void FetchText(const std::wstring& id, const std::wstring& url)
{
    StartWork([id, url] {
        std::string body;
        DWORD status = 0;
        std::wstring error;
        const bool ok = HttpGet(url, body, status, error);
        SendLater(L"{\"type\":\"fetched\",\"id\":" + Json(id) + L",\"ok\":" + Bool(ok) + L",\"status\":" + std::to_wstring(status) +
                  L",\"error\":" + Json(error) + L",\"body\":" + Json(Utf16(body)) + L"}");
    });
}

void CheckManifest(const std::wstring& url, const std::wstring& sigUrl)
{
    StartWork([url, sigUrl] {
        std::string text, sig;
        DWORD status = 0;
        std::wstring error;
        Manifest m;
        bool ok = HttpGet(url, text, status, error) && HttpGet(sigUrl, sig, status, error);
        if (ok && !SignatureOk(text, sig))
        {
            ok = false;
            error = T(L"подпись обновления не совпала с ключом CryMT — не устанавливаю", L"the update's signature does not match the CryMT key — not installing");
        }
        else if (ok && !ParseManifest(text, m))
        {
            ok = false;
            error = T(L"список файлов обновления не читается", L"the update's file list cannot be read");
        }
        if (ok)
        {
            std::lock_guard<std::mutex> guard(g_manifestLock);
            g_manifest = text;
        }
        SendLater(L"{\"type\":\"manifest\",\"ok\":" + std::wstring(Bool(ok)) + L",\"error\":" + Json(error) + L",\"text\":" +
                  Json(ok ? Utf16(text) : L"") + L"}");
    });
}

void Progress(const wchar_t* stage, uint64_t done, uint64_t total)
{
    SendLater(L"{\"type\":\"progress\",\"stage\":" + Json(stage) + L",\"done\":" + std::to_wstring(done) + L",\"total\":" + std::to_wstring(total) + L"}");
}

void Install(const std::wstring& zipUrl)
{
    StartWork([zipUrl] {
        std::string text;
        {
            std::lock_guard<std::mutex> guard(g_manifestLock);
            text = g_manifest;
        }
        Manifest m;
        std::wstring error;
        bool restart = false;
        const auto done = [&](bool ok) {
            SendLater(L"{\"type\":\"installed\",\"ok\":" + std::wstring(Bool(ok)) + L",\"error\":" + Json(error) + L",\"restart\":" +
                      Bool(ok && restart) + L",\"version\":" + Json(Utf16(m.version)) + L"}");
        };
        if (!ParseManifest(text, m))
        {
            error = T(L"нет проверенного списка файлов", L"no checked file list");
            return done(false);
        }
        const std::wstring stage = g_dir + L"cache\\update\\" + Utf16(m.version);
        RemoveTree(stage);
        SHCreateDirectoryExW(nullptr, (stage + L"\\files").c_str(), nullptr);
        std::string zip;
        DWORD status = 0;
        if (!HttpGet(zipUrl, zip, status, error, [](uint64_t d, uint64_t t) { Progress(L"download", d, t); }))
            return done(false);
        if (!WriteAll(stage + L"\\package.zip", zip))
        {
            error = T(L"не удалось сохранить архив", L"could not save the archive");
            return done(false);
        }
        zip.clear();
        Progress(L"unpack", 0, 0);
        if (RunWait(L"tar.exe -xf \"" + stage + L"\\package.zip\" -C \"" + stage + L"\\files\"") != 0)
        {
            error = T(L"архив не распаковался (tar.exe)", L"the archive did not unpack (tar.exe)");
            return done(false);
        }
        // Every file of the package against the signed manifest before anything in the game folder changes.
        uint64_t checked = 0;
        for (const ManifestFile& f : m.files)
        {
            const std::string data = ReadAll(Backslashes(stage + L"\\files\\" + Utf16(f.path)));
            if (data.size() != f.size || Sha256Hex(data) != f.sha)
            {
                error = T(L"файл не совпал со списком: ", L"a file does not match the list: ") + Utf16(f.path);
                return done(false);
            }
            Progress(L"check", ++checked, m.files.size());
        }
        if (GameRunning())
        {
            error = T(L"игра запущена — закройте её и обновите снова", L"the game is running — close it and update again");
            return done(false);
        }
        // The files this update touches, as they are now, go to backup\<installed version>.
        const std::string before = InstalledVersion().empty() ? "before-" + m.version : InstalledVersion();
        const std::wstring backup = g_dir + L"backup\\" + Utf16(before);
        RemoveTree(backup);
        SHCreateDirectoryExW(nullptr, backup.c_str(), nullptr);
        std::string list;
        for (const ManifestFile& f : m.files)
        {
            const std::wstring target = GamePath(f.path);
            const bool exists = GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES;
            if (f.keep && exists)
                continue;
            if (exists)
            {
                const std::wstring copy = Backslashes(backup + L"\\" + Utf16(f.path));
                if (!MakeDirFor(copy) || !CopyFileW(target.c_str(), copy.c_str(), FALSE))
                {
                    error = T(L"не удалось сохранить копию ", L"could not back up ") + Utf16(f.path);
                    return done(false);
                }
                list += "old " + f.path + "\n";
            }
            else
                list += "new " + f.path + "\n";
        }
        if (GetFileAttributesW((g_dir + L"version.txt").c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            CopyFileW((g_dir + L"version.txt").c_str(), (backup + L"\\version.txt").c_str(), FALSE);
            list += "version\n";
        }
        WriteAll(backup + L"\\files.txt", list);
        uint64_t put = 0;
        for (const ManifestFile& f : m.files)
        {
            const std::wstring target = GamePath(f.path);
            if (f.keep && GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES)
                continue;
            if (Sha256Hex(ReadAll(target)) != f.sha)
            {
                if (!PutFile(Backslashes(stage + L"\\files\\" + Utf16(f.path)), target))
                {
                    error = T(L"не удалось заменить ", L"could not replace ") + Utf16(f.path) + T(L" (вернуть прежнее: «Откатить»)", L" (to go back: Roll back)");
                    return done(false);
                }
                restart = restart || LauncherFile(f.path);
            }
            Progress(L"install", ++put, m.files.size());
        }
        WriteAll(g_dir + L"version.txt", text);
        RemoveTree(stage);
        RebuildPaksAfterUpdate(restart);
        done(true);
    });
}

// One step back: the newest backup\<version> is put back (files that were new are removed).
void Rollback()
{
    StartWork([] {
        std::wstring error, name;
        bool restart = false;
        const auto done = [&](bool ok) {
            SendLater(L"{\"type\":\"rolledback\",\"ok\":" + std::wstring(Bool(ok)) + L",\"error\":" + Json(error) + L",\"restart\":" +
                      Bool(ok && restart) + L",\"version\":" + Json(name) + L"}");
        };
        WIN32_FIND_DATAW f;
        FILETIME newest{};
        const HANDLE h = FindFirstFileW((g_dir + L"backup\\*").c_str(), &f);
        if (h != INVALID_HANDLE_VALUE)
        {
            do
                if ((f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && f.cFileName[0] != L'.' && CompareFileTime(&f.ftLastWriteTime, &newest) > 0)
                {
                    newest = f.ftLastWriteTime;
                    name = f.cFileName;
                }
            while (FindNextFileW(h, &f));
            FindClose(h);
        }
        const std::wstring backup = g_dir + L"backup\\" + name;
        const std::string list = name.empty() ? std::string() : ReadAll(backup + L"\\files.txt");
        if (list.empty())
        {
            error = T(L"нет сохранённой версии для отката", L"no saved version to roll back to");
            return done(false);
        }
        if (GameRunning())
        {
            error = T(L"игра запущена — закройте её", L"the game is running — close it");
            return done(false);
        }
        bool hadVersion = false;
        for (size_t at = 0; at < list.size();)
        {
            const size_t end = list.find('\n', at);
            const std::string line = list.substr(at, end == std::string::npos ? std::string::npos : end - at);
            at = end == std::string::npos ? list.size() : end + 1;
            if (line == "version")
                hadVersion = true;
            else if (line.size() > 4)
            {
                const std::string path = line.substr(4);
                const std::wstring target = GamePath(path);
                if (line.compare(0, 4, "old ") == 0)
                {
                    if (!PutFile(Backslashes(backup + L"\\" + Utf16(path)), target))
                    {
                        error = T(L"не удалось вернуть ", L"could not restore ") + Utf16(path);
                        return done(false);
                    }
                }
                else if (!DeleteFileW(target.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
                    MoveFileExW(target.c_str(), (target + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
                restart = restart || LauncherFile(path);
            }
        }
        if (hadVersion)
            CopyFileW((backup + L"\\version.txt").c_str(), (g_dir + L"version.txt").c_str(), FALSE);
        else
            DeleteFileW((g_dir + L"version.txt").c_str());
        RemoveTree(backup);
        RebuildPaksAfterUpdate(restart);
        done(true);
    });
}

// The installed files against CryMT\version.txt.
void VerifyInstalled()
{
    StartWork([] {
        Manifest m;
        std::wstring bad;
        int checked = 0, wrong = 0;
        const bool ok = ParseManifest(ReadAll(g_dir + L"version.txt"), m);
        for (const ManifestFile& f : m.files)
        {
            if (f.keep)
                continue;
            checked++;
            const std::string data = ReadAll(GamePath(f.path));
            if (data.size() != f.size || Sha256Hex(data) != f.sha)
            {
                wrong++;
                if (wrong <= 8)
                    bad += (bad.empty() ? L"" : L",") + Json(Utf16(f.path));
            }
        }
        SendLater(L"{\"type\":\"verified\",\"ok\":" + std::wstring(Bool(ok)) + L",\"checked\":" + std::to_wstring(checked) + L",\"wrong\":" +
                  std::to_wstring(wrong) + L",\"bad\":[" + bad + L"]}");
    });
}

void Restart()
{
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring args = PathGetArgsW(GetCommandLineW());
    // A test's --page=#news?auto=update|rollback runs once, not again in the restarted window.
    const size_t autoAt = args.find(L"auto=");
    if (autoAt != std::wstring::npos)
        args.erase(autoAt, args.find_first_of(L" \"", autoAt) - autoAt);
    if (args.find(L"--restarted") == std::wstring::npos)
        args += L" --restarted";
    if (g_once)
    {
        CloseHandle(g_once);
        g_once = nullptr;
    }
    ShellExecuteW(nullptr, L"open", self, args.c_str(), g_dir.c_str(), SW_SHOWNORMAL);
    PostMessageW(g_wnd, WM_CLOSE, 0, 0);
}

void OnMessage(const std::wstring& m)
{
    const size_t nl = m.find(L'\n');
    const std::wstring cmd = m.substr(0, nl), rest = nl == std::wstring::npos ? L"" : m.substr(nl + 1);
    if (cmd == L"drag")
    {
        ReleaseCapture();
        SendMessageW(g_wnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
    }
    else if (cmd == L"min")
        ShowWindow(g_wnd, SW_MINIMIZE);
    else if (cmd == L"max")
        ShowWindow(g_wnd, IsZoomed(g_wnd) ? SW_RESTORE : SW_MAXIMIZE);
    else if (cmd == L"resize" && !IsZoomed(g_wnd))
    {
        // The page covers the window, so its edges are the page's: it asks for the system's sizing loop.
        static const std::pair<const wchar_t*, WPARAM> edges[] = {{L"n", HTTOP}, {L"s", HTBOTTOM}, {L"e", HTRIGHT}, {L"w", HTLEFT},
                                                                  {L"ne", HTTOPRIGHT}, {L"nw", HTTOPLEFT}, {L"se", HTBOTTOMRIGHT}, {L"sw", HTBOTTOMLEFT}};
        for (const auto& [name, hit] : edges)
            if (rest == name)
            {
                ReleaseCapture();
                SendMessageW(g_wnd, WM_NCLBUTTONDOWN, hit, 0);
            }
    }
    else if (cmd == L"close")
        PostMessageW(g_wnd, WM_CLOSE, 0, 0);
    else if (cmd == L"load")
        SendState(L"load");
    else if (cmd == L"save")
        Save(rest);
    else if (cmd == L"backup-ini")
    {
        const std::wstring ini = IniPath();
        const std::wstring bak = g_dir + L"cache\\CryMT.ini.before_v22.bak";
        CreateDirectoryW((g_dir + L"cache").c_str(), nullptr);
        if (Exists(ini) && !Exists(bak))
            CopyFileW(ini.c_str(), bak.c_str(), TRUE);
    }
    else if (cmd == L"play")
    {
        std::vector<std::wstring> part;
        for (size_t at = 0;;)
        {
            const size_t end = rest.find(L'\n', at);
            part.push_back(rest.substr(at, end == std::wstring::npos ? std::wstring::npos : end - at));
            if (end == std::wstring::npos)
                break;
            at = end + 1;
        }
        part.resize(3);
        const int pakMode = part[0] == L"1" ? 1 : part[0] == L"2" ? 2 : 0;
        Play(pakMode, part[1], part[2]);
    }
    else if (cmd == L"editor")
    {
        std::vector<std::wstring> part; // pakMode, crymt, arguments, after
        for (size_t at = 0;;)
        {
            const size_t nl2 = rest.find(L'\n', at);
            part.push_back(rest.substr(at, nl2 == std::wstring::npos ? std::wstring::npos : nl2 - at));
            if (nl2 == std::wstring::npos)
                break;
            at = nl2 + 1;
        }
        part.resize(4);
        const int pakMode = part[0] == L"1" ? 1 : part[0] == L"2" ? 2 : 0;
        Editor(pakMode, part[1] == L"1", part[2], part[3].empty() ? L"stay" : part[3]);
    }
    else if (cmd == L"fetch")
    {
        const size_t nl2 = rest.find(L'\n');
        if (nl2 != std::wstring::npos)
            FetchText(rest.substr(0, nl2), rest.substr(nl2 + 1));
    }
    else if (cmd == L"update-manifest")
    {
        const size_t nl2 = rest.find(L'\n');
        if (nl2 != std::wstring::npos)
            CheckManifest(rest.substr(0, nl2), rest.substr(nl2 + 1));
    }
    else if (cmd == L"update-install")
        Install(rest);
    else if (cmd == L"lang")
        g_en = rest == L"en";
    else if (cmd == L"rollback")
        Rollback();
    else if (cmd == L"verify")
        VerifyInstalled();
    else if (cmd == L"restart")
        Restart();
    else if (cmd == L"compat-fix")
        FixCompat();
    else if (cmd == L"open")
    {
        const std::wstring path = rest == L"game" ? g_game : rest == L"logs" ? g_dir + L"logs" : rest == L"mods" ? g_game + L"Mods" : g_dir;
        if (rest == L"mods")
            CreateDirectoryW(path.c_str(), nullptr);
        ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void CreateView()
{
    const HMODULE loader = LoadLibraryW((g_dir + L"WebView2Loader.dll").c_str());
    using Create = HRESULT(STDAPICALLTYPE*)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
    const auto create = loader ? reinterpret_cast<Create>(GetProcAddress(loader, "CreateCoreWebView2EnvironmentWithOptions")) : nullptr;
    const auto fail = [](const std::wstring& what) {
        MessageBoxW(g_wnd, (what + T(L"\n\nНужен Microsoft Edge WebView2 Runtime (есть в Windows 10 и 11 с обновлениями):\n", L"\n\nThe Microsoft Edge WebView2 Runtime is needed (part of updated Windows 10 and 11):\n")
                                   + L"https://developer.microsoft.com/microsoft-edge/webview2/").c_str(),
                    L"CryMT", MB_ICONERROR);
        PostMessageW(g_wnd, WM_CLOSE, 0, 0);
    };
    if (!create)
    {
        fail(T(L"Не найден WebView2Loader.dll рядом с лаунчером.", L"WebView2Loader.dll was not found next to the launcher."));
        return;
    }
    const std::wstring data = g_dir + L"cache\\launcher";
    const HRESULT hr = create(nullptr, data.c_str(), nullptr,
        new Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, HRESULT, ICoreWebView2Environment*>(
            IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, [fail](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(hr) || !env)
                {
                    fail(T(L"WebView2 не запустился (0x", L"WebView2 did not start (0x") + std::to_wstring(static_cast<unsigned long>(hr)) + L").");
                    return S_OK;
                }
                return env->CreateCoreWebView2Controller(g_wnd,
                    new Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, HRESULT, ICoreWebView2Controller*>(
                        IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, [](HRESULT hr, ICoreWebView2Controller* ctrl) -> HRESULT {
                            if (FAILED(hr) || !ctrl)
                                return S_OK;
                            g_ctrl = ctrl;
                            g_ctrl->AddRef();
                            g_ctrl->get_CoreWebView2(&g_view);
                            ICoreWebView2Controller2* ctrl2 = nullptr;
                            if (SUCCEEDED(g_ctrl->QueryInterface(IID_ICoreWebView2Controller2, reinterpret_cast<void**>(&ctrl2))))
                            {
                                ctrl2->put_DefaultBackgroundColor(COREWEBVIEW2_COLOR{255, GetRValue(kBack), GetGValue(kBack), GetBValue(kBack)});
                                ctrl2->Release();
                            }
                            RECT r;
                            GetClientRect(g_wnd, &r);
                            g_ctrl->put_Bounds(r);
                            ICoreWebView2Settings* s = nullptr;
                            if (SUCCEEDED(g_view->get_Settings(&s)))
                            {
                                s->put_AreDefaultContextMenusEnabled(g_dev);
                                s->put_AreDevToolsEnabled(g_dev);
                                s->put_IsStatusBarEnabled(FALSE);
                                s->put_IsZoomControlEnabled(FALSE);
                                ICoreWebView2Settings3* s3 = nullptr;
                                if (SUCCEEDED(s->QueryInterface(IID_ICoreWebView2Settings3, reinterpret_cast<void**>(&s3))))
                                {
                                    s3->put_AreBrowserAcceleratorKeysEnabled(g_dev);
                                    s3->Release();
                                }
                                s->Release();
                            }
                            EventRegistrationToken token;
                            g_view->add_WebMessageReceived(
                                new Handler<ICoreWebView2WebMessageReceivedEventHandler, ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs*>(
                                    IID_ICoreWebView2WebMessageReceivedEventHandler,
                                    [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        LPWSTR text = nullptr;
                                        if (SUCCEEDED(args->TryGetWebMessageAsString(&text)) && text)
                                        {
                                            OnMessage(text);
                                            CoTaskMemFree(text);
                                        }
                                        return S_OK;
                                    }),
                                &token);
                            // The page's folder as https://crymt.launcher/ (the page and its scripts load like a site).
                            ICoreWebView2_3* view3 = nullptr;
                            if (SUCCEEDED(g_view->QueryInterface(IID_ICoreWebView2_3, reinterpret_cast<void**>(&view3))))
                            {
                                view3->SetVirtualHostNameToFolderMapping(L"crymt.launcher", g_ui.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);
                                view3->Release();
                                g_view->Navigate((L"https://crymt.launcher/index.html" + g_page).c_str());
                            }
                            else
                                g_view->Navigate((L"file:///" + g_ui + L"index.html").c_str());
                            g_ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
                            return S_OK;
                        }));
            }));
    if (FAILED(hr))
        fail(T(L"WebView2 не запустился (0x", L"WebView2 did not start (0x") + std::to_wstring(static_cast<unsigned long>(hr)) + L").");
}

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_NCCALCSIZE: // no system frame: the client area is the whole window
        if (wp)
        {
            // Maximised, a sizable window reaches past the screen by its frame: the client is the work area then.
            if (IsZoomed(wnd))
            {
                MONITORINFO mi{sizeof(mi)};
                if (GetMonitorInfoW(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &mi))
                    reinterpret_cast<NCCALCSIZE_PARAMS*>(lp)->rgrc[0] = mi.rcWork;
            }
            return 0;
        }
        break;
    case WM_NCHITTEST:
        return HTCLIENT;
    case WM_GETMINMAXINFO: // the smallest size the page fits in (at this monitor's DPI)
    {
        const UINT dpi = GetDpiForWindow(wnd);
        reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = {MulDiv(kMinWidth, dpi, 96), MulDiv(kMinHeight, dpi, 96)};
        return 0;
    }
    case WM_DPICHANGED:
    {
        const RECT* r = reinterpret_cast<const RECT*>(lp);
        SetWindowPos(wnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SIZE:
        if (g_ctrl)
        {
            g_ctrl->put_IsVisible(wp != SIZE_MINIMIZED);
            RECT r;
            GetClientRect(wnd, &r);
            g_ctrl->put_Bounds(r);
        }
        if (wp != SIZE_MINIMIZED && g_view)
        {
            static int last = -1;
            const int max = wp == SIZE_MAXIMIZED;
            if (max != last)
                Send(L"{\"type\":\"window\",\"max\":" + std::wstring(Bool(max)) + L"}");
            last = max;
        }
        return 0;
    case WM_MOVE:
        if (g_ctrl)
            g_ctrl->NotifyParentWindowPositionChanged();
        return 0;
    case WM_ACTIVATE: // back from Notepad: CryMT.ini edited there is read again
        if (LOWORD(wp) != WA_INACTIVE && g_view && Exists(IniPath()) && !SameTime(WriteTime(IniPath()), g_iniTime))
            SendState(L"external");
        break;
    case WM_SETFOCUS:
        if (g_ctrl)
            g_ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return 0;
    case WM_HOSTJSON:
    {
        auto* json = reinterpret_cast<std::wstring*>(lp);
        Send(*json);
        // After a start: minimise or close, as the page asked.
        if (json->find(L"\"type\":\"played\",\"ok\":true") != std::wstring::npos)
        {
            if (json->find(L"\"after\":\"close\"") != std::wstring::npos)
                PostMessageW(wnd, WM_CLOSE, 0, 0);
            else if (json->find(L"\"after\":\"minimize\"") != std::wstring::npos)
                ShowWindow(wnd, SW_MINIMIZE);
        }
        delete json;
        return 0;
    }
    case WM_DESTROY:
    {
        // The size and the maximised state for the next start: cache\window.txt, "<width> <height> <maximised>" at 96 DPI.
        WINDOWPLACEMENT wp2{sizeof(wp2)};
        if (GetWindowPlacement(wnd, &wp2))
        {
            const UINT dpi = GetDpiForWindow(wnd);
            const RECT& r = wp2.rcNormalPosition;
            WriteAll(g_dir + L"cache\\window.txt", std::to_string(MulDiv(r.right - r.left, 96, dpi)) + " " + std::to_string(MulDiv(r.bottom - r.top, 96, dpi)) +
                                                    (wp2.showCmd == SW_SHOWMAXIMIZED ? " 1" : " 0"));
        }
    }
        if (g_ctrl)
        {
            g_ctrl->Close();
            g_ctrl->Release();
            g_ctrl = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

std::wstring Arg(const wchar_t* cmd, const wchar_t* name)
{
    const wchar_t* at = wcsstr(cmd, name);
    if (!at)
        return {};
    at += wcslen(name);
    const bool quoted = *at == L'"';
    if (quoted)
        at++;
    const wchar_t* end = quoted ? wcschr(at, L'"') : wcschr(at, L' ');
    return end ? std::wstring(at, end) : std::wstring(at);
}
std::wstring FolderPath(std::wstring path)
{
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/')
        path += L'\\';
    return path;
}
// Retires legacy CryMTSettings.exe left from earlier releases after an update: saves a copy into the newest rollback
// backup so "Roll back" to v21 or older still restores it, then removes it from CryMT\.
void RetireOldSettingsExe()
{
    const std::wstring oldExe = g_dir + L"CryMTSettings.exe";
    if (!Exists(oldExe))
        return;
    WIN32_FIND_DATAW f;
    FILETIME newest{};
    std::wstring best;
    const HANDLE h = FindFirstFileW((g_dir + L"backup\\*").c_str(), &f);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
            if ((f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && f.cFileName[0] != L'.' && CompareFileTime(&f.ftLastWriteTime, &newest) > 0 &&
                Exists(g_dir + L"backup\\" + f.cFileName + L"\\files.txt"))
            {
                newest = f.ftLastWriteTime;
                best = f.cFileName;
            }
        while (FindNextFileW(h, &f));
        FindClose(h);
    }
    if (!best.empty())
    {
        const std::wstring backup = g_dir + L"backup\\" + best;
        const std::wstring listPath = backup + L"\\files.txt";
        std::string list = ReadAll(listPath);
        if (list.find("CryMT/CryMTSettings.exe") == std::string::npos)
        {
            const std::wstring copy = backup + L"\\CryMT\\CryMTSettings.exe";
            if (MakeDirFor(copy) && CopyFileW(oldExe.c_str(), copy.c_str(), FALSE))
            {
                if (!list.empty() && list.back() != '\n')
                    list += '\n';
                list += "old CryMT/CryMTSettings.exe\n";
                WriteAll(listPath, list);
            }
        }
    }
    DeleteFileW(oldExe.c_str());
}
} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmd, int show)
{
    if (cmd && (wcsstr(cmd, L"--gi-install") || wcsstr(cmd, L"--gi-remove")))
    {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::wstring dir = self;
        dir.resize(dir.find_last_of(L'\\') + 1);
        std::wstring game = Arg(cmd, L"--game=");
        if (game.empty())
        {
            game = dir.substr(0, dir.size() - 1);
            game.resize(game.find_last_of(L'\\') + 1);
        }
        game = FolderPath(game);
        if (wcsstr(cmd, L"--gi-install"))
        {
            wchar_t langVal[16] = {};
            GetPrivateProfileStringW(L"Launcher", L"Lang", L"", langVal, 16, (dir + L"CryMT.ini").c_str());
            const bool ru = _wcsicmp(langVal, L"ru") == 0 ? true : _wcsicmp(langVal, L"en") == 0 ? false
                                                                                                 : PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN;
            return CryMTInstallGiShaders(dir, game, ru).empty() ? 0 : 1;
        }
        CryMTRemoveGiShaders(dir, game, true);
        return 0;
    }
    // One launcher at a time: a second start brings the first one forward.
    g_once = CreateMutexW(nullptr, TRUE, L"CryMTLauncherOnce");
    if (GetLastError() == ERROR_ALREADY_EXISTS && !wcsstr(cmd, L"--restarted"))
    {
        if (const HWND other = FindWindowW(kClass, nullptr))
        {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    g_dir = self;
    g_dir.resize(g_dir.find_last_of(L'\\') + 1);
    g_game = Arg(cmd, L"--game=");
    if (g_game.empty())
    {
        g_game = g_dir.substr(0, g_dir.size() - 1);
        g_game.resize(g_game.find_last_of(L'\\') + 1);
    }
    g_game = FolderPath(g_game);
    g_ui = Arg(cmd, L"--ui=");
    g_ui = FolderPath(g_ui.empty() ? g_dir + L"ui" : g_ui);
    g_dev = wcsstr(cmd, L"--dev") != nullptr;
    g_page = Arg(cmd, L"--page=");
    CreateDirectoryW((g_dir + L"cache").c_str(), nullptr);
    // Left by a self-update (the running launcher and its loader were renamed to .old); the old process may still be
    // ending, so a few tries.
    for (int i = 0; i < 30; i++)
    {
        const bool a = DeleteFileW((g_dir + L"CryMTLauncher.exe.old").c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
        const bool b = DeleteFileW((g_dir + L"WebView2Loader.dll.old").c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
        if (a && b)
            break;
        Sleep(100);
    }
    RetireOldSettingsExe();

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(kBack);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);

    // Centred on the monitor under the cursor, at its DPI.
    POINT cursor;
    GetCursorPos(&cursor);
    const HMONITOR mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    UINT dpi = 96;
    if (const HMODULE shcore = LoadLibraryW(L"shcore.dll"))
        if (const auto getDpi = reinterpret_cast<HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*)>(GetProcAddress(shcore, "GetDpiForMonitor")))
        {
            UINT y = 96;
            getDpi(mon, 0, &dpi, &y);
        }
    const RECT& work = mi.rcWork;
    int w = kWidth, h = kHeight, maxed = 0;
    sscanf(ReadAll(g_dir + L"cache\\window.txt").c_str(), "%d %d %d", &w, &h, &maxed);
    w = std::min(std::max(MulDiv(std::max(w, kMinWidth), dpi, 96), 1), std::max<int>((work.right - work.left) * 92 / 100, MulDiv(kMinWidth, dpi, 96)));
    h = std::min(std::max(MulDiv(std::max(h, kMinHeight), dpi, 96), 1), std::max<int>((work.bottom - work.top) * 92 / 100, MulDiv(kMinHeight, dpi, 96)));
    if (maxed && show != SW_SHOWMINIMIZED && show != SW_MINIMIZE && show != SW_SHOWMINNOACTIVE)
        show = SW_SHOWMAXIMIZED;
    // WS_CAPTION / WS_THICKFRAME keep the shadow, the taskbar's minimise and Aero snap; WM_NCCALCSIZE hides the frame.
    g_wnd = CreateWindowExW(0, kClass, L"CryMT", WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX,
                            work.left + (work.right - work.left - w) / 2, work.top + (work.bottom - work.top - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
    const MARGINS shadow{1, 1, 1, 1};
    DwmExtendFrameIntoClientArea(g_wnd, &shadow);
    const DWORD square = 1; // DWMWA_WINDOW_CORNER_PREFERENCE = DWMWCP_DONOTROUND (Windows 11): the menu look has square corners
    DwmSetWindowAttribute(g_wnd, 33, &square, sizeof(square));
    SetWindowPos(g_wnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    ShowWindow(g_wnd, show);
    CreateView();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}
