// Test runs without the user's desktop: tools\prof\run_game.ps1 starts the game on a desktop of its own, where no window ever
// is the active one. The engine sleeps 10 x 100 ms per update while GetActiveWindow is not its window (single player) and asks
// GetFocus and GetForegroundWindow elsewhere: those calls answer with the game's window here, the cursor calls do nothing.
// By import name, so for every build of the engine alike; in the loader, so for every CryMT.dll and for the game without it.
// CRYMT_USERDOCS=<folder>: the engine's "Documents" (its My Games\Crysis: saves, profiles, game.cfg, shader cache), so a test
// run leaves the player's alone (autosaves, r_Fullscreen and the volumes of tests went there until 2026-11-25).
#include "Background.h"

#include <windows.h>

#include <shlobj.h>
#include <winternl.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iterator>

namespace
{
std::atomic<HWND> g_own;

HWND Answer(HWND(WINAPI* real)())
{
    HWND w = g_own;
    return w && IsWindow(w) ? w : real();
}

HWND WINAPI HookActiveWindow()
{
    return Answer(&GetActiveWindow);
}

HWND WINAPI HookFocus()
{
    return Answer(&GetFocus);
}

HWND WINAPI HookForegroundWindow()
{
    return Answer(&GetForegroundWindow);
}

BOOL WINAPI HookSetForegroundWindow(HWND)
{
    return TRUE;
}

BOOL WINAPI HookClipCursor(const RECT*)
{
    return TRUE;
}

BOOL WINAPI HookSetCursorPos(int, int)
{
    return TRUE;
}

char g_userDocs[MAX_PATH];
using FolderPathFn = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPSTR);
FolderPathFn g_folderPath;

HRESULT WINAPI HookFolderPath(HWND w, int folder, HANDLE token, DWORD flags, LPSTR path)
{
    if ((folder & 0xFF) == CSIDL_PERSONAL && path)
    {
        strcpy_s(path, MAX_PATH, g_userDocs);
        return S_OK;
    }
    return g_folderPath(w, folder, token, flags, path);
}

// The engine's window by its class; a desktop of its own also has Windows' UAC_InputIndicatorOverlayWnd in every process.
BOOL CALLBACK FindEngineWindow(HWND w, LPARAM out)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    wchar_t cls[64] = {};
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w) || !GetClassNameW(w, cls, 64) || wcsncmp(cls, L"CryENGINE", 9) != 0)
        return TRUE;
    *reinterpret_cast<HWND*>(out) = w;
    return FALSE;
}

struct ImportHook
{
    const char* name;
    const void* hook;
};

void HookImports(HMODULE module, const char* dll, const ImportHook* hooks, size_t count);

void HookWindowCalls(HMODULE module)
{
    static const ImportHook kHooks[] = {{"GetActiveWindow", reinterpret_cast<const void*>(&HookActiveWindow)},
                  {"GetFocus", reinterpret_cast<const void*>(&HookFocus)},
                  {"GetForegroundWindow", reinterpret_cast<const void*>(&HookForegroundWindow)},
                  {"SetForegroundWindow", reinterpret_cast<const void*>(&HookSetForegroundWindow)},
                  {"ClipCursor", reinterpret_cast<const void*>(&HookClipCursor)},
                  {"SetCursorPos", reinterpret_cast<const void*>(&HookSetCursorPos)}};
    HookImports(module, "USER32.dll", kHooks, std::size(kHooks));
}

void HookImports(HMODULE module, const char* dll, const ImportHook* hooks, size_t count)
{
    const auto base = reinterpret_cast<uintptr_t>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress)
        return;
    for (auto* imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; imp++)
    {
        if (_stricmp(reinterpret_cast<const char*>(base + imp->Name), dll) != 0 || !imp->OriginalFirstThunk)
            continue;
        auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + imp->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++)
        {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal))
                continue;
            const char* fn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name;
            for (size_t i = 0; i < count; i++)
                if (strcmp(fn, hooks[i].name) == 0)
                {
                    DWORD old;
                    VirtualProtect(&iat->u1.Function, 8, PAGE_READWRITE, &old);
                    iat->u1.Function = reinterpret_cast<ULONGLONG>(hooks[i].hook);
                    VirtualProtect(&iat->u1.Function, 8, old, &old);
                }
        }
    }
}

DWORD WINAPI BackgroundMain(void*)
{
    static const wchar_t* const modules[] = {L"CrySystem.dll", L"CryRenderD3D10.dll", L"CryGame.dll"};
    HMODULE hooked[std::size(modules)] = {};
    for (;; Sleep(100))
    {
        HWND window = nullptr;
        EnumWindows(&FindEngineWindow, reinterpret_cast<LPARAM>(&window));
        g_own = window;
        for (size_t i = 0; window && i < std::size(modules); i++) // a window: the imports are bound
        {
            HMODULE m = GetModuleHandleW(modules[i]);
            if (m && m != hooked[i])
                HookWindowCalls(m);
            hooked[i] = m;
        }
    }
}

// Crysis.exe (c1-launcher) asks for the folder, CrySystem can: the exe's imports are bound before this DLL starts, CrySystem's
// when it is announced.
const ImportHook kFolderHook[] = {{"SHGetFolderPathA", reinterpret_cast<const void*>(&HookFolderPath)}};

struct LoadedDll
{
    ULONG flags;
    const UNICODE_STRING* path;
    const UNICODE_STRING* name;
    void* base;
    ULONG size;
};

VOID CALLBACK OnDllLoaded(ULONG reason, const LoadedDll* d, PVOID)
{
    if (reason == 1 && d->name->Length == 13 * sizeof(wchar_t) && _wcsnicmp(d->name->Buffer, L"CrySystem.dll", 13) == 0)
        HookImports(static_cast<HMODULE>(d->base), "SHELL32.dll", kFolderHook, 1);
}

void UserDocsStart()
{
    const DWORD n = GetEnvironmentVariableA("CRYMT_USERDOCS", g_userDocs, sizeof(g_userDocs));
    if (n == 0 || n >= sizeof(g_userDocs))
        return;
    g_folderPath = reinterpret_cast<FolderPathFn>(GetProcAddress(LoadLibraryW(L"shell32.dll"), "SHGetFolderPathA"));
    using RegisterFn = LONG(NTAPI*)(ULONG, decltype(&OnDllLoaded), PVOID, PVOID*);
    const auto reg = reinterpret_cast<RegisterFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
    static PVOID cookie;
    if (!g_folderPath)
        return;
    HookImports(GetModuleHandleW(nullptr), "SHELL32.dll", kFolderHook, 1);
    if (reg)
        reg(0, &OnDllLoaded, nullptr, &cookie);
}
} // namespace

void BackgroundStart()
{
    UserDocsStart();
    wchar_t value[8] = {};
    if (GetEnvironmentVariableW(L"CRYMT_BACKGROUND", value, 8) != 0 && wcscmp(value, L"0") != 0)
        CreateThread(nullptr, 0, &BackgroundMain, nullptr, 0, nullptr);
}
