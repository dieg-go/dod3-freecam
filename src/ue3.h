#pragma once
#include <stdint.h>

namespace dod3 {

struct FreeCamPov {
    float location[3];
    int32_t rotation[3];  // Pitch, Yaw, Roll (Unreal units: 65536 = 360 deg)
    float fov;
};

// Callback invoked from ULocalPlayer::CalcSceneView (fallback: UpdateCamera / PlayerTick).
// Return true to override the rendered POV (location, rotation, FOV).
using PovCallback = bool (*)(bool is_gameplay, void* pawn, FreeCamPov* pov);
using HudHiddenCallback = bool (*)();

bool ue3_init(PovCallback pov_cb, HudHiddenCallback hud_cb);
void ue3_shutdown();

// Freeze / unfreeze the world (pauses UWorld::Tick; falls back to bPlayersOnly + CustomTimeDilation).
bool ue3_set_world_frozen(bool on, void* pawn);
void ue3_hold_world_frozen(void* pawn);

// Read a pawn's world location (for distance / logging).
bool ue3_get_actor_location(void* actor, float out_loc[3]);

}  // namespace dod3
