#include <windows.h>
#include <cstring>
#include "config.h"
#include "game_hooks.h"
#include "d3d11_renderer.h"

static HMODULE g_selfMod = nullptr;
extern void WinmmProxyInit();

static bool IsDyingLightProcess() {
    char exePath[MAX_PATH] = {};
    if (!GetModuleFileNameA(nullptr, exePath, MAX_PATH)) return false;
    const char* name = strrchr(exePath, '\\');
    name = name ? (name + 1) : exePath;
    return _stricmp(name, "DyingLightGame.exe") == 0;
}

// ---------------------------------------------------------------------------
// Steam overlay (gameoverlayrenderer64.dll) compatibility.
//
// The overlay hooks IDXGISwapChain::Present / ResizeBuffers on the *real*
// swapchain. The DXGI swapchain vtable is shared process-wide, so patching it
// before the overlay installed its own hooks makes the overlay capture OUR
// hooks as "the original function"; the two chains then call each other and
// the first ResizeBuffers (game window WM_SIZE) overflows the stack (0xC00000FD).
// Fix: never touch the vtable before the game window exists and is visible,
// so the overlay always hooks first and this mod chains onto its hooks.
// ---------------------------------------------------------------------------
static const char* kGameWindowClass = "techland_game_class";

static bool IsGameMainWindowReady(HWND hwnd) {
    if (!hwnd) return false;
    if (!IsWindowVisible(hwnd)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    return pid == GetCurrentProcessId();
}

static bool WaitForGameMainWindow(DWORD timeoutMs) {
    const DWORD pollMs = 100;
    DWORD waited = 0;
    LogPrintf("Waiting for game main window (class '%s')...", kGameWindowClass);
    while (waited <= timeoutMs) {
        HWND hwnd = FindWindowA(kGameWindowClass, nullptr);
        if (IsGameMainWindowReady(hwnd)) {
            LogPrintf("Game main window ready (hwnd=%p).", static_cast<void*>(hwnd));
            return true;
        }
        Sleep(pollMs);
        waited += pollMs;
    }
    LogPrintf("WARNING: game main window '%s' not visible after %lu ms; hooking anyway.",
              kGameWindowClass, static_cast<unsigned long>(timeoutMs));
    return false;
}

static DWORD WINAPI InitThread(LPVOID) {
    LogInit(g_selfMod);
    ConfigLoad(g_selfMod);

    LogPrintf("Waiting for game modules (gamedll, engine, rd3d11)...");
    for (int i = 0; i < 200; ++i) {
        if (GetModuleHandleA("gamedll_x64_rwdi.dll") &&
            GetModuleHandleA("engine_x64_rwdi.dll") &&
            GetModuleHandleA("rd3d11_x64_rwdi.dll")) {
            break;
        }
        Sleep(150);
    }

    // Brief settle so ReShade / crinloader finish their startup patches first.
    Sleep(800);

    bool gameOk = GameHooksInit();

    // Wait for the real game window (and therefore the real swapchain plus the
    // Steam overlay's own hook) before patching the shared DXGI vtable.
    WaitForGameMainWindow(30000);
    // Extra settle so the game's first CreateSwapChain + ResizeBuffers and the
    // Steam overlay initialization are fully done before we chain our hooks.
    Sleep(1500);

    bool dxOk   = D3D11OverlayInit();
    LogPrintf("Init complete: gameHooks=%d d3d11Overlay=%d", gameOk, dxOk);
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_selfMod = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
        WinmmProxyInit();
        if (IsDyingLightProcess()) {
            HANDLE hThread = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
            if (hThread) CloseHandle(hThread);
        }
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        D3D11OverlayShutdown();
        GameHooksShutdown();
    }
    return TRUE;
}
