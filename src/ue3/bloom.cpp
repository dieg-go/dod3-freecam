#include "ue3/bloom.h"
#include "ue3/postprocess.h"
#include "ue3/reflect.h"
#include "ue3/scanner.h"
#include "log.h"
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <atomic>
#include <mutex>
#include <vector>

namespace dod3 {

namespace {

struct GameBloomSnapshot {
    bool enable_bloom = false;
    float scale = 1.0f;
    float threshold = 1.0f;
    float blur_kernel = 16.0f;
    float screen_blend = 10.0f;
    float tint[3] = { 1.0f, 1.0f, 1.0f };
    float interp_dur = 1.0f;
};

struct EffectBloomSnapshot {
    void* effect = nullptr;
    bool use_world_settings = true;
    bool show_in_game = true;
    float scale = 1.0f;
    float threshold = 1.0f;
    float blur_kernel = 16.0f;
    float screen_blend = 10.0f;
    float tint[3] = { 1.0f, 1.0f, 1.0f };
};

std::mutex g_mu;
BloomParams g_params{};
BloomUiStatus g_status{};
std::atomic<bool> g_req_sample_game{ false };

// Game-thread state
void* g_last_local_player = nullptr;
bool g_override_applied = false;
bool g_has_saved_snap = false;
GameBloomSnapshot g_game_snap{};
std::vector<EffectBloomSnapshot> g_saved_effects;
bool g_logged_effects = false;

BloomParams clamp_params(BloomParams p)
{
    p.scale = ue3::pp_clampf(p.scale, 0.0f, 10.0f);
    p.threshold = ue3::pp_clampf(p.threshold, 0.0f, 4.0f);
    p.blur_kernel_size = ue3::pp_clampf(p.blur_kernel_size, 0.0f, 64.0f);
    p.screen_blend_threshold = ue3::pp_clampf(p.screen_blend_threshold, 0.0f, 20.0f);
    for (int i = 0; i < 3; i++) {
        p.tint[i] = ue3::pp_clampf(p.tint[i], 0.0f, 1.0f);
    }
    return p;
}

bool is_bloom_effect_object(void* eff)
{
    if (!ue3::is_valid_uobject(eff)) return false;
    void* cls = ue3::get_obj_class(eff);
    char cls_name[64] = {};
    if (!cls || !ue3::get_obj_name(cls, cls_name, sizeof(cls_name))) return false;
    return ue3::str_icontains(cls_name, "Bloom") || ue3::str_icontains(cls_name, "UberPostProcess");
}

bool read_effect_snapshot_safe(void* eff, EffectBloomSnapshot& out)
{
    if (!ue3::is_valid_uobject(eff)) return false;
    const auto& off = ue3::offsets();
    const auto* b = reinterpret_cast<const uint8_t*>(eff);
    out.effect = eff;
    __try {
        out.show_in_game = ue3::pp_read_bool(b, off.ppe_show_in_game_off, off.ppe_show_in_game_mask, 0);
        out.use_world_settings = ue3::pp_read_bool(b, off.ppe_use_world_settings_off, off.ppe_use_world_settings_mask, 0);
        out.scale = ue3::pp_read_float(b, off.bloom_eff_scale_off, 1.0f, 0);
        out.threshold = ue3::pp_read_float(b, off.bloom_eff_threshold_off, 1.0f, 0);
        out.blur_kernel = ue3::pp_read_float(b, off.bloom_eff_blur_kernel_off, 16.0f, 0);
        out.screen_blend = ue3::pp_read_float(b, off.bloom_eff_screen_blend_off, 10.0f, 0);
        ue3::pp_read_color(b, off.bloom_eff_tint_off, out.tint, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool write_effect_bloom_safe(void* eff, const BloomParams& p)
{
    if (!ue3::is_valid_uobject(eff)) return false;
    const auto& off = ue3::offsets();
    auto* b = reinterpret_cast<uint8_t*>(eff);
    __try {
        if (p.mode == BloomMode::Disabled) {
            ue3::pp_write_float(b, off.bloom_eff_scale_off, 0.0f, 0);
        } else {
            ue3::pp_write_float(b, off.bloom_eff_scale_off, p.scale, 0);
            ue3::pp_write_float(b, off.bloom_eff_threshold_off, p.threshold, 0);
            ue3::pp_write_float(b, off.bloom_eff_blur_kernel_off, p.blur_kernel_size, 0);
            ue3::pp_write_float(b, off.bloom_eff_screen_blend_off, p.screen_blend_threshold, 0);
            ue3::pp_write_color(b, off.bloom_eff_tint_off, p.tint, 0);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool restore_effect_snapshot_safe(const EffectBloomSnapshot& snap)
{
    if (!ue3::is_valid_uobject(snap.effect)) return false;
    const auto& off = ue3::offsets();
    auto* b = reinterpret_cast<uint8_t*>(snap.effect);
    __try {
        ue3::pp_write_float(b, off.bloom_eff_scale_off, snap.scale, 0);
        ue3::pp_write_float(b, off.bloom_eff_threshold_off, snap.threshold, 0);
        ue3::pp_write_float(b, off.bloom_eff_blur_kernel_off, snap.blur_kernel, 0);
        ue3::pp_write_float(b, off.bloom_eff_screen_blend_off, snap.screen_blend, 0);
        ue3::pp_write_color(b, off.bloom_eff_tint_off, snap.tint, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void collect_chain_bloom_effects(void* chain, const char* src_label, std::vector<void*>& out, bool log_details)
{
    const auto& off = ue3::offsets();
    if (!ue3::is_valid_uobject(chain) || off.pp_chain_effects_off < 0) return;

    ue3::TArray<void*> effects{};
    memcpy(&effects, reinterpret_cast<const uint8_t*>(chain) + off.pp_chain_effects_off, sizeof(effects));
    if (!ue3::ptr_plausible(effects.Data) || effects.Count <= 0 || effects.Count > 64) return;

    for (int32_t i = 0; i < effects.Count; i++) {
        void* eff = effects.Data[i];
        if (!is_bloom_effect_object(eff)) continue;

        if (log_details) {
            char cls_name[64] = "?";
            char obj_name[64] = "?";
            if (void* c = ue3::get_obj_class(eff)) ue3::get_obj_name(c, cls_name, sizeof(cls_name));
            ue3::get_obj_name(eff, obj_name, sizeof(obj_name));
            EffectBloomSnapshot es{};
            read_effect_snapshot_safe(eff, es);
            log_printf("[ue3/bloom] [%s] [%d] %s (%s) show=%d useWorld=%d scale=%.2f thresh=%.2f kernel=%.1f "
                       "screenBlend=%.2f tint=(%.2f,%.2f,%.2f)",
                       src_label, i, cls_name, obj_name, es.show_in_game ? 1 : 0, es.use_world_settings ? 1 : 0,
                       (double)es.scale, (double)es.threshold, (double)es.blur_kernel, (double)es.screen_blend,
                       (double)es.tint[0], (double)es.tint[1], (double)es.tint[2]);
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

void collect_active_bloom_effects(void* local_player, std::vector<void*>& out, bool log_details)
{
    out.clear();
    const auto& off = ue3::offsets();

    if (ue3::is_valid_uobject(local_player)) {
        if (off.lp_player_pp_off >= 0) {
            void* ppc = nullptr;
            memcpy(&ppc, reinterpret_cast<const uint8_t*>(local_player) + off.lp_player_pp_off, sizeof(ppc));
            collect_chain_bloom_effects(ppc, "PlayerPostProcess", out, log_details);
        }
        if (off.lp_player_pp_chains_off >= 0) {
            ue3::TArray<void*> chains{};
            memcpy(&chains, reinterpret_cast<const uint8_t*>(local_player) + off.lp_player_pp_chains_off,
                   sizeof(chains));
            if (ue3::ptr_plausible(chains.Data) && chains.Count > 0 && chains.Count <= 32) {
                for (int32_t i = 0; i < chains.Count; i++) {
                    collect_chain_bloom_effects(chains.Data[i], "PlayerPPChains", out, log_details);
                }
            }
        }
    }

    if (off.wi_world_pp_chain_off >= 0) {
        if (void* wi = ue3::find_live_world_info()) {
            void* wppc = nullptr;
            memcpy(&wppc, reinterpret_cast<const uint8_t*>(wi) + off.wi_world_pp_chain_off, sizeof(wppc));
            collect_chain_bloom_effects(wppc, "WorldPostProcessChain", out, log_details);
        }
    }
}

bool read_snapshot_safe(const uint8_t* pp, GameBloomSnapshot& out)
{
    const auto& off = ue3::offsets();
    const int sz = ue3::globals().pp_settings_size;
    __try {
        out.enable_bloom = ue3::pp_read_bool(pp, off.pp_enable_bloom_off, off.pp_enable_bloom_mask, sz);
        out.scale = ue3::pp_read_float(pp, off.pp_bloom_scale_off, 1.0f, sz);
        out.threshold = ue3::pp_read_float(pp, off.pp_bloom_threshold_off, 1.0f, sz);
        out.blur_kernel = ue3::pp_read_float(pp, off.pp_bloom_blur_kernel_off, 16.0f, sz);
        out.screen_blend = ue3::pp_read_float(pp, off.pp_bloom_screen_blend_off, 10.0f, sz);
        ue3::pp_read_color(pp, off.pp_bloom_tint_off, out.tint, sz);
        out.interp_dur = ue3::pp_read_float(pp, off.pp_bloom_interp_dur_off, 1.0f, sz);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool restore_snapshot_safe(uint8_t* pp, const GameBloomSnapshot& snap)
{
    const auto& off = ue3::offsets();
    const int sz = ue3::globals().pp_settings_size;
    __try {
        ue3::pp_write_bool(pp, off.pp_enable_bloom_off, off.pp_enable_bloom_mask, snap.enable_bloom, sz);
        ue3::pp_write_float(pp, off.pp_bloom_scale_off, snap.scale, sz);
        ue3::pp_write_float(pp, off.pp_bloom_threshold_off, snap.threshold, sz);
        ue3::pp_write_float(pp, off.pp_bloom_blur_kernel_off, snap.blur_kernel, sz);
        ue3::pp_write_float(pp, off.pp_bloom_screen_blend_off, snap.screen_blend, sz);
        ue3::pp_write_color(pp, off.pp_bloom_tint_off, snap.tint, sz);
        ue3::pp_write_float(pp, off.pp_bloom_interp_dur_off, snap.interp_dur, sz);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void write_bloom_fields(uint8_t* pp, const BloomParams& p, bool write_overrides, int max_sz)
{
    const auto& off = ue3::offsets();

    if (p.mode == BloomMode::Disabled) {
        if (write_overrides) {
            ue3::pp_write_bool(pp, off.pp_ovr_enable_bloom_off, off.pp_ovr_enable_bloom_mask, true, max_sz);
            ue3::pp_write_bool(pp, off.pp_ovr_bloom_scale_off, off.pp_ovr_bloom_scale_mask, true, max_sz);
            ue3::pp_write_bool(pp, off.pp_ovr_bloom_interp_dur_off, off.pp_ovr_bloom_interp_dur_mask, true, max_sz);
        }
        ue3::pp_write_bool(pp, off.pp_enable_bloom_off, off.pp_enable_bloom_mask, false, max_sz);
        ue3::pp_write_float(pp, off.pp_bloom_scale_off, 0.0f, max_sz);
        ue3::pp_write_float(pp, off.pp_bloom_interp_dur_off, 0.0f, max_sz);
        return;
    }

    // BloomMode::Custom
    if (write_overrides) {
        ue3::pp_write_bool(pp, off.pp_ovr_enable_bloom_off, off.pp_ovr_enable_bloom_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_bloom_scale_off, off.pp_ovr_bloom_scale_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_bloom_threshold_off, off.pp_ovr_bloom_threshold_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_bloom_tint_off, off.pp_ovr_bloom_tint_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_bloom_screen_blend_off, off.pp_ovr_bloom_screen_blend_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_bloom_blur_kernel_off, off.pp_ovr_bloom_blur_kernel_mask, true, max_sz);
        ue3::pp_write_bool(pp, off.pp_ovr_bloom_interp_dur_off, off.pp_ovr_bloom_interp_dur_mask, true, max_sz);
    }

    ue3::pp_write_bool(pp, off.pp_enable_bloom_off, off.pp_enable_bloom_mask, true, max_sz);
    ue3::pp_write_float(pp, off.pp_bloom_scale_off, p.scale, max_sz);
    ue3::pp_write_float(pp, off.pp_bloom_threshold_off, p.threshold, max_sz);
    ue3::pp_write_color(pp, off.pp_bloom_tint_off, p.tint, max_sz);
    ue3::pp_write_float(pp, off.pp_bloom_screen_blend_off, p.screen_blend_threshold, max_sz);
    ue3::pp_write_float(pp, off.pp_bloom_blur_kernel_off, p.blur_kernel_size, max_sz);
    ue3::pp_write_float(pp, off.pp_bloom_interp_dur_off, 0.0f, max_sz);
}

bool write_bloom_fields_safe(uint8_t* pp, const BloomParams& p, bool write_overrides, int max_sz)
{
    __try {
        write_bloom_fields(pp, p, write_overrides, max_sz);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_bloom_reflection_ready()
{
    const auto& off = ue3::offsets();
    return ue3::pp_is_base_reflection_ready() && (off.bloom_eff_scale_off >= 0 || off.pp_bloom_scale_off >= 0);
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

}  // namespace

BloomParams bloom_get_params()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_params;
}

void bloom_set_params(const BloomParams& params)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_params = clamp_params(params);
}

void bloom_apply_preset(BloomPreset preset)
{
    std::lock_guard<std::mutex> lk(g_mu);
    switch (preset) {
        case BloomPreset::Subtle:
            g_params.mode = BloomMode::Custom;
            g_params.scale = 0.5f;
            g_params.threshold = 1.2f;
            g_params.blur_kernel_size = 16.0f;
            g_params.screen_blend_threshold = 10.0f;
            g_params.tint[0] = 1.0f;
            g_params.tint[1] = 1.0f;
            g_params.tint[2] = 1.0f;
            break;
        case BloomPreset::Dreamy:
            g_params.mode = BloomMode::Custom;
            g_params.scale = 1.8f;
            g_params.threshold = 0.7f;
            g_params.blur_kernel_size = 32.0f;
            g_params.screen_blend_threshold = 6.0f;
            g_params.tint[0] = 1.0f;
            g_params.tint[1] = 0.96f;
            g_params.tint[2] = 0.90f;
            break;
        case BloomPreset::Radiant:
            g_params.mode = BloomMode::Custom;
            g_params.scale = 3.5f;
            g_params.threshold = 0.4f;
            g_params.blur_kernel_size = 40.0f;
            g_params.screen_blend_threshold = 4.0f;
            g_params.tint[0] = 1.0f;
            g_params.tint[1] = 0.92f;
            g_params.tint[2] = 0.80f;
            break;
        case BloomPreset::Off:
            g_params.mode = BloomMode::Disabled;
            break;
    }
    g_params = clamp_params(g_params);
}

void bloom_request_sample_game()
{
    g_req_sample_game.store(true, std::memory_order_release);
}

void bloom_reset()
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_params = BloomParams{};
}

BloomUiStatus bloom_get_status()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_status;
}

namespace ue3 {

void bloom_pre_calc_scene_view_step(void* local_player, bool photomode_active, uint8_t* pp_buf, int pp_sz,
                                    bool* out_wants_override)
{
    if (out_wants_override) *out_wants_override = false;
    if (is_valid_uobject(local_player)) {
        g_last_local_player = local_player;
    }

    const bool ready = is_bloom_reflection_ready();
    uint8_t* last_pp = ready ? pp_get_last_settings(local_player) : nullptr;
    if (!ready || !last_pp) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_status.ready = false;
        return;
    }

    std::vector<void*> active_effects;
    const bool log_now = photomode_active && !g_logged_effects;
    if (photomode_active || g_override_applied) {
        collect_active_bloom_effects(local_player, active_effects, log_now);
        if (log_now) g_logged_effects = true;
    }

    EffectBloomSnapshot live_direct_eff{};
    bool has_direct_eff = false;
    if (!g_override_applied) {
        read_snapshot_safe(last_pp, g_game_snap);
        for (void* eff : active_effects) {
            EffectBloomSnapshot es{};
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

    // Handle one-shot "Sample Game Bloom" request from the UI.
    if (g_req_sample_game.exchange(false, std::memory_order_acq_rel)) {
        BloomParams sampled{};
        sampled.mode = BloomMode::Custom;
        if (has_direct_eff) {
            sampled.scale = live_direct_eff.scale;
            sampled.threshold = live_direct_eff.threshold;
            sampled.blur_kernel_size = live_direct_eff.blur_kernel;
            sampled.screen_blend_threshold = live_direct_eff.screen_blend;
            memcpy(sampled.tint, live_direct_eff.tint, sizeof(sampled.tint));
        } else {
            sampled.scale = g_game_snap.scale;
            sampled.threshold = g_game_snap.threshold;
            sampled.blur_kernel_size = g_game_snap.blur_kernel;
            sampled.screen_blend_threshold = g_game_snap.screen_blend;
            memcpy(sampled.tint, g_game_snap.tint, sizeof(sampled.tint));
        }
        sampled = clamp_params(sampled);

        std::lock_guard<std::mutex> lk(g_mu);
        g_params = sampled;
    }

    BloomParams params{};
    {
        std::lock_guard<std::mutex> lk(g_mu);
        params = g_params;
    }

    // Publish live status for UI readout.
    {
        const auto& off = offsets();
        std::lock_guard<std::mutex> lk(g_mu);
        g_status.ready = true;
        g_status.has_blur_kernel = (off.bloom_eff_blur_kernel_off >= 0 || off.pp_bloom_blur_kernel_off >= 0);
        if (has_direct_eff) {
            g_status.game_bloom_enabled = live_direct_eff.show_in_game && live_direct_eff.scale > 0.001f;
            g_status.game_scale = live_direct_eff.scale;
            g_status.game_threshold = live_direct_eff.threshold;
            g_status.game_blur_kernel = live_direct_eff.blur_kernel;
            g_status.game_screen_blend = live_direct_eff.screen_blend;
            memcpy(g_status.game_tint, live_direct_eff.tint, sizeof(g_status.game_tint));
        } else {
            g_status.game_bloom_enabled = g_game_snap.enable_bloom && g_game_snap.scale > 0.001f;
            g_status.game_scale = g_game_snap.scale;
            g_status.game_threshold = g_game_snap.threshold;
            g_status.game_blur_kernel = g_game_snap.blur_kernel;
            g_status.game_screen_blend = g_game_snap.screen_blend;
            memcpy(g_status.game_tint, g_game_snap.tint, sizeof(g_status.game_tint));
        }
    }

    const bool want_override = photomode_active && (params.mode != BloomMode::GameDefault);
    if (!want_override) {
        clear_override_now(local_player);
        return;
    }

    if (!g_override_applied) {
        g_has_saved_snap = true;
        g_saved_effects.clear();
        for (void* eff : active_effects) {
            EffectBloomSnapshot es{};
            if (read_effect_snapshot_safe(eff, es)) {
                g_saved_effects.push_back(es);
            }
        }
        g_override_applied = true;
        log_printf("[ue3/bloom] Override active (mode=%d, effects=%zu, direct=%d, game_bloom=%d scale=%.2f "
                   "thresh=%.2f kernel=%.1f)",
                   static_cast<int>(params.mode), g_saved_effects.size(), has_direct_eff ? 1 : 0,
                   g_status.game_bloom_enabled ? 1 : 0, (double)g_status.game_scale, (double)g_status.game_threshold,
                   (double)g_status.game_blur_kernel);
    }

    // 1. Populate shared pp_buf for ULocalPlayer::OverridePostProcessSettings (for bUseWorldSettings=true).
    if (pp_buf && pp_sz > 0) {
        write_bloom_fields(pp_buf, params, /*write_overrides=*/true, pp_sz);
        if (out_wants_override) *out_wants_override = true;
    }

    // 2. Sync CurrentPPInfo.LastSettings directly so WorldSettings-driven Bloom updates instantaneously while frozen.
    write_bloom_fields_safe(last_pp, params, /*write_overrides=*/false, pp_sz);

    // 3. Apply directly to any active DOFAndBloomEffect / UberPostProcessEffect with bUseWorldSettings=false.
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
            EffectBloomSnapshot es{};
            if (read_effect_snapshot_safe(eff, es)) {
                use_ws = es.use_world_settings;
                g_saved_effects.push_back(es);
            }
        }
        if (!use_ws) {
            write_effect_bloom_safe(eff, params);
        }
    }
}

void bloom_on_photomode_exit()
{
    clear_override_now(g_last_local_player);
    g_logged_effects = false;
    bloom_reset();
}

}  // namespace ue3

}  // namespace dod3
