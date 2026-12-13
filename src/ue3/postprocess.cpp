#include "ue3/postprocess.h"
#include "ue3/bloom.h"
#include "ue3/color.h"
#include "ue3/dof.h"
#include "ue3/reflect.h"
#include "ue3/scanner.h"
#include <windows.h>
#include <math.h>
#include <string.h>

namespace dod3::ue3 {

namespace {

using FnOverridePP = void(__fastcall*)(void* local_player, const void* pp_settings, float blend_in_time);
using FnClearPP = void(__fastcall*)(void* local_player, float blend_out_time);

void* g_last_local_player = nullptr;
bool g_lp_override_active = false;
alignas(16) uint8_t g_saved_base_pp[1024] = {};
int g_saved_base_pp_sz = 0;
bool g_has_saved_base_pp = false;

bool snapshot_base_pp_safe(const uint8_t* last_pp, int pp_sz)
{
    if (!last_pp || pp_sz <= 0 || pp_sz > static_cast<int>(sizeof(g_saved_base_pp))) return false;
    __try {
        memcpy(g_saved_base_pp, last_pp, static_cast<size_t>(pp_sz));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    // Zero embedded FLUTBlender (TArray<UTexture*> + TArray<float> + UBOOL bHasChanged = 36 bytes)
    // so we never pass stale heap TArray pointers into OverridePostProcessSettings across frames.
    const int lut_off = offsets().pp_color_grading_lut_blender_off;
    constexpr int kLutBlenderSize = 36;
    if (lut_off >= 0 && lut_off + kLutBlenderSize <= pp_sz) {
        memset(g_saved_base_pp + lut_off, 0, kLutBlenderSize);
    }

    g_saved_base_pp_sz = pp_sz;
    g_has_saved_base_pp = true;
    return true;
}

bool call_override_pp_safe(void* local_player, const void* pp_buf, float blend_in_time)
{
    const int vtoff = globals().lp_override_pp_vtoff;
    if (vtoff < 0 || !is_valid_uobject(local_player)) return false;
    void** vtable = nullptr;
    memcpy(&vtable, local_player, sizeof(vtable));
    if (!ptr_plausible(vtable)) return false;
    void* fn = vtable[vtoff / sizeof(void*)];
    if (!in_text_section(fn)) return false;

    __try {
        reinterpret_cast<FnOverridePP>(fn)(local_player, pp_buf, blend_in_time);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool call_clear_pp_safe(void* local_player, float blend_out_time)
{
    const int vtoff = globals().lp_clear_pp_vtoff;
    if (vtoff < 0 || !is_valid_uobject(local_player)) return false;
    void** vtable = nullptr;
    memcpy(&vtable, local_player, sizeof(vtable));
    if (!ptr_plausible(vtable)) return false;
    void* fn = vtable[vtoff / sizeof(void*)];
    if (!in_text_section(fn)) return false;

    __try {
        reinterpret_cast<FnClearPP>(fn)(local_player, blend_out_time);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

bool pp_read_bool(const uint8_t* base, int off, uint32_t mask, int max_sz)
{
    if (!base || off < 0 || mask == 0 || (max_sz > 0 && off + 4 > max_sz)) return false;
    uint32_t bits = 0;
    memcpy(&bits, base + off, 4);
    return (bits & mask) != 0;
}

void pp_write_bool(uint8_t* base, int off, uint32_t mask, bool val, int max_sz)
{
    if (!base || off < 0 || mask == 0 || (max_sz > 0 && off + 4 > max_sz)) return;
    uint32_t bits = 0;
    memcpy(&bits, base + off, 4);
    if (val) bits |= mask;
    else bits &= ~mask;
    memcpy(base + off, &bits, 4);
}

float pp_read_float(const uint8_t* base, int off, float fallback, int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 4 > max_sz)) return fallback;
    float v = fallback;
    memcpy(&v, base + off, 4);
    return isfinite(v) ? v : fallback;
}

void pp_write_float(uint8_t* base, int off, float val, int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 4 > max_sz)) return;
    memcpy(base + off, &val, 4);
}

uint8_t pp_read_u8(const uint8_t* base, int off, uint8_t fallback, int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 1 > max_sz)) return fallback;
    return base[off];
}

void pp_write_u8(uint8_t* base, int off, uint8_t val, int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 1 > max_sz)) return;
    base[off] = val;
}

void pp_read_vec3(const uint8_t* base, int off, float out[3], int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 12 > max_sz)) {
        out[0] = out[1] = out[2] = 0.0f;
        return;
    }
    memcpy(out, base + off, 12);
}

void pp_write_vec3(uint8_t* base, int off, const float in[3], int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 12 > max_sz)) return;
    memcpy(base + off, in, 12);
}

void pp_read_color(const uint8_t* base, int off, float out_rgb[3], int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 4 > max_sz)) {
        out_rgb[0] = out_rgb[1] = out_rgb[2] = 1.0f;
        return;
    }
    uint8_t bgra[4] = {};
    memcpy(bgra, base + off, 4);
    out_rgb[0] = static_cast<float>(bgra[2]) / 255.0f;
    out_rgb[1] = static_cast<float>(bgra[1]) / 255.0f;
    out_rgb[2] = static_cast<float>(bgra[0]) / 255.0f;
}

void pp_write_color(uint8_t* base, int off, const float in_rgb[3], int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + 4 > max_sz)) return;
    uint8_t bgra[4] = {
        static_cast<uint8_t>(lrintf(pp_clampf(in_rgb[2], 0.0f, 1.0f) * 255.0f)),
        static_cast<uint8_t>(lrintf(pp_clampf(in_rgb[1], 0.0f, 1.0f) * 255.0f)),
        static_cast<uint8_t>(lrintf(pp_clampf(in_rgb[0], 0.0f, 1.0f) * 255.0f)),
        255u,
    };
    memcpy(base + off, bgra, 4);
}

void* pp_read_ptr(const uint8_t* base, int off, int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + static_cast<int>(sizeof(void*)) > max_sz)) return nullptr;
    void* p = nullptr;
    memcpy(&p, base + off, sizeof(p));
    return p;
}

void pp_write_ptr(uint8_t* base, int off, void* val, int max_sz)
{
    if (!base || off < 0 || (max_sz > 0 && off + static_cast<int>(sizeof(void*)) > max_sz)) return;
    memcpy(base + off, &val, sizeof(val));
}

uint8_t* pp_get_last_settings(void* local_player)
{
    const auto& off = offsets();
    if (!is_valid_uobject(local_player)) return nullptr;
    if (off.lp_current_pp_info_off < 0 || off.pp_info_last_settings_off < 0) return nullptr;
    return reinterpret_cast<uint8_t*>(local_player) + off.lp_current_pp_info_off + off.pp_info_last_settings_off;
}

bool pp_is_base_reflection_ready()
{
    const auto& off = offsets();
    return is_reflection_ready() && off.lp_current_pp_info_off >= 0 && off.pp_info_last_settings_off >= 0 &&
           globals().pp_settings_size > 0 && globals().pp_settings_size <= 1024;
}

void postprocess_pre_calc_scene_view(void* local_player, void* pawn, const FreeCamPov& pov, bool photomode_active)
{
    const bool lp_changed = is_valid_uobject(local_player) && local_player != g_last_local_player;
    if (is_valid_uobject(local_player)) {
        g_last_local_player = local_player;
    }
    if (lp_changed) {
        g_has_saved_base_pp = false;
        g_saved_base_pp_sz = 0;
    }

    const int pp_sz = globals().pp_settings_size;
    if ((!g_lp_override_active || !g_has_saved_base_pp) && pp_is_base_reflection_ready()) {
        if (const uint8_t* last_pp = pp_get_last_settings(local_player)) {
            snapshot_base_pp_safe(last_pp, pp_sz);
        }
    }

    alignas(16) uint8_t pp_buf[1024] = {};
    if (g_has_saved_base_pp && g_saved_base_pp_sz == pp_sz && pp_sz > 0 && pp_sz <= 1024) {
        memcpy(pp_buf, g_saved_base_pp, static_cast<size_t>(pp_sz));
        // Guard against a GC'd ColorGrading_LookupTable UTexture* across level transitions.
        const int lut_tex_off = offsets().pp_color_grading_lut_tex_off;
        if (lut_tex_off >= 0) {
            void* lut_tex = pp_read_ptr(pp_buf, lut_tex_off, pp_sz);
            if (lut_tex && !is_valid_uobject(lut_tex)) {
                pp_write_ptr(pp_buf, lut_tex_off, nullptr, pp_sz);
            }
        }
    }

    bool dof_wants_override = false;
    bool bloom_wants_override = false;
    bool color_wants_override = false;

    dof_pre_calc_scene_view_step(local_player, pawn, pov, photomode_active, pp_buf, pp_sz, &dof_wants_override);
    bloom_pre_calc_scene_view_step(local_player, photomode_active, pp_buf, pp_sz, &bloom_wants_override);
    color_pre_calc_scene_view_step(local_player, photomode_active, pp_buf, pp_sz, &color_wants_override);

    if (dof_wants_override || bloom_wants_override || color_wants_override) {
        if (pp_sz > 0 && pp_sz <= 1024) {
            call_override_pp_safe(local_player, pp_buf, 0.0f);
            g_lp_override_active = true;
        }
    } else if (g_lp_override_active) {
        call_clear_pp_safe(local_player, 0.0f);
        g_lp_override_active = false;
    }
}

void postprocess_post_calc_scene_view(void* local_player, void* scene_view, bool photomode_active)
{
    color_post_calc_scene_view_step(local_player, scene_view, photomode_active);
}

void postprocess_on_photomode_exit()
{
    if (g_lp_override_active && is_valid_uobject(g_last_local_player)) {
        call_clear_pp_safe(g_last_local_player, 0.0f);
    }
    g_lp_override_active = false;
    g_has_saved_base_pp = false;
    g_saved_base_pp_sz = 0;
    memset(g_saved_base_pp, 0, sizeof(g_saved_base_pp));

    dof_on_photomode_exit();
    bloom_on_photomode_exit();
    color_on_photomode_exit();
}

}  // namespace dod3::ue3
