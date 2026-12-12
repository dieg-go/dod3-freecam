#include "ue3/camera.h"
#include "ue3/hud.h"
#include "ue3/postprocess.h"
#include "ue3/reflect.h"
#include "ue3/scanner.h"
#include "ue3/time.h"
#include "log.h"
#include <MinHook.h>
#include <stdint.h>
#include <string.h>

namespace dod3::ue3 {

namespace {

using FnProcessEvent = void(__fastcall*)(void* obj, void* func, void* parms, void* result);
using FnCalcSceneView = void*(__fastcall*)(void* local_player, void* view_family, float* out_view_loc,
                                           int32_t* out_view_rot, void* viewport, void* view_drawer);

FnProcessEvent g_orig_process_event = nullptr;
FnCalcSceneView g_orig_calc_scene_view = nullptr;

PovCallback g_pov_cb = nullptr;

bool g_seen_update_camera = false;
bool g_logged_camera_hook = false;

// Scoped render-path camera override state (game thread only, active inside CalcSceneView)
bool g_in_calc_scene_view = false;
bool g_csv_override_active = false;
FreeCamPov g_csv_override_pov{};
bool g_has_last_game_pov = false;
FreeCamPov g_last_game_pov{};

void apply_camera_pov_override(void* camera, const char* source_event)
{
    const auto& off = offsets();
    if (!g_pov_cb || !ptr_plausible(camera) || off.cam_cache_off < 0) return;

    auto* cbytes = reinterpret_cast<uint8_t*>(camera);
    FreeCamPov pov{};
    memcpy(&pov, cbytes + off.cam_cache_off + off.cam_cache_pov_off, sizeof(pov));

    void* target = nullptr;
    if (off.cam_vt_off >= 0) {
        memcpy(&target, cbytes + off.cam_vt_off + off.vt_target_off, sizeof(target));
    }

    bool is_gameplay = false;
    char tgt_cls[64] = "none";
    if (ptr_plausible(target)) {
        void* tcls = get_obj_class(target);
        if (tcls && get_obj_name(tcls, tgt_cls, sizeof(tgt_cls))) {
            is_gameplay = str_icontains(tgt_cls, "Pawn");
        }
    }

    if (!g_logged_camera_hook) {
        g_logged_camera_hook = true;
        char cam_cls[64] = "?";
        if (void* c = get_obj_class(camera)) get_obj_name(c, cam_cls, sizeof(cam_cls));
        log_printf("[ue3] Camera hook active via %s: cam=%s target=%s POV=(%.1f, %.1f, %.1f) FOV=%.1f", source_event,
                   cam_cls, tgt_cls, (double)pov.location[0], (double)pov.location[1], (double)pov.location[2],
                   (double)pov.fov);
    }

    if (g_pov_cb(is_gameplay, is_gameplay ? target : nullptr, &pov)) {
        memcpy(cbytes + off.cam_cache_off + off.cam_cache_pov_off, &pov, sizeof(pov));
        if (off.cam_vt_off >= 0) {
            memcpy(cbytes + off.cam_vt_off + off.vt_pov_off, &pov, sizeof(pov));
        }
    }
    hud_sync_visibility();
}

void* __fastcall hook_calc_scene_view(void* local_player, void* view_family, float* out_view_loc,
                                      int32_t* out_view_rot, void* viewport, void* view_drawer)
{
    if (!g_pov_cb || !ptr_plausible(local_player)) {
        return g_orig_calc_scene_view(local_player, view_family, out_view_loc, out_view_rot, viewport, view_drawer);
    }

    if (!is_reflection_ready()) {
        if (!is_reflection_failed()) {
            ensure_reflection_ready();
        }
        return g_orig_calc_scene_view(local_player, view_family, out_view_loc, out_view_rot, viewport, view_drawer);
    }

    const auto& off = offsets();

    // Resolve PlayerController -> PlayerCamera -> ViewTarget for is_gameplay / pawn detection
    void* actor = nullptr;
    memcpy(&actor, reinterpret_cast<const uint8_t*>(local_player) + off.player_actor_off, sizeof(actor));
    if (ptr_plausible(actor)) {
        set_last_pc(actor);
        if (off.pc_my_hud_off >= 0) {
            void* hud = nullptr;
            memcpy(&hud, reinterpret_cast<const uint8_t*>(actor) + off.pc_my_hud_off, sizeof(hud));
            if (ptr_plausible(hud)) set_last_hud(hud);
        }
    }

    void* cam = nullptr;
    if (ptr_plausible(actor) && off.pc_camera_off >= 0) {
        memcpy(&cam, reinterpret_cast<const uint8_t*>(actor) + off.pc_camera_off, sizeof(cam));
    }

    void* target = nullptr;
    if (ptr_plausible(cam) && off.cam_vt_off >= 0) {
        memcpy(&target, reinterpret_cast<const uint8_t*>(cam) + off.cam_vt_off + off.vt_target_off, sizeof(target));
    }

    bool is_gameplay = false;
    char tgt_cls[64] = "none";
    if (ptr_plausible(target)) {
        void* tcls = get_obj_class(target);
        if (tcls && get_obj_name(tcls, tgt_cls, sizeof(tgt_cls))) {
            is_gameplay = str_icontains(tgt_cls, "Pawn");
        }
    }

    FreeCamPov pov{};
    if (g_has_last_game_pov) {
        pov = g_last_game_pov;
    } else if (ptr_plausible(cam) && off.cam_cache_off >= 0) {
        memcpy(&pov, reinterpret_cast<const uint8_t*>(cam) + off.cam_cache_off + off.cam_cache_pov_off, sizeof(pov));
    }

    if (!g_logged_camera_hook && (g_has_last_game_pov || ptr_plausible(cam))) {
        g_logged_camera_hook = true;
        char cam_cls[64] = "none";
        if (ptr_plausible(cam)) {
            if (void* c = get_obj_class(cam)) get_obj_name(c, cam_cls, sizeof(cam_cls));
        }
        log_printf("[ue3] Camera hook active via CalcSceneView: cam=%s target=%s POV=(%.1f, %.1f, %.1f) FOV=%.1f",
                   cam_cls, tgt_cls, (double)pov.location[0], (double)pov.location[1], (double)pov.location[2],
                   (double)pov.fov);
    }

    const bool override_now = g_pov_cb(is_gameplay, is_gameplay ? target : nullptr, &pov);
    hud_sync_visibility();
    postprocess_pre_calc_scene_view(local_player, is_gameplay ? target : nullptr, pov, override_now);
    if (override_now) {
        g_csv_override_pov = pov;
        g_csv_override_active = true;
    }

    g_in_calc_scene_view = true;
    void* view = g_orig_calc_scene_view(local_player, view_family, out_view_loc, out_view_rot, viewport, view_drawer);
    g_in_calc_scene_view = false;
    g_csv_override_active = false;
    postprocess_post_calc_scene_view(local_player, view, override_now);
    return view;
}

void __fastcall hook_process_event(void* obj, void* func, void* parms, void* result)
{
    const auto& off = offsets();

    // During World Freeze, temporarily mask our headless WorldInfo::Pauser while HUD::PostRender
    // runs so Drakengard 3 doesn't force-hide the battle HUD, leaving visibility controlled by F7 (bShowHUD).
    void** pauser_slot = nullptr;
    void* saved_pauser = nullptr;
    if (time_mod_set_pauser() && off.wi_pauser_off >= 0 && off.fname_post_render >= 0 && obj && func &&
        obj == get_last_hud()) {
        const int32_t pre_fn_idx = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(func) + kUObjName);
        void* paused_wi = time_paused_world_info();
        if (pre_fn_idx == off.fname_post_render && is_valid_uobject(paused_wi)) {
            pauser_slot = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(paused_wi) + off.wi_pauser_off);
            saved_pauser = *pauser_slot;
            if (saved_pauser != nullptr) {
                *pauser_slot = nullptr;
            } else {
                pauser_slot = nullptr;
            }
        }
    }

    g_orig_process_event(obj, func, parms, result);

    if (pauser_slot) {
        *pauser_slot = saved_pauser;
    }

    if (!g_pov_cb || !obj || !func) return;

    if (!is_reflection_ready()) {
        if (!is_reflection_failed()) {
            ensure_reflection_ready();
        }
        return;
    }

    const int32_t fn_idx = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(func) + kUObjName);

    // Primary render-path override: intercept GetFOVAngle & GetPlayerViewPoint inside CalcSceneView
    if (g_orig_calc_scene_view) {
        if (!g_in_calc_scene_view || !parms) return;
        if (fn_idx == off.fname_get_fov_angle) {
            if (g_csv_override_active) {
                *reinterpret_cast<float*>(parms) = g_csv_override_pov.fov;
            } else {
                g_last_game_pov.fov = *reinterpret_cast<const float*>(parms);
            }
        } else if (fn_idx == off.fname_get_player_view_point) {
            auto* p = reinterpret_cast<uint8_t*>(parms);
            if (g_csv_override_active) {
                memcpy(p, g_csv_override_pov.location, 12);
                memcpy(p + 12, g_csv_override_pov.rotation, 12);
            } else {
                memcpy(g_last_game_pov.location, p, 12);
                memcpy(g_last_game_pov.rotation, p + 12, 12);
                g_has_last_game_pov = true;
            }
        }
        return;
    }

    // Fallback path if CalcSceneView was not hooked
    if (fn_idx != off.fname_update_camera && fn_idx != off.fname_player_tick) return;

    if (fn_idx == off.fname_update_camera) {
        char obj_cls[64];
        void* cls = get_obj_class(obj);
        if (cls && get_obj_name(cls, obj_cls, sizeof(obj_cls)) && str_icontains(obj_cls, "Camera")) {
            g_seen_update_camera = true;
            apply_camera_pov_override(obj, "UpdateCamera");
        }
    } else if (!g_seen_update_camera && fn_idx == off.fname_player_tick && off.pc_camera_off >= 0) {
        char obj_cls[64];
        void* cls = get_obj_class(obj);
        if (cls && get_obj_name(cls, obj_cls, sizeof(obj_cls)) && str_icontains(obj_cls, "PlayerController")) {
            void* cam = nullptr;
            memcpy(&cam, reinterpret_cast<const uint8_t*>(obj) + off.pc_camera_off, sizeof(cam));
            if (ptr_plausible(cam)) {
                apply_camera_pov_override(cam, "PlayerTick");
            }
        }
    }
}

}  // namespace

void camera_init(PovCallback cb) { g_pov_cb = cb; }

bool camera_install_process_event_hook()
{
    void* addr = globals().process_event_addr;
    if (MH_CreateHook(addr, reinterpret_cast<void*>(&hook_process_event),
                      reinterpret_cast<void**>(&g_orig_process_event)) != MH_OK) {
        log_printf("[ue3] Failed to create ProcessEvent hook");
        return false;
    }
    if (MH_EnableHook(addr) != MH_OK) {
        log_printf("[ue3] Failed to enable ProcessEvent hook");
        return false;
    }
    log_printf("[ue3] Hooked UObject::ProcessEvent");
    return true;
}

void camera_install_calc_scene_view_hook()
{
    void* addr = globals().calc_scene_view_addr;
    if (!addr) return;
    if (MH_CreateHook(addr, reinterpret_cast<void*>(&hook_calc_scene_view),
                      reinterpret_cast<void**>(&g_orig_calc_scene_view)) == MH_OK &&
        MH_EnableHook(addr) == MH_OK) {
        log_printf("[ue3] Hooked ULocalPlayer::CalcSceneView");
    } else {
        g_orig_calc_scene_view = nullptr;
        log_printf("[ue3] Warning: Failed to hook ULocalPlayer::CalcSceneView (will fallback to ProcessEvent)");
    }
}

void camera_remove_hooks()
{
    if (globals().calc_scene_view_addr) MH_DisableHook(globals().calc_scene_view_addr);
    if (globals().process_event_addr) MH_DisableHook(globals().process_event_addr);
}

}  // namespace dod3::ue3
