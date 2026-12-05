#pragma once

namespace dod3 {

// Per-frame hotkey poll registered with overlay_set_poll_callback() (6 / Back+Start = Photo Mode, 5 = Panel).
void photomode_ui_poll();

// Main ImGui draw callback registered with overlay_set_draw_callback().
void photomode_ui_draw();

}  // namespace dod3
