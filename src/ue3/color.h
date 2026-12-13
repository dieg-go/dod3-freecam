#pragma once
#include <stdint.h>

namespace dod3 {

enum class ColorMode : int32_t {
    GameDefault = 0,  // Leave game Color, Tone & LUT untouched
    Neutral,          // Strip game LUT & apply neutral identity Color/Tone
    Custom,           // Apply custom Photo Mode Color, Tone & Game LUT Strength
};

enum class ColorPreset : int32_t {
    Neutral = 0,
    Vivid,
    Warm,
    Cool,
    Noir,
    NoLut,
};

struct ColorParams {
    ColorMode mode = ColorMode::GameDefault;
    float lut_strength = 1.0f;                 // Game LUT strength (0.0 .. 1.0)
    float desaturation = 0.0f;                 // Scene_Desaturation (-1.0 .. 1.0; 0 = normal, 1 = B&W)
    float tonemapper_scale = 1.0f;             // Scene_TonemapperScale (0.0 .. 4.0)
    float image_grain_scale = 0.0f;            // Scene_ImageGrainScale (0.0 .. 1.0)
    float colorize[3] = { 1.0f, 1.0f, 1.0f };  // Scene_Colorize RGB (0.0 .. 2.0)
    float shadows[3] = { 0.0f, 0.0f, 0.0f };   // Scene_Shadows RGB (-0.5 .. 0.5)
    float midtones[3] = { 1.0f, 1.0f, 1.0f };  // Scene_MidTones RGB (0.2 .. 3.0)
    float highlights[3] = { 1.0f, 1.0f, 1.0f }; // Scene_HighLights RGB (0.2 .. 3.0)
};

struct ColorUiStatus {
    bool ready = false;
    bool has_desaturation = false;
    bool has_colorize = false;
    bool has_highlights = false;
    bool has_midtones = false;
    bool has_shadows = false;
    bool has_tonemapper_scale = false;
    bool has_image_grain = false;
    bool has_lut_override = false;
    bool has_lut_blender = false;

    bool game_scene_effect_enabled = false;
    float game_desaturation = 0.0f;
    float game_tonemapper_scale = 1.0f;
    float game_image_grain = 0.0f;
    bool game_lut_active = false;
    char game_lut_name[64] = {};
};

// Thread-safe UI accessors (safe to call from the DX11 ImGui render thread)
ColorParams color_get_params();
void color_set_params(const ColorParams& params);
void color_apply_preset(ColorPreset preset);
void color_request_sample_game();
void color_reset();
ColorUiStatus color_get_status();

}  // namespace dod3

namespace dod3::ue3 {

// Called on the game thread by postprocess_pre_calc_scene_view().
void color_pre_calc_scene_view_step(void* local_player, bool photomode_active, uint8_t* pp_buf, int pp_sz,
                                    bool* out_wants_override);

// Called on the game thread by postprocess_post_calc_scene_view() right after CalcSceneView returns FSceneView*.
void color_post_calc_scene_view_step(void* local_player, void* scene_view, bool photomode_active);

// Called on Photo Mode exit or mod shutdown to restore the game's original Color & Tone settings.
void color_on_photomode_exit();

// Hooks UUberPostProcessEffect::CreateSceneProxy so Photo Mode color grading (incl. stage LUT strength)
// is applied directly to each frame's FUberPostProcessSceneProxy.
bool color_install_hooks();
void color_remove_hooks();

}  // namespace dod3::ue3
