// CryMT engine layer: console/command queue, time of day, hotkeys, async saves and DXGI swapchain hooks (included by CryMT.cpp).

namespace
{

// Pause menu when the game loses focus (CRYMT_PAUSEONFOCUS). The framework's PreUpdate (IGameFramework slot 9, Mod SDK
// order) runs on main every frame with the focus flag; on the frame focus goes, an Escape key event is posted through
// IInput::PostInputEvent (slot 7), which reaches the HUD exactly like the key: it opens the in-game menu and pauses
// the game, with its own checks for cutscenes and modal screens. Only while a game runs and is not paused already
// (IsGameStarted slot 15, IsGamePaused slot 14), so an open menu is never closed. The framework and the input system
// come from the CreateGameFramework / CreateInput exports.
struct InputEvent // SInputEvent, Mod SDK IInput.h
{
    int deviceId, state;
    const char* keyName;
    int keyId;
    uint32_t timestamp;
    int modifiers;
    float value;
    void* symbol;
};
void PatchVtableSlot(uintptr_t vtable, int slot, uintptr_t* original, const void* hook);
using CreateExportFn = void*(*)(void*, void*, void*, void*); // arguments passed through as they came
using PreUpdateFn = bool (*)(void*, bool, unsigned int);
using FrameworkQueryFn = bool (*)(void*);
using PostInputEventFn = void (*)(void*, const InputEvent&);
CreateExportFn g_origCreateFramework, g_origCreateInput;
PreUpdateFn g_origPreUpdate;
void* g_input;
bool g_pauseOnFocus, g_hadFocus = true;
uint64_t g_focusPauses;

void FocusLog(const char* format, ...)
{
    // Appended across sessions; it had grown to 7 MB (2026-11-19): a session's first line starts it over past 1 MB.
    static std::once_flag once;
    const std::string path = CryMTLog("crymt_focus.txt");
    std::call_once(once, [&path] {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &a) && (a.nFileSizeHigh || a.nFileSizeLow > (1u << 20)))
            DeleteFileA(path.c_str());
    });
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "a") != 0 || !f)
        return;
    va_list args;
    va_start(args, format);
    vfprintf(f, format, args);
    va_end(args);
    fputc('\n', f);
    fclose(f);
}

// CGame::Update always passes haveFocus = true (Mod SDK Game.cpp), so focus is whether the foreground window is ours.
bool GameHasFocus()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// Console commands on main, two queues. CRYMT_STARTCMD: the loader's (DbgHelpProxy: what the .cmd launchers pass, the
// ini's [CVars]), one per frame from the first frame. Test tool (CRYMT_TESTCMD="map village;map island",
// CRYMT_TESTCMDSEC=60): after those, each that many seconds after the previous one, e.g. level changes or a teleport.
// The loader used to write its commands into CRYMT_TESTCMD itself and so dropped the test scripts' commands.
// IConsole::ExecuteString is slot 31 (Mod SDK order); the console is gEnv->pConsole (+0x30) of CryAction's gEnv
// (0x30964AE0, read by IsGamePaused).
constexpr uintptr_t kCryActionEnv = 0x30964AE0;
// Whether a module is loaded at the base its own header asks for (CryMT's fixed addresses in it hold).
bool ModuleAtOwnBase(const wchar_t* name)
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(name));
    if (!base)
        return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return nt->OptionalHeader.ImageBase == base;
}

// The engine's gEnv: the renderer's copy (0x382E74D0) where the renderer is at its own base, else CryAction's while CryAction
// is at its own. A module at another base has nothing at these addresses: in an editor host CryAction was relocated (Sandbox
// X, 2026-11-19) and the console commands read unmapped memory at Ctrl+G. Null before either loads.
const uint8_t* EngineEnv()
{
    static std::atomic<bool> renderAtBase{false};
    if (!renderAtBase.load(std::memory_order_relaxed) && ModuleAtOwnBase(L"CryRenderD3D10.dll"))
        renderAtBase.store(true, std::memory_order_relaxed);
    if (renderAtBase.load(std::memory_order_relaxed))
        if (const auto* env = *reinterpret_cast<const uint8_t* const*>(0x382E74D0))
            return env;
    if (ModuleAtOwnBase(L"CryAction.dll"))
        return *reinterpret_cast<const uint8_t* const*>(kCryActionEnv);
    return nullptr;
}
uintptr_t g_origPresent10;      // the stock D3D10 path's capture (Present10Hook), 0 not hooked
std::atomic<int> g_cap10Now{0}; // frames crymt_capture still wants there; main sets it, Present counts it down

// Waits inside a queue (fast tests): "crymt_wait <seconds>" before the next command instead of the interval;
// "crymt_waitlevel" until 100 more 3D scenes were handed over (a level is running; at most 2 minutes), so it waits for the
// new level after a "map" too. The stock D3D10 renderer (MT only) hands over none: frames count there.
struct CommandQueue
{
    char text[8192]; // 1024 until 2026-11-13: a longer CRYMT_TESTCMD (Lua spawns) left the queue empty
    size_t next;
    int interval;
    DWORD last;
    bool hasDelay, waitLevel;
    DWORD delayMs;
    uint64_t waitFrom;
};
uint64_t ScenesDone()
{
    return g_dlssOn ? g_dlssFrame : g_frame;
}
CommandQueue g_startCommands, g_testCommands;

// Synchronize with the render thread before dispatching console/Lua commands from HookPreUpdate:
// with CRYMT_EARLYBARRIER, main runs ahead before PrepareDepthMap finishes, so e.g. HolsterItem(true)
// cleared an attachment mid-render (CryAnimation+0x16333).
void ConsoleCommand(const char* command)
{
    const auto* env = EngineEnv();
    void* console = env ? *reinterpret_cast<void* const*>(env + 0x30) : nullptr;
    if (console && g_mode == 2 && g_async && GetCurrentThreadId() == g_mainThread)
        WaitIdle(436);
    FocusLog("frame %llu: console command '%s' (console %p)", static_cast<unsigned long long>(g_frame), command, console);
    if (console)
        reinterpret_cast<void (*)(void*, const char*)>((*reinterpret_cast<void* const* const*>(console))[31])(console, command);
}

// The anti-aliasing mode (GiControl.h kAa*; the panel's Engine > Anti-aliasing, crymt_gictl aa N), main thread: the back
// end reads GiControl::aa for SMAA and DLAA, the game's edge blur follows here (r_UseEdgeAA 1 only in its two modes).
void SetAaMode(int mode)
{
    g_giControl.aa = mode;
    // The editors keep their edge blur: with r_UseEdgeAA 0 objects flickered as grey triangles in Sandbox X's game mode
    // (the user, 2026-11-20: every mode but SMAA 1x + EdgeAA), so it is only ever turned on there.
    if (AaEdge(Dx12AaMode()))
        ConsoleCommand("r_UseEdgeAA 1");
    else if (!g_editor)
        ConsoleCommand("r_UseEdgeAA 0");
    FocusLog("frame %llu: anti-aliasing mode %d", static_cast<unsigned long long>(g_frame), Dx12AaMode());
}

// Timedemo recording keys, a beep each (high: started, low: stopped). CRYMT_RECORDKEYS=<demo name>
// (Bin64\CryMT_GI_Record_Rooms.bat): Num1 "record <name>", Num2 "stoprecording", the GI keys off. CRYMT_RECORDKEYS=auto
// (Bin64\CryMT_GI_Test*.bat): Insert and Delete (free in the game's and DevMode's key maps), the GI keys stay; every
// recording gets its own name, rec_MMDD_HHMMSS, so none is overwritten. The engine writes the demo into the loaded
// level's folder (Game\Levels\<level>\<name>.tmd); logs\mt\crymt_records.txt lists them. With auto, PgUp also
// writes the next 8 frames at full size (D3D12 back end: logs\play\key_MMDD_HHMMSS_w1_c<n>.ppm), what the player sees.
char g_recordName[64];
bool g_recordAuto;
bool g_recordKeyDown[2];
bool g_captureKeyDown;

void RecordHotkeys()
{
    if (!g_recordName[0])
        return;
    static const int kNumpad[2] = {VK_NUMPAD1, VK_NUMPAD2}, kAuto[2] = {VK_INSERT, VK_DELETE};
    const int* keys = g_recordAuto ? kAuto : kNumpad;
    const bool focus = GameHasFocus();
    if (g_recordAuto)
    {
        const bool down = focus && (GetAsyncKeyState(VK_PRIOR) & 0x8000) != 0;
        if (down && !g_captureKeyDown)
        {
            Dx12CaptureNow(8, (g_giControl.enabled ? 1 : 0) | (g_giControl.gtao != 0 ? 2 : 0) | (g_giControl.contact != 0 ? 4 : 0) |
                                  ((g_giControl.bakedOff > 0 ? g_giControl.bakedOff.load() : 0) & 30) << 2);
            SYSTEMTIME t;
            GetLocalTime(&t);
            FILE* f = nullptr;
            if (fopen_s(&f, CryMTLog("crymt_records.txt").c_str(), "a") == 0 && f)
            {
                fprintf(f, "%04u-%02u-%02u %02u:%02u:%02u capture 8 frames (logs\\play\\key_*)\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
                fclose(f);
            }
            Beep(2000, 80);
        }
        g_captureKeyDown = down;
    }
    for (int i = 0; i < 2; i++)
    {
        const bool down = focus && (GetAsyncKeyState(keys[i]) & 0x8000) != 0;
        const bool pressed = down && !g_recordKeyDown[i];
        g_recordKeyDown[i] = down;
        if (!pressed)
            continue;
        SYSTEMTIME t;
        GetLocalTime(&t);
        char name[64];
        if (g_recordAuto)
            sprintf_s(name, "rec_%02u%02u_%02u%02u%02u", t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        else
            strcpy_s(name, g_recordName);
        char command[96];
        if (i == 0)
            sprintf_s(command, "record %s", name);
        else
            sprintf_s(command, "stoprecording");
        ConsoleCommand(command);
        FILE* f = nullptr;
        if (fopen_s(&f, CryMTLog("crymt_records.txt").c_str(), "a") == 0 && f)
        {
            fprintf(f, "%04u-%02u-%02u %02u:%02u:%02u %s\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, command);
            fclose(f);
        }
        Beep(i == 0 ? 1200 : 500, 150);
    }
}

void ApplyGiCtlCommand(const char* name, float value)
{
    const int v = static_cast<int>(value);
    bool known = true, keepGi = false, activateGi = true;
    if (_stricmp(name, "gi") == 0)
        g_giControl.enabled = v != 0;
    else if (_stricmp(name, "foliagegi") == 0) // leaves: the GI's occlusion times this
        g_giControl.foliageGi = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 0), 399), keepGi = true;
    else if (_stricmp(name, "foliagebounce") == 0) // ... its bounce light
        g_giControl.foliageBounce = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 0), 300), keepGi = true;
    else if (_stricmp(name, "foliagescatter") == 0) // ... the light scattered among them
        g_giControl.foliageScatter = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 0), 95), keepGi = true;
    else if (_stricmp(name, "leafao") == 0) // leaves' AO: 0 GTAO, 1 the engine's SSAO, 2 GTAO in full
        g_giControl.leafAo = std::min(std::max(v, 0), 3), keepGi = true;
    else if (_stricmp(name, "leafshade") == 0) // GTAO on leaves in the sun's shadow, percent
        g_giControl.leafShade = std::min(std::max(v, 0), 100), keepGi = true;
    else if (_stricmp(name, "leaffar") == 0) // ... far away, percent
        g_giControl.leafFar = std::min(std::max(v, 0), 100), keepGi = true;
    else if (_stricmp(name, "gtaofarfrom") == 0) // metres from which GTAO's far weakenings count
        g_giControl.gtaoFarFrom = std::min(std::max(v, 0), 255), keepGi = true;
    else if (_stricmp(name, "leafboost") == 0) // GTAO's occlusion on leaves, percent
        g_giControl.leafBoost = std::min(std::max(v, 0), 250), keepGi = true;
    else if (_stricmp(name, "gtaofull") == 0) // GTAO at full size 1 / half 0
        g_giControl.gtaoFull = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "gtaohistory") == 0) // GTAO's own history: 0 off, 1 0.5, 2 0.7, 3 0.9 (the AO page's row)
        g_giControl.gtaoHistory = std::min(std::max(v, 0), 4), keepGi = true; // 4: 0.95 (tests)
    else if (_stricmp(name, "sssfacetfirst") == 0) // the first-person view's SSS only facing the sun, cosine x 1000 (0 off)
        g_giControl.sssFacetFirst = std::min(std::max(v, 0), 1000), keepGi = true;
    else if (_stricmp(name, "sssoldnear") == 0) // the old contact shadows: 1 the first-person view, 2 skin and eyes, 3 both
        g_giControl.sssOldNear = std::min(std::max(v, 0), 3), keepGi = true;
    else if (_stricmp(name, "nearcs") == 0) // NearCS compute contact shadows: 0 old 12-step, 1 NearCS+denoiser, 2 NearCS raw
        g_giControl.nearCs = std::min(std::max(v, 0), 2), keepGi = true;
    else if (_stricmp(name, "nearcsstr") == 0) // NearCS intensity percent (20..200)
        g_giControl.nearCsStr = std::min(std::max(v, 20), 200), keepGi = true;
    else if (_stricmp(name, "nearcsrad") == 0) // NearCS ray radius percent (40..200)
        g_giControl.nearCsRad = std::min(std::max(v, 40), 200), keepGi = true;
    else if (_stricmp(name, "microshadow") == 0) // 0 off, 1 micro+GTAO, 2 1P GI wrap safe, 3 1P GI wrap raw
        g_giControl.microShadow = std::min(std::max(v, 0), 3), keepGi = true;
    else if (_stricmp(name, "sssfoliage") == 0) // soft grass/foliage profile in bend_sss.hlsl 1 / 0
        g_giControl.sssFoliage = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "rainpuddles") == 0) // dynamic rain puddles + ripples 1 / 0
        g_giControl.rainPuddles = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "rainforce") == 0) // force rain level: 0 off, 1 or 100 = 100%, 0.5 or 50 = 50%
        g_giControl.rainForce = value <= 0.0f ? 0 : (value <= 1.0f ? static_cast<int>(lroundf(value * 100.0f)) : std::min(v, 100)), keepGi = true;
    else if (_stricmp(name, "localcs") == 0) // NearCS contact shadows from flashlight + lamps 1 / 0
        g_giControl.localCs = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "deband") == 0) // triangular PDF debanding 1 / 0
        g_giControl.deband = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "floravar") == 0) // world-space foliage color variation 1 / 0
        g_giControl.floraVar = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "florawet") == 0) // wet foliage sheen in rain 1 / 0
        g_giControl.floraWet = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "visorrain") == 0) // raindrops on visor in rain 1 / 0
        g_giControl.visorRain = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "weapondof") == 0) // subtle near 1P weapon DOF 1 / 0
        g_giControl.weaponDof = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "opticcopy") == 0) // world-only HDR copy for OpticScope zoomSampler 1 / 0
        g_giControl.opticCopy = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "gileafloose") == 0) // the GI filter among leaves: the distances' tolerance x this (0 as for all)
        g_giControl.giLeafLoose = std::min(std::max(v, 0), 15), keepGi = true;
    else if (_stricmp(name, "gileaftemporal") == 0) // the GI history's weight on leaves, percent (0 the common one)
        g_giControl.giLeafTemporal = std::min(std::max(v, 0), 99), keepGi = true;
    else if (_stricmp(name, "gtaoleafloose") == 0) // GTAO's blur among leaves: the distances' tolerance x this (0 as for all)
        g_giControl.gtaoLeafLoose = std::min(std::max(v, 0), 15), keepGi = true;
    else if (_stricmp(name, "gihistrange") == 0) // the GI filter's history by the distances around 1 / 0
        g_giControl.giHistRange = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "gtaorange") == 0) // GTAO's history by the distances around 1 / its own point's 0
        g_giControl.gtaoRange = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "gtaoclamp") == 0) // GTAO's history clamp: the spread x 0.1
        g_giControl.gtaoClamp = std::min(std::max(v, 1), 200), keepGi = true;
    else if (_stricmp(name, "gtao1pradius") == 0) // 1P GTAO cavity radius in mm (10..250, -1 default/env)
        g_giControl.gtao1pRadius = v < 0 ? -1 : std::min(std::max(v, 10), 250), keepGi = true;
    else if (_stricmp(name, "gtao1pstr") == 0) // 1P GTAO output strength, percent (0..150, -1 default 95)
        g_giControl.gtao1pStr = v < 0 ? -1 : std::min(std::max(v, 0), 150), keepGi = true;
    else if (_stricmp(name, "aopreset") == 0) // the vegetation's AO: 0 the defaults, 1 as 1a94729 (GiControl.h ApplyAoPreset)
        ApplyAoPreset(v), keepGi = true;
    else if (_stricmp(name, "leafcrown") == 0) // leaves' occlusion as the SSAO's: radius x 0.1 GTAO's, 0 GTAO's horizons
        g_giControl.leafCrown = std::min(std::max(v, 0), 31), keepGi = true;
    else if (_stricmp(name, "grassao") == 0) // grass occludes the ground in GTAO 1 / 0
        g_giControl.grassAo = v == 1 ? 100 : std::min(std::max(v, 0), 100), keepGi = true; // percent (1 = 100)
    else if (_stricmp(name, "gtaofarstr") == 0) // GTAO's strength in its far part, percent
        g_giControl.gtaoFarStrength = std::min(std::max(v, 0), 100), keepGi = true;
    else if (_stricmp(name, "gtaotod") == 0) // ... times the level's SSAO amount 1 / 0
        g_giControl.gtaoTod = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "gtaofar") == 0) // GTAO's radius grows by itself every this many metres (0 not)
        g_giControl.gtaoFar = std::min(std::max(v, 0), 1000), keepGi = true;
    else if (_stricmp(name, "gtao") == 0)
        g_giControl.gtao = v;
    else if (_stricmp(name, "contact") == 0)
        g_giControl.contact = v;
    else if (_stricmp(name, "probes") == 0)
        g_giControl.probes = v > 0 ? 2 : 0;
    else if (_stricmp(name, "memcheck") == 0) // the replayed draws' memory looked at: 0 none, 1 every 8th draw, 2 all
        g_giControl.memCheck = v, keepGi = true;
    else if (_stricmp(name, "geometry") == 0)
        g_giControl.geometry = v;
    else if (_stricmp(name, "voxcull") == 0) // the voxel replays of objects outside a level: 1 left out, 0 all, -1 default
        g_giControl.voxCull = v, keepGi = true;
    else if (_stricmp(name, "holdkeep") == 0) // objects of recorded commands held across frames: 1, 0 no, -1 default
        D3DLayerSetHoldKeep(v), keepGi = true;
    else if (_stricmp(name, "submitdraws") == 0) // draws a command list: N, 0 automatic, -1 default
        g_giControl.submitDraws = v, keepGi = true;
    else if (_stricmp(name, "env") == 0)
        g_giControl.env = v;
    else if (_stricmp(name, "envall") == 0)
        g_giControl.envAll = v != 0;
    else if (_stricmp(name, "dirlight") == 0)
        g_giControl.dirLight = v;
    else if (_stricmp(name, "occlusion") == 0)
        g_giControl.occlusionScale = value;
    else if (_stricmp(name, "bounce") == 0)
        g_giControl.bounceScale = value;
    else if (_stricmp(name, "vfog") == 0) // the GI in the fog: 0 off, 1 on, 2 a zero volume (the engine's fog)
        g_giControl.vfog = v;
    else if (_stricmp(name, "vfoggi") == 0) // ... its strength (factor)
        g_giControl.vfogGi = static_cast<int>(value * 100.0f + 0.5f);
    else if (_stricmp(name, "vfogout") == 0) // ... its darkening outdoors (factor)
        g_giControl.vfogOut = static_cast<int>(value * 100.0f + 0.5f);
    else if (_stricmp(name, "vfogsun") == 0) // ... the sun's shadow maps in it (0..1)
        g_giControl.vfogSun = static_cast<int>(value * 100.0f + 0.5f);
    else if (_stricmp(name, "vfoghaze") == 0) // ... the near air's share of light taken (0..0.9)
        g_giControl.vfogHaze = static_cast<int>(value * 100.0f + 0.5f);
    else if (_stricmp(name, "vfogsamples") == 0) // ... the sun's shadow samples per cell (1, 4, 8)
        g_giControl.vfogSamples = v;
    else if (_stricmp(name, "vfogvolumes") == 0) // local FogVolumes volumetric GI & sun shadows (0..2)
        g_giControl.vfogVolumes = v;
    else if (_stricmp(name, "ssms") == 0) // Screen Space Multiple Scattering (1 / 0)
        g_giControl.ssms = v;
    else if (_stricmp(name, "ssmsstrength") == 0) // ... intensity factor
        g_giControl.ssmsStrength = static_cast<int>(value * 100.0f + 0.5f);
    else if (_stricmp(name, "ssmsradius") == 0) // ... blur radius blend factor (0.3..0.95)
        g_giControl.ssmsRadius = static_cast<int>(value * 100.0f + 0.5f);
    else if (_stricmp(name, "probefast") == 0) // GI v2's probes: the faster response (MSME) 1 / 0
        g_giControl.probeFast = v;
    else if (_stricmp(name, "farprobes") == 0) // ... the probes' occlusion past 32 m, no cones there 1 / 0
        g_giControl.farProbes = v;
    else if (_stricmp(name, "skyocc") == 0) // the cones' occlusion from the sky only 1 / 0
        g_giControl.skyOcc = v;
    else if (_stricmp(name, "cellaxes") == 0) // the cones' surface test by the cell read 1 / 0
        g_giControl.cellAxes = v;
    else if (_stricmp(name, "pomold") == 0) // the game's parallax occlusion mapping 1 / CryMT's 0
        g_giControl.pomOld = v;
    else if (_stricmp(name, "pbrlite") == 0) // PBR-lite's specular AA and Fresnel 1 / 0
        g_giControl.pbrLite = v, keepGi = true;
    else if (_stricmp(name, "pbrenv") == 0) // PBR-lite: the environment BRDF and horizon on the reflection 1 / 0
        g_giControl.pbrEnv = v, keepGi = true;
    else if (_stricmp(name, "specshadow") == 0) // ... no light's highlight in its shadow 1 / 0
        g_giControl.specShadow = v, keepGi = true;
    else if (_stricmp(name, "envsun") == 0) // ... the environment's sun hidden in the sun's shadow 1 / 0
        g_giControl.envSun = v, keepGi = true;
    else if (_stricmp(name, "pbrenergy") == 0) // ... Illum's energy conservation of the diffuse 1 / 0
        g_giControl.pbrEnergy = v, keepGi = true;
    else if (_stricmp(name, "pbrsmith") == 0) // ... Illum's lights: Smith G and N.L on the highlight 1 / 0
        g_giControl.pbrSmith = v, keepGi = true;
    else if (_stricmp(name, "pbrfresnel") == 0) // ... Illum's lights: the Fresnel per light 1 / 0
        g_giControl.pbrLightFresnel = v, keepGi = true;
    else if (_stricmp(name, "pbrfiles") == 0) // the .pbr companions' roughness and AO on Illum 1 / 0
        g_giControl.pbrFiles = v, keepGi = true;
    else if (_stricmp(name, "truepbr") == 0) // True PBR v2 for .pbr materials 1 / 0
        g_giControl.truePbr = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "skinpbr") == 0) // Pre-integrated skin SSS + dual-lobe GGX 1 / 0
        g_giControl.skinPbr = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "skintrans") == 0) // SkinPBR view-dependent backlighting translucency, percent (0..200; 0 off)
        g_giControl.skinTrans = std::min(std::max(v, 0), 200), keepGi = true;
    else if (_stricmp(name, "skinssss") == 0) // SkinPBR 2-pass screen-space SSS strength/radius, percent (0..200; 0 off)
        g_giControl.skinSsss = std::min(std::max(v, 0), 200), keepGi = true;
    else if (_stricmp(name, "pbremis") == 0) // .pbr emissive (_emis.dds / scalar value) on Illum 1 / 0
        g_giControl.pbrEmis = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "pbremisscale") == 0) // .pbr emissive nits->HDR scale percent (100 = 0.01 HDR/nit)
        g_giControl.pbrEmisScale = std::min(std::max(v, 0), 2000), keepGi = true;
    else if (_stricmp(name, "aa") == 0) // the anti-aliasing mode, GiControl.h kAa*: 0 none, 1 SMAA 1x, 2 the game's
        SetAaMode(v), keepGi = true;      // edge blur, 3 both, 4 DLAA, 5 SMAA's edges, 6 SMAA on the left half
    else if (_stricmp(name, "taafeedback") == 0) // TAA: the history's share, percent (90)
        g_giControl.taaFeedback = v, keepGi = true;
    else if (_stricmp(name, "taagamma") == 0) // TAA: the variance box's half width, percent of sigma (100)
        g_giControl.taaGamma = v, keepGi = true;
    else if (_stricmp(name, "aadebug") == 0) // the temporal AA's parts off: 1 jitter, 2 motion vectors, 3 depth cut-out, 4 all
        g_giControl.aaDebug = v, keepGi = true;
    else if (_stricmp(name, "taastatic") == 0) // TAA: this frame's share on still pixels, percent (5; 0 off)
        g_giControl.taaStatic = v, keepGi = true;
    else if (_stricmp(name, "decallog") == 0) // the next frame's blended draws to d3d12.txt
        g_giControl.decalLog = true, keepGi = true;
    else if (_stricmp(name, "fullopacity") == 0) // opacity under more than 4 lights kept 1 / the engine's 0
        g_giControl.fullOpacity = v, keepGi = true;
    else if (_stricmp(name, "cbufferveg") == 0) // e_cbuffer vs vegetation/sprites: 0 engine, 1 skip veg, 2 skip veg + octree pad, 3 skip nodes
        g_giControl.cbufferVeg = std::min(std::max(v, 0), 3), keepGi = true;
    else if (_stricmp(name, "lighthold") == 0) // lights lost at portals held 1 / 0
        g_giControl.lightHold = v, keepGi = true;
    else if (_stricmp(name, "lightpick") == 0) // more than 32 lights in view: the most important kept 1 / the engine's 0
        g_giControl.lightPick = v, keepGi = true;
    else if (_stricmp(name, "gitest") == 0) // diagnosis: GiControl::giTest
        g_giControl.giTest = v, keepGi = true;
    else if (_stricmp(name, "stream") == 0) // the frame / GI streams (CRYMT_CAPTURE_STREAM, CRYMT_GISTREAM) 1 / 0
        g_giControl.stream = v, keepGi = true;
    else if (_stricmp(name, "panel") == 0) // the panel shown 1 / 0 (tests hide it)
        g_giControl.panel = v != 0, keepGi = true;
    else if (_stricmp(name, "glowaa") == 0) // glow AA: 0 off, 1 temporal clamped, 2 spatial (no trails)
        g_giControl.glowAa = std::min(std::max(v, 0), 2), keepGi = true;
    else if (_stricmp(name, "taasharpen") == 0) // TAA: the output's sharpening 0..100 (50)
        g_giControl.taaSharpen = v, keepGi = true;
    else if (_stricmp(name, "smaa") == 0) // SMAA 1x 1 / no anti-aliasing 0
        SetAaMode(v ? kAaSmaa : kAaOff), keepGi = true;
    else if (_stricmp(name, "suitenv") == 0) // the nanosuit's reflection: x4 x8 x16 x32
        g_giControl.suitEnv = v >= 32 ? 3 : v >= 16 ? 2 : v >= 8 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "envshape") == 0) // ... the environment BRDF's strength, percent (0 25 50 75 100)
        g_giControl.envShape = std::min(std::max(v, 0), 100), keepGi = true;
    else if (_stricmp(name, "cubeownlight") == 0) // the engine cube's light: 0 the main view's GI, 1 its mean, 2 the engine's own
        g_giControl.envCubeOwnLight = std::max(v, 0), keepGi = true;
    else if (_stricmp(name, "cubedown") == 0) // its -Z face in its turn 1 / 0
        g_giControl.envCubeDown = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "envbox") == 0) // the materials' reflections projected on the camera's room 1 / 0
        g_giControl.envBox = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "cuberoomdist") == 0) // the objects' view distance in the cube in a room, percent (10 = the engine's)
        g_giControl.envCubeRoomDist = std::min(std::max(v, 1), 400), keepGi = true;
    else if (_stricmp(name, "matssr") == 0) // SSR on the materials 0 off, 1 on, 2 debug
        g_giControl.matSsr = v, keepGi = true;
    else if (_stricmp(name, "matssrstrength") == 0) // ... its strength (0 .. 4)
        g_giControl.matSsrStrength = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 0), 400), keepGi = true;
    else if (_stricmp(name, "matssredge") == 0) // ... the hits' fade at the screen's borders, percent (1..40)
        g_giControl.matSsrEdge = std::min(std::max(v, 1), 40), keepGi = true;
    else if (_stricmp(name, "matssrsmooth") == 0) // ... rough surfaces' hits smoothed 1 / 0
        g_giControl.matSsrSmooth = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "matssrenc") == 0) // ... the scene as the cube holds it 1, as on the screen 0
        g_giControl.matSsrEnc = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "matssrlight") == 0) // B: the materials' reflections without the engine's light factor 1 / 0
        g_giControl.matSsrLightFree = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "matssrsky") == 0) // the materials' missed rays: the sky from the screen 1 / 0
        g_giControl.matSsrSky = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "matssrtemp") == 0) // the materials' SSR temporal accumulation + GGX jitter 1 / 0
        g_giControl.matSsrTemporal = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "matssrfirst") == 0) // the first-person view's stock materials: 0 screen, 1 cube, 2 B, 3 B lifted
        g_giControl.matSsrFirst = std::min(std::max(v, 0), 3), keepGi = true;
    else if (_stricmp(name, "glossenv") == 0) // A: Illum's gloss map in the reflection's level 1 / 0
        g_giControl.glossEnv = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "gilamps") == 0) // tests: how many of the GI's lamps light the voxels
        g_giControl.giLamps = std::min(std::max(v, 0), kGiLamps), keepGi = true;
    else if (_stricmp(name, "lightareas") == 0) // lamps in VisAreas: the engine's frame tolerance (2 its own)
        g_giControl.lightAreas = std::min(std::max(v, 2), 60), keepGi = true;
    else if (_stricmp(name, "lightportal") == 0) // Test 2 portal-frustum bypass 0 / 1
        g_giControl.lightPortal = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "lightage") == 0) // Test 3 DLF_THIS_AREA_ONLY age window 8..60
        g_giControl.lightAge = std::min(std::max(v, 8), 60), keepGi = true;
    else if (_stricmp(name, "lightcap") == 0) // the 3D engine's lights a frame (0: its own 128)
        g_giControl.lightCap = std::min(std::max(v, 0), 4096), keepGi = true;
    else if (_stricmp(name, "masksun") == 0) // tests: 0 the shadow mask's red taken as the sun's everywhere, as before
        g_giControl.maskSun = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "sssfacet") == 0) // the screen-space shadows' fade on surfaces the sun grazes: the cosine (0: none)
        g_giControl.sssFacet = std::min(std::max(static_cast<int>(value * 1000.0f + 0.5f), 0), 1000), keepGi = true;
    else if (_stricmp(name, "sssfirst") == 0) // the screen-space shadows' longer pass for the first-person view 1 / 0
        g_giControl.sssFirst = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "sssturn") == 0) // tests: their sun turned (azimuth), degrees
        g_giControl.sssTurn = static_cast<int>(std::lround(value * 10.0f)), keepGi = true;
    else if (_stricmp(name, "ssslift") == 0) // ... lifted (elevation), degrees
        g_giControl.sssLift = static_cast<int>(std::lround(value * 10.0f)), keepGi = true;
    else if (_stricmp(name, "sssplanar") == 0) // the screen-space shadows tell planes from edges 1 / 0 (A/B)
        g_giControl.sssPlanar = v, keepGi = true;
    else if (_stricmp(name, "watertest") == 0) // 1: the water's mirrored ray may go below the horizon (A/B)
        g_giControl.waterTest = v, keepGi = true;
    else if (_stricmp(name, "waterfarsky") == 0) // the far water's sky: 0 the screen's, 1 the cube's
        g_giControl.waterFarSky = v, keepGi = true;
    else if (_stricmp(name, "waterblur") == 0) // the water's SSR blur 0..3
        g_giControl.waterBlur = std::min(std::max(v, 0), 3), keepGi = true;
    else if (_stricmp(name, "watershadow") == 0) // sun shadows on water 0..2
        g_giControl.waterShadow = std::min(std::max(v, 0), 2), keepGi = true;
    else if (_stricmp(name, "waterfluid") == 0) // interactive ocean fluid 0..5
        g_giControl.waterFluid = std::min(std::max(v, 0), 5), keepGi = true;
    else if (_stricmp(name, "waterfluidstr") == 0) // water ripples strength percent 50..200
        g_giControl.waterFluidStrength = std::min(std::max(v, 50), 200), keepGi = true;
    else if (_stricmp(name, "waterfluidfoam") == 0) // dynamic wake/ripple foam percent 0..200
        g_giControl.waterFluidFoam = std::min(std::max(v, 0), 200), keepGi = true;
    else if (_stricmp(name, "waterfluidsurf") == 0) // shore surf / shoaling waves 0..3
        g_giControl.waterFluidSurf = std::min(std::max(v, 0), 3), keepGi = true;
    else if (_stricmp(name, "waterfluidsea") == 0) // sea state 0..3 (auto/calm/windy/storm)
        g_giControl.waterFluidSea = std::min(std::max(v, 0), 3), keepGi = true;
    else if (_stricmp(name, "waterfluidrange") == 0) // sim window range 0..4 (32/48/64/96/128 m)
        g_giControl.waterFluidRange = std::min(std::max(v, 0), 4), keepGi = true;
    else if (_stricmp(name, "waterfluidvort") == 0) // vorticity swirl percent 0..200
        g_giControl.waterFluidVort = std::min(std::max(v, 0), 200), keepGi = true;
    else if (_stricmp(name, "waterfluiddamp") == 0) // wave damping 0..2 (long/normal/fast)
        g_giControl.waterFluidDamp = std::min(std::max(v, 0), 2), keepGi = true;
    else if (_stricmp(name, "waterfluidmesh") == 0) // dense 448x640 radial ocean mesh 1/0
        g_giControl.waterFluidMesh = v ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "riverstyle") == 0) // rivers & lakes style 0 vanilla, 1 balanced, 2 ocean
        g_giControl.riverStyle = std::min(std::max(v, 0), 2), keepGi = true;
    else if (_stricmp(name, "matssrweapon") == 0) // ... the weapon: 0 none, 1 exact, 2 the screen as a probe
        g_giControl.matSsrWeapon = v, keepGi = true;
    else if (_stricmp(name, "matssrrough") == 0) // ... the roughness it reaches to (0.1 .. 1)
        g_giControl.matSsrRough = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 10), 100), keepGi = true;
    else if (_stricmp(name, "tonemap") == 0) // tone mapping: 0 the engine's, 1 PBR Neutral, 2 AgX, 3 AgX punchy, 4 ACES Filmic
        g_giControl.tonemap = std::min(std::max(v, 0), 4), keepGi = true;
    else if (_stricmp(name, "tonemapcurve") == 0) // ... shadow contrast / toe: 0..100% (1 -> 100, 0..1 float -> percent)
    {
        int pct = (value > 0.0f && value <= 1.0f) ? static_cast<int>(value * 100.0f + 0.5f) : std::min(std::max(v, 0), 100);
        g_giControl.tonemapCurve = pct, keepGi = true;
    }
    else if (_stricmp(name, "tonemapexp") == 0) // ... its exposure, times its own (0.25 .. 4)
        g_giControl.tonemapExposure = std::min(std::max(static_cast<int>(value * 100.0f + 0.5f), 25), 400), keepGi = true;
    else if (_stricmp(name, "segmark") == 0) // A/B segment marker (tools/prof/ab_run.ps1): keep GI history and panel state
        keepGi = true, activateGi = false;
    else if (_stricmp(name, "cpuopt") == 0) // CPU hot-path + SRV table deduplication (1 default, 0 baseline)
        g_giControl.cpuOpt = v != 0 ? 1 : 0, keepGi = true, activateGi = false;
    else if (_stricmp(name, "cpuopt2") == 0) // CPU bundle 2 (1 default, 0 baseline over bundle 1)
        g_giControl.cpuOpt2 = v != 0 ? 1 : 0, keepGi = true, activateGi = false;
    else if (_stricmp(name, "rtopt") == 0) // RT engine hot-paths (1 default, 0 baseline over bundles 1+2)
        g_giControl.rtOpt = v != 0 ? 1 : 0, keepGi = true, activateGi = false;
    else if (_stricmp(name, "giopt") == 0) // Full GI optimisation (occOnly cones + skip idle L1 with 6-dir): 1 / 0
        g_giControl.giOpt = v != 0 ? 1 : 0, keepGi = true, activateGi = false;
    else if (_stricmp(name, "todvox") == 0) // relight off-screen voxels on sun / time-of-day change: 1 / 0
        g_giControl.todVox = v != 0 ? 1 : 0, keepGi = true, activateGi = false;
    else if (_stricmp(name, "probeview") == 0) // probe debug view: 0 off, 1..5 cascades 0..4, 6 cascade 0 distances
        g_giControl.probeView = std::min(std::max(v, 0), 6), keepGi = true, activateGi = false;
    else if (_stricmp(name, "voxsky") == 0) // voxel sky fill from g_PS_SkyColor 1 / sun*skyFill 0
        g_giControl.voxSky = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "voxsun") == 0) // voxel sun shadow cascades + coarse march fallback 1 / single level 0
        g_giControl.voxSun = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "probeleak") == 0) // probe anti-leak (Chebyshev 0.001 + VisArea + relocation reset) 1 / old 0
        g_giControl.probeLeak = v != 0 ? 1 : 0;
    else if (_stricmp(name, "voxbounce") == 0) // voxel 2nd bounce from DDGI probes (0..50% or 0..0.5; <0 resets to default)
    {
        if (v < 0)
            g_giControl.voxBounce = -1;
        else
        {
            const int pct = (value > 0.0f && value <= 1.0f) ? static_cast<int>(value * 100.0f + 0.5f) : v;
            g_giControl.voxBounce = std::min(std::max(pct, 0), 50);
        }
        keepGi = true;
    }
    else if (_stricmp(name, "gibend") == 0) // giBendTex wind reprojection in gi.hlsl::filter() 1 / 0
        g_giControl.giBend = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "gileafnorm") == 0) // stable foliage orientation in gi.hlsl::trace() 1 / 0
        g_giControl.giLeafNorm = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "foliageopacity") == 0) // voxel foliage opacity (5..100% or 0.05..1.0)
    {
        const int pct = (value > 0.0f && value <= 1.0f) ? static_cast<int>(value * 100.0f + 0.5f) : v;
        g_giControl.foliageOpacity = std::min(std::max(pct, 5), 100), keepGi = true;
    }
    else if (_stricmp(name, "voxinherit") == 0) // entered voxel cells inherit from level l+1 1 / zero 0
        g_giControl.voxInherit = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "probeinit") == 0) // new (!valid) probes inherit from c+1 + 1-probe edge margin 1 / 0
        g_giControl.probeInit = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "matssrspecocc") == 0) // Lagarde cubemap specular occlusion: 0 off, 1 on, 2 strong
        g_giControl.matSsrSpecOcc = std::min(std::max(v, 0), 2), keepGi = true;
    else if (_stricmp(name, "matssrvoxel") == 0) // half-res voxel specular cone in matssr.hlsl: 1 on, 0 off
        g_giControl.matSsrVoxel = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "envground") == 0) // optional outdoor ground-plane parallax (R.z < 0): 0 off, 1 on
        g_giControl.envGround = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "envpool") == 0) // LRU pool of VisArea room env probes 1 / cam cube 0
        g_giControl.envPool = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "envroomgi") == 0) // local DDGI probe GI at fixed room probe center inside cube 1 / old 0
        g_giControl.envRoomGi = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "envcontact") == 0) // BoxProject contact-hardening mip modulation 1 / off 0
        g_giControl.envContact = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "voxnormals") == 0) // Stage 2B geometric voxel normals 1 / off 0
        g_giControl.voxNormals = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "probehires0") == 0) // Stage 2B 14x14 cascade-0 DDGI depth tiles 1 / 8x8 0
        g_giControl.probeHiRes0 = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "voxcascfix") == 0) // Adaptive cascade cone start/step/self-occ + L3 backfill/projection 1 / old 0
        g_giControl.voxCascFix = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "ginormbilat") == 0) // Normal-aware bilateral GI filter & upsample 1 / off 0
        g_giControl.giNormBilat = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "voxterrain") == 0) // CTerrain 256x256 heightmap injection into voxels 1 / off 0
        g_giControl.voxTerrain = v != 0 ? 1 : 0, keepGi = true;
    else if (_stricmp(name, "corepin") == 0) // Live thread placement switch: 0 off, 1 primaryLP, 2 fullMask+idealLP
        CryMTCorePinSetMode(v), keepGi = true, activateGi = false;
    else if (_stricmp(name, "fillsyncopt") == 0) // Live mid-frame fill sync switch: 0 baseline, 1 optimized
        CryMTFillSyncSetMode(v), keepGi = true, activateGi = false;
    else if (_stricmp(name, "particlemerge") == 0) // Live particle object merge hash table: 0 original (default), 1 hash
        CryMTParticleMergeSetMode(v), keepGi = true, activateGi = false;
    else if (_stricmp(name, "gpuopt") == 0) // Live native-res MatSSR tile early-outs: 0 baseline, 1 optimized
        g_giControl.gpuOpt = v != 0 ? 1 : 0, keepGi = true, activateGi = false;
    else if (_stricmp(name, "clouds") == 0) // Volumetric clouds: 0 off, 1 auto (level/material), 2 manual (<0: env)
        g_giControl.clouds = v < 0 ? -1 : std::min(std::max(v, 0), 2), keepGi = true;
    else if (_stricmp(name, "cloudfull") == 0) // Full-frame clouds (no 1/4 checkerboard): 1/0 (<0: env)
        g_giControl.cloudFull = v < 0 ? -1 : (v ? 1 : 0), keepGi = true;
    else if (_stricmp(name, "cloudquality") == 0) // Cloud quality preset: 0 medium (32->64), 1 high (48->96), 2 ultra (64->128), <0 env
        g_giControl.cloudQuality = v < 0 ? -1 : std::min(std::max(v, 0), 2), keepGi = true;
    else if (_stricmp(name, "cloudlut") == 0) // Optional 128^3 R8 cloud noise LUT: 1 on, 0 procedural reference (<0: env)
        g_giControl.cloudLut = v < 0 ? -1 : (v ? 1 : 0), keepGi = true;
    else if (_stricmp(name, "cloudsteps") == 0) // Debug ray step override: 0 preset/material, 16..128 fixed base steps
        g_giControl.cloudSteps = v <= 0 ? 0 : std::min(std::max(v, 16), 128), keepGi = true;
    else if (_stricmp(name, "cloudhide") == 0) // Hide vanilla CRECloud + DistanceClouds.cfx: 1/0 (<0: env)
        g_giControl.cloudHideVanilla = v < 0 ? -1 : (v ? 1 : 0), keepGi = true;
    else if (_stricmp(name, "cloudcov") == 0) // Cloud coverage 0..1 (or 1..100%), <0 resets to preset/material
        g_giControl.cloudCoverage = value < 0.0f ? -1.0f : std::min(std::max(value > 1.0f ? value * 0.01f : value, 0.0f), 1.0f), keepGi = true;
    else if (_stricmp(name, "cloudbase") == 0) // Cloud base height m (200..6000), <0 resets
        g_giControl.cloudBase = value < 0.0f ? -1.0f : std::min(std::max(value, 200.0f), 6000.0f), keepGi = true;
    else if (_stricmp(name, "cloudthick") == 0) // Cloud thickness m (200..7000), <0 resets
        g_giControl.cloudThick = value < 0.0f ? -1.0f : std::min(std::max(value, 200.0f), 7000.0f), keepGi = true;
    else if (_stricmp(name, "clouddens") == 0) // Cloud density/extinction per km (0..8), <0 resets
        g_giControl.cloudDensity = value < 0.0f ? -1.0f : std::min(std::max(value, 0.0f), 8.0f), keepGi = true;
    else if (_stricmp(name, "cloudlight") == 0) // Cloud sunlight multiplier (0..3), <0 resets
        g_giControl.cloudLight = value < 0.0f ? -1.0f : std::min(std::max(value, 0.0f), 3.0f), keepGi = true;
    else if (_stricmp(name, "cloudwind") == 0) // Cloud max wind speed m/s (0..80), <0 resets
        g_giControl.cloudWind = value < 0.0f ? -1.0f : std::min(std::max(value, 0.0f), 80.0f), keepGi = true;
    else if (_stricmp(name, "cloudreset") == 0) // Clear all manual cloud overrides back to auto preset/material
    {
        g_giControl.cloudCoverage = -1.0f;
        g_giControl.cloudBase = -1.0f;
        g_giControl.cloudThick = -1.0f;
        g_giControl.cloudDensity = -1.0f;
        g_giControl.cloudLight = -1.0f;
        g_giControl.cloudWind = -1.0f;
        g_giControl.cloudSteps = 0;
        keepGi = true;
    }
    else if (_stricmp(name, "fpslimit") == 0) // Live frame limiter override for benchmarks (0 = uncapped, 10..1000 = cap)
    {
        g_fpsLimitAuto = false;
        g_fpsLimit = (value >= 10.0f && value <= 1000.0f) ? static_cast<double>(value) : 0.0;
        keepGi = true, activateGi = false;
    }
    else
        known = false;
    if (activateGi)
        g_giControl.active = true;
    if (!keepGi) // the GI's history starts over (not for the picture's last steps)
        g_giControl.resetSerial++;
    FocusLog("frame %llu: crymt_gictl %s %.3f%s", static_cast<unsigned long long>(g_frame), name, value, known ? "" : " (unknown name)");
}

void RunTestCommands()
{
    CommandQueue& q = g_startCommands.text[g_startCommands.next] ? g_startCommands : g_testCommands;
    if (!q.text[q.next])
        return;
    const DWORD now = GetTickCount();
    if (!q.last)
        q.last = now;
    if (q.waitLevel)
    {
        if (ScenesDone() < q.waitFrom + 100 && now - q.last < 120000)
            return;
        FocusLog("frame %llu: test commands: level running (scenes %llu)", static_cast<unsigned long long>(g_frame),
                 static_cast<unsigned long long>(ScenesDone()));
        q.waitLevel = false;
        q.last = now;
    }
    if (now - q.last < (q.hasDelay ? q.delayMs : static_cast<DWORD>(q.interval) * 1000))
        return;
    q.last = now;
    q.hasDelay = false;
    char command[1024];
    size_t n = 0;
    while (q.text[q.next] && q.text[q.next] != ';' && n + 1 < sizeof(command))
        command[n++] = q.text[q.next++];
    command[n] = 0;
    if (q.text[q.next] == ';')
        q.next++;
    if (_strnicmp(command, "crymt_wait ", 11) == 0)
    {
        q.hasDelay = true;
        q.delayMs = static_cast<DWORD>(atof(command + 11) * 1000.0);
        return;
    }
    if (_stricmp(command, "crymt_waitlevel") == 0)
    {
        q.waitLevel = true;
        q.waitFrom = ScenesDone();
        return;
    }
    // The game's edge blur goes off ("r_UseEdgeAA 0": the loader's in DLAA mode, CryMT's own at the start with the D3D12
    // back end) only where CryMT's anti-aliasing replaces it: the back end runs and its mode has no edge blur (DLAA where
    // DLSS started, else SMAA 1x). On D3D10, or with CRYMT_SMAA=0 and no DLSS, the game keeps its own anti-aliasing.
    // CryMT's own test commands: crymt_statsreset counts the census from here on (a test's place, not the session). Before a
    // test's quit the logs are written: the frame log otherwise keeps only whole blocks of 3000 frames (the DLL's detach
    // does not run its writes at the game's quit).
    // crymt_contact <0|1|2>: the contact shadows' mode as the panel sets it (off, the old 12 steps, Bend's screen-space
    // shadows); crymt_capture <frames>: that many back buffers as the capture key (logs\play\key_*): A/B in one run.
    if (_strnicmp(command, "crymt_contact ", 14) == 0)
    {
        g_giControl.contact = atoi(command + 14);
        g_giControl.active = true;
        FocusLog("frame %llu: contact shadows mode %d", static_cast<unsigned long long>(g_frame), g_giControl.contact.load());
        return;
    }
    if (_strnicmp(command, "crymt_sssreach ", 15) == 0)
    {
        g_giControl.sssReach = atoi(command + 15);
        g_giControl.active = true;
        FocusLog("frame %llu: screen-space shadows reach %d m", static_cast<unsigned long long>(g_frame), g_giControl.sssReach.load());
        return;
    }
    if (_strnicmp(command, "crymt_watercube ", 16) == 0) // the ocean's reflection 1 from the env cube, 0 planar (the cvar apart)
    {
        g_giControl.waterCube = atoi(command + 16);
        g_giControl.active = true;
        FocusLog("frame %llu: water cube %d", static_cast<unsigned long long>(g_frame), g_giControl.waterCube.load());
        return;
    }
    if (_stricmp(command, "crymt_pbrscan") == 0) // the .pbr companions again (an editor import while it runs)
    {
        FocusLog("frame %llu: crymt_pbrscan scheduled (async)", static_cast<unsigned long long>(g_frame));
        PbrScanAsync();
        return;
    }
    if (_strnicmp(command, "crymt_envmode ", 14) == 0) // the materials' reflection: 0 the game's maps, 1 the voxel cube, 2 the engine's
    {
        g_giControl.env = std::min(std::max(atoi(command + 14), 0), 2);
        g_giControl.active = true;
        FocusLog("frame %llu: materials' reflection mode %d", static_cast<unsigned long long>(g_frame), g_giControl.env.load());
        return;
    }
    if (_strnicmp(command, "crymt_envcubecull ", 18) == 0) // the engine's cube faces' culling: 0 the engine's, 1 none, 2 inverted, 3 per face
    {
        g_giControl.envCubeCull = std::min(std::max(atoi(command + 18), 0), 3);
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube culling %d", static_cast<unsigned long long>(g_frame), g_giControl.envCubeCull.load());
        return;
    }
    if (_strnicmp(command, "crymt_envcubemip ", 17) == 0) // the water reads the engine cube's HDR copy at this level (-1 auto)
    {
        g_giControl.envCubeMip = std::min(std::max(atoi(command + 17), -1), 8);
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube mip %d", static_cast<unsigned long long>(g_frame), g_giControl.envCubeMip.load());
        return;
    }
    if (_strnicmp(command, "crymt_envcubeents ", 18) == 0) // entities (clouds, vehicles, characters) in the engine cube 1 / 0
    {
        g_giControl.envCubeEntities = atoi(command + 18) != 0 ? 1 : 0;
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube entities %d", static_cast<unsigned long long>(g_frame), g_giControl.envCubeEntities.load());
        return;
    }
    if (_strnicmp(command, "crymt_envcubeblend ", 19) == 0) // 0 a new face replaces, 1 half, 2 a quarter
    {
        g_giControl.envCubeBlend = std::min(std::max(atoi(command + 19), 0), 2);
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube blending %d", static_cast<unsigned long long>(g_frame), g_giControl.envCubeBlend.load());
        return;
    }
    if (_strnicmp(command, "crymt_voxsnap ", 14) == 0) // the voxel grid's geometry levels to a file (tools/prof/voxsnap_diff.py)
    {
        Dx12VoxSnap(command + 14);
        FocusLog("frame %llu: voxel snapshot '%s' asked", static_cast<unsigned long long>(g_frame), command + 14);
        return;
    }
    // crymt_testcrash (tests of the crash path: the fault log, the minidump, the report): an access violation on main.
    if (_stricmp(command, "crymt_testcrash") == 0)
    {
        FocusLog("frame %llu: crymt_testcrash", static_cast<unsigned long long>(g_frame));
        *static_cast<volatile int*>(nullptr) = 0;
        return;
    }
    if (_stricmp(command, "crymt_cubepic") == 0) // the engine's cube as one picture (as Num0)
    {
        Dx12DumpEngineCube();
        FocusLog("frame %llu: engine cube picture asked; cube at %.1f %.1f %.1f", static_cast<unsigned long long>(g_frame), g_envCubePos[0],
                 g_envCubePos[1], g_envCubePos[2]);
        return;
    }
    if (_strnicmp(command, "crymt_envcuberate ", 18) == 0) // the engine's cube: frames per face (1..8)
    {
        g_giControl.envCubeRate = std::min(std::max(atoi(command + 18), 0), 8); // 0 automatic
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube a face every %d frames", static_cast<unsigned long long>(g_frame), g_giControl.envCubeRate.load());
        return;
    }
    if (_strnicmp(command, "crymt_watersky ", 15) == 0) // the cube's brightness on the water
    {
        g_giControl.waterSky = static_cast<float>(atof(command + 15));
        g_giControl.active = true;
        FocusLog("frame %llu: water sky %.2f", static_cast<unsigned long long>(g_frame), g_giControl.waterSky.load());
        return;
    }
    // crymt_gictl <name> <value> (shared with IConsole registration below).
    if (_strnicmp(command, "crymt_gictl ", 12) == 0)
    {
        char name[32] = {};
        float value = 0;
        if (sscanf_s(command + 12, "%31s %f", name, static_cast<unsigned>(sizeof(name)), &value) == 2)
            ApplyGiCtlCommand(name, value);
        return;
    }
    if (_strnicmp(command, "crymt_envcubeclouds ", 20) == 0) // clouds in the engine cube 1 / 0
    {
        g_giControl.envCubeClouds = atoi(command + 20) != 0 ? 1 : 0;
        g_giControl.active = true;
        FocusLog("frame %llu: engine cube clouds %d", static_cast<unsigned long long>(g_frame), g_giControl.envCubeClouds.load());
        return;
    }
    if (_strnicmp(command, "crymt_sssweapon ", 16) == 0) // the panel's list index: 0.5% 2% 5% 10% 20%
    {
        g_giControl.sssWeapon = atoi(command + 16);
        g_giControl.active = true;
        FocusLog("frame %llu: screen-space shadows weapon thickness index %d", static_cast<unsigned long long>(g_frame), g_giControl.sssWeapon.load());
        return;
    }
    if (_strnicmp(command, "crymt_dlsspreset ", 17) == 0) // the panel's DLAA model row: 0 K, 1 J, 2 L, 3 M, 4 F, 5 E
    {
        g_giControl.dlssPreset = atoi(command + 17);
        FocusLog("frame %llu: DLAA model index %d", static_cast<unsigned long long>(g_frame), g_giControl.dlssPreset.load());
        return;
    }
    if (_strnicmp(command, "crymt_dlsscompare ", 18) == 0) // the panel's comparison row: -1 off, else the right half's model index
    {
        g_giControl.dlssCompare = atoi(command + 18);
        FocusLog("frame %llu: DLAA model comparison %d", static_cast<unsigned long long>(g_frame), g_giControl.dlssCompare.load());
        return;
    }
    if (_strnicmp(command, "crymt_capture ", 14) == 0)
    {
        if (g_origPresent10) // the stock D3D10 path (CRYMT_CAPTURE_D3D10=1)
            g_cap10Now = atoi(command + 14);
        else
            Dx12CaptureNow(atoi(command + 14), (g_giControl.enabled ? 1 : 0) | (g_giControl.contact != 0 ? 4 : 0));
        FocusLog("frame %llu: capture (contact shadows mode %d)", static_cast<unsigned long long>(g_frame), g_giControl.contact.load());
        return;
    }
    if (_stricmp(command, "crymt_statsreset") == 0)
    {
        FocusLog("frame %llu: census counts reset", static_cast<unsigned long long>(g_frame));
        D3DLayerResetStats();
        CryMTParticleMergeResetStats();
        CryMTFillSyncResetStats();
        g_envCubeFaces = g_envCubeTicks = g_envCubeRoomFaces = 0; // the cube's cost from here (crymt_stats "ms a render")
        return;
    }
    if (_stricmp(command, "quit") == 0)
    {
        WriteStats();
        if (g_frameLogOn)
        {
            WriteFrameLog();
            if (g_mode == 2)
                WriteDetailLog();
        }
    }
    if (_stricmp(command, "r_UseEdgeAA 0") == 0 && (!D3DLayerPacketsAvailable() || AaEdge(Dx12AaMode()) || g_editor))
    {
        SetupLog(g_editor                    ? "r_UseEdgeAA 0 skipped: the editors keep their edge blur (grey flicker in game mode without it)"
                 : D3DLayerPacketsAvailable() ? "r_UseEdgeAA 0 skipped: the anti-aliasing mode keeps the game's edge blur"
                                              : "r_UseEdgeAA 0 skipped: no D3D12 back end, the game's own anti-aliasing stays");
        return;
    }
    ConsoleCommand(command);
}

// The panel's keys (CRYMT_GI_KEYS=1, the launcher's in-game keys): the numpad on main while the game has focus (NumLock
// on), passed to the panel's item table (D3D12Backend.cpp, Device::PanelKey: tabs, rows, values; GiControl.h holds
// them, the back end applies them and draws the panel); Num+/Num- the time of day +/- 1 hour. CRYMT_GI_STARTTIME sets the
// time once 300 world frames in (a level sets its own after the start configs), CRYMT_GI_TIMESPEED the fast speed in
// game hours per second.
// The time of day goes through ITimeOfDay (gEnv->p3DEngine (+0x40) vtable 161 GetTimeOfDay; SetTime slot 3, GetTime 4,
// Mod SDK order, as e_time_of_day's change callback 0x3012CD50 calls it). The cvar itself keeps the last value set, and
// e_time_of_day_speed (fAnimSpeed) does not run the clock on a level that keeps it paused, so the fast mode moves the
// time itself each frame.
bool g_giKeys;
float g_giStartTime = -1.0f, g_giTimeSpeed = 0.3f;
bool g_giKeyDown[24];
LARGE_INTEGER g_giLastTick;
std::atomic<ULONGLONG> g_giPreUpdateMs{0};

void* TimeOfDayObject()
{
    const auto* env = EngineEnv();
    void* engine = env ? *reinterpret_cast<void* const*>(env + 0x40) : nullptr;
    return engine ? reinterpret_cast<void* (*)(void*)>((*reinterpret_cast<void* const* const*>(engine))[161])(engine) : nullptr;
}

float GetTimeOfDay()
{
    void* tod = TimeOfDayObject();
    return tod ? reinterpret_cast<float (*)(void*)>((*reinterpret_cast<void* const* const*>(tod))[4])(tod) : -1.0f;
}

// force: everything recomputed at once (a jump; costs about 15 ms a call), else as the cvar's callback does.
void SetTimeOfDay(float hours, bool force = true)
{
    if (void* tod = TimeOfDayObject())
    {
        if (g_mode == 2 && g_async && GetCurrentThreadId() == g_mainThread)
        {
            if (force)
                WaitIdle(437);
            else
                WaitShadowPrep();
        }
        reinterpret_cast<void (*)(void*, float, bool)>((*reinterpret_cast<void* const* const*>(tod))[3])(tod, hours, force);
    }
}

void GiHotkeys()
{
    ApplyFullOpacity(); // the panel's "decals, glass under >4 lights" (main, once a frame)
    ApplyLightAreas();
    ApplyLightPortal();
    ApplyLightAge();
    ApplyLightCap();
    ApplySsaoOff();
    if (!g_giKeys)
        return;
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    const float dt = g_giLastTick.QuadPart ? static_cast<float>(now.QuadPart - g_giLastTick.QuadPart) / static_cast<float>(freq.QuadPart) : 0.0f;
    g_giLastTick = now;
    if (g_giStartTime >= 0 && g_frame >= 300)
    {
        SetTimeOfDay(g_giStartTime);
        g_giStartTime = -1.0f;
    }
    float hours = GetTimeOfDay();
    if (g_giControl.fastTime && hours >= 0 && dt > 0 && dt < 0.5f)
    {
        hours += g_giTimeSpeed * dt;
        hours = hours >= 24.0f ? hours - 24.0f : hours;
        SetTimeOfDay(hours, false);
    }
    g_giControl.timeOfDay = hours;
    // e_gsm_cache: Cry3DEngine's CVars object (*0x3022B8E0) +0x368, a float (registered at 0x3012DDF0 with its default in
    // xmm3; read as an int it was never 1, so the old panel key sent "e_gsm_cache 1" every time). The value the loader /
    // launcher set at the start is the panel's default.
    if (ModuleAtOwnBase(L"Cry3DEngine.dll"))
        if (const auto cvars = *reinterpret_cast<const uintptr_t*>(0x3022B8E0))
        {
            g_giControl.gsmCache = *reinterpret_cast<const float*>(cvars + 0x368) > 0.5f ? 1 : 0;
            if (g_giControl.gsmDefault < 0 && g_frame >= 120)
                g_giControl.gsmDefault = g_giControl.gsmCache.load();
        }
    // The panel's keys (Device::PanelKey: Num/ show / hide, Num7 / Num9 tab, Num8 / Num2 row, Num4 / Num6 value, Num5
    // default; the arrows and the value keys repeat while held) and the time of day on Num+ / Num- on any tab.
    struct Key
    {
        int vk, action; // action < 0: the time of day -1 later, -2 earlier
        bool repeat;
    };
    static const Key kKeys[] = {{VK_DIVIDE, kPanelShow, false},  {VK_NUMPAD7, kPanelTabPrev, false}, {VK_NUMPAD9, kPanelTabNext, false},
                                {VK_NUMPAD8, kPanelUp, true},     {VK_NUMPAD2, kPanelDown, true},     {VK_NUMPAD4, kPanelLess, true},
                                {VK_NUMPAD6, kPanelMore, true},   {VK_NUMPAD5, kPanelDefault, false}, {VK_ADD, -1, false},
                                {VK_SUBTRACT, -2, false},         {VK_NUMPAD0, -3, false}};
    static ULONGLONG downSince[std::size(kKeys)], lastRepeat[std::size(kKeys)];
    g_giControl.numLockOff = (GetKeyState(VK_NUMLOCK) & 1) == 0;
    {
        static bool logged;
        if (!logged)
        {
            logged = true;
            FocusLog("GiHotkeys active (editor=%d, numLockOff=%d)", g_editor ? 1 : 0, g_giControl.numLockOff.load() ? 1 : 0);
        }
    }
    const bool focus = GameHasFocus();
    const ULONGLONG ms = GetTickCount64();
    for (size_t i = 0; i < std::size(kKeys); i++)
    {
        const bool down = focus && (GetAsyncKeyState(kKeys[i].vk) & 0x8000) != 0;
        bool fire = false;
        if (down && !g_giKeyDown[i])
        {
            fire = true;
            downSince[i] = lastRepeat[i] = ms;
        }
        else if (down && kKeys[i].repeat && ms - downSince[i] > 400 && ms - lastRepeat[i] >= 110)
        {
            fire = true;
            lastRepeat[i] = ms;
        }
        g_giKeyDown[i] = down;
        if (!fire)
            continue;
        if (kKeys[i].action >= 0)
            Dx12PanelKey(kKeys[i].action);
        else if (kKeys[i].action == -3)
        {
            // Num0: the engine's cube as one picture; where it was drawn against the view camera (ISystem slot 0x280/8).
            Dx12DumpEngineCube();
            float view[3] = {};
            if (auto* sys = *reinterpret_cast<uint8_t**>(0x382E6A98))
            {
                auto* cam = reinterpret_cast<const float* (*)(void*)>((*reinterpret_cast<void***>(sys))[0x280 / 8])(sys);
                view[0] = cam[3], view[1] = cam[7], view[2] = cam[11];
            }
            FocusLog("frame %llu: engine cube picture asked; cube at %.1f %.1f %.1f, view camera at %.1f %.1f %.1f", static_cast<unsigned long long>(g_frame),
                     g_envCubePos[0], g_envCubePos[1], g_envCubePos[2], view[0], view[1], view[2]);
        }
        else if (const float tod = g_giControl.timeOfDay; tod >= 0)
        {
            const float t = tod + (kKeys[i].action == -1 ? 1.0f : -1.0f);
            SetTimeOfDay(t >= 24.0f ? t - 24.0f : t < 0.0f ? t + 24.0f : t);
        }
        FocusLog("frame %llu: panel key %d", static_cast<unsigned long long>(g_frame), kKeys[i].vk);
    }
}

void GiHotkeysFallback()
{
    if (!g_giKeys)
        return;
    const ULONGLONG now = GetTickCount64();
    if (now - g_giPreUpdateMs.load(std::memory_order_relaxed) > 50)
        GiHotkeys();
}

// CRYMT_GI_TIMESWEEP=from,to,frames (tests): the time of day goes from `from` to `to` hours over world frames 0..frames
// (then stays), by the frame counter, so every run of a timedemo has the same time at the same frame.
void TimeSweep()
{
    // CRYMT_TODJUMPS=N (tests): every N world frames from frame 300 the time of day jumps +1 hour with everything
    // recomputed at once, as the panel's Num+ does (the user's device removal on 2026-11-11 came after such presses).
    static const int jumpEvery = [] {
        wchar_t v[16] = {};
        return GetEnvironmentVariableW(L"CRYMT_TODJUMPS", v, 16) ? _wtoi(v) : 0;
    }();
    if (jumpEvery > 0 && g_frame >= 300 && g_frame % jumpEvery == 0)
    {
        const float t = GetTimeOfDay() + 1.0f;
        if (t > 0.0f)
            SetTimeOfDay(t >= 24.0f ? t - 24.0f : t);
    }
    static int state = 0; // 0 unread, 1 on, 2 off
    static float from, to, frames;
    if (state == 0)
    {
        char text[64] = {};
        state = GetEnvironmentVariableA("CRYMT_GI_TIMESWEEP", text, sizeof(text)) && sscanf_s(text, "%f,%f,%f", &from, &to, &frames) == 3 && frames > 0 ? 1 : 2;
    }
    if (state != 1)
        return;
    const float t = static_cast<float>(g_frame) / frames;
    SetTimeOfDay(from + (to - from) * (t > 1.0f ? 1.0f : t), false);
}

// CRYMT_CAPTURE_D3D10=1 (tests on the D3D10 path: CRYMT_MODE=0 for the stock renderer, or mode 2 without CRYMT_D3D12):
// the world frames CRYMT_CAPTURE_FRAME lists, CRYMT_CAPTURE_COUNT from each (8), read back at the swap chain's Present
// into logs\play\<CRYMT_CAPTURE_TAG>_w<window>_c<n>.ppm, as the D3D12 back end's capture names them: stock references
// for the same timedemo frames. Without CRYMT_CAPTURE_FRAME: "crymt_capture <frames>" writes them (window 1, 2, ...).
using Present10Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
struct Capture10
{
    std::vector<uint64_t> starts;
    size_t window = 0;
    int count = 8, done = 0;
    char tag[64] = "capture";
};
Capture10 g_cap10;

void Capture10Write(IDXGISwapChain* sc, size_t window, int index)
{
    ID3D10Texture2D* back = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D10Texture2D), reinterpret_cast<void**>(&back))) || !back)
        return;
    D3D10_TEXTURE2D_DESC d{};
    back->GetDesc(&d);
    ID3D10Device* dev = nullptr;
    back->GetDevice(&dev);
    const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    d.Usage = D3D10_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D10_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D10Texture2D* staging = nullptr;
    if (dev && d.SampleDesc.Count == 1 && SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &staging)) && staging)
    {
        dev->CopyResource(staging, back);
        D3D10_MAPPED_TEXTURE2D m{};
        if (SUCCEEDED(staging->Map(0, D3D10_MAP_READ, 0, &m)))
        {
            char path[MAX_PATH];
            snprintf(path, sizeof(path), "%s%s_w%zu_c%d.ppm", CryMTCapture("").c_str(), g_cap10.tag, window + 1, index + 1);
            FILE* f = nullptr;
            if (fopen_s(&f, path, "wb") == 0 && f)
            {
                fprintf(f, "P6\n%u %u\n255\n", d.Width, d.Height);
                std::vector<uint8_t> row(static_cast<size_t>(d.Width) * 3);
                for (UINT y = 0; y < d.Height; y++)
                {
                    const uint8_t* src = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
                    for (UINT x = 0; x < d.Width; x++)
                    {
                        row[x * 3] = src[x * 4 + (bgra ? 2 : 0)];
                        row[x * 3 + 1] = src[x * 4 + 1];
                        row[x * 3 + 2] = src[x * 4 + (bgra ? 0 : 2)];
                    }
                    fwrite(row.data(), 1, row.size(), f);
                }
                fclose(f);
            }
            staging->Unmap(0);
        }
        staging->Release();
    }
    if (dev)
        dev->Release();
    back->Release();
}

HRESULT STDMETHODCALLTYPE Present10Hook(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    Capture10& c = g_cap10;
    if (g_cap10Now.load(std::memory_order_relaxed) > 0)
    {
        Capture10Write(sc, c.window, c.done++);
        if (g_cap10Now.fetch_sub(1, std::memory_order_relaxed) == 1)
        {
            c.done = 0;
            c.window++;
        }
    }
    else if (c.window < c.starts.size() && g_frame >= c.starts[c.window])
    {
        Capture10Write(sc, c.window, c.done);
        if (++c.done >= c.count)
        {
            c.done = 0;
            c.window++;
        }
    }
    return reinterpret_cast<Present10Fn>(g_origPresent10)(sc, sync, flags);
}

void Capture10Install()
{
    static int state = 0; // 0 unread, 1 waiting for the swap chain, 2 done or off
    if (state == 2)
        return;
    if (state == 0)
    {
        char text[256] = {};
        if (!GetEnvironmentVariableA("CRYMT_CAPTURE_D3D10", text, sizeof(text)) || strcmp(text, "0") == 0)
        {
            state = 2;
            return;
        }
        text[0] = 0;
        GetEnvironmentVariableA("CRYMT_CAPTURE_FRAME", text, sizeof(text));
        for (const char* q = text; *q;)
        {
            g_cap10.starts.push_back(static_cast<uint64_t>(atof(q)));
            while (*q && *q != ',')
                q++;
            if (*q == ',')
                q++;
        }
        if (GetEnvironmentVariableA("CRYMT_CAPTURE_COUNT", text, sizeof(text)))
            g_cap10.count = atoi(text);
        if (GetEnvironmentVariableA("CRYMT_CAPTURE_TAG", text, sizeof(text)))
            strcpy_s(g_cap10.tag, text);
        state = 1;
    }
    const auto* env = EngineEnv();
    const uintptr_t renderer = env ? *reinterpret_cast<const uintptr_t*>(env + 0x18) : 0; // gEnv->pRenderer
    auto* unk = renderer ? *reinterpret_cast<IUnknown**>(renderer + kSwapChainOffset) : nullptr;
    IDXGISwapChain* sc = nullptr;
    if (!unk || FAILED(unk->QueryInterface(__uuidof(IDXGISwapChain), reinterpret_cast<void**>(&sc))) || !sc)
        return;
    PatchVtableSlot(*reinterpret_cast<uintptr_t*>(sc), 8, &g_origPresent10, reinterpret_cast<const void*>(&Present10Hook));
    sc->Release();
    SetupLog("capture: D3D10 Present hooked");
    state = 2;
}

// Installed at Cry3DEngine load (OnDll) and kept here as an idempotent fallback for late-mode hooks.
void InstallParticleRays()
{
    static bool tried;
    if (tried || g_mode != 2)
        return;
    tried = true;
    int patched = 0;
    for (uintptr_t site : kParticleRaySites)
        patched += RedirectCall(site, kParticleRayFn, reinterpret_cast<const void*>(&ParticleRayHook));
    char line[128];
    sprintf_s(line, "particle object rays: %s on the render thread; %d of 2 call sites", g_particleObjectRays ? "kept (CRYMT_PARTICLERAYS=1)" : "off, terrain only", patched);
    SetupLog(line);
}

void CmdPbrScan(void*)
{
    PbrScanAsync();
    FocusLog("console: crymt_pbrscan scheduled (async)");
}

void CmdGiCtl(void* args)
{
    if (!args)
        return;
    void* const* const vtbl = *reinterpret_cast<void* const* const*>(args);
    using GetArgCountFn = int (*)(const void*);
    using GetArgFn = const char* (*)(const void*, int);
    const int argc = reinterpret_cast<GetArgCountFn>(vtbl[0])(args);
    if (argc < 3)
    {
        FocusLog("console: crymt_gictl expects <name> <value> (got %d args)", argc);
        return;
    }
    const char* name = reinterpret_cast<GetArgFn>(vtbl[1])(args, 1);
    const char* valStr = reinterpret_cast<GetArgFn>(vtbl[1])(args, 2);
    if (!name || !name[0] || !valStr || !valStr[0])
        return;
    ApplyGiCtlCommand(name, strtof(valStr, nullptr));
}

// Register CryMT commands directly with IConsole (slot 29 = AddCommand in Mod SDK IConsole.h / CryAction.dll) so
// both the game console and Sandbox X (CRYMT_EDITOR=1) recognize them interactively.
void RegisterCryMTConsoleCommands()
{
    static std::atomic<bool> registered{false};
    if (registered.load(std::memory_order_acquire))
        return;
    const auto* env = EngineEnv();
    void* console = env ? *reinterpret_cast<void* const*>(env + 0x30) : nullptr;
    if (!console)
        return;
    if (registered.exchange(true, std::memory_order_acq_rel))
        return;
    using AddCommandFn = void (*)(void*, const char*, void (*)(void*), int, const char*);
    auto addCmd = reinterpret_cast<AddCommandFn>((*reinterpret_cast<void* const* const*>(console))[29]);
    addCmd(console, "crymt_pbrscan", &CmdPbrScan, 0, "Rescan .pbr companion files (CryMT)");
    addCmd(console, "crymt_gictl", &CmdGiCtl, 0, "CryMT live setting: crymt_gictl <name> <value>");
    FocusLog("console: registered crymt_pbrscan, crymt_gictl (console %p, editor=%d)", console, g_editor ? 1 : 0);
}

bool PreUpdateTurn(void* framework, bool engineFocus, unsigned int flags)
{
    InstallParticleRays();
    return g_origPreUpdate(framework, engineFocus, flags);
}

bool HookPreUpdate(void* framework, bool engineFocus, unsigned int flags)
{
    CryMTForceNoMsaa();
    RegisterCryMTConsoleCommands();
    {
        static const bool camTraceGame = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_CAMTRACE", v, 8) && wcscmp(v, L"1") == 0;
        }();
        if (camTraceGame && g_frame == 600)
            g_camTraceAt = GetTickCount(); // the game (tests): the camera trace from here
    }
    RunTestCommands();
    RecordHotkeys();
    g_giPreUpdateMs.store(GetTickCount64(), std::memory_order_relaxed);
    GiHotkeys();
    TimeSweep();
    Capture10Install();
    static const uint64_t keyAt = [] { // CRYMT_CAPTURE_KEYAT=<world frame> (tests): the capture key pressed at that frame
        char text[32] = {};
        return GetEnvironmentVariableA("CRYMT_CAPTURE_KEYAT", text, sizeof(text)) ? static_cast<uint64_t>(_atoi64(text)) : 0ull;
    }();
    if (keyAt && g_frame == keyAt)
    {
        Dx12CaptureNow(8, 7);
        rdoc::Trigger();
    }
    rdoc::Poll(GameHasFocus());
    if (g_dlssOn)
        SnapshotLamps();
    if (!g_pauseOnFocus)
        return PreUpdateTurn(framework, engineFocus, flags);
    const bool haveFocus = GameHasFocus();
    if (haveFocus != g_hadFocus)
        FocusLog("frame %llu: focus %d", static_cast<unsigned long long>(g_frame), haveFocus);
    if (!haveFocus && g_hadFocus && g_input)
    {
        auto* const* slots = *reinterpret_cast<void* const* const*>(framework);
        const bool started = reinterpret_cast<FrameworkQueryFn>(slots[15])(framework);
        const bool paused = reinterpret_cast<FrameworkQueryFn>(slots[14])(framework);
        FocusLog("  game started %d, paused %d", started, paused);
        if (started && !paused)
        {
            const auto post = reinterpret_cast<PostInputEventFn>((*reinterpret_cast<void* const* const*>(g_input))[7]);
            InputEvent e{0, 1, "escape", 0, GetTickCount(), 0, 1.0f, nullptr}; // keyboard, pressed, eKI_Escape
            post(g_input, e);
            e.state = 2; // released
            e.value = 0.0f;
            post(g_input, e);
            g_focusPauses++;
        }
    }
    g_hadFocus = haveFocus;
    return PreUpdateTurn(framework, engineFocus, flags);
}

// Save file written on a worker (CRYMT_ASYNCSAVE, default on). A save captures the game state into an XML tree on main
// (entities, AI, ...: ~155 ms on harbor) and then calls the save object's Complete(true), which converts the tree to text,
// compresses it, writes the file through ICryPak and deletes the object (~110 ms of the ~270 ms freeze). Nothing touches
// the object or the file after that call, so the call site hands the object to a worker and reports success. The next
// save, LoadGame and process exit wait for the write. A failed write is logged (the game had already shown success).
using SaveCompleteFn = bool(__fastcall*)(void*, bool);

struct SaveWriteJob
{
    void* save;
    SaveCapture* cap;
};

DWORD WINAPI SaveWriterMain(void* param)
{
    auto* job = static_cast<SaveWriteJob*>(param);
    void* const save = job->save;
    SaveCapture* const cap = job->cap;
    delete job;
    const int64_t start = Now();
    if (cap)
        ReplaySaveCapture(save, cap);
    const bool ok = reinterpret_cast<SaveCompleteFn>((*static_cast<void***>(save))[kSaveCompleteSlot])(save, true);
    g_saveWriteTicks += Now() - start;
    g_saveWrites++;
    if (!ok)
    {
        g_saveWriteFailures++;
        SetupLog("async save: the write failed");
    }
    return ok ? 0 : 1;
}

void WaitSaveWriter(DWORD timeoutMs)
{
    if (HANDLE h = g_saveWriter.exchange(nullptr))
    {
        g_saveWaits += WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
        WaitForSingleObject(h, timeoutMs);
        CloseHandle(h);
    }
}

extern "C" bool SaveCompleteHook(void* save)
{
    SaveCapture* const cap = TakeActiveSaveCapture(save);
    WaitSaveWriter(INFINITE); // one write at a time (a quicksave may rewrite the file of the previous one)
    auto* job = new SaveWriteJob{save, cap};
    HANDLE h = CreateThread(nullptr, 0, SaveWriterMain, job, 0, nullptr);
    if (!h)
    {
        delete job;
        if (cap)
            ReplaySaveCapture(save, cap);
        return reinterpret_cast<SaveCompleteFn>((*static_cast<void***>(save))[kSaveCompleteSlot])(save, true);
    }
    g_saveWriter = h;
    return true;
}

using LoadGameFn = uint64_t(__fastcall*)(void*, uint64_t, uint64_t, uint64_t);
LoadGameFn g_origLoadGame;
uint64_t __fastcall HookLoadGame(void* framework, uint64_t path, uint64_t quick, uint64_t ignoreDelay)
{
    DiscardActiveSaveCapture();
    WaitSaveWriter(INFINITE);
    return g_origLoadGame(framework, path, quick, ignoreDelay);
}

using ExitProcessFn = void(WINAPI*)(UINT);
using TerminateProcessFn = BOOL(WINAPI*)(HANDLE, UINT);
ExitProcessFn g_origExitProcess;
TerminateProcessFn g_origTerminateProcess;
// The frame log (CRYMT_FRAMELOG) is written every 3000 frames; a benchmark ends with TerminateProcess (no DLL detach),
// so the last block (a benchmark's second pass) was lost (2026-11-18). Written once more here, at the game's exit.
void WriteLogsAtExit()
{
    static std::atomic<bool> done{false};
    if (!g_frameLogOn || done.exchange(true))
        return;
    WriteStats();
    WriteFrameLog();
    if (g_mode == 2)
        WriteDetailLog();
}
void WINAPI HookExitProcess(UINT code)
{
    WaitSaveWriter(10000);
    WriteLogsAtExit();
    g_origExitProcess(code);
}
BOOL WINAPI HookTerminateProcess(HANDLE process, UINT code)
{
    if (process == GetCurrentProcess() || GetProcessId(process) == GetCurrentProcessId())
    {
        WaitSaveWriter(10000);
        WriteLogsAtExit();
    }
    return g_origTerminateProcess(process, code);
}

// The call sequence is replaced by "mov rcx,rbx; call cave" (the cave jumps to SaveCompleteHook, whose bool lands in al
// as Complete's did). CryAction has no ASLR, so the cave is allocated within rel32 reach above the module.
void InstallAsyncSave(uintptr_t base)
{
    wchar_t value[8] = {};
    if (GetEnvironmentVariableW(L"CRYMT_ASYNCSAVE", value, 8) && wcscmp(value, L"0") == 0)
        return;
    auto* site = reinterpret_cast<uint8_t*>(kSaveCompleteSite);
    if (memcmp(site, kSaveCompleteCode, sizeof(kSaveCompleteCode)) != 0)
    {
        SetupLog("async save: CryAction code differs, off");
        return;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    uint8_t* cave = nullptr;
    for (uintptr_t hint = base + nt->OptionalHeader.SizeOfImage + 0x100000; hint < base + 0x40000000 && !cave; hint += 0x10000)
        cave = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!cave)
    {
        SetupLog("async save: no code cave, off");
        return;
    }
    cave[0] = 0x48; // movabs rax, SaveCompleteHook
    cave[1] = 0xB8;
    const auto hook = reinterpret_cast<uint64_t>(&SaveCompleteHook);
    memcpy(cave + 2, &hook, 8);
    cave[10] = 0xFF; // jmp rax
    cave[11] = 0xE0;
    DWORD old;
    VirtualProtect(cave, 4096, PAGE_EXECUTE_READ, &old);
    VirtualProtect(site, sizeof(kSaveCompleteCode), PAGE_EXECUTE_READWRITE, &old);
    site[0] = 0x48; // mov rcx, rbx
    site[1] = 0x8B;
    site[2] = 0xCB;
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cave) - reinterpret_cast<intptr_t>(site + 8));
    site[3] = 0xE8;
    memcpy(site + 4, &rel, 4);
    memset(site + 8, 0x90, sizeof(kSaveCompleteCode) - 8);
    VirtualProtect(site, sizeof(kSaveCompleteCode), old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(kSaveCompleteCode));
    // Quitting while a write runs would cut the file short: the game ends with TerminateProcess (CrySystem) or
    // ExitProcess (the CRT, the launcher).
    HMODULE kernel = GetModuleHandleW(L"KERNEL32.dll");
    g_origExitProcess = reinterpret_cast<ExitProcessFn>(GetProcAddress(kernel, "ExitProcess"));
    g_origTerminateProcess = reinterpret_cast<TerminateProcessFn>(GetProcAddress(kernel, "TerminateProcess"));
    static const char* const names[] = {"ExitProcess", "TerminateProcess"};
    static const void* const hooks[] = {reinterpret_cast<const void*>(&HookExitProcess), reinterpret_cast<const void*>(&HookTerminateProcess)};
    int patched = 0;
    for (const wchar_t* module : {static_cast<const wchar_t*>(nullptr), L"CrySystem.dll", L"MSVCR80.dll", L"CryGame.dll", L"CryAction.dll"})
        if (HMODULE m = module ? GetModuleHandleW(module) : GetModuleHandleW(nullptr))
            patched += CryMTPatchImports(reinterpret_cast<uintptr_t>(m), "KERNEL32.dll", names, hooks, 2);
    g_saveWriterOn = true;
    wchar_t binVal[8] = {};
    const bool wantBin = !(GetEnvironmentVariableW(L"CRYMT_ASYNCSAVE_BIN", binVal, 8) && wcscmp(binVal, L"0") == 0);
    if (wantBin)
    {
        const uintptr_t xmlVt = base + 0x370188;
        const uintptr_t richVt = base + 0x380C78;
        const auto* xmlSlots = reinterpret_cast<const uintptr_t*>(xmlVt);
        const auto* richSlots = reinterpret_cast<const uintptr_t*>(richVt);
        if (xmlSlots[4] == richSlots[4] && xmlSlots[kSaveCompleteSlot] == richSlots[kSaveCompleteSlot])
        {
            PatchVtableSlot(xmlVt, 4, reinterpret_cast<uintptr_t*>(&g_origSaveAddSection), reinterpret_cast<const void*>(&HookSaveAddSection));
            uintptr_t dummyRichOrig = 0;
            PatchVtableSlot(richVt, 4, &dummyRichOrig, reinterpret_cast<const void*>(&HookSaveAddSection));
            g_saveBinOn = true;
        }
    }
    char line[128];
    sprintf_s(line, "async save: on (bin=%d, exit imports patched %d)", g_saveBinOn ? 1 : 0, patched);
    SetupLog(line);
}

void* HookCreateGameFramework(void* a, void* b, void* c, void* d)
{
    void* framework = g_origCreateFramework(a, b, c, d);
    if (framework && !g_origLoadGame && g_saveWriterOn)
        PatchVtableSlot(**reinterpret_cast<uintptr_t**>(&framework), kFrameworkLoadGameSlot, reinterpret_cast<uintptr_t*>(&g_origLoadGame),
                        reinterpret_cast<const void*>(&HookLoadGame));
    if (framework && !g_origPreUpdate)
        PatchVtableSlot(**reinterpret_cast<uintptr_t**>(&framework), 9, reinterpret_cast<uintptr_t*>(&g_origPreUpdate),
                        reinterpret_cast<const void*>(&HookPreUpdate));
    FocusLog("framework %p, vtable %p, PreUpdate %p", framework, framework ? *reinterpret_cast<void**>(framework) : nullptr,
             reinterpret_cast<void*>(g_origPreUpdate));
    return framework;
}

void* HookCreateInput(void* a, void* b, void* c, void* d)
{
    g_input = g_origCreateInput(a, b, c, d);
    FocusLog("input %p", g_input);
    return g_input;
}

// CryAction and CryInput of build 6156; another build keeps the feature off (CryMT itself still runs).
void InstallPauseOnFocus(const UNICODE_STRING* n, uintptr_t base)
{
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const DWORD stamp = nt->FileHeader.TimeDateStamp;
    if (NameIs(n, L"CryAction.dll") && stamp == 0x47D6DE82)
        InstallAsyncSave(base);
    if (NameIs(n, L"CryAction.dll") && stamp == 0x47D6DE82)
        g_origCreateFramework = reinterpret_cast<CreateExportFn>(PatchModuleExport(base, "CreateGameFramework", reinterpret_cast<const void*>(&HookCreateGameFramework)));
    else if (NameIs(n, L"CryInput.dll") && stamp == 0x47D6E17A)
        g_origCreateInput = reinterpret_cast<CreateExportFn>(PatchModuleExport(base, "CreateInput", reinterpret_cast<const void*>(&HookCreateInput)));
}

// More back buffers (CRYMT_BUFFERS). The renderer creates its swap chain with BufferCount 1, so when the GPU
// is the limit it waits inside Present for the presented buffer before it can start the next frame
// (0.2 ms of GPU time in Present in calm frames, 1.7 ms in explosions at 5120x1440). The renderer gets
// CreateDXGIFactory through GetProcAddress, so the dxgi export is redirected and the factory's
// CreateSwapChain (vtable slot 10) and the swap chain's ResizeBuffers (slot 13) raise the count.
using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
constexpr int kCreateSwapChainSlot = 10;
constexpr int kResizeBuffersSlot = 13;
UINT g_backBuffers;
bool g_dxgiPatched;
CreateFactoryFn g_origCreateFactory;
CreateSwapChainFn g_origCreateSwapChain;
ResizeBuffersFn g_origResizeBuffers;

void PatchVtableSlot(uintptr_t vtable, int slot, uintptr_t* original, const void* hook);

HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags)
{
    if (count != 0 && count < g_backBuffers)
        count = g_backBuffers;
    return g_origResizeBuffers(sc, count, w, h, fmt, flags);
}

// Borderless fullscreen on the D3D10 swap chain (Window.h): the chain stays windowed, the game is told what it asked for.
using SetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using GetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL*, IDXGIOutput**);
using ResizeTargetFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, const DXGI_MODE_DESC*);
SetFullscreenStateFn g_origSetFullscreenState;
GetFullscreenStateFn g_origGetFullscreenState;
ResizeTargetFn g_origResizeTarget;

HRESULT STDMETHODCALLTYPE HookSetFullscreenState(IDXGISwapChain* sc, BOOL fullscreen, IDXGIOutput*)
{
    DXGI_SWAP_CHAIN_DESC d{};
    sc->GetDesc(&d);
    BorderlessSetFullscreen(d.OutputWindow, fullscreen != FALSE);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE HookGetFullscreenState(IDXGISwapChain*, BOOL* fullscreen, IDXGIOutput** target)
{
    if (fullscreen)
        *fullscreen = BorderlessFullscreen();
    if (target)
        *target = nullptr;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE HookResizeTarget(IDXGISwapChain* sc, const DXGI_MODE_DESC* mode)
{
    return BorderlessFullscreen() ? S_OK : g_origResizeTarget(sc, mode);
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out)
{
    DXGI_SWAP_CHAIN_DESC d = *desc;
    d.BufferCount = std::max(d.BufferCount, g_backBuffers);
    const bool borderless = BorderlessOn();
    if (borderless)
        d.Windowed = TRUE;
    HRESULT hr = g_origCreateSwapChain(factory, device, &d, out);
    if (FAILED(hr) && d.BufferCount != desc->BufferCount)
    {
        d.BufferCount = desc->BufferCount;
        hr = g_origCreateSwapChain(factory, device, &d, out);
    }
    if (SUCCEEDED(hr) && *out && !g_origResizeBuffers)
        PatchVtableSlot(**reinterpret_cast<uintptr_t**>(out), kResizeBuffersSlot, reinterpret_cast<uintptr_t*>(&g_origResizeBuffers),
                        reinterpret_cast<const void*>(&HookResizeBuffers));
    if (SUCCEEDED(hr) && *out && borderless)
    {
        if (!g_origSetFullscreenState)
        {
            const uintptr_t table = **reinterpret_cast<uintptr_t**>(out);
            PatchVtableSlot(table, 10, reinterpret_cast<uintptr_t*>(&g_origSetFullscreenState), reinterpret_cast<const void*>(&HookSetFullscreenState));
            PatchVtableSlot(table, 11, reinterpret_cast<uintptr_t*>(&g_origGetFullscreenState), reinterpret_cast<const void*>(&HookGetFullscreenState));
            PatchVtableSlot(table, 14, reinterpret_cast<uintptr_t*>(&g_origResizeTarget), reinterpret_cast<const void*>(&HookResizeTarget));
        }
        factory->MakeWindowAssociation(d.OutputWindow, DXGI_MWA_NO_ALT_ENTER);
        BorderlessSetFullscreen(d.OutputWindow, !desc->Windowed);
    }
    char line[96];
    sprintf_s(line, "swap chain created: buffers %u -> %u hr=%lx", desc->BufferCount, SUCCEEDED(hr) ? d.BufferCount : desc->BufferCount,
              static_cast<unsigned long>(hr));
    SetupLog(line);
    return hr;
}

HRESULT WINAPI HookCreateDXGIFactory(REFIID riid, void** out)
{
    const HRESULT hr = g_origCreateFactory(riid, out);
    IDXGIFactory* factory = nullptr;
    if (SUCCEEDED(hr) && *out && !g_origCreateSwapChain &&
        SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory))))
    {
        PatchVtableSlot(*reinterpret_cast<uintptr_t*>(factory), kCreateSwapChainSlot, reinterpret_cast<uintptr_t*>(&g_origCreateSwapChain),
                        reinterpret_cast<const void*>(&HookCreateSwapChain));
        factory->Release();
    }
    return hr;
}

void PatchDxgi(uintptr_t dxgi)
{
    wchar_t d3d12[8] = {};
    if (g_dxgiPatched || (!g_backBuffers && !BorderlessOn()) || !dxgi ||
        (GetEnvironmentVariableW(L"CRYMT_D3D12", d3d12, 8) && wcscmp(d3d12, L"0") != 0))
        return;
    g_dxgiPatched = true;
    g_origCreateFactory = reinterpret_cast<CreateFactoryFn>(
        PatchModuleExport(dxgi, "CreateDXGIFactory", reinterpret_cast<const void*>(&HookCreateDXGIFactory)));
    SetupLog(g_origCreateFactory ? "dxgi CreateDXGIFactory redirected" : "dxgi CreateDXGIFactory not found");
}

void InstallDeferredFree()
{
    const auto exe = GetModuleHandleW(nullptr);
    g_origCryMalloc = reinterpret_cast<CryMallocFn>(GetProcAddress(exe, "CryMalloc"));
    g_origCryGetMemSize = reinterpret_cast<CryGetMemSizeFn>(GetProcAddress(exe, "CryGetMemSize"));
    if (!g_origCryMalloc || !g_origCryGetMemSize)
    {
        SetupLog("EXE does not export CryMalloc, deferred free not installed");
        return;
    }
    g_origCryFree = reinterpret_cast<CryFreeFn>(PatchExeExport("CryFree", reinterpret_cast<const void*>(&HookCryFree)));
    g_origCryRealloc = reinterpret_cast<CryReallocFn>(PatchExeExport("CryRealloc", reinterpret_cast<const void*>(&HookCryRealloc)));
    g_origCrtFree = reinterpret_cast<CrtFreeFn>(PatchExeExport("CrySystemCrtFree", reinterpret_cast<const void*>(&HookCrtFree)));
    char line[96];
    sprintf_s(line, "deferred free installed: free=%d realloc=%d crtfree=%d", g_origCryFree != nullptr,
              g_origCryRealloc != nullptr, g_origCrtFree != nullptr);
    SetupLog(line);
}

} // namespace

// For the panel's item table (D3D12Backend.cpp), on main.
void CryMTConsoleCommand(const char* command) { ConsoleCommand(command); }
void CryMTSetTimeOfDay(float hours) { SetTimeOfDay(hours, true); }
void CryMTSetAaMode(int mode) { SetAaMode(mode); }
bool CryMTIsEditor() { return g_editor; }
int CryMTFullOpacityBase() { return FullOpacityBase(); }
int CryMTFullOpacity() { return FullOpacityNow(); }
int CryMTCBufferVegBase() { return CBufferVegBase(); }
int CryMTCBufferVegMode() { return CBufferVegMode(); }

extern "C" void __cdecl FenceHook(int reason)
{
    if (g_mode == 2 && g_async && GetCurrentThreadId() == g_mainThread)
        WaitIdlePublic(reason);
}

// With CRYMT_EARLYBARRIER: main waits only until the last flush's shadow prep is done (reason 1: entity system update,
// 2: terrain calls of C3DEngine::Update), not for the whole flush.
extern "C" void __cdecl ShadowFenceHook(int site)
{
    if (GetCurrentThreadId() == g_mainThread)
        WaitShadowPrep(site);
}
