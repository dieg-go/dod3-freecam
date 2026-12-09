#pragma once
#include <string>

namespace dod3 {

enum Bind {
    kToggle = 0,
    kFreeze,
    kHud,
    kReset,
    kForward,
    kBack,
    kLeft,
    kRight,
    kUp,
    kDown,
    kRollLeft,
    kRollRight,
    kFast,
    kSlow,
    kFovIn,
    kFovOut,
    kBinds
};

struct FreeCamConfig {
    bool enabled = true;
    bool cutscenes = true;
    bool mouse_look = true;
    bool world_up = false;
    bool log_view = false;
    bool start_frozen = true;
    bool start_hide_hud = true;
    bool face_editor = false;

    float speed = 600.0f;
    float sens = 1.0f;
    float smooth = 0.35f;
    float accel = 14.0f;
    float fov_step = 2.0f;

    int keys[kBinds][4] = {};
    int nkeys[kBinds] = {};
    std::string bind_raw[kBinds];
};

void config_load(const wchar_t* dir, FreeCamConfig& cfg);
int config_parse_keys(const char* str, int* out_vks, int max_vks);

}  // namespace dod3
