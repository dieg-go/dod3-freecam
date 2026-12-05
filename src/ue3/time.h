#pragma once

namespace dod3::ue3 {

void time_install_hooks();
void time_remove_hooks();

bool time_set_world_frozen(bool on, void* pawn);
void time_hold_world_frozen(void* pawn);

bool time_is_game_paused();
bool time_mod_set_pauser();
void* time_paused_world_info();

}  // namespace dod3::ue3
