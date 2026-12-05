#pragma once
#include <windows.h>

namespace dod3 {

using OverlayDrawCallback = void (*)();
using OverlayPollCallback = void (*)();

// Hook IDXGISwapChain::Present & ResizeBuffers via a temporary dummy DX11 swapchain.
// Safe to call early during DLL init before the game creates its own swapchain.
bool overlay_init();
void overlay_shutdown();

// Register the draw callback invoked every frame between ImGui::NewFrame() and ImGui::Render()
// whenever the overlay is visible.
void overlay_set_draw_callback(OverlayDrawCallback cb);

// Register an optional per-frame poll callback invoked from Present even when hidden (e.g. hotkeys).
void overlay_set_poll_callback(OverlayPollCallback cb);

// Control overlay visibility (and whether it accepts cursor/keyboard input).
void overlay_set_visible(bool visible);
bool overlay_is_visible();

// Forward Win32 messages from the game's subclassed WndProc.
// Returns true if the overlay consumed the message and it should not reach the game.
bool overlay_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

// True when the overlay is visible (used by input layer to release cursor capture & block game input).
bool overlay_wants_input();

// Fine-grained ImGui capture state (safe to call from the game thread).
bool overlay_wants_mouse();
bool overlay_wants_text_input();

}  // namespace dod3
