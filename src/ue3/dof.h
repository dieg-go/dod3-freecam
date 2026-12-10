#pragma once
#include "ue3.h"
#include <stdint.h>

namespace dod3 {

enum class DofMode : int32_t {
    GameDefault = 0,  // Leave game DOF untouched
    Disabled,         // Force DOF off (bEnableDOF = 0)
    Custom,           // Apply custom Photo Mode DOF parameters
};

enum class DofPreset : int32_t {
    Portrait = 0,
    Cinematic,
    Macro,
    Off,
};

struct DofParams {
    DofMode mode = DofMode::GameDefault;
    bool auto_focus = true;
    float focus_offset = 0.0f;          // Offset added to Auto-Focus depth (-500 .. +500)
    float focus_distance = 300.0f;      // Manual focus distance in UE3 units (10 .. 10000)
    float focus_inner_radius = 120.0f;  // Radius around focus plane kept sharp (5 .. 5000)
    float blur_kernel_size = 16.0f;     // Blur disc / bokeh radius (0 .. 64)
    float falloff_exponent = 2.0f;      // Blur falloff sharpness (0.5 .. 8.0)
    float max_far_blur = 1.0f;          // Maximum background blur (0.0 .. 1.0)
    float max_near_blur = 0.75f;        // Maximum foreground blur (0.0 .. 1.0)
    float min_blur = 0.0f;              // Minimum blur across entire frame (0.0 .. 1.0)
};

struct DofUiStatus {
    bool ready = false;
    bool auto_focus_has_target = false;
    bool auto_focus_using_head = false;
    float live_focus_distance = 0.0f;

    bool game_dof_enabled = false;
    float game_focus_distance = 0.0f;
    float game_inner_radius = 0.0f;
    float game_blur_kernel = 0.0f;
};

// Thread-safe UI accessors (safe to call from the DX11 ImGui render thread)
DofParams dof_get_params();
void dof_set_params(const DofParams& params);
void dof_apply_preset(DofPreset preset);
void dof_request_sample_game();
void dof_reset();
DofUiStatus dof_get_status();

}  // namespace dod3

namespace dod3::ue3 {

// Called on the game thread by postprocess_pre_calc_scene_view().
void dof_pre_calc_scene_view_step(void* local_player, void* pawn, const FreeCamPov& pov, bool photomode_active,
                                  uint8_t* pp_buf, int pp_sz, bool* out_wants_override);

// Called on Photo Mode exit or mod shutdown to restore the game's original DOF.
void dof_on_photomode_exit();

}  // namespace dod3::ue3
