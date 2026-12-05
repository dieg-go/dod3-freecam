#include "ue3/time.h"
#include "ue3/reflect.h"
#include "ue3/scanner.h"
#include "log.h"
#include <windows.h>
#include <MinHook.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <atomic>

namespace dod3::ue3 {

namespace {

using FnWorldTick = void(__fastcall*)(void* world, int32_t tick_type, float delta_seconds);
FnWorldTick g_orig_world_tick = nullptr;

std::atomic<bool> g_world_frozen{ false };
std::atomic<bool> g_mod_set_pauser{ false };
bool g_mod_paused_audio = false;
void* g_paused_world_info = nullptr;

// Saved pawn CustomTimeDilation while frozen (kept for selective freeze / fallback)
void* g_frozen_pawn = nullptr;
float g_saved_pawn_dilation = 1.0f;
bool g_has_saved_dilation = false;
void* g_frozen_world_info = nullptr;

void restore_frozen_pawn_dilation()
{
    const auto& off = offsets();
    if (g_has_saved_dilation && is_valid_uobject(g_frozen_pawn) && off.actor_custom_time_dilation_off >= 0) {
        memcpy(reinterpret_cast<uint8_t*>(g_frozen_pawn) + off.actor_custom_time_dilation_off, &g_saved_pawn_dilation,
               sizeof(float));
    }
    g_frozen_pawn = nullptr;
    g_has_saved_dilation = false;
}

void apply_pawn_dilation_freeze(void* pawn)
{
    const auto& off = offsets();
    if (!ptr_plausible(pawn) || off.actor_custom_time_dilation_off < 0) return;
    if (g_has_saved_dilation && g_frozen_pawn != pawn) {
        restore_frozen_pawn_dilation();
    }
    auto* ptr = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(pawn) + off.actor_custom_time_dilation_off);
    if (!g_has_saved_dilation) {
        g_frozen_pawn = pawn;
        g_saved_pawn_dilation = (*ptr > 0.001f && isfinite(*ptr)) ? *ptr : 1.0f;
        g_has_saved_dilation = true;
    }
    *ptr = 0.0f;
}

void call_set_force_pause_audio(bool pause)
{
    auto fn = globals().set_force_pause_audio;
    if (!fn) return;
    __try {
        fn(nullptr, pause ? 1 : 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log_printf("[ue3] Exception 0x%08X in SetForcePauseAudio(%d)", GetExceptionCode(), pause ? 1 : 0);
    }
}

void set_headless_pause(bool on)
{
    const auto& off = offsets();
    if (on) {
        if (is_reflection_ready() && off.wi_pauser_off >= 0 && !g_mod_set_pauser.load(std::memory_order_relaxed)) {
            void* wi = find_live_world_info();
            if (is_valid_uobject(wi)) {
                void* cur_pauser = nullptr;
                memcpy(&cur_pauser, reinterpret_cast<const uint8_t*>(wi) + off.wi_pauser_off, sizeof(cur_pauser));
                if (cur_pauser == nullptr) {
                    void* pri = find_player_replication_info();
                    if (is_valid_uobject(pri)) {
                        memcpy(reinterpret_cast<uint8_t*>(wi) + off.wi_pauser_off, &pri, sizeof(pri));
                        g_paused_world_info = wi;
                        g_mod_set_pauser.store(true, std::memory_order_relaxed);
                    }
                }
            }
        }
        if (!g_mod_paused_audio && globals().set_force_pause_audio) {
            call_set_force_pause_audio(true);
            g_mod_paused_audio = true;
        }
    } else {
        if (g_mod_set_pauser.load(std::memory_order_relaxed)) {
            void* wi = find_live_world_info();
            void* target_wi = is_valid_uobject(wi) ? wi : g_paused_world_info;
            if (is_valid_uobject(target_wi) && off.wi_pauser_off >= 0) {
                void* null_pauser = nullptr;
                memcpy(reinterpret_cast<uint8_t*>(target_wi) + off.wi_pauser_off, &null_pauser, sizeof(null_pauser));
            }
            g_paused_world_info = nullptr;
            g_mod_set_pauser.store(false, std::memory_order_relaxed);
        }
        if (g_mod_paused_audio) {
            call_set_force_pause_audio(false);
            g_mod_paused_audio = false;
        }
    }
}

void __fastcall hook_world_tick(void* world, int32_t tick_type, float delta_seconds)
{
    void** world_ptr = globals().world_ptr;
    if (g_world_frozen.load(std::memory_order_relaxed) &&
        (!world_ptr || !ptr_plausible(*world_ptr) || world == *world_ptr)) {
        // UWorld::Tick normally resets UnrealScript's runaway-loop counter each frame.
        // Without this, render-time scripts (e.g. Canvas:Reset) accumulate past 1,000,000
        // and trigger a fatal "Runaway loop detected" crash after staying frozen for ~1 min.
        if (int32_t* runaway = globals().script_runaway_ptr) {
            *runaway = 0;
        }
        return;
    }
    g_orig_world_tick(world, tick_type, delta_seconds);
}

}  // namespace

void time_install_hooks()
{
    void* addr = globals().world_tick_addr;
    if (!addr) return;
    if (MH_CreateHook(addr, reinterpret_cast<void*>(&hook_world_tick),
                      reinterpret_cast<void**>(&g_orig_world_tick)) == MH_OK &&
        MH_EnableHook(addr) == MH_OK) {
        log_printf("[ue3] Hooked UWorld::Tick");
    } else {
        g_orig_world_tick = nullptr;
        log_printf("[ue3] Warning: Failed to hook UWorld::Tick (will fallback to bPlayersOnly)");
    }
}

void time_remove_hooks()
{
    if (globals().world_tick_addr) MH_DisableHook(globals().world_tick_addr);
}

bool time_is_game_paused()
{
    if (g_mod_set_pauser.load(std::memory_order_relaxed)) return false;
    const auto& off = offsets();
    if (!is_reflection_ready() || off.wi_pauser_off < 0) return false;
    void* wi = find_live_world_info();
    if (!ptr_plausible(wi)) return false;
    void* pauser = nullptr;
    memcpy(&pauser, reinterpret_cast<const uint8_t*>(wi) + off.wi_pauser_off, sizeof(pauser));
    return pauser != nullptr;
}

bool time_mod_set_pauser() { return g_mod_set_pauser.load(std::memory_order_relaxed); }
void* time_paused_world_info() { return g_paused_world_info; }

bool time_set_world_frozen(bool on, void* pawn)
{
    if (g_orig_world_tick) {
        if (on) {
            set_headless_pause(true);
            g_world_frozen.store(true, std::memory_order_relaxed);
            log_printf("[ue3] World frozen (UWorld::Tick, pauser=%d, audio=%d)",
                       g_mod_set_pauser.load(std::memory_order_relaxed) ? 1 : 0, g_mod_paused_audio ? 1 : 0);
        } else {
            g_world_frozen.store(false, std::memory_order_relaxed);
            set_headless_pause(false);
            log_printf("[ue3] World resumed (UWorld::Tick)");
        }
        return true;
    }

    // Fallback: reflection-based bPlayersOnly + pawn CustomTimeDilation (also kept for future selective freeze)
    ensure_reflection_ready();
    const auto& off = offsets();
    if (!is_reflection_ready() || off.wi_players_only_off < 0 || !off.wi_players_only_mask) {
        return false;
    }

    void* wi = find_live_world_info();
    if (on) {
        if (!ptr_plausible(wi)) return false;
        g_frozen_world_info = wi;
        auto* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(wi) + off.wi_players_only_off);
        *flags |= off.wi_players_only_mask;
        apply_pawn_dilation_freeze(pawn);
        log_printf("[ue3] World frozen (WorldInfo=%p, pawn=%p)", wi, pawn);
        return true;
    } else {
        void* target_wi = ptr_plausible(wi) ? wi : g_frozen_world_info;
        if (ptr_plausible(target_wi)) {
            auto* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(target_wi) + off.wi_players_only_off);
            *flags &= ~off.wi_players_only_mask;
            if (off.wi_players_only_pending_off >= 0 && off.wi_players_only_pending_mask) {
                auto* pflags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(target_wi) +
                                                           off.wi_players_only_pending_off);
                *pflags &= ~off.wi_players_only_pending_mask;
            }
        }
        g_frozen_world_info = nullptr;
        restore_frozen_pawn_dilation();
        log_printf("[ue3] World resumed");
        return true;
    }
}

void time_hold_world_frozen(void* pawn)
{
    if (g_orig_world_tick) return;
    const auto& off = offsets();
    if (!is_reflection_ready() || off.wi_players_only_off < 0 || !off.wi_players_only_mask) return;
    void* wi = find_live_world_info();
    if (!ptr_plausible(wi)) return;
    g_frozen_world_info = wi;
    auto* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(wi) + off.wi_players_only_off);
    if ((*flags & off.wi_players_only_mask) == 0) *flags |= off.wi_players_only_mask;
    if (pawn) apply_pawn_dilation_freeze(pawn);
}

}  // namespace dod3::ue3
