#include "input.h"
#include "log.h"
#include "overlay.h"
#include <windows.h>
#include <xinput.h>
#include <MinHook.h>
#include <atomic>
#include <mutex>

namespace dod3 {

namespace {

std::atomic<bool> g_blocking{ false };
thread_local bool tl_bypass = false;
std::atomic<int> g_mouse_dx{ 0 };
std::atomic<int> g_mouse_dy{ 0 };
std::atomic<int> g_wheel_delta{ 0 };

std::mutex g_pad_mu;
PadSnapshot g_pad{};

std::mutex g_wnd_mu;
std::atomic<HWND> g_game_hwnd{ nullptr };
WNDPROC g_orig_wndproc = nullptr;
bool g_raw_mouse_registered = false;
std::atomic<bool> g_raw_mouse_seen{ false };
bool g_cursor_centered = false;
POINT g_cursor_center{};

using FnXInputGetState = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using FnGetAsyncKeyState = SHORT(WINAPI*)(int);
using FnGetKeyState = SHORT(WINAPI*)(int);
using FnSetCursorPos = BOOL(WINAPI*)(int, int);

FnXInputGetState g_orig_xinput_get_state = nullptr;
FnGetAsyncKeyState g_orig_get_async_key_state = nullptr;
FnGetKeyState g_orig_get_key_state = nullptr;
FnSetCursorPos g_orig_set_cursor_pos = nullptr;

void* g_xinput_target = nullptr;
void* g_get_async_key_state_target = nullptr;
void* g_get_key_state_target = nullptr;
void* g_set_cursor_pos_target = nullptr;

float norm_stick(SHORT v)
{
    if (v >= 0) return (float)v / 32767.0f;
    return (float)v / 32768.0f;
}

bool should_block_game()
{
    if (tl_bypass) return false;
    return g_blocking.load(std::memory_order_relaxed) || overlay_wants_input();
}

DWORD WINAPI hook_xinput_get_state(DWORD user_idx, XINPUT_STATE* state)
{
    const DWORD rc = g_orig_xinput_get_state(user_idx, state);
    if (rc == ERROR_SUCCESS && state && user_idx == 0) {
        PadSnapshot snap{};
        snap.buttons = state->Gamepad.wButtons;
        snap.lx = norm_stick(state->Gamepad.sThumbLX);
        snap.ly = norm_stick(state->Gamepad.sThumbLY);
        snap.rx = norm_stick(state->Gamepad.sThumbRX);
        snap.ry = -norm_stick(state->Gamepad.sThumbRY);  // down = positive, like mouse Y
        snap.lt = (float)state->Gamepad.bLeftTrigger / 255.0f;
        snap.rt = (float)state->Gamepad.bRightTrigger / 255.0f;
        {
            std::lock_guard<std::mutex> lk(g_pad_mu);
            g_pad = snap;
        }
        if (should_block_game()) {
            memset(&state->Gamepad, 0, sizeof(state->Gamepad));
        }
    }
    return rc;
}

SHORT WINAPI hook_get_async_key_state(int vkey)
{
    if (should_block_game()) return 0;
    return g_orig_get_async_key_state(vkey);
}

SHORT WINAPI hook_get_key_state(int vkey)
{
    if (should_block_game()) return 0;
    return g_orig_get_key_state(vkey);
}

BOOL WINAPI hook_set_cursor_pos(int x, int y)
{
    if (should_block_game()) return TRUE;
    return g_orig_set_cursor_pos(x, y);
}

bool get_window_center(POINT* out)
{
    HWND hwnd = g_game_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd) || !out) return false;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return false;
    POINT c{ (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 };
    if (!ClientToScreen(hwnd, &c)) return false;
    *out = c;
    return true;
}

bool register_raw_mouse()
{
    HWND hwnd = g_game_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) return false;
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01;  // Generic Desktop
    rid.usUsage = 0x02;      // Mouse
    rid.dwFlags = 0;
    rid.hwndTarget = hwnd;
    if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        g_raw_mouse_registered = true;
        return true;
    }
    return false;
}

void drain_mouse_deltas()
{
    g_mouse_dx.store(0, std::memory_order_relaxed);
    g_mouse_dy.store(0, std::memory_order_relaxed);
    g_wheel_delta.store(0, std::memory_order_relaxed);
}

void apply_cursor_capture()
{
    drain_mouse_deltas();
    HWND hwnd = g_game_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) return;

    RECT rc{};
    if (GetClientRect(hwnd, &rc) && rc.right > rc.left && rc.bottom > rc.top) {
        POINT tl{ rc.left, rc.top };
        POINT br{ rc.right, rc.bottom };
        ClientToScreen(hwnd, &tl);
        ClientToScreen(hwnd, &br);
        RECT clip{ tl.x, tl.y, br.x, br.y };
        ClipCursor(&clip);
    }
    if (get_window_center(&g_cursor_center)) {
        g_cursor_centered = true;
        if (g_orig_set_cursor_pos) g_orig_set_cursor_pos(g_cursor_center.x, g_cursor_center.y);
        else SetCursorPos(g_cursor_center.x, g_cursor_center.y);
    }
}

void release_cursor_capture()
{
    g_cursor_centered = false;
    ClipCursor(nullptr);
    drain_mouse_deltas();
}

LRESULT CALLBACK hook_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_KILLFOCUS || (msg == WM_ACTIVATEAPP && wp == FALSE)) {
        if (g_blocking.load(std::memory_order_relaxed)) {
            release_cursor_capture();
        }
        return CallWindowProcW(g_orig_wndproc, hwnd, msg, wp, lp);
    }

    if (msg == WM_SETFOCUS || (msg == WM_ACTIVATEAPP && wp != FALSE) || msg == WM_EXITSIZEMOVE) {
        const LRESULT res = CallWindowProcW(g_orig_wndproc, hwnd, msg, wp, lp);
        if (g_blocking.load(std::memory_order_relaxed) && !overlay_wants_input() && input_is_focused()) {
            register_raw_mouse();
            apply_cursor_capture();
        }
        return res;
    }

    if (msg == WM_INPUT) {
        UINT sz = 0;
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, nullptr, &sz, sizeof(RAWINPUTHEADER)) == 0 &&
            sz > 0 && sz <= 256) {
            uint8_t buf[256];
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, buf, &sz, sizeof(RAWINPUTHEADER)) == sz) {
                const auto* raw = reinterpret_cast<const RAWINPUT*>(buf);
                if (raw->header.dwType == RIM_TYPEMOUSE) {
                    if ((raw->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                        const int dx = (int)raw->data.mouse.lLastX;
                        const int dy = (int)raw->data.mouse.lLastY;
                        if (dx != 0 || dy != 0) {
                            g_raw_mouse_seen.store(true, std::memory_order_relaxed);
                            g_mouse_dx.fetch_add(dx, std::memory_order_relaxed);
                            g_mouse_dy.fetch_add(dy, std::memory_order_relaxed);
                        }
                    }
                    if (raw->data.mouse.usButtonFlags & RI_MOUSE_WHEEL) {
                        const SHORT wd = static_cast<SHORT>(raw->data.mouse.usButtonData);
                        g_wheel_delta.fetch_add((int)(wd / WHEEL_DELTA), std::memory_order_relaxed);
                    }
                }
            }
        }
        if (g_blocking.load(std::memory_order_relaxed) || overlay_wants_input()) {
            return 0;
        }
    }

    if (msg == WM_MOUSEWHEEL) {
        if (!overlay_wants_mouse()) {
            const SHORT wd = GET_WHEEL_DELTA_WPARAM(wp);
            if (!g_raw_mouse_seen.load(std::memory_order_relaxed)) {
                g_wheel_delta.fetch_add((int)(wd / WHEEL_DELTA), std::memory_order_relaxed);
            }
            if (g_blocking.load(std::memory_order_relaxed) || overlay_wants_input()) {
                return 0;
            }
        }
    }

    if (overlay_wndproc(hwnd, msg, wp, lp)) {
        return 0;
    }

    if (msg == WM_MOUSEWHEEL) {
        const SHORT wd = GET_WHEEL_DELTA_WPARAM(wp);
        if (!g_raw_mouse_seen.load(std::memory_order_relaxed)) {
            g_wheel_delta.fetch_add((int)(wd / WHEEL_DELTA), std::memory_order_relaxed);
        }
        if (g_blocking.load(std::memory_order_relaxed)) {
            return 0;
        }
    }

    if (g_blocking.load(std::memory_order_relaxed)) {
        switch (msg) {
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
        case WM_CHAR:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
        case WM_MOUSEMOVE:
            return 0;
        default:
            break;
        }
    }

    return CallWindowProcW(g_orig_wndproc, hwnd, msg, wp, lp);
}

struct FindWinCtx {
    DWORD pid;
    HWND best;
};

BOOL CALLBACK enum_windows_cb(HWND hwnd, LPARAM lp)
{
    auto* ctx = reinterpret_cast<FindWinCtx*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc) || (rc.right - rc.left) < 320 || (rc.bottom - rc.top) < 200) return TRUE;
    ctx->best = hwnd;
    return FALSE;
}

}  // namespace

bool input_init()
{
    // Hook XInputGetState from XINPUT1_3.dll (used directly by Sqex03Game.exe)
    HMODULE xinput_mod = GetModuleHandleW(L"XINPUT1_3.dll");
    if (!xinput_mod) xinput_mod = LoadLibraryW(L"XINPUT1_3.dll");
    if (xinput_mod) {
        g_xinput_target = reinterpret_cast<void*>(GetProcAddress(xinput_mod, "XInputGetState"));
        if (g_xinput_target &&
            MH_CreateHook(g_xinput_target, reinterpret_cast<void*>(&hook_xinput_get_state),
                          reinterpret_cast<void**>(&g_orig_xinput_get_state)) == MH_OK &&
            MH_EnableHook(g_xinput_target) == MH_OK) {
            log_printf("[input] Hooked XINPUT1_3!XInputGetState");
        }
    }

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        g_get_async_key_state_target = reinterpret_cast<void*>(GetProcAddress(user32, "GetAsyncKeyState"));
        if (g_get_async_key_state_target &&
            MH_CreateHook(g_get_async_key_state_target, reinterpret_cast<void*>(&hook_get_async_key_state),
                          reinterpret_cast<void**>(&g_orig_get_async_key_state)) == MH_OK &&
            MH_EnableHook(g_get_async_key_state_target) == MH_OK) {
            log_printf("[input] Hooked user32!GetAsyncKeyState");
        }

        g_get_key_state_target = reinterpret_cast<void*>(GetProcAddress(user32, "GetKeyState"));
        if (g_get_key_state_target &&
            MH_CreateHook(g_get_key_state_target, reinterpret_cast<void*>(&hook_get_key_state),
                          reinterpret_cast<void**>(&g_orig_get_key_state)) == MH_OK &&
            MH_EnableHook(g_get_key_state_target) == MH_OK) {
            log_printf("[input] Hooked user32!GetKeyState");
        }

        g_set_cursor_pos_target = reinterpret_cast<void*>(GetProcAddress(user32, "SetCursorPos"));
        if (g_set_cursor_pos_target &&
            MH_CreateHook(g_set_cursor_pos_target, reinterpret_cast<void*>(&hook_set_cursor_pos),
                          reinterpret_cast<void**>(&g_orig_set_cursor_pos)) == MH_OK &&
            MH_EnableHook(g_set_cursor_pos_target) == MH_OK) {
            log_printf("[input] Hooked user32!SetCursorPos");
        }
    }

    input_poll_window();
    return true;
}

void input_shutdown()
{
    g_blocking.store(false);
    release_cursor_capture();
    {
        std::lock_guard<std::mutex> lk(g_wnd_mu);
        HWND hwnd = g_game_hwnd.exchange(nullptr, std::memory_order_acq_rel);
        if (hwnd && g_orig_wndproc && IsWindow(hwnd)) {
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_orig_wndproc));
        }
        g_orig_wndproc = nullptr;
    }

    if (g_xinput_target) MH_DisableHook(g_xinput_target);
    if (g_get_async_key_state_target) MH_DisableHook(g_get_async_key_state_target);
    if (g_get_key_state_target) MH_DisableHook(g_get_key_state_target);
    if (g_set_cursor_pos_target) MH_DisableHook(g_set_cursor_pos_target);
}

void input_poll_window()
{
    HWND cur = g_game_hwnd.load(std::memory_order_acquire);
    if (cur && IsWindow(cur)) return;

    std::lock_guard<std::mutex> lk(g_wnd_mu);
    cur = g_game_hwnd.load(std::memory_order_relaxed);
    if (cur && IsWindow(cur)) return;

    FindWinCtx ctx{ GetCurrentProcessId(), nullptr };
    EnumWindows(enum_windows_cb, reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.best) return;

    g_orig_wndproc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(ctx.best, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&hook_wndproc)));
    g_game_hwnd.store(ctx.best, std::memory_order_release);
    log_printf("[input] Subclassed game HWND=%p", ctx.best);

    if (register_raw_mouse()) {
        log_printf("[input] Registered RawInput mouse on game HWND");
    }
}

bool input_is_focused()
{
    if (!g_game_hwnd.load(std::memory_order_acquire)) return true;
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    return fg_pid == GetCurrentProcessId();
}

bool input_key_down(int vk)
{
    if (vk <= 0) return false;
    const SHORT st = g_orig_get_async_key_state ? g_orig_get_async_key_state(vk) : GetAsyncKeyState(vk);
    return (st & 0x8000) != 0;
}

void input_take_mouse_delta(int* out_dx, int* out_dy)
{
    int dx = g_mouse_dx.exchange(0, std::memory_order_relaxed);
    int dy = g_mouse_dy.exchange(0, std::memory_order_relaxed);

    // Fallback to GetCursorPos center-warp if RawInput isn't delivering WM_INPUT
    if (!g_raw_mouse_seen.load(std::memory_order_relaxed) &&
        g_blocking.load(std::memory_order_relaxed) && !overlay_wants_input() && input_is_focused()) {
        POINT center{};
        if (get_window_center(&center)) {
            POINT cur{};
            if (GetCursorPos(&cur)) {
                if (g_cursor_centered) {
                    dx += cur.x - g_cursor_center.x;
                    dy += cur.y - g_cursor_center.y;
                }
                g_cursor_center = center;
                g_cursor_centered = true;
                if (cur.x != center.x || cur.y != center.y) {
                    if (g_orig_set_cursor_pos) g_orig_set_cursor_pos(center.x, center.y);
                    else SetCursorPos(center.x, center.y);
                }
            }
        }
    }

    if (out_dx) *out_dx = dx;
    if (out_dy) *out_dy = dy;
}

int input_take_wheel_delta()
{
    return g_wheel_delta.exchange(0, std::memory_order_relaxed);
}

void input_set_cursor_pos(int x, int y)
{
    if (g_orig_set_cursor_pos) g_orig_set_cursor_pos(x, y);
    else SetCursorPos(x, y);
}

PadSnapshot input_get_pad()
{
    // If the game hasn't polled XInput recently (e.g. menu), poll directly as fallback
    if (g_orig_xinput_get_state) {
        XINPUT_STATE st{};
        if (g_orig_xinput_get_state(0, &st) == ERROR_SUCCESS) {
            PadSnapshot snap{};
            snap.buttons = st.Gamepad.wButtons;
            snap.lx = norm_stick(st.Gamepad.sThumbLX);
            snap.ly = norm_stick(st.Gamepad.sThumbLY);
            snap.rx = norm_stick(st.Gamepad.sThumbRX);
            snap.ry = -norm_stick(st.Gamepad.sThumbRY);
            snap.lt = (float)st.Gamepad.bLeftTrigger / 255.0f;
            snap.rt = (float)st.Gamepad.bRightTrigger / 255.0f;
            std::lock_guard<std::mutex> lk(g_pad_mu);
            g_pad = snap;
            return snap;
        }
    }
    std::lock_guard<std::mutex> lk(g_pad_mu);
    return g_pad;
}

void input_set_blocking(bool block)
{
    const bool prev = g_blocking.exchange(block, std::memory_order_relaxed);
    if (block && !prev) {
        // Re-assert RawInput in case DirectInput8 overwrote it during startup
        g_raw_mouse_seen.store(false, std::memory_order_relaxed);
        register_raw_mouse();

        // Drain stale deltas and clip/center cursor if the game window is focused and overlay is closed
        if (input_is_focused() && !overlay_wants_input()) {
            apply_cursor_capture();
        } else {
            drain_mouse_deltas();
        }
    } else if (!block && prev) {
        release_cursor_capture();
    }
}

void input_on_overlay_visibility_changed(bool visible)
{
    if (visible) {
        release_cursor_capture();
    } else if (g_blocking.load(std::memory_order_relaxed) && input_is_focused()) {
        register_raw_mouse();
        apply_cursor_capture();
    }
}

void input_set_thread_bypass(bool bypass)
{
    tl_bypass = bypass;
}

}  // namespace dod3
