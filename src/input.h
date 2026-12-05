#pragma once
#include <stdint.h>

namespace dod3 {

struct PadSnapshot {
    uint16_t buttons = 0;  // XINPUT_GAMEPAD_* bitmask
    float lx = 0.0f;       // -1..+1 (right positive)
    float ly = 0.0f;       // -1..+1 (up positive)
    float rx = 0.0f;       // -1..+1 (right positive)
    float ry = 0.0f;       // -1..+1 (down positive, matching mouse Y)
    float lt = 0.0f;       // 0..1
    float rt = 0.0f;       // 0..1
};

bool input_init();
void input_shutdown();

// Must be called periodically (e.g. every frame from freecam_tick) to ensure
// the game window WndProc is subclassed once the window exists.
void input_poll_window();

bool input_is_focused();
bool input_key_down(int vk);

void input_take_mouse_delta(int* out_dx, int* out_dy);
int input_take_wheel_delta();
void input_set_cursor_pos(int x, int y);
PadSnapshot input_get_pad();

// Tell the input layer whether Free Cam currently owns all input.
void input_set_blocking(bool block);

// Called by overlay when its visibility toggles so cursor capture is released/restored.
void input_on_overlay_visibility_changed(bool visible);

// Thread-local bypass for internal callers (e.g. ImGui_ImplWin32) that call GetKeyState/GetAsyncKeyState.
void input_set_thread_bypass(bool bypass);

}  // namespace dod3
