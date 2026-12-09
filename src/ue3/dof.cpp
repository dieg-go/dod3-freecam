#include "ue3/dof.h"
#include "ue3/face.h"
#include "ue3/reflect.h"
#include "ue3/scanner.h"
#include "log.h"
#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <atomic>
#include <mutex>
#include <vector>

namespace dod3 {

namespace {

constexpr float kRadian = 3.14159265358979f / 180.0f;
constexpr float kUnitsPerDegree = 65536.0f / 360.0f;

using FnOverridePP = void(__fastcall*)(void* local_player, const void* pp_settings, float blend_in_time);
using FnClearPP = void(__fastcall*)(void* local_player, float blend_out_time);

struct GameDofSnapshot {
    bool enable_dof = false;
    float falloff = 2.0f;
    float blur_kernel = 16.0f;
    float max_near = 1.0f;
    float min_blur = 0.0f;
    float max_far = 1.0f;
    uint8_t focus_type = 0;
    float focus_inner_radius = 200.0f;
    float focus_distance = 500.0f;
    float focus_position[3] = {};
    float interp_dur = 1.0f;
};

struct EffectDofSnapshot {
    void* effect = nullptr;
    bool use_world_settings = true;
    bool show_in_game = true;
    float falloff = 2.0f;
    float blur_kernel = 16.0f;
    float max_near = 1.0f;
    float min_blur = 0.0f;
    float max_far = 1.0f;
    uint8_t focus_type = 0;
    float focus_inner_radius = 200.0f;
    float focus_distance = 500.0f;
    float focus_position[3] = {};
};

std::mutex g_mu;
DofParams g_params{};
DofUiStatus g_status{};
std::atomic<bool> g_req_sample_game{ false };

// Game-thread state
void* g_last_local_player = nullptr;
bool g_override_applied = false;
bool g_has_saved_snap = false;
GameDofSnapshot g_game_snap{};
std::vector<EffectDofSnapshot> g_saved_effects;
bool g_logged_chains = false;

float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

DofParams clamp_params(DofParams p)
{
    p.focus_offset = clampf(p.focus_offset, -500.0f, 500.0f);
    p.focus_distance = clampf(p.focus_distance, 10.0f, 10000.0f);
    p.focus_inner_radius = clampf(p.focus_inner_radius, 5.0f, 5000.0f);
    p.blur_kernel_size = clampf(p.blur_kernel_size, 0.0f, 64.0f);
    p.falloff_exponent = clampf(p.falloff_exponent, 0.5f, 8.0f);
    p.max_far_blur = clampf(p.max_far_blur, 0.0f, 1.0f);
    p.max_near_blur = clampf(p.max_near_blur, 0.0f, 1.0f);
    p.min_blur = clampf(p.min_blur, 0.0f, 1.0f);
    return p;
}

bool read_bool(const uint8_t* base, int off, uint32_t mask, int max_sz)
{
    if (!base || off < 0 || mask == 0 || (max_sz > 0 && off + 4 > max_sz)) return false;
    uint32_t bits = 0;
    memcpy(&bits, base + off, 4);
    return (bits & mask) != 0;
}

void write_bool(uint8_t* base, int off, uint32_t mask, bool val, int max_sz)
{
    if (!base || off < 0 || mask == 0 || (max_sz > 0 && off + 4 > max_sz)) return;
    uint32_t bits = 0;
    memcpy(&bits, base + off, 4);
    if (val) bits |= mask;
    else bits &= ~mask;
    memcpy(base + off, &bits, 4);
}

float read_float(const uint8_t* base, int off, float fallback, int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 4 > max_sz)) return fallback;
    float v = fallback;
    memcpy(&v, base + off, 4);
    return isfinite(v) ? v : fallback;
}

void write_float(uint8_t* base, int off, float val, int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 4 > max_sz)) return;
    memcpy(base + off, &val, 4);
}

uint8_t read_u8(const uint8_t* base, int off, uint8_t fallback, int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 1 > max_sz)) return fallback;
    return base[off];
}

void write_u8(uint8_t* base, int off, uint8_t val, int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 1 > max_sz)) return;
    base[off] = val;
}

void read_vec3(const uint8_t* base, int off, float out[3], int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 12 > max_sz)) {
        out[0] = out[1] = out[2] = 0.0f;
        return;
    }
    memcpy(out, base + off, 12);
}

void write_vec3(uint8_t* base, int off, const float in[3], int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 12 > max_sz)) return;
    memcpy(base + off, in, 12);
}

bool is_dof_effect_object(void* eff)
{
    if (!ue3::is_valid_uobject(eff)) return false;
    void* cls = ue3::get_obj_class(eff);
    char cls_name[64] = {};
    if (!cls || !ue3::get_obj_name(cls, cls_name, sizeof(cls_name))) return false;
    return ue3::str_icontains(cls_name, "DOF") || ue3::str_icontains(cls_name, "UberPostProcess");
}

bool read_effect_snapshot_safe(void* eff, EffectDofSnapshot& out)
{
    if (!ue3::is_valid_uobject(eff)) return false;
    const auto& off = ue3::offsets();
    const auto* b = reinterpret_cast<const uint8_t*>(eff);
    out.effect = eff;
    __try {
        out.show_in_game = read_bool(b, off.ppe_show_in_game_off, off.ppe_show_in_game_mask, 0);
        out.use_world_settings = read_bool(b, off.ppe_use_world_settings_off, off.ppe_use_world_settings_mask, 0);
        out.falloff = read_float(b, off.dof_eff_falloff_off, 2.0f, 0);
        out.blur_kernel = read_float(b, off.dof_eff_blur_kernel_off, 16.0f, 0);
        out.max_near = read_float(b, off.dof_eff_max_near_off, 1.0f, 0);
        out.min_blur = read_float(b, off.dof_eff_min_blur_off, 0.0f, 0);
        out.max_far = read_float(b, off.dof_eff_max_far_off, 1.0f, 0);
        out.focus_type = read_u8(b, off.dof_eff_focus_type_off, 0, 0);
        out.focus_inner_radius = read_float(b, off.dof_eff_focus_inner_radius_off, 200.0f, 0);
        out.focus_distance = read_float(b, off.dof_eff_focus_distance_off, 500.0f, 0);
        read_vec3(b, off.dof_eff_focus_position_off, out.focus_position, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool write_effect_dof_safe(void* eff, const DofParams& p, float effective_dist)
{
    if (!ue3::is_valid_uobject(eff)) return false;
    const auto& off = ue3::offsets();
    auto* b = reinterpret_cast<uint8_t*>(eff);
    __try {
        if (p.mode == DofMode::Disabled) {
            write_float(b, off.dof_eff_blur_kernel_off, 0.0f, 0);
            write_float(b, off.dof_eff_max_near_off, 0.0f, 0);
            write_float(b, off.dof_eff_max_far_off, 0.0f, 0);
            write_float(b, off.dof_eff_min_blur_off, 0.0f, 0);
        } else {
            write_u8(b, off.dof_eff_focus_type_off, 0 /* FOCUS_Distance */, 0);
            write_float(b, off.dof_eff_focus_distance_off, effective_dist, 0);
            write_float(b, off.dof_eff_focus_inner_radius_off, p.focus_inner_radius, 0);
            write_float(b, off.dof_eff_blur_kernel_off, p.blur_kernel_size, 0);
            write_float(b, off.dof_eff_falloff_off, p.falloff_exponent, 0);
            write_float(b, off.dof_eff_max_far_off, p.max_far_blur, 0);
            write_float(b, off.dof_eff_max_near_off, p.max_near_blur, 0);
            write_float(b, off.dof_eff_min_blur_off, p.min_blur, 0);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool restore_effect_snapshot_safe(const EffectDofSnapshot& snap)
{
    if (!ue3::is_valid_uobject(snap.effect)) return false;
    const auto& off = ue3::offsets();
    auto* b = reinterpret_cast<uint8_t*>(snap.effect);
    __try {
        write_float(b, off.dof_eff_falloff_off, snap.falloff, 0);
        write_float(b, off.dof_eff_blur_kernel_off, snap.blur_kernel, 0);
        write_float(b, off.dof_eff_max_near_off, snap.max_near, 0);
        write_float(b, off.dof_eff_min_blur_off, snap.min_blur, 0);
        write_float(b, off.dof_eff_max_far_off, snap.max_far, 0);
        write_u8(b, off.dof_eff_focus_type_off, snap.focus_type, 0);
        write_float(b, off.dof_eff_focus_inner_radius_off, snap.focus_inner_radius, 0);
        write_float(b, off.dof_eff_focus_distance_off, snap.focus_distance, 0);
        write_vec3(b, off.dof_eff_focus_position_off, snap.focus_position, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void collect_chain_dof_effects(void* chain, const char* src_label, std::vector<void*>& out, bool log_details)
{
    const auto& off = ue3::offsets();
    if (!ue3::is_valid_uobject(chain) || off.pp_chain_effects_off < 0) return;

    ue3::TArray<void*> effects{};
    memcpy(&effects, reinterpret_cast<const uint8_t*>(chain) + off.pp_chain_effects_off, sizeof(effects));
    if (!ue3::ptr_plausible(effects.Data) || effects.Count <= 0 || effects.Count > 64) return;

    char chain_name[64] = "?";
    ue3::get_obj_name(chain, chain_name, sizeof(chain_name));
    if (log_details) {
        log_printf("[ue3/dof] Chain [%s] %s (%d effects):", src_label, chain_name, effects.Count);
    }

    for (int32_t i = 0; i < effects.Count; i++) {
        void* eff = effects.Data[i];
        if (!ue3::is_valid_uobject(eff)) continue;

        const bool is_dof = is_dof_effect_object(eff);
        if (log_details) {
            char cls_name[64] = "?";
            char obj_name[64] = "?";
            char eff_name[64] = "";
            if (void* c = ue3::get_obj_class(eff)) ue3::get_obj_name(c, cls_name, sizeof(cls_name));
            ue3::get_obj_name(eff, obj_name, sizeof(obj_name));
            if (off.ppe_effect_name_off >= 0) {
                ue3::FName fn{};
                memcpy(&fn, reinterpret_cast<const uint8_t*>(eff) + off.ppe_effect_name_off, sizeof(fn));
                ue3::read_fname(fn, eff_name, sizeof(eff_name));
            }
            const auto* eb = reinterpret_cast<const uint8_t*>(eff);
            const bool show = read_bool(eb, off.ppe_show_in_game_off, off.ppe_show_in_game_mask, 0);
            const bool use_ws = read_bool(eb, off.ppe_use_world_settings_off, off.ppe_use_world_settings_mask, 0);
            if (is_dof) {
                EffectDofSnapshot es{};
                read_effect_snapshot_safe(eff, es);
                log_printf("[ue3/dof]   [%d] %s (%s, name=%s) show=%d useWorld=%d dist=%.1f rad=%.1f kernel=%.1f "
                           "falloff=%.2f near=%.2f far=%.2f min=%.2f type=%u",
                           i, cls_name, obj_name, eff_name, show ? 1 : 0, use_ws ? 1 : 0, (double)es.focus_distance,
                           (double)es.focus_inner_radius, (double)es.blur_kernel, (double)es.falloff,
                           (double)es.max_near, (double)es.max_far, (double)es.min_blur, (unsigned)es.focus_type);
            } else {
                log_printf("[ue3/dof]   [%d] %s (%s, name=%s) show=%d useWorld=%d", i, cls_name, obj_name, eff_name,
                           show ? 1 : 0, use_ws ? 1 : 0);
            }
        }

        if (!is_dof) continue;
        bool dup = false;
        for (void* existing : out) {
            if (existing == eff) {
                dup = true;
                break;
            }
        }
        if (!dup) out.push_back(eff);
    }
}

void collect_active_dof_effects(void* local_player, std::vector<void*>& out, bool log_details)
{
    out.clear();
    const auto& off = ue3::offsets();

    if (ue3::is_valid_uobject(local_player)) {
        if (off.lp_player_pp_off >= 0) {
            void* ppc = nullptr;
            memcpy(&ppc, reinterpret_cast<const uint8_t*>(local_player) + off.lp_player_pp_off, sizeof(ppc));
            collect_chain_dof_effects(ppc, "PlayerPostProcess", out, log_details);
        }
        if (off.lp_player_pp_chains_off >= 0) {
            ue3::TArray<void*> chains{};
            memcpy(&chains, reinterpret_cast<const uint8_t*>(local_player) + off.lp_player_pp_chains_off,
                   sizeof(chains));
            if (ue3::ptr_plausible(chains.Data) && chains.Count > 0 && chains.Count <= 32) {
                for (int32_t i = 0; i < chains.Count; i++) {
                    collect_chain_dof_effects(chains.Data[i], "PlayerPPChains", out, log_details);
                }
            }
        }
    }

    if (off.wi_world_pp_chain_off >= 0) {
        if (void* wi = ue3::find_live_world_info()) {
            void* wppc = nullptr;
            memcpy(&wppc, reinterpret_cast<const uint8_t*>(wi) + off.wi_world_pp_chain_off, sizeof(wppc));
            collect_chain_dof_effects(wppc, "WorldPostProcessChain", out, log_details);
        }
    }
}

bool read_snapshot_safe(const uint8_t* pp, GameDofSnapshot& out)
{
    const auto& off = ue3::offsets();
    const int sz = ue3::globals().pp_settings_size;
    __try {
        out.enable_dof = read_bool(pp, off.pp_enable_dof_off, off.pp_enable_dof_mask, sz);
        out.falloff = read_float(pp, off.pp_dof_falloff_off, 2.0f, sz);
        out.blur_kernel = read_float(pp, off.pp_dof_blur_kernel_off, 16.0f, sz);
        out.max_near = read_float(pp, off.pp_dof_max_near_off, 1.0f, sz);
        out.min_blur = read_float(pp, off.pp_dof_min_blur_off, 0.0f, sz);
        out.max_far = read_float(pp, off.pp_dof_max_far_off, 1.0f, sz);
        out.focus_type = read_u8(pp, off.pp_dof_focus_type_off, 0, sz);
        out.focus_inner_radius = read_float(pp, off.pp_dof_focus_inner_radius_off, 200.0f, sz);
        out.focus_distance = read_float(pp, off.pp_dof_focus_distance_off, 500.0f, sz);
        read_vec3(pp, off.pp_dof_focus_position_off, out.focus_position, sz);
        out.interp_dur = read_float(pp, off.pp_dof_interp_dur_off, 1.0f, sz);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool restore_snapshot_safe(uint8_t* pp, const GameDofSnapshot& snap)
{
    const auto& off = ue3::offsets();
    const int sz = ue3::globals().pp_settings_size;
    __try {
        write_bool(pp, off.pp_enable_dof_off, off.pp_enable_dof_mask, snap.enable_dof, sz);
        write_float(pp, off.pp_dof_falloff_off, snap.falloff, sz);
        write_float(pp, off.pp_dof_blur_kernel_off, snap.blur_kernel, sz);
        write_float(pp, off.pp_dof_max_near_off, snap.max_near, sz);
        write_float(pp, off.pp_dof_min_blur_off, snap.min_blur, sz);
        write_float(pp, off.pp_dof_max_far_off, snap.max_far, sz);
        write_u8(pp, off.pp_dof_focus_type_off, snap.focus_type, sz);
        write_float(pp, off.pp_dof_focus_inner_radius_off, snap.focus_inner_radius, sz);
        write_float(pp, off.pp_dof_focus_distance_off, snap.focus_distance, sz);
        write_vec3(pp, off.pp_dof_focus_position_off, snap.focus_position, sz);
        write_float(pp, off.pp_dof_interp_dur_off, snap.interp_dur, sz);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void write_dof_fields(uint8_t* pp, const DofParams& p, float effective_dist, bool write_overrides, int max_sz)
{
    const auto& off = ue3::offsets();

    if (p.mode == DofMode::Disabled) {
        if (write_overrides) {
            write_bool(pp, off.pp_ovr_enable_dof_off, off.pp_ovr_enable_dof_mask, true, max_sz);
            write_bool(pp, off.pp_ovr_dof_interp_dur_off, off.pp_ovr_dof_interp_dur_mask, true, max_sz);
        }
        write_bool(pp, off.pp_enable_dof_off, off.pp_enable_dof_mask, false, max_sz);
        write_float(pp, off.pp_dof_interp_dur_off, 0.0f, max_sz);
        return;
    }

    // DofMode::Custom
    if (write_overrides) {
        write_bool(pp, off.pp_ovr_enable_dof_off, off.pp_ovr_enable_dof_mask, true, max_sz);
        write_bool(pp, off.pp_ovr_dof_focus_type_off, off.pp_ovr_dof_focus_type_mask, true, max_sz);
        write_bool(pp, off.pp_ovr_dof_focus_distance_off, off.pp_ovr_dof_focus_distance_mask, true, max_sz);
        write_bool(pp, off.pp_ovr_dof_focus_inner_radius_off, off.pp_ovr_dof_focus_inner_radius_mask, true, max_sz);
        write_bool(pp, off.pp_ovr_dof_blur_kernel_off, off.pp_ovr_dof_blur_kernel_mask, true, max_sz);
        write_bool(pp, off.pp_ovr_dof_falloff_off, off.pp_ovr_dof_falloff_mask, true, max_sz);
        write_bool(pp, off.pp_ovr_dof_max_far_off, off.pp_ovr_dof_max_far_mask, true, max_sz);
        write_bool(pp, off.pp_ovr_dof_max_near_off, off.pp_ovr_dof_max_near_mask, true, max_sz);
        write_bool(pp, off.pp_ovr_dof_min_blur_off, off.pp_ovr_dof_min_blur_mask, true, max_sz);
        write_bool(pp, off.pp_ovr_dof_interp_dur_off, off.pp_ovr_dof_interp_dur_mask, true, max_sz);
    }

    write_bool(pp, off.pp_enable_dof_off, off.pp_enable_dof_mask, true, max_sz);
    write_u8(pp, off.pp_dof_focus_type_off, 0 /* FOCUS_Distance */, max_sz);
    write_float(pp, off.pp_dof_focus_distance_off, effective_dist, max_sz);
    write_float(pp, off.pp_dof_focus_inner_radius_off, p.focus_inner_radius, max_sz);
    write_float(pp, off.pp_dof_blur_kernel_off, p.blur_kernel_size, max_sz);
    write_float(pp, off.pp_dof_falloff_off, p.falloff_exponent, max_sz);
    write_float(pp, off.pp_dof_max_far_off, p.max_far_blur, max_sz);
    write_float(pp, off.pp_dof_max_near_off, p.max_near_blur, max_sz);
    write_float(pp, off.pp_dof_min_blur_off, p.min_blur, max_sz);
    write_float(pp, off.pp_dof_interp_dur_off, 0.0f, max_sz);
}

bool write_dof_fields_safe(uint8_t* pp, const DofParams& p, float effective_dist, bool write_overrides, int max_sz)
{
    __try {
        write_dof_fields(pp, p, effective_dist, write_overrides, max_sz);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool call_override_pp_safe(void* local_player, const void* pp_buf, float blend_in_time)
{
    const int vtoff = ue3::globals().lp_override_pp_vtoff;
    if (vtoff < 0 || !ue3::is_valid_uobject(local_player)) return false;
    void** vtable = nullptr;
    memcpy(&vtable, local_player, sizeof(vtable));
    if (!ue3::ptr_plausible(vtable)) return false;
    void* fn = vtable[vtoff / sizeof(void*)];
    if (!ue3::in_text_section(fn)) return false;

    __try {
        reinterpret_cast<FnOverridePP>(fn)(local_player, pp_buf, blend_in_time);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool call_clear_pp_safe(void* local_player, float blend_out_time)
{
    const int vtoff = ue3::globals().lp_clear_pp_vtoff;
    if (vtoff < 0 || !ue3::is_valid_uobject(local_player)) return false;
    void** vtable = nullptr;
    memcpy(&vtable, local_player, sizeof(vtable));
    if (!ue3::ptr_plausible(vtable)) return false;
    void* fn = vtable[vtoff / sizeof(void*)];
    if (!ue3::in_text_section(fn)) return false;

    __try {
        reinterpret_cast<FnClearPP>(fn)(local_player, blend_out_time);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint8_t* get_last_pp_settings(void* local_player)
{
    const auto& off = ue3::offsets();
    if (!ue3::is_valid_uobject(local_player)) return nullptr;
    if (off.lp_current_pp_info_off < 0 || off.pp_info_last_settings_off < 0) return nullptr;
    return reinterpret_cast<uint8_t*>(local_player) + off.lp_current_pp_info_off + off.pp_info_last_settings_off;
}

bool is_dof_reflection_ready()
{
    const auto& off = ue3::offsets();
    return ue3::is_reflection_ready() && off.lp_current_pp_info_off >= 0 && off.pp_info_last_settings_off >= 0 &&
           off.pp_enable_dof_off >= 0 && off.pp_dof_focus_distance_off >= 0 && off.pp_dof_focus_inner_radius_off >= 0 &&
           off.pp_dof_blur_kernel_off >= 0 && ue3::globals().pp_settings_size > 0 &&
           ue3::globals().pp_settings_size <= 1024;
}

void clear_override_now(void* local_player)
{
    if (!g_override_applied) return;
    void* lp = ue3::is_valid_uobject(local_player) ? local_player : g_last_local_player;
    if (ue3::is_valid_uobject(lp)) {
        call_clear_pp_safe(lp, 0.0f);
        if (g_has_saved_snap) {
            if (uint8_t* last_pp = get_last_pp_settings(lp)) {
                restore_snapshot_safe(last_pp, g_game_snap);
            }
        }
    }
    for (const auto& es : g_saved_effects) {
        restore_effect_snapshot_safe(es);
    }
    g_saved_effects.clear();
    g_override_applied = false;
    g_has_saved_snap = false;
}

bool compute_autofocus_depth(void* pawn, const FreeCamPov& pov, float& out_depth, bool& out_using_head)
{
    float target_pos[3] = {};
    bool have_target = false;
    out_using_head = false;

    if (ue3::face_get_head_world_pos(target_pos)) {
        have_target = true;
        out_using_head = true;
    } else {
        void* p = ue3::is_valid_uobject(pawn) ? pawn : ue3::find_player_pawn();
        if (ue3::is_valid_uobject(p) && ue3::get_actor_location(p, target_pos)) {
            have_target = true;
        }
    }

    if (!have_target) return false;

    // Project (target - cam) onto camera forward vector to match UE3 SceneDepth plane.
    const float pitch_rad = ((float)pov.rotation[0] / kUnitsPerDegree) * kRadian;
    const float yaw_rad = ((float)pov.rotation[1] / kUnitsPerDegree) * kRadian;
    const float cp = cosf(pitch_rad);
    const float fwd[3] = { cp * cosf(yaw_rad), cp * sinf(yaw_rad), sinf(pitch_rad) };

    const float dx = target_pos[0] - pov.location[0];
    const float dy = target_pos[1] - pov.location[1];
    const float dz = target_pos[2] - pov.location[2];
    const float depth = dx * fwd[0] + dy * fwd[1] + dz * fwd[2];
    if (!isfinite(depth)) return false;

    out_depth = depth;
    return true;
}

}  // namespace

DofParams dof_get_params()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_params;
}

void dof_set_params(const DofParams& params)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_params = clamp_params(params);
}

void dof_apply_preset(DofPreset preset)
{
    std::lock_guard<std::mutex> lk(g_mu);
    switch (preset) {
        case DofPreset::Portrait:
            g_params.mode = DofMode::Custom;
            g_params.auto_focus = true;
            g_params.focus_offset = 0.0f;
            g_params.focus_inner_radius = 90.0f;
            g_params.blur_kernel_size = 24.0f;
            g_params.falloff_exponent = 2.0f;
            g_params.max_far_blur = 1.0f;
            g_params.max_near_blur = 0.65f;
            g_params.min_blur = 0.0f;
            break;
        case DofPreset::Cinematic:
            g_params.mode = DofMode::Custom;
            g_params.auto_focus = true;
            g_params.focus_offset = 0.0f;
            g_params.focus_inner_radius = 250.0f;
            g_params.blur_kernel_size = 16.0f;
            g_params.falloff_exponent = 1.5f;
            g_params.max_far_blur = 0.85f;
            g_params.max_near_blur = 0.50f;
            g_params.min_blur = 0.0f;
            break;
        case DofPreset::Macro:
            g_params.mode = DofMode::Custom;
            g_params.auto_focus = true;
            g_params.focus_offset = 0.0f;
            g_params.focus_inner_radius = 35.0f;
            g_params.blur_kernel_size = 32.0f;
            g_params.falloff_exponent = 2.5f;
            g_params.max_far_blur = 1.0f;
            g_params.max_near_blur = 1.0f;
            g_params.min_blur = 0.0f;
            break;
        case DofPreset::Off:
            g_params.mode = DofMode::Disabled;
            break;
    }
    g_params = clamp_params(g_params);
}

void dof_request_sample_game()
{
    g_req_sample_game.store(true, std::memory_order_release);
}

void dof_reset()
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_params = DofParams{};
}

DofUiStatus dof_get_status()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_status;
}

namespace ue3 {

void dof_pre_calc_scene_view(void* local_player, void* pawn, const FreeCamPov& pov, bool photomode_active)
{
    if (is_valid_uobject(local_player)) {
        g_last_local_player = local_player;
    }

    const bool ready = is_dof_reflection_ready();
    uint8_t* last_pp = ready ? get_last_pp_settings(local_player) : nullptr;
    if (!ready || !last_pp) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_status.ready = false;
        return;
    }

    // Collect active DOFEffect / UberPostProcessEffect instances from player & world chains.
    std::vector<void*> active_effects;
    const bool log_now = photomode_active && !g_logged_chains;
    if (photomode_active || g_override_applied) {
        collect_active_dof_effects(local_player, active_effects, log_now);
        if (log_now) g_logged_chains = true;
    }

    // Track the game's live DOF whenever we are not actively overriding it.
    EffectDofSnapshot live_direct_eff{};
    bool has_direct_eff = false;
    if (!g_override_applied) {
        read_snapshot_safe(last_pp, g_game_snap);
        for (void* eff : active_effects) {
            EffectDofSnapshot es{};
            if (read_effect_snapshot_safe(eff, es) && !es.use_world_settings) {
                live_direct_eff = es;
                has_direct_eff = true;
                break;
            }
        }
    } else {
        for (const auto& es : g_saved_effects) {
            if (!es.use_world_settings) {
                live_direct_eff = es;
                has_direct_eff = true;
                break;
            }
        }
    }

    // Handle one-shot "Sample Game DOF" request from the UI.
    if (g_req_sample_game.exchange(false, std::memory_order_acq_rel)) {
        DofParams sampled{};
        sampled.mode = DofMode::Custom;
        sampled.auto_focus = false;
        sampled.focus_offset = 0.0f;
        if (has_direct_eff) {
            sampled.focus_distance = live_direct_eff.focus_distance;
            sampled.focus_inner_radius = live_direct_eff.focus_inner_radius;
            sampled.blur_kernel_size = live_direct_eff.blur_kernel;
            sampled.falloff_exponent = live_direct_eff.falloff;
            sampled.max_far_blur = live_direct_eff.max_far;
            sampled.max_near_blur = live_direct_eff.max_near;
            sampled.min_blur = live_direct_eff.min_blur;
        } else {
            sampled.focus_distance = g_game_snap.focus_distance;
            sampled.focus_inner_radius = g_game_snap.focus_inner_radius;
            sampled.blur_kernel_size = g_game_snap.blur_kernel;
            sampled.falloff_exponent = g_game_snap.falloff;
            sampled.max_far_blur = g_game_snap.max_far;
            sampled.max_near_blur = g_game_snap.max_near;
            sampled.min_blur = g_game_snap.min_blur;
        }
        sampled = clamp_params(sampled);

        std::lock_guard<std::mutex> lk(g_mu);
        g_params = sampled;
    }

    DofParams params{};
    {
        std::lock_guard<std::mutex> lk(g_mu);
        params = g_params;
    }

    float af_depth = 0.0f;
    bool af_using_head = false;
    const bool af_has_target = compute_autofocus_depth(pawn, pov, af_depth, af_using_head);
    const float effective_dist =
        (params.auto_focus && af_has_target) ? clampf(af_depth + params.focus_offset, 1.0f, 50000.0f)
                                             : params.focus_distance;

    // Publish live status for UI readout.
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_status.ready = true;
        g_status.auto_focus_has_target = af_has_target;
        g_status.auto_focus_using_head = af_using_head;
        g_status.live_focus_distance = effective_dist;
        if (has_direct_eff) {
            g_status.game_dof_enabled = live_direct_eff.show_in_game && live_direct_eff.blur_kernel > 0.01f &&
                                        (live_direct_eff.max_far > 0.001f || live_direct_eff.max_near > 0.001f);
            g_status.game_focus_distance = live_direct_eff.focus_distance;
            g_status.game_inner_radius = live_direct_eff.focus_inner_radius;
            g_status.game_blur_kernel = live_direct_eff.blur_kernel;
        } else {
            g_status.game_dof_enabled = g_game_snap.enable_dof;
            g_status.game_focus_distance = g_game_snap.focus_distance;
            g_status.game_inner_radius = g_game_snap.focus_inner_radius;
            g_status.game_blur_kernel = g_game_snap.blur_kernel;
        }
    }

    const bool want_override = photomode_active && (params.mode != DofMode::GameDefault);
    if (!want_override) {
        clear_override_now(local_player);
        return;
    }

    if (!g_override_applied) {
        g_has_saved_snap = true;
        g_saved_effects.clear();
        for (void* eff : active_effects) {
            EffectDofSnapshot es{};
            if (read_effect_snapshot_safe(eff, es)) {
                g_saved_effects.push_back(es);
            }
        }
        g_override_applied = true;
        log_printf("[ue3/dof] Override active (mode=%d, effects=%zu, direct=%d, game_dof=%d dist=%.1f rad=%.1f "
                   "kernel=%.1f)",
                   static_cast<int>(params.mode), g_saved_effects.size(), has_direct_eff ? 1 : 0,
                   g_status.game_dof_enabled ? 1 : 0, (double)g_status.game_focus_distance,
                   (double)g_status.game_inner_radius, (double)g_status.game_blur_kernel);
    }

    // 1. Apply via ULocalPlayer::OverridePostProcessSettings(buf, 0.0f) for effects with bUseWorldSettings=true.
    alignas(16) uint8_t pp_buf[1024] = {};
    const int pp_sz = globals().pp_settings_size;
    write_dof_fields(pp_buf, params, effective_dist, /*write_overrides=*/true, pp_sz);
    call_override_pp_safe(local_player, pp_buf, 0.0f);

    // 2. Sync CurrentPPInfo.LastSettings directly so WorldSettings-driven DOF updates instantaneously while frozen.
    write_dof_fields_safe(last_pp, params, effective_dist, /*write_overrides=*/false, pp_sz);

    // 3. Also apply directly to any active DOFEffect / UberPostProcessEffect with bUseWorldSettings=false.
    for (void* eff : active_effects) {
        bool already_saved = false;
        bool use_ws = true;
        for (const auto& es : g_saved_effects) {
            if (es.effect == eff) {
                already_saved = true;
                use_ws = es.use_world_settings;
                break;
            }
        }
        if (!already_saved) {
            EffectDofSnapshot es{};
            if (read_effect_snapshot_safe(eff, es)) {
                use_ws = es.use_world_settings;
                g_saved_effects.push_back(es);
            }
        }
        if (!use_ws) {
            write_effect_dof_safe(eff, params, effective_dist);
        }
    }
}

void dof_on_photomode_exit()
{
    clear_override_now(g_last_local_player);
    g_logged_chains = false;
    dof_reset();
}

}  // namespace ue3

}  // namespace dod3
