#include "freecam.h"
#include "input.h"
#include "log.h"
#include "overlay.h"
#include <windows.h>
#include <xinput.h>
#include <math.h>
#include <stdint.h>
#include <atomic>
#include <mutex>

namespace dod3 {

namespace {

constexpr float kRadian = 3.14159265358979f / 180.0f;
constexpr float kUnitsPerDegree = 65536.0f / 360.0f;
constexpr float kDegreesPerCount = 0.08f;
constexpr float kPadLookRate = 220.0f;
constexpr float kPadRollRate = 90.0f;
constexpr float kSpeedMin = 5.0f;
constexpr float kSpeedMax = 40000.0f;
constexpr float kFovMin = 20.0f;
constexpr float kFovMax = 140.0f;
constexpr float kPitchLimit = 89.0f;
constexpr float kPadDeadZone = 0.14f;

FreeCamConfig g_cfg{};
std::mutex g_state_mu;

std::atomic<bool> g_active{ false };
std::atomic<bool> g_hud_hidden{ false };

bool g_wanted = false;
bool g_frozen = false;
int g_req_active = -1;  // -1 = none, 0 = off, 1 = on
int g_req_freeze = -1;  // -1 = none, 0 = off, 1 = on
bool g_req_reset = false;
bool g_focused_now = true;
bool g_held[kBinds] = {};
bool g_rmb_dragging = false;
POINT g_rmb_anchor{};

float g_speed = 600.0f;
float g_loc[3] = {};
float g_loc_captured[3] = {};
float g_pitch = 0.0f, g_yaw = 0.0f, g_roll = 0.0f;
float g_pitch_captured = 0.0f, g_yaw_captured = 0.0f;
float g_target_pitch = 0.0f, g_target_yaw = 0.0f;
float g_fov = 65.0f, g_fov_captured = 65.0f;
float g_vel[3] = {};

void* g_pawn = nullptr;
uint64_t g_tick_us = 0;
uint64_t g_next_log_us = 0;

uint64_t now_us()
{
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return (uint64_t)((t.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart);
}

float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

float wrap_degrees(float d)
{
    while (d > 180.0f) d -= 360.0f;
    while (d < -180.0f) d += 360.0f;
    return d;
}

int32_t angle_to_units(float degrees) { return (int32_t)lrintf(wrap_degrees(degrees) * kUnitsPerDegree); }

void basis(float pitch, float yaw, float roll, float f[3], float r[3], float u[3])
{
    const float sp = sinf(pitch * kRadian), cp = cosf(pitch * kRadian);
    const float sy = sinf(yaw * kRadian), cy = cosf(yaw * kRadian);
    const float sr = sinf(roll * kRadian), cr = cosf(roll * kRadian);
    f[0] = cp * cy;
    f[1] = cp * sy;
    f[2] = sp;
    r[0] = sr * sp * cy - cr * sy;
    r[1] = sr * sp * sy + cr * cy;
    r[2] = -sr * cp;
    u[0] = -(cr * sp * cy + sr * sy);
    u[1] = cy * sr - cr * sp * sy;
    u[2] = cr * cp;
}

bool any_held(int b)
{
    if (!g_focused_now) return false;
    for (int i = 0; i < g_cfg.nkeys[b]; i++) {
        if (input_key_down(g_cfg.keys[b][i])) return true;
    }
    return false;
}

bool edge(int b)
{
    const bool now = any_held(b);
    const bool was = g_held[b];
    g_held[b] = now;
    return now && !was;
}

bool capture_pov(const FreeCamPov* in)
{
    for (int i = 0; i < 3; i++) {
        if (!isfinite(in->location[i]) || fabsf(in->location[i]) > 1e7f) return false;
    }
    for (int i = 0; i < 3; i++) {
        g_loc[i] = in->location[i];
        g_loc_captured[i] = in->location[i];
        g_vel[i] = 0.0f;
    }
    g_pitch = clampf((float)in->rotation[0] / kUnitsPerDegree, -kPitchLimit, kPitchLimit);
    g_yaw = wrap_degrees((float)in->rotation[1] / kUnitsPerDegree);
    g_roll = wrap_degrees((float)in->rotation[2] / kUnitsPerDegree);
    g_pitch_captured = g_pitch;
    g_yaw_captured = g_yaw;
    g_target_pitch = g_pitch;
    g_target_yaw = g_yaw;
    g_fov = (in->fov > 1.0f && in->fov < 170.0f) ? in->fov : 65.0f;
    g_fov_captured = g_fov;

    int dx = 0, dy = 0;
    input_take_mouse_delta(&dx, &dy);
    input_take_wheel_delta();
    return true;
}

void reset_camera_pose()
{
    for (int i = 0; i < 3; i++) {
        g_loc[i] = g_loc_captured[i];
        g_vel[i] = 0.0f;
    }
    g_pitch = g_target_pitch = g_pitch_captured;
    g_yaw = g_target_yaw = g_yaw_captured;
    g_roll = 0.0f;
    g_fov = g_fov_captured;
}

void set_active(bool on)
{
    if (on == g_active.load(std::memory_order_relaxed)) return;
    if (on) {
        g_active.store(true, std::memory_order_relaxed);
        input_set_blocking(true);
        if (g_cfg.start_frozen && !g_frozen) {
            if (ue3_set_world_frozen(true, g_pawn)) {
                g_frozen = true;
            }
        }
        if (g_cfg.start_hide_hud) {
            g_hud_hidden.store(true, std::memory_order_relaxed);
        }
        log_printf("[freecam] ON: (%.1f, %.1f, %.1f) pitch=%+.1f yaw=%+.1f roll=%+.1f fov=%.1f speed=%.0f freeze=%d hud=%d",
                   (double)g_loc[0], (double)g_loc[1], (double)g_loc[2], (double)g_pitch, (double)g_yaw,
                   (double)g_roll, (double)g_fov, (double)g_speed, g_frozen ? 1 : 0,
                   g_hud_hidden.load(std::memory_order_relaxed) ? 0 : 1);
    } else {
        ue3_postprocess_on_photomode_exit();
        ue3_face_on_photomode_exit();
        if (g_frozen) {
            ue3_set_world_frozen(false, g_pawn);
            g_frozen = false;
        }
        g_hud_hidden.store(false, std::memory_order_relaxed);
        g_active.store(false, std::memory_order_relaxed);
        g_wanted = false;
        input_set_blocking(false);
        log_printf("[freecam] OFF");
    }
}

void tick()
{
    input_poll_window();

    const uint64_t now = now_us();
    if (g_tick_us && now - g_tick_us < 1000) return;
    float dt = g_tick_us ? (float)(now - g_tick_us) / 1e6f : 0.0f;
    g_tick_us = now;
    if (dt > 0.1f) dt = 0.1f;

    const bool focused = input_is_focused();
    const bool kb_ok = focused && !overlay_wants_text_input();
    g_focused_now = kb_ok;

    const PadSnapshot pad = focused ? input_get_pad() : PadSnapshot{};

    // Apply any pending UI requests safely on the game thread
    if (g_req_active >= 0) {
        const bool want = (g_req_active != 0);
        g_req_active = -1;
        if (want) {
            if (!g_active.load(std::memory_order_relaxed)) {
                g_wanted = true;
            }
        } else {
            if (g_active.load(std::memory_order_relaxed)) {
                set_active(false);
            } else {
                g_wanted = false;
            }
        }
    }

    if (g_req_freeze >= 0) {
        const bool want = (g_req_freeze != 0);
        g_req_freeze = -1;
        if (want != g_frozen && ue3_set_world_frozen(want, g_pawn)) {
            g_frozen = want;
        }
    }

    if (g_req_reset) {
        g_req_reset = false;
        if (g_active.load(std::memory_order_relaxed)) {
            reset_camera_pose();
        }
    }

    if (kb_ok && edge(kHud)) {
        const bool next = !g_hud_hidden.load(std::memory_order_relaxed);
        g_hud_hidden.store(next, std::memory_order_relaxed);
        log_printf("[freecam] HUD %s", next ? "hidden" : "shown");
    }

    if (kb_ok && edge(kFreeze)) {
        const bool want_freeze = !g_frozen;
        if (ue3_set_world_frozen(want_freeze, g_pawn)) {
            g_frozen = want_freeze;
        }
    }

    if (!g_active.load(std::memory_order_relaxed)) {
        g_rmb_dragging = false;
        if (g_frozen) {
            ue3_hold_world_frozen(g_pawn);
        }
        return;
    }

    const bool ui_open = overlay_is_visible();
    const bool ui_mouse = overlay_wants_mouse();

    // Look (Mouse + Right Stick)
    // When the Photo Mode panel is open, hold Right Mouse Button outside the panel to mouse-look.
    int mdx = 0, mdy = 0;
    input_take_mouse_delta(&mdx, &mdy);
    bool apply_mouse_look = false;
    if (!ui_open) {
        g_rmb_dragging = false;
        apply_mouse_look = focused && g_cfg.mouse_look;
    } else {
        const bool rmb_down = focused && g_cfg.mouse_look && input_key_down(VK_RBUTTON);
        if (!g_rmb_dragging) {
            if (rmb_down && !ui_mouse && GetCursorPos(&g_rmb_anchor)) {
                g_rmb_dragging = true;
            }
            mdx = 0;
            mdy = 0;
        } else if (!rmb_down) {
            g_rmb_dragging = false;
            mdx = 0;
            mdy = 0;
        } else {
            POINT cur{};
            if (GetCursorPos(&cur)) {
                const int cdx = cur.x - g_rmb_anchor.x;
                const int cdy = cur.y - g_rmb_anchor.y;
                if (cur.x != g_rmb_anchor.x || cur.y != g_rmb_anchor.y) {
                    input_set_cursor_pos(g_rmb_anchor.x, g_rmb_anchor.y);
                }
                if (mdx == 0 && mdy == 0) {
                    mdx = cdx;
                    mdy = cdy;
                }
            }
            apply_mouse_look = true;
        }
    }
    if (apply_mouse_look) {
        g_target_yaw = wrap_degrees(g_target_yaw + (float)mdx * g_cfg.sens * kDegreesPerCount);
        g_target_pitch = clampf(g_target_pitch - (float)mdy * g_cfg.sens * kDegreesPerCount, -kPitchLimit, kPitchLimit);
    }

    if (focused) {
        const float ax = fabsf(pad.rx) > kPadDeadZone ? pad.rx : 0.0f;
        const float ay = fabsf(pad.ry) > kPadDeadZone ? pad.ry : 0.0f;
        g_target_yaw = wrap_degrees(g_target_yaw + ax * kPadLookRate * dt * g_cfg.sens);
        g_target_pitch = clampf(g_target_pitch - ay * kPadLookRate * dt * g_cfg.sens, -kPitchLimit, kPitchLimit);
    }

    // Exponential look smoothing
    const float tau = g_cfg.smooth * 0.12f;
    const float k_look = tau > 0.0001f ? 1.0f - expf(-dt / tau) : 1.0f;
    g_yaw = wrap_degrees(g_yaw + wrap_degrees(g_target_yaw - g_yaw) * k_look);
    g_pitch = clampf(g_pitch + (g_target_pitch - g_pitch) * k_look, -kPitchLimit, kPitchLimit);

    // Roll (Z/X or D-Pad Left/Right when LB not held)
    const float roll_kb = (float)(any_held(kRollRight) - any_held(kRollLeft));
    float roll_pad = 0.0f;
    if (!(pad.buttons & XINPUT_GAMEPAD_LEFT_SHOULDER)) {
        roll_pad = (float)(((pad.buttons & XINPUT_GAMEPAD_DPAD_RIGHT) ? 1 : 0) -
                           ((pad.buttons & XINPUT_GAMEPAD_DPAD_LEFT) ? 1 : 0));
    }
    g_roll = wrap_degrees(g_roll + (roll_kb + roll_pad) * kPadRollRate * dt);

    // FOV (- / = or D-Pad Up/Down)
    if (edge(kFovIn)) g_fov = clampf(g_fov - g_cfg.fov_step, kFovMin, kFovMax);
    if (edge(kFovOut)) g_fov = clampf(g_fov + g_cfg.fov_step, kFovMin, kFovMax);
    const float fov_pad = (float)(((pad.buttons & XINPUT_GAMEPAD_DPAD_UP) ? 1 : 0) -
                                  ((pad.buttons & XINPUT_GAMEPAD_DPAD_DOWN) ? 1 : 0));
    if (fov_pad != 0.0f) g_fov = clampf(g_fov + fov_pad * 30.0f * dt, kFovMin, kFovMax);

    // Reset (R)
    if (edge(kReset)) reset_camera_pose();

    // Mouse Wheel speed adjustment (skip while hovering an ImGui window so scrolling works)
    const int wheel = input_take_wheel_delta();
    if (focused && (!ui_open || !ui_mouse) && wheel != 0) {
        g_speed = clampf(g_speed * powf(1.15f, (float)wheel), kSpeedMin, kSpeedMax);
    }

    // 6-DoF Movement
    float f[3], r[3], u[3];
    basis(g_pitch, g_yaw, g_roll, f, r, u);

    float fwd = (float)(any_held(kForward) - any_held(kBack));
    float side = (float)(any_held(kRight) - any_held(kLeft));
    float vert = (float)(any_held(kUp) - any_held(kDown));

    if (focused) {
        if (fabsf(pad.ly) > kPadDeadZone) fwd += pad.ly;
        if (fabsf(pad.lx) > kPadDeadZone) side += pad.lx;
        if (pad.rt > 0.05f) vert += pad.rt;
        if (pad.lt > 0.05f) vert -= pad.lt;
    }

    const float up[3] = { g_cfg.world_up ? 0.0f : u[0], g_cfg.world_up ? 0.0f : u[1], g_cfg.world_up ? 1.0f : u[2] };
    float move[3] = {
        f[0] * fwd + r[0] * side + up[0] * vert,
        f[1] * fwd + r[1] * side + up[1] * vert,
        f[2] * fwd + r[2] * side + up[2] * vert,
    };
    const float len = sqrtf(move[0] * move[0] + move[1] * move[1] + move[2] * move[2]);

    float speed = g_speed;
    if (any_held(kFast)) speed *= 4.0f;
    if (any_held(kSlow)) speed *= 0.2f;
    if (pad.buttons & XINPUT_GAMEPAD_RIGHT_SHOULDER) speed *= 2.0f;
    if (pad.buttons & XINPUT_GAMEPAD_LEFT_SHOULDER) speed *= 0.5f;

    const float scale = len > 1.0f ? speed / len : speed;
    const float k_accel = clampf(g_cfg.accel * dt, 0.0f, 1.0f);
    for (int i = 0; i < 3; i++) {
        const float want = (len < 0.001f) ? 0.0f : move[i] * scale;
        g_vel[i] += (want - g_vel[i]) * k_accel;
        g_loc[i] += g_vel[i] * dt;
    }

    if (g_frozen) {
        ue3_hold_world_frozen(g_pawn);
    }

    if (g_cfg.log_view && now >= g_next_log_us) {
        g_next_log_us = now + 500000;
        log_printf("[freecam] pos=(%.1f, %.1f, %.1f) rot=(%+.1f, %+.1f, %+.1f) fov=%.1f speed=%.0f freeze=%d hud=%d",
                   (double)g_loc[0], (double)g_loc[1], (double)g_loc[2], (double)g_pitch, (double)g_yaw,
                   (double)g_roll, (double)g_fov, (double)g_speed, g_frozen ? 1 : 0,
                   g_hud_hidden.load(std::memory_order_relaxed) ? 0 : 1);
    }
}

}  // namespace

void freecam_init(const FreeCamConfig& cfg)
{
    std::lock_guard<std::mutex> lk(g_state_mu);
    g_cfg = cfg;
    g_speed = cfg.speed;
    log_printf("[freecam] Ready: %s=Toggle, %s=HUD, %s=Freeze, %s=Reset (enabled=%d, cutscenes=%d)",
               cfg.bind_raw[kToggle].c_str(), cfg.bind_raw[kHud].c_str(), cfg.bind_raw[kFreeze].c_str(),
               cfg.bind_raw[kReset].c_str(), cfg.enabled ? 1 : 0, cfg.cutscenes ? 1 : 0);
}

void freecam_shutdown()
{
    std::lock_guard<std::mutex> lk(g_state_mu);
    set_active(false);
}

bool freecam_on_pov(bool is_gameplay, void* pawn, FreeCamPov* pov)
{
    std::lock_guard<std::mutex> lk(g_state_mu);
    if (!g_cfg.enabled || !pov) return false;
    g_pawn = pawn;
    tick();

    if (g_wanted && !g_active.load(std::memory_order_relaxed)) {
        if (!is_gameplay && !g_cfg.cutscenes) return false;
        if (capture_pov(pov)) {
            g_wanted = false;
            set_active(true);
        } else {
            g_wanted = false;
            log_printf("[freecam] Rejected invalid POV (%.1f, %.1f, %.1f, fov=%.1f)", (double)pov->location[0],
                       (double)pov->location[1], (double)pov->location[2], (double)pov->fov);
            return false;
        }
    }

    const bool active_now = g_active.load(std::memory_order_relaxed);
    ue3_face_tick(g_pawn, active_now ? g_loc : pov->location, active_now, g_frozen);

    if (!active_now) return false;

    pov->location[0] = g_loc[0];
    pov->location[1] = g_loc[1];
    pov->location[2] = g_loc[2];
    pov->rotation[0] = angle_to_units(g_pitch);
    pov->rotation[1] = angle_to_units(g_yaw);
    pov->rotation[2] = angle_to_units(g_roll);
    pov->fov = g_fov;
    return true;
}

bool freecam_is_hud_hidden()
{
    return g_cfg.enabled && g_hud_hidden.load(std::memory_order_relaxed);
}

FreeCamUiState freecam_get_ui_state()
{
    std::lock_guard<std::mutex> lk(g_state_mu);
    FreeCamUiState s{};
    s.active = g_active.load(std::memory_order_relaxed);
    s.frozen = g_frozen;
    s.hud_hidden = g_hud_hidden.load(std::memory_order_relaxed);
    for (int i = 0; i < 3; i++) s.loc[i] = g_loc[i];
    s.pitch = g_pitch;
    s.yaw = g_yaw;
    s.roll = g_roll;
    s.fov = g_fov;
    s.speed = g_speed;
    s.sens = g_cfg.sens;
    s.smooth = g_cfg.smooth;
    s.accel = g_cfg.accel;
    s.fov_step = g_cfg.fov_step;
    for (int i = 0; i < kBinds; i++) s.bind_raw[i] = g_cfg.bind_raw[i];
    return s;
}

void freecam_ui_set_active(bool on)
{
    std::lock_guard<std::mutex> lk(g_state_mu);
    g_req_active = on ? 1 : 0;
}

void freecam_ui_set_frozen(bool on)
{
    std::lock_guard<std::mutex> lk(g_state_mu);
    g_req_freeze = on ? 1 : 0;
}

void freecam_ui_set_hud_hidden(bool hidden)
{
    g_hud_hidden.store(hidden, std::memory_order_relaxed);
    log_printf("[freecam] HUD %s", hidden ? "hidden" : "shown");
}

void freecam_ui_reset_pose()
{
    std::lock_guard<std::mutex> lk(g_state_mu);
    g_req_reset = true;
}

void freecam_ui_set_pose(const float loc[3], float pitch, float yaw, float roll)
{
    std::lock_guard<std::mutex> lk(g_state_mu);
    if (loc) {
        for (int i = 0; i < 3; i++) {
            g_loc[i] = loc[i];
            g_vel[i] = 0.0f;
        }
    }
    g_pitch = g_target_pitch = clampf(pitch, -kPitchLimit, kPitchLimit);
    g_yaw = g_target_yaw = wrap_degrees(yaw);
    g_roll = wrap_degrees(roll);
}

void freecam_ui_set_fov(float fov)
{
    std::lock_guard<std::mutex> lk(g_state_mu);
    g_fov = clampf(fov, kFovMin, kFovMax);
}

void freecam_ui_set_speed(float speed)
{
    std::lock_guard<std::mutex> lk(g_state_mu);
    g_speed = clampf(speed, kSpeedMin, kSpeedMax);
}

void freecam_ui_set_tuning(float sens, float smooth, float accel, float fov_step)
{
    std::lock_guard<std::mutex> lk(g_state_mu);
    g_cfg.sens = clampf(sens, 0.05f, 10.0f);
    g_cfg.smooth = clampf(smooth, 0.0f, 1.0f);
    g_cfg.accel = clampf(accel, 0.5f, 60.0f);
    g_cfg.fov_step = clampf(fov_step, 0.5f, 20.0f);
}

}  // namespace dod3
