#include "ue3.h"
#include "ue3/camera.h"
#include "ue3/color.h"
#include "ue3/face.h"
#include "ue3/hud.h"
#include "ue3/postprocess.h"
#include "ue3/reflect.h"
#include "ue3/time.h"

namespace dod3 {

bool ue3_init(PovCallback pov_cb, HudHiddenCallback hud_cb)
{
    ue3::camera_init(pov_cb);
    ue3::hud_init(hud_cb);

    if (!ue3::locate_engine_globals()) return false;
    if (!ue3::camera_install_process_event_hook()) return false;

    ue3::hud_install_hooks();
    ue3::time_install_hooks();
    ue3::face_install_hooks();
    ue3::camera_install_calc_scene_view_hook();
    ue3::color_install_hooks();

    return true;
}

void ue3_shutdown()
{
    ue3::postprocess_on_photomode_exit();
    ue3::color_remove_hooks();
    ue3::face_remove_hooks();
    ue3::hud_restore();
    ue3::time_set_world_frozen(false, nullptr);
    ue3::reset_runtime_caches();

    ue3::camera_remove_hooks();
    ue3::time_remove_hooks();
    ue3::hud_remove_hooks();
}

bool ue3_set_world_frozen(bool on, void* pawn) { return ue3::time_set_world_frozen(on, pawn); }

void ue3_hold_world_frozen(void* pawn) { ue3::time_hold_world_frozen(pawn); }

bool ue3_get_actor_location(void* actor, float out_loc[3]) { return ue3::get_actor_location(actor, out_loc); }

void ue3_face_tick(void* pawn, const float cam_loc[3], bool photomode_active, bool world_frozen)
{
    ue3::face_tick(pawn, cam_loc, photomode_active, world_frozen);
}

void ue3_face_on_photomode_exit() { ue3::face_on_photomode_exit(); }

void ue3_postprocess_on_photomode_exit() { ue3::postprocess_on_photomode_exit(); }

}  // namespace dod3
