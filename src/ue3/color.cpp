#include "ue3/color.h"
#include "ue3/postprocess.h"
#include "ue3/reflect.h"
#include "ue3/scanner.h"
#include "log.h"
#include <MinHook.h>
#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <mutex>
#include <vector>

namespace dod3 {

namespace {

struct GameColorSnapshot {
    bool enable_scene_effect = false;
    float desaturation = 0.0f;
    float colorize[3] = { 1.0f, 1.0f, 1.0f };
    float highlights[3] = { 1.0f, 1.0f, 1.0f };
    float midtones[3] = { 1.0f, 1.0f, 1.0f };
    float shadows[3] = { 0.0f, 0.0f, 0.0f };
    float tonemapper_scale = 1.0f;
    float image_grain = 0.0f;
    float interp_dur = 1.0f;
    void* lut_tex = nullptr;
};

struct EffectColorSnapshot {
    void* effect = nullptr;
    bool use_world_settings = true;
    bool show_in_game = true;
    float desaturation = 0.0f;
    float colorize[3] = { 1.0f, 1.0f, 1.0f };
    float highlights[3] = { 1.0f, 1.0f, 1.0f };
    float midtones[3] = { 1.0f, 1.0f, 1.0f };
    float shadows[3] = { 0.0f, 0.0f, 0.0f };
    float tonemapper_scale = 1.0f;
    uint8_t tonemapper_type = 0;
    float image_grain = 0.0f;
    bool enable_grain = false;
};

struct FLutBlenderRaw {
    ue3::TArray<void*> textures;
    ue3::TArray<float> weights;
};

std::mutex g_mu;
ColorParams g_params{};
ColorUiStatus g_status{};
std::atomic<bool> g_req_sample_game{ false };
std::atomic<bool> g_req_sample_no_lut{ false };

// Game-thread state
void* g_last_local_player = nullptr;
bool g_override_applied = false;
bool g_has_saved_snap = false;
GameColorSnapshot g_game_snap{};
std::vector<EffectColorSnapshot> g_saved_effects;
bool g_logged_effects = false;

// FSceneView FLUTBlender discovery cache (game thread only)
int g_scene_view_lut_off = -1;
bool g_logged_lut_blender = false;
void* g_last_detected_lut_tex = nullptr;
uint8_t g_detected_tonemapper_type = 0;

ColorParams clamp_params(ColorParams p)
{
    p.lut_strength = ue3::pp_clampf(p.lut_strength, 0.0f, 1.0f);
    p.desaturation = ue3::pp_clampf(p.desaturation, -1.0f, 1.0f);
    p.tonemapper_scale = ue3::pp_clampf(p.tonemapper_scale, 0.0f, 4.0f);
    p.image_grain_scale = ue3::pp_clampf(p.image_grain_scale, 0.0f, 1.0f);
    for (int i = 0; i < 3; i++) {
        p.colorize[i] = ue3::pp_clampf(p.colorize[i], 0.0f, 2.0f);
        p.shadows[i] = ue3::pp_clampf(p.shadows[i], -0.5f, 0.5f);
        p.midtones[i] = ue3::pp_clampf(p.midtones[i], 0.2f, 3.0f);
        p.highlights[i] = ue3::pp_clampf(p.highlights[i], 0.2f, 3.0f);
    }
    return p;
}

ColorParams make_neutral_params()
{
    ColorParams p{};
    p.mode = ColorMode::Neutral;
    p.lut_strength = 0.0f;
    p.desaturation = 0.0f;
    p.tonemapper_scale = 1.0f;
    p.image_grain_scale = 0.0f;
    p.colorize[0] = p.colorize[1] = p.colorize[2] = 1.0f;
    p.shadows[0] = p.shadows[1] = p.shadows[2] = 0.0f;
    p.midtones[0] = p.midtones[1] = p.midtones[2] = 1.0f;
    p.highlights[0] = p.highlights[1] = p.highlights[2] = 1.0f;
    return p;
}

bool is_uber_pp_effect_object(void* eff)
{
    if (!ue3::is_valid_uobject(eff)) return false;
    void* cls = ue3::get_obj_class(eff);
    char cls_name[64] = {};
    if (!cls || !ue3::get_obj_name(cls, cls_name, sizeof(cls_name))) return false;
    return ue3::str_icontains(cls_name, "UberPostProcess");
}

bool read_effect_snapshot_safe(void* eff, EffectColorSnapshot& out)
{
    if (!ue3::is_valid_uobject(eff)) return false;
    const auto& off = ue3::offsets();
    const auto* b = reinterpret_cast<const uint8_t*>(eff);
    out.effect = eff;
    __try {
        out.show_in_game = ue3::pp_read_bool(b, off.ppe_show_in_game_off, off.ppe_show_in_game_mask, 0);
        out.use_world_settings =
            ue3::pp_read_bool(b, off.ppe_use_world_settings_off, off.ppe_use_world_settings_mask, 0);
        out.desaturation = ue3::pp_read_float(b, off.color_eff_desaturation_off, 0.0f, 0);
        if (off.color_eff_colorize_off >= 0) ue3::pp_read_vec3(b, off.color_eff_colorize_off, out.colorize, 0);
        if (off.color_eff_highlights_off >= 0) ue3::pp_read_vec3(b, off.color_eff_highlights_off, out.highlights, 0);
        if (off.color_eff_midtones_off >= 0) ue3::pp_read_vec3(b, off.color_eff_midtones_off, out.midtones, 0);
        if (off.color_eff_shadows_off >= 0) ue3::pp_read_vec3(b, off.color_eff_shadows_off, out.shadows, 0);
        out.tonemapper_scale = ue3::pp_read_float(b, off.color_eff_tonemapper_scale_off, 1.0f, 0);
        out.tonemapper_type = ue3::pp_read_u8(b, off.color_eff_tonemapper_type_off, 0, 0);
        out.image_grain = ue3::pp_read_float(b, off.color_eff_image_grain_off, 0.0f, 0);
        out.enable_grain = ue3::pp_read_bool(b, off.color_eff_enable_grain_off, off.color_eff_enable_grain_mask, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void compute_effective_colorize(const ColorParams& p, float out_colorize[3])
{
    // When UE3's UberPostProcessEffect has TonemapperType == 0 (Tonemapper_Off), the pixel shader
    // ignores TonemapperScale; apply Exposure as a linear SceneColorize gain multiplier instead.
    const float gain = (g_detected_tonemapper_type == 0) ? p.tonemapper_scale : 1.0f;
    for (int i = 0; i < 3; i++) {
        out_colorize[i] = p.colorize[i] * gain;
    }
}

bool write_effect_color_safe(void* eff, const ColorParams& p)
{
    if (!ue3::is_valid_uobject(eff)) return false;
    const auto& off = ue3::offsets();
    auto* b = reinterpret_cast<uint8_t*>(eff);
    float eff_colorize[3] = {};
    compute_effective_colorize(p, eff_colorize);
    __try {
        ue3::pp_write_float(b, off.color_eff_desaturation_off, p.desaturation, 0);
        ue3::pp_write_vec3(b, off.color_eff_colorize_off, eff_colorize, 0);
        ue3::pp_write_vec3(b, off.color_eff_highlights_off, p.highlights, 0);
        ue3::pp_write_vec3(b, off.color_eff_midtones_off, p.midtones, 0);
        ue3::pp_write_vec3(b, off.color_eff_shadows_off, p.shadows, 0);
        ue3::pp_write_float(b, off.color_eff_tonemapper_scale_off, p.tonemapper_scale, 0);
        ue3::pp_write_float(b, off.color_eff_image_grain_off, p.image_grain_scale, 0);
        if (off.color_eff_enable_grain_off >= 0) {
            ue3::pp_write_bool(b, off.color_eff_enable_grain_off, off.color_eff_enable_grain_mask,
                               p.image_grain_scale > 0.0001f, 0);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool restore_effect_snapshot_safe(const EffectColorSnapshot& snap)
{
    if (!ue3::is_valid_uobject(snap.effect)) return false;
    const auto& off = ue3::offsets();
    auto* b = reinterpret_cast<uint8_t*>(snap.effect);
    __try {
        ue3::pp_write_float(b, off.color_eff_desaturation_off, snap.desaturation, 0);
        ue3::pp_write_vec3(b, off.color_eff_colorize_off, snap.colorize, 0);
        ue3::pp_write_vec3(b, off.color_eff_highlights_off, snap.highlights, 0);
        ue3::pp_write_vec3(b, off.color_eff_midtones_off, snap.midtones, 0);
        ue3::pp_write_vec3(b, off.color_eff_shadows_off, snap.shadows, 0);
        ue3::pp_write_float(b, off.color_eff_tonemapper_scale_off, snap.tonemapper_scale, 0);
        ue3::pp_write_float(b, off.color_eff_image_grain_off, snap.image_grain, 0);
        ue3::pp_write_bool(b, off.color_eff_enable_grain_off, off.color_eff_enable_grain_mask, snap.enable_grain, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void collect_chain_color_effects(void* chain, const char* src_label, std::vector<void*>& out, bool log_details)
{
    const auto& off = ue3::offsets();
    if (!ue3::is_valid_uobject(chain) || off.pp_chain_effects_off < 0) return;

    ue3::TArray<void*> effects{};
    memcpy(&effects, reinterpret_cast<const uint8_t*>(chain) + off.pp_chain_effects_off, sizeof(effects));
    if (!ue3::ptr_plausible(effects.Data) || effects.Count <= 0 || effects.Count > 64) return;

    for (int32_t i = 0; i < effects.Count; i++) {
        void* eff = effects.Data[i];
        if (!ue3::is_valid_uobject(eff)) continue;

        if (log_details && off.mat_eff_material_off >= 0) {
            void* cls = ue3::get_obj_class(eff);
            char cls_name[64] = {};
            if (cls && ue3::get_obj_name(cls, cls_name, sizeof(cls_name)) &&
                ue3::str_icontains(cls_name, "MaterialEffect")) {
                const bool show = ue3::pp_read_bool(reinterpret_cast<const uint8_t*>(eff), off.ppe_show_in_game_off,
                                                    off.ppe_show_in_game_mask, 0);
                if (show) {
                    void* mat = ue3::pp_read_ptr(reinterpret_cast<const uint8_t*>(eff), off.mat_eff_material_off, 0);
                    char mat_name[64] = "None";
                    char mat_cls[64] = "?";
                    if (ue3::is_valid_uobject(mat)) {
                        ue3::get_obj_name(mat, mat_name, sizeof(mat_name));
                        if (void* mc = ue3::get_obj_class(mat)) ue3::get_obj_name(mc, mat_cls, sizeof(mat_cls));
                    }
                    log_printf("[ue3/color] [%s] [%d] Active MaterialEffect -> Material=%s (%s)", src_label, i,
                               mat_name, mat_cls);
                }
            }
        }

        if (!is_uber_pp_effect_object(eff)) continue;

        if (log_details) {
            char cls_name[64] = "?";
            char obj_name[64] = "?";
            if (void* c = ue3::get_obj_class(eff)) ue3::get_obj_name(c, cls_name, sizeof(cls_name));
            ue3::get_obj_name(eff, obj_name, sizeof(obj_name));
            EffectColorSnapshot es{};
            read_effect_snapshot_safe(eff, es);
            log_printf("[ue3/color] [%s] [%d] %s (%s) show=%d useWorld=%d desat=%.2f tone=%.2f(type=%u) "
                       "grain=%.2f(en=%d)",
                       src_label, i, cls_name, obj_name, es.show_in_game ? 1 : 0, es.use_world_settings ? 1 : 0,
                       (double)es.desaturation, (double)es.tonemapper_scale, (unsigned)es.tonemapper_type,
                       (double)es.image_grain, es.enable_grain ? 1 : 0);
        }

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

void collect_active_color_effects(void* local_player, std::vector<void*>& out, bool log_details)
{
    out.clear();
    const auto& off = ue3::offsets();

    if (ue3::is_valid_uobject(local_player)) {
        if (off.lp_player_pp_off >= 0) {
            void* ppc = nullptr;
            memcpy(&ppc, reinterpret_cast<const uint8_t*>(local_player) + off.lp_player_pp_off, sizeof(ppc));
            collect_chain_color_effects(ppc, "PlayerPostProcess", out, log_details);
        }
        if (off.lp_player_pp_chains_off >= 0) {
            ue3::TArray<void*> chains{};
            memcpy(&chains, reinterpret_cast<const uint8_t*>(local_player) + off.lp_player_pp_chains_off,
                   sizeof(chains));
            if (ue3::ptr_plausible(chains.Data) && chains.Count > 0 && chains.Count <= 32) {
                for (int32_t i = 0; i < chains.Count; i++) {
                    collect_chain_color_effects(chains.Data[i], "PlayerPPChains", out, log_details);
                }
            }
        }
    }

    if (off.wi_world_pp_chain_off >= 0) {
        if (void* wi = ue3::find_live_world_info()) {
            void* wppc = nullptr;
            memcpy(&wppc, reinterpret_cast<const uint8_t*>(wi) + off.wi_world_pp_chain_off, sizeof(wppc));
            collect_chain_color_effects(wppc, "WorldPostProcessChain", out, log_details);
        }
    }
}

bool read_snapshot_safe(const uint8_t* pp, GameColorSnapshot& out)
{
    const auto& off = ue3::offsets();
    const int sz = ue3::globals().pp_settings_size;
    __try {
        out.enable_scene_effect =
            ue3::pp_read_bool(pp, off.pp_enable_scene_effect_off, off.pp_enable_scene_effect_mask, sz);
        out.desaturation = ue3::pp_read_float(pp, off.pp_scene_desaturation_off, 0.0f, sz);
        if (off.pp_scene_colorize_off >= 0) ue3::pp_read_vec3(pp, off.pp_scene_colorize_off, out.colorize, sz);
        if (off.pp_scene_highlights_off >= 0) ue3::pp_read_vec3(pp, off.pp_scene_highlights_off, out.highlights, sz);
        if (off.pp_scene_midtones_off >= 0) ue3::pp_read_vec3(pp, off.pp_scene_midtones_off, out.midtones, sz);
        if (off.pp_scene_shadows_off >= 0) ue3::pp_read_vec3(pp, off.pp_scene_shadows_off, out.shadows, sz);
        out.tonemapper_scale = ue3::pp_read_float(pp, off.pp_scene_tonemapper_scale_off, 1.0f, sz);
        out.image_grain = ue3::pp_read_float(pp, off.pp_scene_image_grain_off, 0.0f, sz);
        out.interp_dur = ue3::pp_read_float(pp, off.pp_scene_interp_dur_off, 1.0f, sz);
        out.lut_tex = ue3::pp_read_ptr(pp, off.pp_color_grading_lut_tex_off, sz);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool restore_snapshot_safe(uint8_t* pp, const GameColorSnapshot& snap)
{
    const auto& off = ue3::offsets();
    const int sz = ue3::globals().pp_settings_size;
    __try {
        ue3::pp_write_bool(pp, off.pp_enable_scene_effect_off, off.pp_enable_scene_effect_mask,
                           snap.enable_scene_effect, sz);
        ue3::pp_write_float(pp, off.pp_scene_desaturation_off, snap.desaturation, sz);
        ue3::pp_write_vec3(pp, off.pp_scene_colorize_off, snap.colorize, sz);
        ue3::pp_write_vec3(pp, off.pp_scene_highlights_off, snap.highlights, sz);
        ue3::pp_write_vec3(pp, off.pp_scene_midtones_off, snap.midtones, sz);
        ue3::pp_write_vec3(pp, off.pp_scene_shadows_off, snap.shadows, sz);
        ue3::pp_write_float(pp, off.pp_scene_tonemapper_scale_off, snap.tonemapper_scale, sz);
        ue3::pp_write_float(pp, off.pp_scene_image_grain_off, snap.image_grain, sz);
        ue3::pp_write_float(pp, off.pp_scene_interp_dur_off, snap.interp_dur, sz);
        if (off.pp_color_grading_lut_tex_off >= 0 && (!snap.lut_tex || ue3::is_valid_uobject(snap.lut_tex))) {
            ue3::pp_write_ptr(pp, off.pp_color_grading_lut_tex_off, snap.lut_tex, sz);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void write_color_fields(uint8_t* pp, const ColorParams& p, bool write_overrides, bool strip_lut_via_pp, int max_sz)
{
    const auto& off = ue3::offsets();

    if (write_overrides) {
        ue3::pp_write_bool(pp, off.pp_ovr_enable_scene_effect_off, off.pp_ovr_enable_scene_effect_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_scene_desaturation_off, off.pp_ovr_scene_desaturation_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_scene_colorize_off, off.pp_ovr_scene_colorize_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_scene_highlights_off, off.pp_ovr_scene_highlights_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_scene_midtones_off, off.pp_ovr_scene_midtones_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_scene_shadows_off, off.pp_ovr_scene_shadows_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_scene_tonemapper_scale_off, off.pp_ovr_scene_tonemapper_scale_mask, true,
                           max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_scene_image_grain_off, off.pp_ovr_scene_image_grain_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_scene_interp_dur_off, off.pp_ovr_scene_interp_dur_mask, true, max_sz);
        if (strip_lut_via_pp) {
            ue3::pp_write_bool(pp, off.pp_ovr_color_grading_lut_tex_off, off.pp_ovr_color_grading_lut_tex_mask, true,
                               max_sz);
        }
    }

    float eff_colorize[3] = {};
    compute_effective_colorize(p, eff_colorize);

    ue3::pp_write_bool(pp, off.pp_enable_scene_effect_off, off.pp_enable_scene_effect_mask, true, max_sz);
    ue3::pp_write_float(pp, off.pp_scene_desaturation_off, p.desaturation, max_sz);
    ue3::pp_write_vec3(pp, off.pp_scene_colorize_off, eff_colorize, max_sz);
    ue3::pp_write_vec3(pp, off.pp_scene_highlights_off, p.highlights, max_sz);
    ue3::pp_write_vec3(pp, off.pp_scene_midtones_off, p.midtones, max_sz);
    ue3::pp_write_vec3(pp, off.pp_scene_shadows_off, p.shadows, max_sz);
    ue3::pp_write_float(pp, off.pp_scene_tonemapper_scale_off, p.tonemapper_scale, max_sz);
    ue3::pp_write_float(pp, off.pp_scene_image_grain_off, p.image_grain_scale, max_sz);
    ue3::pp_write_float(pp, off.pp_scene_interp_dur_off, 0.0f, max_sz);
    if (strip_lut_via_pp) {
        ue3::pp_write_ptr(pp, off.pp_color_grading_lut_tex_off, nullptr, max_sz);
    }
}

bool write_color_fields_safe(uint8_t* pp, const ColorParams& p, bool write_overrides, bool strip_lut_via_pp, int max_sz)
{
    __try {
        write_color_fields(pp, p, write_overrides, strip_lut_via_pp, max_sz);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_color_reflection_ready()
{
    const auto& off = ue3::offsets();
    return ue3::pp_is_base_reflection_ready() &&
           (off.pp_scene_desaturation_off >= 0 || off.color_eff_desaturation_off >= 0 ||
            off.pp_scene_highlights_off >= 0 || off.pp_scene_tonemapper_scale_off >= 0 ||
            off.pp_color_grading_lut_tex_off >= 0);
}

void clear_override_now(void* local_player)
{
    if (!g_override_applied) return;
    void* lp = ue3::is_valid_uobject(local_player) ? local_player : g_last_local_player;
    if (ue3::is_valid_uobject(lp) && g_has_saved_snap) {
        if (uint8_t* last_pp = ue3::pp_get_last_settings(lp)) {
            restore_snapshot_safe(last_pp, g_game_snap);
        }
    }
    for (const auto& es : g_saved_effects) {
        restore_effect_snapshot_safe(es);
    }
    g_saved_effects.clear();
    g_override_applied = false;
    g_has_saved_snap = false;
}

bool validate_lut_blender_safe(const uint8_t* addr, void* expected_lut, bool require_active_lut,
                               void** out_first_lut_tex, int* out_count)
{
    if (out_first_lut_tex) *out_first_lut_tex = nullptr;
    if (out_count) *out_count = 0;
    if (!ue3::ptr_plausible(addr)) return false;

    __try {
        FLutBlenderRaw raw{};
        memcpy(&raw, addr, sizeof(raw));

        if (raw.textures.Count < 1 || raw.textures.Count > 16) return false;
        if (raw.weights.Count != raw.textures.Count) return false;
        if (raw.textures.Max < raw.textures.Count || raw.textures.Max > 64) return false;
        if (raw.weights.Max < raw.weights.Count || raw.weights.Max > 64) return false;
        if (!ue3::ptr_plausible(raw.textures.Data) || !ue3::ptr_plausible(raw.weights.Data)) return false;

        // UE3 invariant: slot 0 in FLUTBlender is always nullptr (neutral identity LUT).
        if (raw.textures.Data[0] != nullptr) return false;

        float sum = 0.0f;
        for (int32_t i = 0; i < raw.weights.Count; i++) {
            const float w = raw.weights.Data[i];
            if (!isfinite(w) || w < -0.01f || w > 1.01f) return false;
            sum += w;
        }
        if (sum < 0.95f || sum > 1.05f) return false;

        if (require_active_lut && raw.textures.Count < 2) return false;

        void* first_lut = nullptr;
        bool matched_expected = (expected_lut == nullptr);
        for (int32_t i = 1; i < raw.textures.Count; i++) {
            void* tex = raw.textures.Data[i];
            if (!ue3::is_valid_uobject(tex)) return false;
            void* cls = ue3::get_obj_class(tex);
            char cls_name[64] = {};
            if (!cls || !ue3::get_obj_name(cls, cls_name, sizeof(cls_name))) return false;
            if (!ue3::str_icontains(cls_name, "Texture")) return false;
            if (!first_lut) first_lut = tex;
            if (expected_lut && tex == expected_lut) matched_expected = true;
        }
        if (require_active_lut && !matched_expected) return false;

        if (out_first_lut_tex) *out_first_lut_tex = first_lut;
        if (out_count) *out_count = raw.textures.Count;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool scale_lut_blender_weights_safe(uint8_t* addr, float strength)
{
    if (!ue3::ptr_plausible(addr)) return false;
    __try {
        FLutBlenderRaw raw{};
        memcpy(&raw, addr, sizeof(raw));
        if (raw.textures.Count < 2 || raw.textures.Count > 16 || raw.weights.Count != raw.textures.Count) return false;
        if (!ue3::ptr_plausible(raw.weights.Data)) return false;

        float sum_active = 0.0f;
        for (int32_t i = 1; i < raw.weights.Count; i++) {
            float w = raw.weights.Data[i] * strength;
            w = ue3::pp_clampf(w, 0.0f, 1.0f);
            raw.weights.Data[i] = w;
            sum_active += w;
        }
        raw.weights.Data[0] = ue3::pp_clampf(1.0f - sum_active, 0.0f, 1.0f);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---------------------------------------------------------------------------------------------
// FUberPostProcessSceneProxy override (same approach as dod3-recomp's Photo Mode PostFX).
//
// UUberPostProcessEffect::CreateSceneProxy builds a brand-new FUberPostProcessSceneProxy every
// frame from the effect + WorldSettings (including a copy of the stage's FLUTBlender color grading
// LUT). Editing that freshly created proxy affects the whole rendered frame, never touches persistent
// UObjects, and needs no restore logic beyond forcing a LUT rebuild after the override ends.
//
// x64 layout verified from FUberPostProcessSceneProxy ctor (0x14059BD50) and Render (0x14059EBC0):
// ---------------------------------------------------------------------------------------------
constexpr int kProxyShadows = 0x7C;            // FVector (float[3])
constexpr int kProxyHighLights = 0x88;         // FVector (float[3])
constexpr int kProxyMidTones = 0x94;           // FVector (float[3])
constexpr int kProxyDesaturation = 0xA0;       // float
constexpr int kProxyColorize = 0xA4;           // FVector (float[3])
constexpr int kProxyLutBlender = 0xC8;         // FLUTBlender ColorGradingLUT
constexpr int kProxyLutTextures = 0xC8;        //   TArray<UTexture*> LUTTextures
constexpr int kProxyLutWeights = 0xD8;         //   TArray<FLOAT> LUTWeights
constexpr int kProxyLutChanged = 0xE8;         //   bHasChanged (bit 0)
constexpr int kProxyTonemapperScale = 0xEC;    // float
constexpr int kProxyImageGrainScale = 0xF0;    // float
constexpr int kProxyUseColorGrading = 0x100;   // UBOOL
constexpr int kProxyTonemapperType = 0x104;    // int32
constexpr int kProxyEnableSceneEffect = 0x12C; // UBOOL

using FnUberCreateSceneProxy = void*(__fastcall*)(void* effect, const void* world_settings);
using FnLutBlenderPushLUT = void(__fastcall*)(void* lut_blender, void* texture, float weight);

FnUberCreateSceneProxy g_orig_uber_create_scene_proxy = nullptr;
bool g_proxy_hook_installed = false;
std::atomic<bool> g_pm_active{ false };

// Game-thread state for the proxy override
bool g_proxy_last_override = false;
int g_proxy_lut_dirty_frames = 0;
bool g_proxy_logged = false;
void* g_proxy_last_lut_tex = nullptr;
int g_proxy_last_lut_count = -1;

struct UberProxyInfo {
    bool valid = false;
    bool lut_ok = false;
    int32_t lut_count = 0;
    void* lut_tex[4] = {};
    float lut_w[4] = {};
    int32_t use_color_grading = 0;
    int32_t tonemapper_type = 0;
    int32_t enable_scene_effect = 0;
    float shadows[3] = {};
    float highlights[3] = {};
    float midtones[3] = {};
    float colorize[3] = {};
    float desaturation = 0.0f;
    float tonemapper_scale = 1.0f;
    float image_grain = 0.0f;
};

float finite_or(float v, float fallback) { return isfinite(v) ? v : fallback; }

void mark_proxy_lut_dirty(uint8_t* proxy)
{
    uint32_t flags = 0;
    memcpy(&flags, proxy + kProxyLutChanged, sizeof(flags));
    flags |= 1u;
    memcpy(proxy + kProxyLutChanged, &flags, sizeof(flags));
}

bool apply_uber_proxy_safe(uint8_t* proxy, const ColorParams& p, bool do_override, bool force_dirty,
                           UberProxyInfo* info)
{
    __try {
        UberProxyInfo gi{};
        memcpy(gi.shadows, proxy + kProxyShadows, 12);
        memcpy(gi.highlights, proxy + kProxyHighLights, 12);
        memcpy(gi.midtones, proxy + kProxyMidTones, 12);
        memcpy(gi.colorize, proxy + kProxyColorize, 12);
        memcpy(&gi.desaturation, proxy + kProxyDesaturation, 4);
        memcpy(&gi.tonemapper_scale, proxy + kProxyTonemapperScale, 4);
        memcpy(&gi.image_grain, proxy + kProxyImageGrainScale, 4);
        memcpy(&gi.use_color_grading, proxy + kProxyUseColorGrading, 4);
        memcpy(&gi.tonemapper_type, proxy + kProxyTonemapperType, 4);
        memcpy(&gi.enable_scene_effect, proxy + kProxyEnableSceneEffect, 4);

        ue3::TArray<void*> tex{};
        ue3::TArray<float> w{};
        memcpy(&tex, proxy + kProxyLutTextures, sizeof(tex));
        memcpy(&w, proxy + kProxyLutWeights, sizeof(w));
        gi.lut_ok = tex.Count >= 0 && tex.Count <= 16 && w.Count == tex.Count && tex.Max >= tex.Count &&
                    w.Max >= w.Count && (tex.Count == 0 || (ue3::ptr_plausible(tex.Data) && ue3::ptr_plausible(w.Data)));
        if (gi.lut_ok) {
            gi.lut_count = tex.Count;
            for (int32_t i = 0; i < tex.Count && i < 4; i++) {
                gi.lut_tex[i] = tex.Data[i];
                gi.lut_w[i] = w.Data[i];
            }
        }
        gi.valid = true;
        if (info) *info = gi;

        if (do_override) {
            const float gs = ue3::pp_clampf(p.lut_strength, 0.0f, 1.0f);
            const bool game_scene_on = gi.enable_scene_effect != 0;
            const float exposure = ue3::pp_clampf(p.tonemapper_scale, 0.0f, 4.0f);
            const bool tonemapper_off = (gi.tonemapper_type == 0);

            float sh[3], hl[3], mt[3], col[3];
            for (int i = 0; i < 3; i++) {
                const float g_sh = game_scene_on ? finite_or(gi.shadows[i], 0.0f) : 0.0f;
                const float g_hl = game_scene_on ? ue3::pp_clampf(finite_or(gi.highlights[i], 1.0f), 0.05f, 8.0f) : 1.0f;
                const float g_mt = game_scene_on ? ue3::pp_clampf(finite_or(gi.midtones[i], 1.0f), 0.05f, 8.0f) : 1.0f;
                const float g_col = game_scene_on ? ue3::pp_clampf(finite_or(gi.colorize[i], 1.0f), 0.05f, 4.0f) : 1.0f;

                const float base_sh = g_sh * gs;
                const float base_hl = 1.0f + (g_hl - 1.0f) * gs;
                const float base_mt = 1.0f + (g_mt - 1.0f) * gs;
                const float base_col = 1.0f + (g_col - 1.0f) * gs;

                sh[i] = ue3::pp_clampf(base_sh + p.shadows[i], -0.5f, 0.5f);
                hl[i] = ue3::pp_clampf(base_hl * p.highlights[i], 0.05f, 8.0f);  // shader divides by HighLights
                mt[i] = ue3::pp_clampf(base_mt * p.midtones[i], 0.05f, 8.0f);
                col[i] = ue3::pp_clampf(base_col * p.colorize[i] * (tonemapper_off ? exposure : 1.0f), 0.0f, 8.0f);
            }
            const float g_desat = game_scene_on ? ue3::pp_clampf(finite_or(gi.desaturation, 0.0f), -1.0f, 1.0f) : 0.0f;
            const float base_desat = g_desat * gs;
            const float desat = ue3::pp_clampf(1.0f - (1.0f - base_desat) * (1.0f - p.desaturation), -1.0f, 1.0f);

            const int32_t one = 1;
            memcpy(proxy + kProxyEnableSceneEffect, &one, 4);
            memcpy(proxy + kProxyShadows, sh, 12);
            memcpy(proxy + kProxyHighLights, hl, 12);
            memcpy(proxy + kProxyMidTones, mt, 12);
            memcpy(proxy + kProxyColorize, col, 12);
            memcpy(proxy + kProxyDesaturation, &desat, 4);
            if (!tonemapper_off) {
                const float tms = finite_or(gi.tonemapper_scale, 1.0f) * exposure;
                memcpy(proxy + kProxyTonemapperScale, &tms, 4);
            }
            const float grain = ue3::pp_clampf(p.image_grain_scale, 0.0f, 1.0f);
            memcpy(proxy + kProxyImageGrainScale, &grain, 4);

            // Blend the neutral identity LUT (NULL texture) over the stage LUT(s). FLUTBlender::PushLUT
            // asserts !IsLUTEmpty(), so only push when the proxy actually carries a LUT.
            auto push = reinterpret_cast<FnLutBlenderPushLUT>(ue3::globals().lut_blender_push_lut_addr);
            if (push && gs < 0.999f && gi.lut_ok && gi.lut_count > 0) {
                const float neutral_w = (gs <= 0.001f) ? 1.0f : (1.0f - gs);
                push(proxy + kProxyLutBlender, nullptr, neutral_w);
            }
            mark_proxy_lut_dirty(proxy);
        } else if (force_dirty) {
            mark_proxy_lut_dirty(proxy);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void log_uber_proxy_info(const UberProxyInfo& gi)
{
    char names[4][64] = {};
    for (int i = 0; i < 4; i++) {
        if (i >= gi.lut_count) break;
        if (!gi.lut_tex[i]) {
            snprintf(names[i], sizeof(names[i]), "<neutral>");
        } else if (!ue3::get_obj_name(gi.lut_tex[i], names[i], sizeof(names[i]))) {
            snprintf(names[i], sizeof(names[i]), "%p", gi.lut_tex[i]);
        }
    }
    log_printf("[ue3/color] UberProxy: LUT ok=%d count=%d [%s %.3f] [%s %.3f] [%s %.3f] | useCG=%d tmType=%d "
               "sceneFx=%d tms=%.3f grain=%.3f desat=%.3f",
               gi.lut_ok ? 1 : 0, gi.lut_count, names[0], (double)gi.lut_w[0], names[1], (double)gi.lut_w[1], names[2],
               (double)gi.lut_w[2], gi.use_color_grading, gi.tonemapper_type, gi.enable_scene_effect,
               (double)gi.tonemapper_scale, (double)gi.image_grain, (double)gi.desaturation);
    log_printf("[ue3/color] UberProxy: Shadows=(%.3f,%.3f,%.3f) HighLights=(%.3f,%.3f,%.3f) "
               "MidTones=(%.3f,%.3f,%.3f) Colorize=(%.3f,%.3f,%.3f)",
               (double)gi.shadows[0], (double)gi.shadows[1], (double)gi.shadows[2], (double)gi.highlights[0],
               (double)gi.highlights[1], (double)gi.highlights[2], (double)gi.midtones[0], (double)gi.midtones[1],
               (double)gi.midtones[2], (double)gi.colorize[0], (double)gi.colorize[1], (double)gi.colorize[2]);
}

void on_uber_proxy_created(void* proxy)
{
    ColorParams params{};
    {
        std::lock_guard<std::mutex> lk(g_mu);
        params = g_params;
    }
    const bool pm_active = g_pm_active.load(std::memory_order_relaxed);
    const bool want = pm_active && params.mode != ColorMode::GameDefault;
    const ColorParams effective = (params.mode == ColorMode::Neutral) ? make_neutral_params() : params;

    if (want) {
        g_proxy_last_override = true;
    } else if (g_proxy_last_override) {
        g_proxy_last_override = false;
        g_proxy_lut_dirty_frames = 8;  // force the game's own LUT to be re-resolved after we stop overriding
    }
    const bool force_dirty = !want && g_proxy_lut_dirty_frames > 0;
    if (force_dirty) g_proxy_lut_dirty_frames--;

    UberProxyInfo gi{};
    if (!apply_uber_proxy_safe(static_cast<uint8_t*>(proxy), effective, want, force_dirty, &gi) || !gi.valid) {
        return;
    }

    if (pm_active && !g_proxy_logged) {
        g_proxy_logged = true;
        log_uber_proxy_info(gi);
    }

    // Publish live game values and active stage LUT for the UI readout.
    void* first_lut = nullptr;
    for (int i = 0; i < gi.lut_count && i < 4; i++) {
        if (gi.lut_tex[i]) {
            first_lut = gi.lut_tex[i];
            break;
        }
    }
    char name[64] = {};
    const bool lut_changed = (first_lut != g_proxy_last_lut_tex || gi.lut_count != g_proxy_last_lut_count);
    if (lut_changed) {
        g_proxy_last_lut_tex = first_lut;
        g_proxy_last_lut_count = gi.lut_count;
        if (first_lut && !ue3::get_obj_name(first_lut, name, sizeof(name))) {
            snprintf(name, sizeof(name), "UE3 LUT");
        }
    }

    std::lock_guard<std::mutex> lk(g_mu);
    g_status.game_scene_effect_enabled = (gi.enable_scene_effect != 0);
    g_status.game_desaturation = finite_or(gi.desaturation, 0.0f);
    g_status.game_tonemapper_scale = finite_or(gi.tonemapper_scale, 1.0f);
    g_status.game_image_grain = finite_or(gi.image_grain, 0.0f);
    if (lut_changed) {
        g_status.game_lut_active = (first_lut != nullptr);
        snprintf(g_status.game_lut_name, sizeof(g_status.game_lut_name), "%s", first_lut ? name : "");
    }
}

void* __fastcall hook_uber_create_scene_proxy(void* effect, const void* world_settings)
{
    void* proxy = g_orig_uber_create_scene_proxy(effect, world_settings);
    if (proxy && g_proxy_hook_installed) {
        on_uber_proxy_created(proxy);
    }
    return proxy;
}

// Pre-CalcSceneView step used when the proxy hook is active: publishes UI status and services the
// one-shot Sample / No LUT requests. All actual color work happens in hook_uber_create_scene_proxy.
void color_proxy_pre_step(void* local_player)
{
    clear_override_now(local_player);

    const bool req_sample = g_req_sample_game.exchange(false, std::memory_order_acq_rel);
    const bool req_no_lut = g_req_sample_no_lut.exchange(false, std::memory_order_acq_rel);

    std::lock_guard<std::mutex> lk(g_mu);
    if (req_sample || req_no_lut) {
        // Adjustments are relative to the game's own grade, so "game look" == identity adjustments.
        ColorParams sampled = make_neutral_params();
        sampled.mode = ColorMode::Custom;
        sampled.lut_strength = req_no_lut ? 0.0f : 1.0f;
        g_params = clamp_params(sampled);
    }
    g_status.ready = true;
    g_status.has_desaturation = true;
    g_status.has_colorize = true;
    g_status.has_highlights = true;
    g_status.has_midtones = true;
    g_status.has_shadows = true;
    g_status.has_tonemapper_scale = true;
    g_status.has_image_grain = true;
    g_status.has_lut_override = false;
    g_status.has_lut_blender = (ue3::globals().lut_blender_push_lut_addr != nullptr);
}

}  // namespace

ColorParams color_get_params()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_params;
}

void color_set_params(const ColorParams& params)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_params = clamp_params(params);
}

void color_apply_preset(ColorPreset preset)
{
    if (preset == ColorPreset::NoLut) {
        g_req_sample_no_lut.store(true, std::memory_order_release);
        return;
    }

    std::lock_guard<std::mutex> lk(g_mu);
    switch (preset) {
        case ColorPreset::Neutral:
            g_params = make_neutral_params();
            break;
        case ColorPreset::Vivid:
            g_params = ColorParams{};
            g_params.mode = ColorMode::Custom;
            g_params.lut_strength = 1.0f;
            g_params.desaturation = -0.25f;
            g_params.tonemapper_scale = 1.08f;
            g_params.image_grain_scale = 0.0f;
            g_params.shadows[0] = g_params.shadows[1] = g_params.shadows[2] = 0.02f;
            g_params.midtones[0] = g_params.midtones[1] = g_params.midtones[2] = 1.0f;
            g_params.highlights[0] = g_params.highlights[1] = g_params.highlights[2] = 0.94f;
            break;
        case ColorPreset::Warm:
            g_params = ColorParams{};
            g_params.mode = ColorMode::Custom;
            g_params.lut_strength = 0.75f;
            g_params.desaturation = -0.05f;
            g_params.tonemapper_scale = 1.05f;
            g_params.colorize[0] = 1.06f;
            g_params.colorize[1] = 1.01f;
            g_params.colorize[2] = 0.92f;
            g_params.highlights[0] = 0.95f;
            g_params.highlights[1] = 0.98f;
            g_params.highlights[2] = 1.06f;
            break;
        case ColorPreset::Cool:
            g_params = ColorParams{};
            g_params.mode = ColorMode::Custom;
            g_params.lut_strength = 0.75f;
            g_params.desaturation = 0.12f;
            g_params.tonemapper_scale = 1.0f;
            g_params.colorize[0] = 0.92f;
            g_params.colorize[1] = 0.98f;
            g_params.colorize[2] = 1.08f;
            g_params.shadows[0] = 0.02f;
            g_params.shadows[1] = 0.01f;
            g_params.shadows[2] = -0.01f;
            break;
        case ColorPreset::Noir:
            g_params = ColorParams{};
            g_params.mode = ColorMode::Custom;
            g_params.lut_strength = 0.0f;
            g_params.desaturation = 1.0f;
            g_params.tonemapper_scale = 1.10f;
            g_params.image_grain_scale = 0.12f;
            g_params.shadows[0] = g_params.shadows[1] = g_params.shadows[2] = 0.05f;
            g_params.midtones[0] = g_params.midtones[1] = g_params.midtones[2] = 1.05f;
            g_params.highlights[0] = g_params.highlights[1] = g_params.highlights[2] = 0.85f;
            break;
        case ColorPreset::NoLut:
            break;
    }
    g_params = clamp_params(g_params);
}

void color_request_sample_game()
{
    g_req_sample_game.store(true, std::memory_order_release);
}

void color_reset()
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_params = ColorParams{};
}

ColorUiStatus color_get_status()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_status;
}

namespace ue3 {

void color_pre_calc_scene_view_step(void* local_player, bool photomode_active, uint8_t* pp_buf, int pp_sz,
                                    bool* out_wants_override)
{
    if (out_wants_override) *out_wants_override = false;
    if (is_valid_uobject(local_player)) {
        g_last_local_player = local_player;
    }
    g_pm_active.store(photomode_active, std::memory_order_relaxed);

    if (g_proxy_hook_installed) {
        color_proxy_pre_step(local_player);
        return;
    }

    const bool ready = is_color_reflection_ready();
    uint8_t* last_pp = ready ? pp_get_last_settings(local_player) : nullptr;
    if (!ready || !last_pp) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_status.ready = false;
        return;
    }

    std::vector<void*> active_effects;
    const bool log_now = photomode_active && !g_logged_effects;
    if (photomode_active || g_override_applied) {
        collect_active_color_effects(local_player, active_effects, log_now);
        if (log_now) {
            g_logged_effects = true;
            // Log LastSettings::ColorGradingLUT raw header so we can verify Dod3Re's FLUTBlender layout.
            const auto& off = offsets();
            if (off.pp_color_grading_lut_blender_off >= 0) {
                uint64_t q[8] = {};
                memcpy(q, last_pp + off.pp_color_grading_lut_blender_off, sizeof(q));
                log_printf("[ue3/color] LastSettings+0x%X (ColorGradingLUT): %016llX %016llX %016llX %016llX | "
                           "%016llX %016llX %016llX %016llX",
                           off.pp_color_grading_lut_blender_off, (unsigned long long)q[0], (unsigned long long)q[1],
                           (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)q[4],
                           (unsigned long long)q[5], (unsigned long long)q[6], (unsigned long long)q[7]);
            }
        }
    }

    EffectColorSnapshot live_direct_eff{};
    bool has_direct_eff = false;
    if (!g_override_applied) {
        read_snapshot_safe(last_pp, g_game_snap);
        for (void* eff : active_effects) {
            EffectColorSnapshot es{};
            if (read_effect_snapshot_safe(eff, es)) {
                g_detected_tonemapper_type = es.tonemapper_type;
                if (!es.use_world_settings && !has_direct_eff) {
                    live_direct_eff = es;
                    has_direct_eff = true;
                }
            }
        }
    } else {
        for (const auto& es : g_saved_effects) {
            g_detected_tonemapper_type = es.tonemapper_type;
            if (!es.use_world_settings) {
                live_direct_eff = es;
                has_direct_eff = true;
                break;
            }
        }
    }

    // Handle one-shot "Sample Game Color" or "No LUT" preset request from the UI.
    const bool req_sample = g_req_sample_game.exchange(false, std::memory_order_acq_rel);
    const bool req_no_lut = g_req_sample_no_lut.exchange(false, std::memory_order_acq_rel);
    if (req_sample || req_no_lut) {
        ColorParams sampled{};
        sampled.mode = ColorMode::Custom;
        sampled.lut_strength = req_no_lut ? 0.0f : 1.0f;
        if (has_direct_eff) {
            sampled.desaturation = live_direct_eff.desaturation;
            memcpy(sampled.colorize, live_direct_eff.colorize, sizeof(sampled.colorize));
            memcpy(sampled.highlights, live_direct_eff.highlights, sizeof(sampled.highlights));
            memcpy(sampled.midtones, live_direct_eff.midtones, sizeof(sampled.midtones));
            memcpy(sampled.shadows, live_direct_eff.shadows, sizeof(sampled.shadows));
            sampled.tonemapper_scale = (g_detected_tonemapper_type == 0) ? 1.0f : live_direct_eff.tonemapper_scale;
            sampled.image_grain_scale = live_direct_eff.image_grain;
        } else {
            sampled.desaturation = g_game_snap.desaturation;
            memcpy(sampled.colorize, g_game_snap.colorize, sizeof(sampled.colorize));
            memcpy(sampled.highlights, g_game_snap.highlights, sizeof(sampled.highlights));
            memcpy(sampled.midtones, g_game_snap.midtones, sizeof(sampled.midtones));
            memcpy(sampled.shadows, g_game_snap.shadows, sizeof(sampled.shadows));
            sampled.tonemapper_scale = (g_detected_tonemapper_type == 0) ? 1.0f : g_game_snap.tonemapper_scale;
            sampled.image_grain_scale = g_game_snap.image_grain;
        }
        sampled = clamp_params(sampled);

        std::lock_guard<std::mutex> lk(g_mu);
        g_params = sampled;
    }

    ColorParams params{};
    {
        std::lock_guard<std::mutex> lk(g_mu);
        params = g_params;
    }

    // Publish live status for UI readout.
    {
        const auto& off = offsets();
        std::lock_guard<std::mutex> lk(g_mu);
        g_status.ready = true;
        g_status.has_desaturation = (off.pp_scene_desaturation_off >= 0 || off.color_eff_desaturation_off >= 0);
        g_status.has_colorize = (off.pp_scene_colorize_off >= 0 || off.color_eff_colorize_off >= 0);
        g_status.has_highlights = (off.pp_scene_highlights_off >= 0 || off.color_eff_highlights_off >= 0);
        g_status.has_midtones = (off.pp_scene_midtones_off >= 0 || off.color_eff_midtones_off >= 0);
        g_status.has_shadows = (off.pp_scene_shadows_off >= 0 || off.color_eff_shadows_off >= 0);
        g_status.has_tonemapper_scale = (off.pp_scene_colorize_off >= 0 || off.color_eff_colorize_off >= 0 ||
                                         off.pp_scene_tonemapper_scale_off >= 0 ||
                                         off.color_eff_tonemapper_scale_off >= 0);
        g_status.has_image_grain = (off.pp_scene_image_grain_off >= 0 || off.color_eff_image_grain_off >= 0);
        g_status.has_lut_override = (off.pp_color_grading_lut_tex_off >= 0);
        g_status.has_lut_blender = (g_scene_view_lut_off >= 0);

        if (has_direct_eff) {
            g_status.game_scene_effect_enabled = live_direct_eff.show_in_game;
            g_status.game_desaturation = live_direct_eff.desaturation;
            g_status.game_tonemapper_scale = live_direct_eff.tonemapper_scale;
            g_status.game_image_grain = live_direct_eff.image_grain;
        } else {
            g_status.game_scene_effect_enabled = g_game_snap.enable_scene_effect;
            g_status.game_desaturation = g_game_snap.desaturation;
            g_status.game_tonemapper_scale = g_game_snap.tonemapper_scale;
            g_status.game_image_grain = g_game_snap.image_grain;
        }

        void* lut_obj = is_valid_uobject(g_last_detected_lut_tex) ? g_last_detected_lut_tex : g_game_snap.lut_tex;
        if (is_valid_uobject(lut_obj)) {
            g_status.game_lut_active = true;
            if (!get_obj_name(lut_obj, g_status.game_lut_name, sizeof(g_status.game_lut_name))) {
                snprintf(g_status.game_lut_name, sizeof(g_status.game_lut_name), "Active");
            }
        } else {
            g_status.game_lut_active = false;
            g_status.game_lut_name[0] = '\0';
        }
    }

    const bool want_override = photomode_active && (params.mode != ColorMode::GameDefault);
    if (!want_override) {
        clear_override_now(local_player);
        return;
    }

    const ColorParams effective = (params.mode == ColorMode::Neutral) ? make_neutral_params() : params;

    if (!g_override_applied) {
        g_has_saved_snap = true;
        g_saved_effects.clear();
        for (void* eff : active_effects) {
            EffectColorSnapshot es{};
            if (read_effect_snapshot_safe(eff, es)) {
                g_saved_effects.push_back(es);
            }
        }
        g_override_applied = true;
        log_printf("[ue3/color] Override active (mode=%d, effects=%zu, direct=%d, lut_blender=%d, game_lut=%s)",
                   static_cast<int>(params.mode), g_saved_effects.size(), has_direct_eff ? 1 : 0,
                   g_scene_view_lut_off >= 0 ? 1 : 0,
                   g_status.game_lut_name[0] ? g_status.game_lut_name : "None");
    }

    // Only strip ColorGrading_LookupTable via PostProcessSettings when FLUTBlender is not available;
    // when FLUTBlender IS available, post-CalcSceneView weight scaling handles 0%..100% cleanly without
    // evicting the stage's LUT texture while World Freeze is active.
    const bool strip_lut_via_pp = (g_scene_view_lut_off < 0) && (effective.lut_strength <= 0.001f);

    // 1. Populate shared pp_buf for ULocalPlayer::OverridePostProcessSettings (for bUseWorldSettings=true).
    if (pp_buf && pp_sz > 0) {
        write_color_fields(pp_buf, effective, /*write_overrides=*/true, strip_lut_via_pp, pp_sz);
        if (out_wants_override) *out_wants_override = true;
    }

    // 2. Sync CurrentPPInfo.LastSettings directly so WorldSettings-driven Color updates instantaneously while frozen.
    write_color_fields_safe(last_pp, effective, /*write_overrides=*/false, strip_lut_via_pp, pp_sz);

    // 3. Apply directly to any active UberPostProcessEffect with bUseWorldSettings=false.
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
            EffectColorSnapshot es{};
            if (read_effect_snapshot_safe(eff, es)) {
                use_ws = es.use_world_settings;
                g_saved_effects.push_back(es);
            }
        }
        if (!use_ws) {
            write_effect_color_safe(eff, effective);
        }
    }
}

void color_post_calc_scene_view_step(void* local_player, void* scene_view, bool photomode_active)
{
    (void)local_player;
    if (g_proxy_hook_installed) return;
    if (!photomode_active || !ptr_plausible(scene_view) || !is_color_reflection_ready()) return;

    auto* sv_bytes = reinterpret_cast<uint8_t*>(scene_view);
    void* expected_lut = is_valid_uobject(g_game_snap.lut_tex) ? g_game_snap.lut_tex : nullptr;

    // One-time structural discovery of FLUTBlender inside FSceneView when a game LUT is active.
    if (g_scene_view_lut_off < 0) {
        for (int off = 0x0; off <= 0x1400; off += 8) {
            void* found_tex = nullptr;
            int count = 0;
            if (validate_lut_blender_safe(sv_bytes + off, expected_lut, /*require_active_lut=*/true, &found_tex,
                                          &count)) {
                g_scene_view_lut_off = off;
                g_last_detected_lut_tex = found_tex;
                if (!g_logged_lut_blender) {
                    g_logged_lut_blender = true;
                    char lut_name[64] = "?";
                    if (found_tex) get_obj_name(found_tex, lut_name, sizeof(lut_name));
                    log_printf("[ue3/color] Found FSceneView FLUTBlender at +0x%X (count=%d, lut=%s)", off, count,
                               lut_name);
                }
                break;
            }
        }
        // Retry without expected_lut match if volume LUT pointer wasn't reflected or differed.
        if (g_scene_view_lut_off < 0 && expected_lut != nullptr) {
            for (int off = 0x0; off <= 0x1400; off += 8) {
                void* found_tex = nullptr;
                int count = 0;
                if (validate_lut_blender_safe(sv_bytes + off, nullptr, /*require_active_lut=*/true, &found_tex,
                                              &count)) {
                    g_scene_view_lut_off = off;
                    g_last_detected_lut_tex = found_tex;
                    if (!g_logged_lut_blender) {
                        g_logged_lut_blender = true;
                        char lut_name[64] = "?";
                        if (found_tex) get_obj_name(found_tex, lut_name, sizeof(lut_name));
                        log_printf("[ue3/color] Found FSceneView FLUTBlender at +0x%X (count=%d, lut=%s)", off, count,
                                   lut_name);
                    }
                    break;
                }
            }
        }
    }

    if (g_scene_view_lut_off < 0) return;

    void* active_lut = nullptr;
    int count = 0;
    if (!validate_lut_blender_safe(sv_bytes + g_scene_view_lut_off, nullptr, /*require_active_lut=*/false, &active_lut,
                                   &count)) {
        return;
    }
    g_last_detected_lut_tex = active_lut;

    ColorParams params{};
    {
        std::lock_guard<std::mutex> lk(g_mu);
        params = g_params;
    }

    if (params.mode == ColorMode::GameDefault) return;

    const float target_strength = (params.mode == ColorMode::Neutral) ? 0.0f : params.lut_strength;
    if (count >= 2 && target_strength < 0.999f) {
        scale_lut_blender_weights_safe(sv_bytes + g_scene_view_lut_off, target_strength);
    }
}

void color_on_photomode_exit()
{
    g_pm_active.store(false, std::memory_order_relaxed);
    g_proxy_logged = false;
    if (g_proxy_last_override) {
        g_proxy_last_override = false;
        g_proxy_lut_dirty_frames = 8;
    }
    clear_override_now(g_last_local_player);
    g_logged_effects = false;
    g_last_detected_lut_tex = nullptr;
    color_reset();
}

bool color_install_hooks()
{
    void* addr = globals().uber_create_scene_proxy_addr;
    if (!addr) {
        log_printf("[ue3/color] UberPostProcess proxy hook unavailable (falling back to PostProcessSettings path)");
        return false;
    }
    if (MH_CreateHook(addr, reinterpret_cast<void*>(&hook_uber_create_scene_proxy),
                      reinterpret_cast<void**>(&g_orig_uber_create_scene_proxy)) != MH_OK ||
        MH_EnableHook(addr) != MH_OK) {
        log_printf("[ue3/color] Failed to hook UUberPostProcessEffect::CreateSceneProxy at %p", addr);
        return false;
    }
    g_proxy_hook_installed = true;
    log_printf("[ue3/color] Hooked UUberPostProcessEffect::CreateSceneProxy (PushLUT=%p)",
               globals().lut_blender_push_lut_addr);
    return true;
}

void color_remove_hooks()
{
    if (!g_proxy_hook_installed) return;
    g_proxy_hook_installed = false;
    if (void* addr = globals().uber_create_scene_proxy_addr) MH_DisableHook(addr);
}

}  // namespace ue3

}  // namespace dod3
