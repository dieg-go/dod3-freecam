#include "ue3/hud.h"
#include "ue3/reflect.h"
#include "ue3/time.h"
#include "log.h"
#include <MinHook.h>
#include <stdint.h>

namespace dod3::ue3 {

namespace {

using FnNativeExec = void(__fastcall*)(void* obj, void* stack, void* result);
FnNativeExec g_orig_is_draw_hud = nullptr;

HudHiddenCallback g_hud_cb = nullptr;

// Saved AHUD::bShowHUD state while hidden via F7
void* g_hidden_hud = nullptr;
bool g_saved_show_hud = true;

void __fastcall hook_is_draw_hud(void* obj, void* stack, void* result)
{
    g_orig_is_draw_hud(obj, stack, result);
    if (g_hud_cb && g_hud_cb() && result && !time_is_game_paused()) {
        *reinterpret_cast<uint32_t*>(result) = 0;
    }
}

}  // namespace

void hud_init(HudHiddenCallback cb) { g_hud_cb = cb; }

void hud_install_hooks()
{
    void* addr = globals().is_draw_hud_addr;
    if (!addr) return;
    if (MH_CreateHook(addr, reinterpret_cast<void*>(&hook_is_draw_hud),
                      reinterpret_cast<void**>(&g_orig_is_draw_hud)) == MH_OK &&
        MH_EnableHook(addr) == MH_OK) {
        log_printf("[ue3] Hooked ASqex03GameHUDexecIsDrawHUD");
    } else {
        log_printf("[ue3] Warning: Failed to hook ASqex03GameHUDexecIsDrawHUD");
    }
}

void hud_remove_hooks()
{
    if (globals().is_draw_hud_addr) MH_DisableHook(globals().is_draw_hud_addr);
}

void hud_restore()
{
    if (!g_hidden_hud) return;
    const auto& off = offsets();
    if (off.hud_show_hud_off >= 0 && off.hud_show_hud_mask != 0 && is_valid_uobject(g_hidden_hud)) {
        auto* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(g_hidden_hud) + off.hud_show_hud_off);
        if (g_saved_show_hud) *flags |= off.hud_show_hud_mask;
        else *flags &= ~off.hud_show_hud_mask;
        log_printf("[ue3] HUD bShowHUD restored to %d (HUD=%p)", g_saved_show_hud ? 1 : 0, g_hidden_hud);
    }
    g_hidden_hud = nullptr;
}

void hud_sync_visibility()
{
    const auto& off = offsets();
    if (!is_reflection_ready() || off.hud_show_hud_off < 0 || off.hud_show_hud_mask == 0) {
        return;
    }
    const bool want_hide = g_hud_cb && g_hud_cb() && !time_is_game_paused();
    if (want_hide) {
        void* hud = find_live_hud();
        if (!is_valid_uobject(hud)) return;
        auto* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(hud) + off.hud_show_hud_off);
        if (g_hidden_hud != hud) {
            hud_restore();
            g_saved_show_hud = ((*flags & off.hud_show_hud_mask) != 0);
            g_hidden_hud = hud;
            log_printf("[ue3] HUD bShowHUD=0 (HUD=%p, prev=%d)", hud, g_saved_show_hud ? 1 : 0);
        }
        *flags &= ~off.hud_show_hud_mask;
    } else if (g_hidden_hud) {
        hud_restore();
    }
}

}  // namespace dod3::ue3
