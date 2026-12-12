#include "ue3/color.h"
#include "ue3/postprocess.h"
#include "ue3/reflect.h"
#include "ue3/scanner.h"
#include "log.h"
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
    clear_override_now(g_last_local_player);
    g_logged_effects = false;
    g_last_detected_lut_tex = nullptr;
    color_reset();
}

}  // namespace ue3

}  // namespace dod3
