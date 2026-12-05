#pragma once
#include "ue3.h"

namespace dod3::ue3 {

void hud_init(HudHiddenCallback cb);
void hud_install_hooks();
void hud_remove_hooks();

void hud_sync_visibility();
void hud_restore();

}  // namespace dod3::ue3
