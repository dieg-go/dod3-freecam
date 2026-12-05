#pragma once
#include "config.h"
#include "ue3.h"

namespace dod3 {

struct FreeCamUiState {
    bool active = false;
    bool frozen = false;
    bool hud_hidden = false;

    float loc[3] = {};
    float pitch = 0.0f;
    float yaw = 0.0f;
    float roll = 0.0f;
    float fov = 65.0f;
    float speed = 600.0f;

    float sens = 1.0f;
    float smooth = 0.35f;
    float accel = 14.0f;
    float fov_step = 2.0f;

    std::string bind_raw[kBinds];
};

void freecam_init(const FreeCamConfig& cfg);
void freecam_shutdown();

// Hook callbacks wired to ue3_init()
bool freecam_on_pov(bool is_gameplay, void* pawn, FreeCamPov* pov);
bool freecam_is_hud_hidden();

// Thread-safe UI accessors (safe to call from the DX11 render thread).
FreeCamUiState freecam_get_ui_state();
void freecam_ui_set_active(bool on);
void freecam_ui_set_frozen(bool on);
void freecam_ui_set_hud_hidden(bool hidden);
void freecam_ui_reset_pose();
void freecam_ui_set_pose(const float loc[3], float pitch, float yaw, float roll);
void freecam_ui_set_fov(float fov);
void freecam_ui_set_speed(float speed);
void freecam_ui_set_tuning(float sens, float smooth, float accel, float fov_step);

}  // namespace dod3
