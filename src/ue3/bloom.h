#pragma once
#include <stdint.h>

namespace dod3 {

enum class BloomMode : int32_t {
    GameDefault = 0,  // Leave game Bloom untouched
    Disabled,         // Force Bloom off (BloomScale = 0 / bEnableBloom = 0)
    Custom,           // Apply custom Photo Mode Bloom parameters
};

enum class BloomPreset : int32_t {
    Subtle = 0,
    Dreamy,
    Radiant,
    Off,
};

struct BloomParams {
    BloomMode mode = BloomMode::GameDefault;
    float scale = 1.0f;                   // Bloom intensity (0.0 .. 10.0)
    float threshold = 1.0f;               // Luminance threshold (0.0 .. 4.0)
    float blur_kernel_size = 16.0f;       // Bloom blur radius / spread (0.0 .. 64.0)
    float screen_blend_threshold = 10.0f; // Screen blend threshold (0.0 .. 20.0)
    float tint[3] = { 1.0f, 1.0f, 1.0f }; // RGB tint (0.0 .. 1.0)
};

struct BloomUiStatus {
    bool ready = false;
    bool has_blur_kernel = false;

    bool game_bloom_enabled = false;
    float game_scale = 0.0f;
    float game_threshold = 0.0f;
    float game_blur_kernel = 0.0f;
    float game_screen_blend = 0.0f;
    float game_tint[3] = { 1.0f, 1.0f, 1.0f };
};

// Thread-safe UI accessors (safe to call from the DX11 ImGui render thread)
BloomParams bloom_get_params();
void bloom_set_params(const BloomParams& params);
void bloom_apply_preset(BloomPreset preset);
void bloom_request_sample_game();
void bloom_reset();
BloomUiStatus bloom_get_status();

}  // namespace dod3

namespace dod3::ue3 {

// Called on the game thread by postprocess_pre_calc_scene_view().
void bloom_pre_calc_scene_view_step(void* local_player, bool photomode_active, uint8_t* pp_buf, int pp_sz,
                                    bool* out_wants_override);

// Called on Photo Mode exit or mod shutdown to restore the game's original Bloom.
void bloom_on_photomode_exit();

}  // namespace dod3::ue3
