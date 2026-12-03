#pragma once
#include "config.h"
#include "ue3.h"

namespace dod3 {

void freecam_init(const FreeCamConfig& cfg);
void freecam_shutdown();

// Hook callbacks wired to ue3_init()
bool freecam_on_pov(bool is_gameplay, void* pawn, FreeCamPov* pov);
bool freecam_is_hud_hidden();

}  // namespace dod3
