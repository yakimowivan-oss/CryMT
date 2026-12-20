// Bin64\dbghelp.dll: loads CryMT at the start of every Crysis.exe launch (Steam, shortcuts, mod .bat files), before
// any engine module, and forwards all of dbghelp to the system copy (DbgHelpStubs.S jumps through g_dbghelp).
// Mode: CryMT\CryMT.ini [CryMT] Mode=off|mt|dx12|dlaa, overridden by a -crymt=<mode> argument; [Env] NAME=VALUE lines
// set extra CryMT switches. When a launcher has already set CRYMT_MODE (Inject.exe, the dev scripts), it controls
// CryMT and the proxy only forwards.
#include <windows.h>

#include <cwchar>
#include <string>
#include <vector>

#include "Background.h"
#include "DbgHelpExports.h"
#include "../PakVersion.h"

extern "C" {
void* g_dbghelp[kDbgHelpExports];

uintptr_t MissingExport()
{
    SetLastError(ERROR_PROC_NOT_FOUND);
    return 0;
}
}

namespace
{
std::wstring ModuleDir(HMODULE module)
{
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    const std::wstring s(path, n);
    return s.substr(0, s.find_last_of(L"\\/") + 1);
}

// The value of <name><value> on the command line (lower case), or empty.
std::wstring ArgValue(const wchar_t* name)
{
    std::wstring cmd = GetCommandLineW();
    CharLowerBuffW(cmd.data(), static_cast<DWORD>(cmd.size()));
    const size_t at = cmd.find(name);
    if (at == std::wstring::npos)
        return {};
    const size_t start = at + wcslen(name);
    return cmd.substr(start, cmd.find_first_of(L" \t\"", start) - start);
}

// -mod <Name> or -mod "<Name>" preserving folder case; fallback to CRYMT_MOD env var (e.g. Sandbox X host).
std::wstring ModArgValue()
{
    const std::wstring orig = GetCommandLineW();
    std::wstring low = orig;
    CharLowerBuffW(low.data(), static_cast<DWORD>(low.size()));
    size_t pos = 0;
    while ((pos = low.find(L"-mod", pos)) != std::wstring::npos)
    {
        if (pos > 0 && low[pos - 1] != L' ' && low[pos - 1] != L'\t' && low[pos - 1] != L'"')
        {
            pos += 4;
            continue;
        }
        size_t s = pos + 4;
        if (s >= low.size() || (low[s] != L' ' && low[s] != L'\t' && low[s] != L'='))
        {
            pos += 4;
            continue;
        }
        while (s < low.size() && (low[s] == L' ' || low[s] == L'\t' || low[s] == L'='))
            s++;
        if (s >= orig.size())
            return {};
        if (orig[s] == L'"')
        {
            s++;
            const size_t end = orig.find(L'"', s);
            return end == std::wstring::npos ? orig.substr(s) : orig.substr(s, end - s);
        }
        const size_t end = orig.find_first_of(L" \t\"", s);
        return end == std::wstring::npos ? orig.substr(s) : orig.substr(s, end - s);
    }
    wchar_t envMod[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"CRYMT_MOD", envMod, MAX_PATH))
    {
        std::wstring v = envMod;
        while (!v.empty() && (v.front() == L' ' || v.front() == L'\t' || v.front() == L'"'))
            v.erase(v.begin());
        while (!v.empty() && (v.back() == L' ' || v.back() == L'\t' || v.back() == L'"'))
            v.pop_back();
        if (!v.empty())
            return v;
    }
    return {};
}

// -crymt=<mode> on the command line, else the ini's Mode (mt when there is none), lower case.
std::wstring ChosenMode(const std::wstring& ini)
{
    const std::wstring arg = ArgValue(L"-crymt=");
    if (!arg.empty())
        return arg;
    wchar_t value[32] = {};
    GetPrivateProfileStringW(L"CryMT", L"Mode", L"mt", value, 32, ini.c_str());
    CharLowerW(value);
    return value;
}

// CryMT's shader pak by preset (the user, 2026-11-18: the presets other than Full keep the game's own shaders):
// Game\zzCryMT.pak is a copy of CryMT\paks\zzCryMT.pak (the whole one) with the GI (Full), of zzCryMT_dlaa.pak (the
// game's shaders + the bias mask, jitter and motion patches) for MT + DX12 with a temporal anti-aliasing (DLAA, FSR,
// TAA, SMAA T2x), and absent for vanilla, MT and MT + DX12 with none.
// CryMTSettings.exe --gi-install writes both. Not in the editor (the launcher sets its pak). CRYMT_PAK_KEEP=1 (tests):
// left as it is.
enum PakWant
{
    kPakNone,
    kPakDlaa,
    kPakFull
};

bool FileExists(const std::wstring& path)
{
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool SameFile(const std::wstring& a, const std::wstring& b)
{
    WIN32_FILE_ATTRIBUTE_DATA fa{}, fb{};
    if (!GetFileAttributesExW(a.c_str(), GetFileExInfoStandard, &fa) || !GetFileAttributesExW(b.c_str(), GetFileExInfoStandard, &fb) ||
        fa.nFileSizeLow != fb.nFileSizeLow || fa.nFileSizeHigh != fb.nFileSizeHigh || fa.nFileSizeHigh)
        return false;
    const auto read = [](const std::wstring& path, std::vector<char>& out) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        DWORD got = 0;
        const bool ok = ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size();
        CloseHandle(h);
        return ok;
    };
    std::vector<char> da(fa.nFileSizeLow), db(fb.nFileSizeLow);
    return read(a, da) && read(b, db) && da == db;
}

void PlacePak(const std::wstring& root, PakWant want, const std::wstring& modName = {}, bool modSdk = false)
{
    if (GetEnvironmentVariableW(L"CRYMT_PAK_KEEP", nullptr, 0))
        return;
    const std::wstring live = root + L"Game\\zzCryMT.pak", dir = root + L"CryMT\\paks\\", full = dir + L"zzCryMT.pak",
                       dlaa = dir + L"zzCryMT_dlaa.pak";
    const auto syncModSdk = [&]() {
        if (modName.empty())
            return;
        const std::wstring modGame = root + L"Mods\\" + modName + L"\\Game";
        const std::wstring modLive = modGame + L"\\zzCryMT_sdk.pak";
        const std::wstring sdkSrc = dir + L"zzCryMT_sdk.pak";
        if (want == kPakFull && modSdk)
        {
            const DWORD attr = GetFileAttributesW(modGame.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) && FileExists(sdkSrc) &&
                (!FileExists(modLive) || !SameFile(modLive, sdkSrc)))
                CopyFileW(sdkSrc.c_str(), modLive.c_str(), FALSE);
        }
        else if (FileExists(modLive))
            DeleteFileW(modLive.c_str());
    };
    const bool hasLive = FileExists(live);
    // A valid whole pak in Game\ without its copy here (installed by an older CryMTSettings): it becomes the copy.
    if (hasLive && !FileExists(full) && !(FileExists(dlaa) && SameFile(live, dlaa)) &&
        CrymtCheckStoredZipPak(live, "full").ok)
    {
        CreateDirectoryW(dir.c_str(), nullptr);
        CopyFileW(live.c_str(), full.c_str(), TRUE);
    }
    if (want == kPakNone)
    {
        if (hasLive && FileExists(full))
            DeleteFileW(live.c_str());
        syncModSdk();
        return;
    }
    const std::wstring& source = want == kPakDlaa && FileExists(dlaa) ? dlaa : full;
    if (FileExists(source) && !(hasLive && SameFile(live, source)))
        CopyFileW(source.c_str(), live.c_str(), FALSE);
    syncModSdk();
}

void LoadCryMT(HMODULE self)
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* name = wcsrchr(exe, L'\\');
    // The Sandbox Editor only when CryMT's launcher started it with CRYMT_EDITOR=1 in its environment (it loads this
    // proxy into the suspended editor): a plain start of the editor stays stock. Another editor host (2026-11-19: the
    // user's Sandbox X, SandboxX.exe in its own folder, loads this proxy by full path before CrySystem) says
    // CRYMT_HOST=SandboxX with CRYMT_EDITOR=1: the editor's mode; the shader pak is placed here (no launcher there).
    wchar_t editorMark[4] = {}, hostName[32] = {};
    const bool editorEnv = GetEnvironmentVariableW(L"CRYMT_EDITOR", editorMark, 4) && wcscmp(editorMark, L"1") == 0;
    const bool hostEditor = editorEnv && GetEnvironmentVariableW(L"CRYMT_HOST", hostName, 32) && _wcsicmp(hostName, L"SandboxX") == 0;
    const bool editor = name && editorEnv && (_wcsicmp(name + 1, L"EditorLauncher.exe") == 0 || _wcsicmp(name + 1, L"Editor.exe") == 0 || hostEditor);
    if (!name || (!editor && _wcsicmp(name + 1, L"Crysis.exe") != 0)) // not the dedicated server or tools
        return;
    if (GetEnvironmentVariableW(L"CRYMT_MODE", nullptr, 0))
        return;
    const std::wstring bin = ModuleDir(self);
    const std::wstring root = bin.substr(0, bin.find_last_of(L"\\/", bin.size() - 2) + 1);
    const std::wstring dir = root + L"CryMT\\";
    const std::wstring ini = dir + L"CryMT.ini";
    const std::wstring modName = ModArgValue();
    const std::wstring modManifest = modName.empty() ? std::wstring() : (root + L"Mods\\" + modName + L"\\crymt_mod.ini");
    const bool hasModManifest = !modManifest.empty() && FileExists(modManifest);
    const bool modSdk = hasModManifest && GetPrivateProfileIntW(L"CryMTMod", L"ShaderAPI", 0, modManifest.c_str()) >= 1;
    const std::wstring mode = ChosenMode(ini);
    if (mode != L"mt" && mode != L"dx12" && mode != L"dlaa")
    {
        if (!editor && mode == L"off")
            PlacePak(root, kPakNone, modName, false); // vanilla: the game's shaders
        return;
    }
    SetEnvironmentVariableW(L"CRYMT_MODE", L"2");
    SetEnvironmentVariableW(L"CRYMT_LEVEL", L"2");
    // The fill window (main builds the next frame while the render thread draws). Its single-frame sun shadow dropouts
    // (shared caster lists) are fixed in CryMT.dll since 2026-11-21; "CRYMT_FILL=0" in [Env] turns it off (applied after),
    // as does the variable set before the start (a test's .cmd, e.g. the Sandbox X capture).
    if (!GetEnvironmentVariableW(L"CRYMT_FILL", nullptr, 0))
        SetEnvironmentVariableW(L"CRYMT_FILL", L"1");
    SetEnvironmentVariableW(L"CRYMT_TERRAINOWN", L"1");
    if (mode != L"mt")
    {
        SetEnvironmentVariableW(L"CRYMT_D3D12", L"1");
        SetEnvironmentVariableW(L"CRYMT_D3DSTREAM", L"1");
    }
    // The anti-aliasing (the launcher's CRYMT_AA in [Env], or the environment; 2026-11-20): DLSS starts for auto and dlaa
    // in the DX12 mode (the old "dlaa" mode is DX12 with DLAA); every temporal mode (auto, dlaa, fsr, taa, smaat2x) wants
    // the small shader pak's jitter and motion patches. In Sandbox X too since 2026-11-25 (its viewports have had the scene
    // hand-over with the jitter, the motion vectors and the depth since 2026-11-20); not in the stock Editor.exe, where the
    // temporal modes are not tried. "CRYMT_DLSS=0" in [Env] (applied after) leaves Streamline out.
    const bool legacyIni = GetPrivateProfileIntW(L"Launcher", L"ConfigVersion", 0, ini.c_str()) < 3;
    wchar_t aa[16] = {};
    const bool envAaSet = GetEnvironmentVariableW(L"CRYMT_AA", aa, 16) != 0;
    if (!envAaSet)
    {
        GetPrivateProfileStringW(L"Env", L"CRYMT_AA", L"", aa, 16, ini.c_str());
        if (legacyIni && _wcsicmp(aa, L"edge") == 0)
            aa[0] = 0;
    }
    const bool aaAuto = !aa[0] || _wcsicmp(aa, L"auto") == 0;
    const bool wantDlss = mode == L"dlaa" || (mode == L"dx12" && (aaAuto || _wcsicmp(aa, L"dlaa") == 0));
    const bool aaTemporal = wantDlss || (mode == L"dx12" && (_wcsicmp(aa, L"fsr") == 0 || _wcsicmp(aa, L"taa") == 0 ||
                                                             _wcsicmp(aa, L"smaat2x") == 0 || _wcsicmp(aa, L"t2x") == 0));
    if (wantDlss && (!editor || hostEditor) && !GetEnvironmentVariableW(L"CRYMT_DLSS", nullptr, 0))
        SetEnvironmentVariableW(L"CRYMT_DLSS", L"1");
    wchar_t borderless[8] = {};
    GetPrivateProfileStringW(L"CryMT", L"Borderless", L"1", borderless, 8, ini.c_str());
    SetEnvironmentVariableW(L"CRYMT_BORDERLESS", editor ? L"0" : borderless); // the editor keeps its own windows
    wchar_t pause[8] = {};
    GetPrivateProfileStringW(L"CryMT", L"PauseOnFocusLoss", L"1", pause, 8, ini.c_str());
    SetEnvironmentVariableW(L"CRYMT_PAUSEONFOCUS", editor ? L"0" : pause); // focus moves between the editor's panels
    if (editor)
        SetEnvironmentVariableW(L"CRYMT_ASYNCSAVE", L"0"); // the game's save hooks do not cover the editor's saves
    // Console commands CryMT runs from the first frame (CRYMT_STARTCMD, one per frame): what the .cmd launchers pass on
    // the command line, plus the [CVars] lines of the ini ("r_Something=value"), so a plain start of Crysis.exe is the
    // same. A test script's own CRYMT_TESTCMD stays as it is and runs after these (it was overwritten here before).
    // e_gsm_cache 1: far shadow cascades cached (on in the game's High spec, off in Very High; -25% shadow prep on harbor,
    // the user saw no difference). The launcher's option writes "e_gsm_cache=0" into [CVars] to turn it off (applied after).
    // (Its single-frame far shadow dropouts with the fill window were the shared caster lists, fixed 2026-11-21.)
    std::wstring commands = L"r_DynTexMaxSize 256;e_gsm_cache 1";
    if (aaTemporal && !editor)
        commands += L";r_UseEdgeAA 0";
    wchar_t cvars[2048] = {};
    GetPrivateProfileSectionW(L"CVars", cvars, 2048, ini.c_str());
    for (wchar_t* p = cvars; *p; p += wcslen(p) + 1)
    {
        std::wstring line = p;
        const size_t eq = line.find(L'=');
        if (legacyIni && eq != std::wstring::npos && _wcsicmp(line.substr(0, eq).c_str(), L"e_cbuffer") == 0 &&
            wcscmp(line.substr(eq + 1).c_str(), L"0") == 0)
            continue;
        for (wchar_t& ch : line)
            if (ch == L'=')
                ch = L' ';
        commands += L";" + line;
    }
    SetEnvironmentVariableW(L"CRYMT_STARTCMD", commands.c_str());
    // GI from the ini, or -crymt-gi=0|1 on the command line (the launcher's benchmarks run presets without touching it).
    wchar_t gi[8] = {};
    const std::wstring giArg = ArgValue(L"-crymt-gi=");
    if (!giArg.empty())
        wcsncpy_s(gi, giArg.c_str(), _TRUNCATE);
    else if (hasModManifest && GetPrivateProfileIntW(L"CryMTMod", L"GI", 1, modManifest.c_str()) == 0)
        wcsncpy_s(gi, L"0", _TRUNCATE);
    else
        GetPrivateProfileStringW(L"CryMT", L"GI", L"0", gi, 8, ini.c_str());
    if (mode != L"mt" && gi[0] && wcscmp(gi, L"0") != 0)
        SetEnvironmentVariableW(L"CRYMT_GI", gi); // GI, D3D12 modes; needs the patched shaders
    // The whole pak with the GI; the small one (jitter and motion patches) for a temporal anti-aliasing, the editors' too
    // (their viewports run it since 2026-11-20; no DLSS there, the other modes); none else.
    const PakWant pakWant = GetEnvironmentVariableW(L"CRYMT_GI", nullptr, 0) ? kPakFull : aaTemporal ? kPakDlaa : kPakNone;
    const bool pakWanted = pakWant != kPakNone;
    // Editor.exe: CryMT's launcher sets the GI pak (--gi-install / --gi-remove before the start); the small one is put here.
    const bool placePak = !editor || hostEditor || pakWant == kPakDlaa;
    if (placePak)
        PlacePak(root, pakWant, modName, modSdk);
    // GI and DLAA need CryMT's shader pak (Game\zzCryMT.pak). The launcher removes it for a run without CryMT (the
    // editor's stock mode); a later start that does not go through the launcher (a shortcut, a .cmd, the tests) then had
    // GI on and no GI at all (2026-11-15). It is put back here (from CryMT\paks\ above, else rebuilt), before the engine
    // mounts its paks (CryMTLauncher.exe --gi-install, up to a minute); CryMT.dll logs it (CRYMT_PAK_RESTORED).
    // CRYMT_PAK_RESTORE=0: not.
    wchar_t restore[8] = {};
    const std::wstring tool = FileExists(dir + L"CryMTLauncher.exe") ? (dir + L"CryMTLauncher.exe")
                            : FileExists(dir + L"CryMTSettings.exe") ? (dir + L"CryMTSettings.exe")
                                                                     : std::wstring();
    const char* wantKind = pakWant == kPakFull ? "full" : pakWant == kPakDlaa ? "dlaa" : "";
    const bool needLivePak = pakWanted && !CrymtCheckStoredZipPak(root + L"Game\\zzCryMT.pak", wantKind).ok;
    const bool needSdkPak = pakWant == kPakFull && modSdk && !FileExists(root + L"CryMT\\paks\\zzCryMT_sdk.pak");
    if ((needLivePak || needSdkPak) &&
        !(GetEnvironmentVariableW(L"CRYMT_PAK_RESTORE", restore, 8) && wcscmp(restore, L"0") == 0) &&
        !tool.empty())
    {
        std::wstring command = L"\"" + tool + L"\" --gi-install";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        DWORD code = ~0u;
        if (CreateProcessW(nullptr, &command[0], nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi))
        {
            if (WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0)
                GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        if (placePak)
            PlacePak(root, pakWant, modName, modSdk); // the install leaves the whole pak in Game\: DLAA takes its own
        const bool back = !pakWanted || CrymtCheckStoredZipPak(root + L"Game\\zzCryMT.pak", wantKind).ok;
        SetEnvironmentVariableW(L"CRYMT_PAK_RESTORED", back ? L"1" : L"0");
    }
    // The Full preset's quality switches (the launcher's card, 2026-11-14): [CryMT] GIQuality high = the probes' light
    // with the cones' occlusion (CRYMT_GI_PROBES=2), normal = the cones; Reflections high = the engine's live cube for
    // the water and the materials (the DLL's defaults), normal = the voxel cube. A variable already set (a test
    // script's) or an [Env] line (applied after) wins.
    const auto setIfUnset = [](const wchar_t* name, const wchar_t* value) {
        if (!GetEnvironmentVariableW(name, nullptr, 0))
            SetEnvironmentVariableW(name, value);
    };
    wchar_t giQuality[16] = {}, reflections[16] = {}, langVal[16] = {};
    GetPrivateProfileStringW(L"CryMT", L"GIQuality", L"high", giQuality, 16, ini.c_str());
    GetPrivateProfileStringW(L"CryMT", L"Reflections", L"high", reflections, 16, ini.c_str());
    GetPrivateProfileStringW(L"Launcher", L"Lang", L"", langVal, 16, ini.c_str());
    if (_wcsicmp(langVal, L"ru") == 0 || _wcsicmp(langVal, L"en") == 0)
    {
        CharLowerW(langVal);
        setIfUnset(L"CRYMT_LANG", langVal);
    }
    setIfUnset(L"CRYMT_GI_PROBES", _wcsicmp(giQuality, L"normal") == 0 ? L"0" : L"2");
    if (_wcsicmp(reflections, L"normal") == 0)
    {
        setIfUnset(L"CRYMT_ENVMAP", L"voxels");
        setIfUnset(L"CRYMT_ENVCUBE", L"0");
    }
    // The MT presets (no GI: MT + DX12, MT + DLAA) keep the game's look, CryMT's own effects are the Full preset's (the
    // user, 2026-11-18): the water's planar reflection (no SSR, no engine cube: the materials keep the game's maps), no
    // contact shadows (Bend), the game's texture filtering, no SSR on materials. PBR-lite, POM and the shading fixes
    // follow the GI texture's flags (none without GI). A test script's variable or an [Env] line still wins.
    if (!(mode != L"mt" && gi[0] && wcscmp(gi, L"0") != 0))
    {
        setIfUnset(L"CRYMT_WATERCUBE", L"0");
        setIfUnset(L"CRYMT_ENVMAP", L"game");
        setIfUnset(L"CRYMT_CONTACTSHADOWS", L"0");
        setIfUnset(L"CRYMT_ANISO", L"0");
        setIfUnset(L"CRYMT_MATSSR", L"0");
    }
    const wchar_t* const kModEnvNames[] = {L"CRYMT_CONTACTSHADOWS", L"CRYMT_WATER_FLUID", L"CRYMT_TRUEPBR", L"CRYMT_SKINPBR",
                                            L"CRYMT_VFOG_VOLUMES",   L"CRYMT_VFOG",        L"CRYMT_MATSSR",  L"CRYMT_TONEMAP"};
    bool modEnvPreSet[8] = {};
    for (int i = 0; i < 8; i++)
        modEnvPreSet[i] = GetEnvironmentVariableW(kModEnvNames[i], nullptr, 0) != 0;
    wchar_t env[4096] = {};
    GetPrivateProfileSectionW(L"Env", env, 4096, ini.c_str());
    for (wchar_t* p = env; *p; p += wcslen(p) + 1)
        if (wchar_t* eq = wcschr(p, L'='))
        {
            *eq = 0;
            const wchar_t* val = eq + 1;
            const bool dropLegacy = legacyIni &&
                ((_wcsicmp(p, L"CRYMT_GI_VOXELSTRENGTH") == 0 && wcscmp(val, L"4.5") == 0) ||
                 (_wcsicmp(p, L"CRYMT_GI_TEMPORAL") == 0 && wcscmp(val, L"0.7") == 0) ||
                 (_wcsicmp(p, L"CRYMT_AA") == 0 && _wcsicmp(val, L"edge") == 0));
            if (!dropLegacy && !(envAaSet && _wcsicmp(p, L"CRYMT_AA") == 0))
                SetEnvironmentVariableW(p, val);
            *eq = L'=';
        }
    if (hasModManifest)
    {
        const int apiVer = GetPrivateProfileIntW(L"CryMTMod", L"ShaderAPI", 0, modManifest.c_str());
        std::wstring offList;
        const auto addOff = [&](const wchar_t* key) { offList += (offList.empty() ? L"" : L",") + std::wstring(key); };
        if (GetPrivateProfileIntW(L"CryMTMod", L"GI", 1, modManifest.c_str()) == 0)
            addOff(L"GI");
        struct SubMap
        {
            const wchar_t* iniKey;
            int envIdxA;
            int envIdxB;
        };
        static const SubMap kMaps[] = {
            {L"ContactShadows", 0, -1}, {L"WaterFluid", 1, -1}, {L"TruePBR", 2, -1}, {L"SkinPBR", 3, -1},
            {L"VolumetricFog", 4, 5},   {L"MatSSR", 6, -1},     {L"ToneMap", 7, -1},
        };
        for (const auto& m : kMaps)
        {
            if (GetPrivateProfileIntW(L"CryMTMod", m.iniKey, 1, modManifest.c_str()) == 0)
            {
                addOff(m.iniKey);
                if (!modEnvPreSet[m.envIdxA])
                    SetEnvironmentVariableW(kModEnvNames[m.envIdxA], L"0");
                if (m.envIdxB >= 0 && !modEnvPreSet[m.envIdxB])
                    SetEnvironmentVariableW(kModEnvNames[m.envIdxB], L"0");
            }
        }
        const std::wstring summary = modName + L":api=" + std::to_wstring(apiVer) + L":off=" + (offList.empty() ? L"none" : offList);
        SetEnvironmentVariableW(L"CRYMT_MOD_MANIFEST", summary.c_str());
    }
    // Crysis Wars 6729 (2026-11-18; its dedicated server sits in Bin64) takes CryMT_Wars.dll, the same source built for its
    // addresses; one install folder holds both, so a release and its updates serve either game.
    const bool wars = FileExists(bin + L"CrysisWarsDedicatedServer.exe");
    LoadLibraryW((dir + (wars && FileExists(dir + L"CryMT_Wars.dll") ? L"CryMT_Wars.dll" : L"CryMT.dll")).c_str());
}
} // namespace

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(self);
        wchar_t path[MAX_PATH];
        GetSystemDirectoryW(path, MAX_PATH);
        wcscat_s(path, L"\\dbghelp.dll");
        HMODULE real = LoadLibraryW(path);
        for (int i = 0; i < kDbgHelpExports; i++)
        {
            void* fn = real ? reinterpret_cast<void*>(GetProcAddress(real, kDbgHelpNames[i])) : nullptr;
            g_dbghelp[i] = fn ? fn : reinterpret_cast<void*>(&MissingExport);
        }
        BackgroundStart(); // also without CryMT (mode off): a hidden vanilla run
        LoadCryMT(self);
    }
    return TRUE;
}
