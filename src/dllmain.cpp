#include <windows.h>
#include <MinHook.h>
#include <string>
#include "config.h"
#include "freecam.h"
#include "input.h"
#include "log.h"
#include "overlay.h"
#include "photomode_ui.h"
#include "ue3.h"
#include "ue3/face.h"

namespace {

HMODULE g_self_module = nullptr;

std::wstring get_module_dir(HMODULE mod)
{
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(mod, path, MAX_PATH);
    std::wstring dir(path);
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash);
    return dir;
}

DWORD WINAPI init_thread(LPVOID)
{
    // Place log & config next to Sqex03Game.exe (Binaries\Win64\)
    const std::wstring exe_dir = get_module_dir(nullptr);
    dod3::log_init(exe_dir.c_str());
    dod3::log_printf("[main] dod3_freecam.asi starting...");

    if (MH_Initialize() != MH_OK) {
        dod3::log_printf("[main] MH_Initialize failed");
        return 1;
    }

    dod3::FreeCamConfig cfg{};
    dod3::config_load(exe_dir.c_str(), cfg);
    dod3::freecam_init(cfg);
    dod3::face_init(exe_dir.c_str(), cfg.face_editor);

    if (!dod3::input_init()) {
        dod3::log_printf("[main] input_init failed");
    }

    if (!dod3::ue3_init(&dod3::freecam_on_pov, &dod3::freecam_is_hud_hidden)) {
        dod3::log_printf("[main] ue3_init failed");
        return 1;
    }

    dod3::overlay_set_poll_callback(&dod3::photomode_ui_poll);
    dod3::overlay_set_draw_callback(&dod3::photomode_ui_draw);
    if (!dod3::overlay_init()) {
        dod3::log_printf("[main] overlay_init failed (continuing without ImGui overlay)");
    }

    dod3::log_printf("[main] dod3_freecam.asi initialized successfully!");
    return 0;
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID lpvReserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self_module = hinst;
        DisableThreadLibraryCalls(hinst);
        HANDLE t = CreateThread(nullptr, 0, init_thread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH) {
        // Skip teardown when the process is terminating (lpvReserved != nullptr):
        // other threads may already be gone while holding CRT/mutex locks, and
        // MinHook/WndProc cleanup under the loader lock can deadlock or crash.
        if (lpvReserved != nullptr) return TRUE;
        dod3::overlay_shutdown();
        dod3::freecam_shutdown();
        dod3::ue3_shutdown();
        dod3::input_shutdown();
        MH_Uninitialize();
        dod3::log_shutdown();
    }
    return TRUE;
}
