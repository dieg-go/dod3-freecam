#pragma once
#include "ue3.h"
#include <stdint.h>

namespace dod3::ue3 {

inline float pp_clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

bool pp_read_bool(const uint8_t* base, int off, uint32_t mask, int max_sz);
void pp_write_bool(uint8_t* base, int off, uint32_t mask, bool val, int max_sz);

float pp_read_float(const uint8_t* base, int off, float fallback, int max_sz);
void pp_write_float(uint8_t* base, int off, float val, int max_sz);

uint8_t pp_read_u8(const uint8_t* base, int off, uint8_t fallback, int max_sz);
void pp_write_u8(uint8_t* base, int off, uint8_t val, int max_sz);

void pp_read_vec3(const uint8_t* base, int off, float out[3], int max_sz);
void pp_write_vec3(uint8_t* base, int off, const float in[3], int max_sz);

// UE3 FColor is 4 bytes in little-endian memory: { B, G, R, A }.
void pp_read_color(const uint8_t* base, int off, float out_rgb[3], int max_sz);
void pp_write_color(uint8_t* base, int off, const float in_rgb[3], int max_sz);

void* pp_read_ptr(const uint8_t* base, int off, int max_sz);
void pp_write_ptr(uint8_t* base, int off, void* val, int max_sz);

uint8_t* pp_get_last_settings(void* local_player);
bool pp_is_base_reflection_ready();

// Called on the game thread inside ULocalPlayer::CalcSceneView before the original call.
void postprocess_pre_calc_scene_view(void* local_player, void* pawn, const FreeCamPov& pov, bool photomode_active);

// Called on the game thread inside ULocalPlayer::CalcSceneView immediately after the original call returns FSceneView*.
void postprocess_post_calc_scene_view(void* local_player, void* scene_view, bool photomode_active);

// Called on Photo Mode exit or mod shutdown to restore the game's original post-process settings.
void postprocess_on_photomode_exit();

}  // namespace dod3::ue3
