#include "photomode_ui.h"
#include "freecam.h"
#include "input.h"
#include "log.h"
#include "overlay.h"
#include "ue3/face.h"
#include <windows.h>
#include <xinput.h>
#include <imgui.h>
#include <atomic>

namespace dod3 {

namespace {

std::atomic<bool> g_photomode_active{ false };
bool g_toggle_held = false;
bool g_panel_held = false;
bool g_pad_combo_held = false;

void set_photomode_active(bool on)
{
    const bool prev = g_photomode_active.exchange(on, std::memory_order_acq_rel);
    if (prev == on) return;

    if (on) {
        freecam_ui_set_active(true);
        overlay_set_visible(true);
        log_printf("[photomode] ON");
    } else {
        overlay_set_visible(false);
        freecam_ui_set_active(false);
        log_printf("[photomode] OFF");
    }
}

void draw_controls_tab(const FreeCamUiState& st)
{
    // Camera pose & lens
    ImGui::TextUnformatted("Camera");
    {
        float fov = st.fov;
        if (ImGui::SliderFloat("FOV", &fov, 20.0f, 140.0f, "%.1f deg")) {
            freecam_ui_set_fov(fov);
        }

        bool pose_changed = false;
        float loc[3] = { st.loc[0], st.loc[1], st.loc[2] };
        float pitch = st.pitch;
        float yaw = st.yaw;
        float roll = st.roll;

        if (ImGui::SliderFloat("Roll", &roll, -180.0f, 180.0f, "%.1f deg")) pose_changed = true;
        ImGui::SameLine();
        if (ImGui::SmallButton("0##roll")) {
            roll = 0.0f;
            pose_changed = true;
        }

        if (ImGui::SliderFloat("Pitch", &pitch, -89.0f, 89.0f, "%.1f deg")) pose_changed = true;
        if (ImGui::SliderFloat("Yaw", &yaw, -180.0f, 180.0f, "%.1f deg")) pose_changed = true;
        if (ImGui::DragFloat3("Position", loc, 5.0f, -1e6f, 1e6f, "%.1f")) pose_changed = true;

        if (pose_changed) {
            freecam_ui_set_pose(loc, pitch, yaw, roll);
        }

        if (ImGui::Button("Reset Camera Pose")) {
            freecam_ui_reset_pose();
        }
    }

    ImGui::Separator();

    // Movement & tuning
    ImGui::TextUnformatted("Movement & Tuning");
    float speed = st.speed;
    if (ImGui::SliderFloat("Move Speed", &speed, 5.0f, 40000.0f, "%.0f", ImGuiSliderFlags_Logarithmic)) {
        freecam_ui_set_speed(speed);
    }

    bool tuning_changed = false;
    float sens = st.sens;
    float smooth = st.smooth;
    float accel = st.accel;
    float fov_step = st.fov_step;

    if (ImGui::SliderFloat("Look Sensitivity", &sens, 0.1f, 5.0f, "%.2f")) tuning_changed = true;
    if (ImGui::SliderFloat("Look Smoothing", &smooth, 0.0f, 1.0f, "%.2f")) tuning_changed = true;
    if (ImGui::SliderFloat("Acceleration", &accel, 1.0f, 40.0f, "%.1f")) tuning_changed = true;
    if (ImGui::SliderFloat("FOV Step", &fov_step, 0.5f, 15.0f, "%.1f deg")) tuning_changed = true;

    if (tuning_changed) {
        freecam_ui_set_tuning(sens, smooth, accel, fov_step);
    }

    ImGui::Separator();

    // Active keybinds reference
    if (ImGui::CollapsingHeader("Keybinds")) {
        if (ImGui::BeginTable("KeybindsTable", 2, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
            auto row = [](const char* action, const char* bind) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(action);
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", bind && bind[0] ? bind : "-");
            };

            row("Toggle Photo Mode", "6 / Back + Start");
            row("Toggle Panel / Fly", "5");
            row("Freeze World", st.bind_raw[kFreeze].c_str());
            row("Toggle HUD", st.bind_raw[kHud].c_str());
            row("Reset Pose", st.bind_raw[kReset].c_str());
            row("Look (menu open)", "Hold RMB + Drag");
            row("Move", "WASD / Left Stick");
            row("Up / Down", "E / Q  or  RT / LT");
            row("Roll Left / Right", "Z / X  or  D-Pad L / R");
            row("FOV In / Out", "- / =  or  D-Pad U / D");
            row("Fast / Slow", "LShift / LCtrl  or  RB / LB");
            row("Speed Adjust", "Mouse Wheel");

            ImGui::EndTable();
        }
    }
}

void draw_face_tab()
{
    const FaceUiStatus st = face_get_status();

    if (st.unsupported_pawn) {
        ImGui::TextDisabled("Character: %s (%s)", st.char_name[0] ? st.char_name : "Unknown",
                            st.skel_name[0] ? st.skel_name : "-");
        ImGui::Spacing();
        ImGui::TextWrapped("Face expressions are only supported for playable humanoid characters.");
        return;
    }

    if (!st.rig_ready) {
        ImGui::TextDisabled("Waiting for playable character rig...");
        return;
    }

    // Character & FaceFX status header
    ImGui::Text("%s", st.char_name[0] ? st.char_name : "Playable Character");
    ImGui::SameLine();
    ImGui::TextDisabled("(%s | %s)", st.skel_name[0] ? st.skel_name : "?",
                        st.two_eyes ? "2 Eyes" : "1 Eye / Flower");
    ImGui::TextDisabled("Poses: %d cutscene + %d native | Wink morphs: %d",
                        st.demo_poses_loaded, st.native_poses_loaded, st.wink_morphs_found);
    if (st.source_label[0]) {
        ImGui::TextDisabled("Source: %s", st.source_label);
    }

    ImGui::Separator();

    FaceParams p = face_get_params();
    bool changed = false;

    // 1. Full-Face Expression Preset
    ImGui::TextUnformatted("Expression");
    if (ImGui::BeginCombo("Preset", face_expression_name(p.expression))) {
        for (int i = 0; i < static_cast<int>(FaceExpression::Count); i++) {
            const auto e = static_cast<FaceExpression>(i);
            const bool selected = (p.expression == e);
            if (ImGui::Selectable(face_expression_name(e), selected)) {
                p.expression = e;
                changed = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    const bool has_weighted_expr = (p.expression != FaceExpression::None && p.expression != FaceExpression::NeutralOpen);
    ImGui::BeginDisabled(!has_weighted_expr);
    if (ImGui::SliderFloat("Intensity", &p.expression_intensity, 0.0f, 1.5f, "%.2f")) changed = true;
    ImGui::EndDisabled();

    if (ImGui::Button("Reset Overrides")) {
        face_reset_overrides();
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset All")) {
        face_reset_all();
        return;
    }

    ImGui::Separator();

    // 2. Mix & Match (FaceFX Eye_* and Mouth_* Presets)
    ImGui::TextUnformatted("Mix & Match");
    if (ImGui::BeginCombo("Eyes", face_eye_preset_name(p.eye_preset))) {
        for (int i = 0; i < static_cast<int>(FaceEyePreset::Count); i++) {
            const auto e = static_cast<FaceEyePreset>(i);
            const bool selected = (p.eye_preset == e);
            if (ImGui::Selectable(face_eye_preset_name(e), selected)) {
                p.eye_preset = e;
                changed = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::BeginDisabled(p.eye_preset == FaceEyePreset::None);
    if (ImGui::SliderFloat("Eyes Intensity", &p.eye_intensity, 0.0f, 1.5f, "%.2f")) changed = true;
    ImGui::EndDisabled();

    if (ImGui::BeginCombo("Mouth", face_mouth_preset_name(p.mouth_preset))) {
        for (int i = 0; i < static_cast<int>(FaceMouthPreset::Count); i++) {
            const auto m = static_cast<FaceMouthPreset>(i);
            const bool selected = (p.mouth_preset == m);
            if (ImGui::Selectable(face_mouth_preset_name(m), selected)) {
                p.mouth_preset = m;
                changed = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::BeginDisabled(p.mouth_preset == FaceMouthPreset::None);
    if (ImGui::SliderFloat("Mouth Intensity", &p.mouth_intensity, 0.0f, 1.5f, "%.2f")) changed = true;
    ImGui::EndDisabled();

    ImGui::Separator();

    // 3. Blink & Wink
    ImGui::TextUnformatted("Blink & Wink");
    ImGui::BeginDisabled(!st.has_morphs);
    if (ImGui::SliderFloat("Eyes Close", &p.eyes_close, 0.0f, 1.0f, "%.2f")) changed = true;
    ImGui::EndDisabled();

    if (ImGui::SliderFloat("Blink Left", &p.blink_left, 0.0f, 1.0f, "%.2f")) changed = true;
    if (st.two_eyes) {
        if (ImGui::SliderFloat("Blink Right", &p.blink_right, 0.0f, 1.0f, "%.2f")) changed = true;
    }

    ImGui::Separator();

    // 4. Eye Gaze
    ImGui::TextUnformatted("Eye Gaze");
    ImGui::BeginDisabled(!st.has_eyes);
    if (ImGui::Checkbox("Eyes Look at Camera", &p.look_at_camera)) changed = true;
    const char* gx_lbl = p.look_at_camera ? "Gaze Offset X" : "Gaze X";
    const char* gy_lbl = p.look_at_camera ? "Gaze Offset Y" : "Gaze Y";
    if (ImGui::SliderFloat(gx_lbl, &p.gaze_x, -1.0f, 1.0f, "%.2f")) changed = true;
    if (ImGui::SliderFloat(gy_lbl, &p.gaze_y, -1.0f, 1.0f, "%.2f")) changed = true;
    ImGui::EndDisabled();

    if (changed) {
        face_set_params(p);
    }
}

}  // namespace

void photomode_ui_poll()
{
    if (!input_is_focused()) {
        g_toggle_held = false;
        g_panel_held = false;
        g_pad_combo_held = false;
        return;
    }

    const PadSnapshot pad = input_get_pad();
    constexpr uint16_t kPhotoModePadMask = XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_START;
    const bool pad_combo = (pad.buttons & kPhotoModePadMask) == kPhotoModePadMask;
    const bool pad_edge = pad_combo && !g_pad_combo_held;
    g_pad_combo_held = pad_combo;

    const bool kb_ok = !overlay_wants_text_input();
    const bool toggle_down = kb_ok && input_key_down('6');
    const bool toggle_edge = toggle_down && !g_toggle_held;
    g_toggle_held = toggle_down;

    if (toggle_edge || pad_edge) {
        set_photomode_active(!g_photomode_active.load(std::memory_order_acquire));
    }

    const bool panel_down = kb_ok && input_key_down('5');
    if (panel_down && !g_panel_held && g_photomode_active.load(std::memory_order_acquire)) {
        overlay_set_visible(!overlay_is_visible());
    }
    g_panel_held = panel_down;
}

void photomode_ui_draw()
{
    ImGui::SetNextWindowPos(ImVec2(24.0f, 24.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(390.0f, 0.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(360.0f, 120.0f), ImVec2(640.0f, 820.0f));

    bool open = true;
    if (ImGui::Begin("Photo Mode", &open)) {
        const FreeCamUiState st = freecam_get_ui_state();

        // Main panel quick toggles (always visible across all tabs)
        bool frozen = st.frozen;
        if (ImGui::Checkbox("Freeze World", &frozen)) {
            freecam_ui_set_frozen(frozen);
        }
        ImGui::SameLine();
        bool hud_hidden = st.hud_hidden;
        if (ImGui::Checkbox("Hide HUD", &hud_hidden)) {
            freecam_ui_set_hud_hidden(hud_hidden);
        }

        ImGui::Separator();

        if (ImGui::BeginTabBar("PhotoModeTabs")) {
            if (ImGui::BeginTabItem("Controls")) {
                draw_controls_tab(st);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Face")) {
                draw_face_tab();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::End();

    if (!open) {
        set_photomode_active(false);
    }
}

}  // namespace dod3
