#pragma once
#include "ue3.h"

namespace dod3::ue3 {

void camera_init(PovCallback cb);
bool camera_install_process_event_hook();
void camera_install_calc_scene_view_hook();
void camera_remove_hooks();

}  // namespace dod3::ue3
