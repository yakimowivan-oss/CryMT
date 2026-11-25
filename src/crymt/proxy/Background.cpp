// Test runs without the user's desktop: tools\prof\run_game.ps1 starts the game on a desktop of its own, where no window ever
// is the active one. The engine sleeps 10 x 100 ms per update while GetActiveWindow is not its window (single player) and asks
// GetFocus and GetForegroundWindow elsewhere: those calls answer with the game's window here, the cursor calls do nothing.
// By import name, so for every build of the engine alike; in the loader, so for every CryMT.dll and for the game without it.
#include "Background.h"

#include <windows.h>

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

void HookImports(HMODULE module)
{
    static const struct
    {
        const char* name;
        const void* hook;
    } kHooks[] = {{"GetActiveWindow", reinterpret_cast<const void*>(&HookActiveWindow)},
                  {"GetFocus", reinterpret_cast<const void*>(&HookFocus)},
                  {"GetForegroundWindow", reinterpret_cast<const void*>(&HookForegroundWindow)},
                  {"SetForegroundWindow", reinterpret_cast<const void*>(&HookSetForegroundWindow)},
                  {"ClipCursor", reinterpret_cast<const void*>(&HookClipCursor)},
                  {"SetCursorPos", reinterpret_cast<const void*>(&HookSetCursorPos)}};
    const auto base = reinterpret_cast<uintptr_t>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress)
        return;
    for (auto* imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; imp++)
    {
        if (_stricmp(reinterpret_cast<const char*>(base + imp->Name), "USER32.dll") != 0 || !imp->OriginalFirstThunk)
            continue;
        auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + imp->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++)
        {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal))
                continue;
            const char* fn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name;
            for (const auto& h : kHooks)
                if (strcmp(fn, h.name) == 0)
                {
                    DWORD old;
                    VirtualProtect(&iat->u1.Function, 8, PAGE_READWRITE, &old);
                    iat->u1.Function = reinterpret_cast<ULONGLONG>(h.hook);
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
                HookImports(m);
            hooked[i] = m;
        }
    }
}
} // namespace

void BackgroundStart()
{
    wchar_t value[8] = {};
    if (GetEnvironmentVariableW(L"CRYMT_BACKGROUND", value, 8) != 0 && wcscmp(value, L"0") != 0)
        CreateThread(nullptr, 0, &BackgroundMain, nullptr, 0, nullptr);
}
