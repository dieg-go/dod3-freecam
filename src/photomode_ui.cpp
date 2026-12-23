#include "photomode_ui.h"
#include "freecam.h"
#include "input.h"
#include "log.h"
#include "overlay.h"
#include "ue3/bloom.h"
#include "ue3/color.h"
#include "ue3/dof.h"
#include "ue3/face.h"
#include "ue3/facefx_loader.h"
#include <windows.h>
#include <xinput.h>
#include <imgui.h>
#include <string.h>
#include <atomic>

namespace dod3 {

namespace {

std::atomic<bool> g_photomode_active{ false };
bool g_toggle_held = false;
bool g_panel_held = false;
bool g_pad_combo_held = false;

// Expression Editor UI state (render thread only, gated by DOD3_FACE_EDITOR=1)
bool g_editor_open = false;
bool g_editor_solo = true;
bool g_editor_mirror = true;
bool g_editor_active_only = true;
int g_editor_selected_bone = facefx::FB_L_BROW1;
int g_editor_region = -1;  // -1 = All Facial, 0..FBR_Count-1 = specific region
float g_editor_pos_scale = 1.0f;
float g_editor_rot_scale = 1.0f;
float g_editor_nudge[3] = {};
char g_editor_status_msg[128] = {};

// Cutscene Pose Player UI state (render thread only)
char g_pose_capture_name[64] = {};
int g_pose_capture_face_idx = 1;  // Default: "Smile_All1"
char g_pose_status_msg[128] = {};

const char* default_pose_for_params(const FaceParams& p)
{
    switch (p.expression) {
        case FaceExpression::Idle:      return "Idle_1";
        case FaceExpression::Smile1:    return "Smile_All1";
        case FaceExpression::Smile2:    return "Smile_All2";
        case FaceExpression::Laugh:     return "Laugh_All1";
        case FaceExpression::Sad:       return "Sad_All1";
        case FaceExpression::Shout:     return "Shout_All1";
        case FaceExpression::Angry:     return "Eye_Angry";
        case FaceExpression::Furious:   return "Eye_Angry";
        case FaceExpression::Disgusted: return "Eye_Disgust";
        case FaceExpression::Surprised: return "Eye_Surprise";
        case FaceExpression::Happy:     return "Eye_Happy";
        case FaceExpression::Smirk:     return "Mouth_Smile3";
        case FaceExpression::Joyful:    return "Mouth_Laugh2";
        default:                        return "Smile_All1";
    }
}

void set_photomode_active(bool on)
{
    const bool prev = g_photomode_active.exchange(on, std::memory_order_acq_rel);
    if (prev == on) return;

    if (on) {
        freecam_ui_set_active(true);
        overlay_set_visible(true);
        log_printf("[photomode] ON");
    } else {
        g_editor_open = false;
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

    const float arrow_w = ImGui::GetFrameHeight();
    const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
    const float combo_w = ImGui::CalcItemWidth() - (arrow_w + spacing) * 2.0f;
    const float cw = combo_w > 80.0f ? combo_w : 80.0f;

    // 1. Full-Face Expression Preset
    ImGui::TextUnformatted("Expression");
    {
        const int cnt = static_cast<int>(FaceExpression::Count);
        int cur = static_cast<int>(p.expression);
        ImGui::SetNextItemWidth(cw);
        if (ImGui::BeginCombo("##ExprPresetCombo", face_expression_name(p.expression))) {
            for (int i = 0; i < cnt; i++) {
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
        ImGui::SameLine(0.0f, spacing);
        if (ImGui::ArrowButton("##prev_expr", ImGuiDir_Left)) {
            p.expression = static_cast<FaceExpression>((cur - 1 + cnt) % cnt);
            changed = true;
        }
        ImGui::SameLine(0.0f, spacing);
        if (ImGui::ArrowButton("##next_expr", ImGuiDir_Right)) {
            p.expression = static_cast<FaceExpression>((cur + 1) % cnt);
            changed = true;
        }
        ImGui::SameLine(0.0f, spacing);
        ImGui::TextUnformatted("Preset");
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
    {
        const int cnt = static_cast<int>(FaceEyePreset::Count);
        int cur = static_cast<int>(p.eye_preset);
        ImGui::SetNextItemWidth(cw);
        if (ImGui::BeginCombo("##EyePresetCombo", face_eye_preset_name(p.eye_preset))) {
            for (int i = 0; i < cnt; i++) {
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
        ImGui::SameLine(0.0f, spacing);
        if (ImGui::ArrowButton("##prev_eye", ImGuiDir_Left)) {
            p.eye_preset = static_cast<FaceEyePreset>((cur - 1 + cnt) % cnt);
            changed = true;
        }
        ImGui::SameLine(0.0f, spacing);
        if (ImGui::ArrowButton("##next_eye", ImGuiDir_Right)) {
            p.eye_preset = static_cast<FaceEyePreset>((cur + 1) % cnt);
            changed = true;
        }
        ImGui::SameLine(0.0f, spacing);
        ImGui::TextUnformatted("Eyes");
    }
    ImGui::BeginDisabled(p.eye_preset == FaceEyePreset::None);
    if (ImGui::SliderFloat("Eyes Intensity", &p.eye_intensity, 0.0f, 1.5f, "%.2f")) changed = true;
    ImGui::EndDisabled();

    {
        const int cnt = static_cast<int>(FaceMouthPreset::Count);
        int cur = static_cast<int>(p.mouth_preset);
        ImGui::SetNextItemWidth(cw);
        if (ImGui::BeginCombo("##MouthPresetCombo", face_mouth_preset_name(p.mouth_preset))) {
            for (int i = 0; i < cnt; i++) {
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
        ImGui::SameLine(0.0f, spacing);
        if (ImGui::ArrowButton("##prev_mouth", ImGuiDir_Left)) {
            p.mouth_preset = static_cast<FaceMouthPreset>((cur - 1 + cnt) % cnt);
            changed = true;
        }
        ImGui::SameLine(0.0f, spacing);
        if (ImGui::ArrowButton("##next_mouth", ImGuiDir_Right)) {
            p.mouth_preset = static_cast<FaceMouthPreset>((cur + 1) % cnt);
            changed = true;
        }
        ImGui::SameLine(0.0f, spacing);
        ImGui::TextUnformatted("Mouth");
    }
    ImGui::BeginDisabled(p.mouth_preset == FaceMouthPreset::None);
    if (ImGui::SliderFloat("Mouth Intensity", &p.mouth_intensity, 0.0f, 1.5f, "%.2f")) changed = true;
    ImGui::EndDisabled();

    ImGui::Separator();

    // 3. Blink & Wink
    ImGui::TextUnformatted("Blink & Wink");
    if (ImGui::Checkbox("Stop Vanilla Blink", &p.stop_vanilla_blink)) changed = true;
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

    ImGui::Separator();

    // 5. Head Rotation & Tilt
    ImGui::TextUnformatted("Head Rotation & Tilt");
    ImGui::BeginDisabled(!st.has_head);
    if (ImGui::Checkbox("Head Look at Camera", &p.head_look_at_camera)) changed = true;

    const char* hyaw_lbl = p.head_look_at_camera ? "Yaw Offset" : "Yaw (Turn)";
    const char* hpitch_lbl = p.head_look_at_camera ? "Pitch Offset" : "Pitch (Nod)";

    if (ImGui::SliderFloat(hyaw_lbl, &p.head_yaw, -80.0f, 80.0f, "%.1f deg")) changed = true;
    ImGui::SameLine();
    if (ImGui::SmallButton("0##head_yaw")) {
        p.head_yaw = 0.0f;
        changed = true;
    }

    if (ImGui::SliderFloat(hpitch_lbl, &p.head_pitch, -55.0f, 55.0f, "%.1f deg")) changed = true;
    ImGui::SameLine();
    if (ImGui::SmallButton("0##head_pitch")) {
        p.head_pitch = 0.0f;
        changed = true;
    }

    if (ImGui::SliderFloat("Roll (Tilt)", &p.head_roll, -45.0f, 45.0f, "%.1f deg")) changed = true;
    ImGui::SameLine();
    if (ImGui::SmallButton("0##head_roll")) {
        p.head_roll = 0.0f;
        changed = true;
    }

    if (ImGui::Button("Reset Head")) {
        p.head_look_at_camera = false;
        p.head_yaw = 0.0f;
        p.head_pitch = 0.0f;
        p.head_roll = 0.0f;
        changed = true;
    }
    ImGui::EndDisabled();

    if (changed) {
        face_set_params(p);
    }

    if (face_is_editor_enabled()) {
        ImGui::Separator();
        if (!g_editor_open) {
            if (ImGui::Button("Open Expression Editor")) {
                g_editor_open = true;
                g_editor_status_msg[0] = '\0';
                face_editor_open_pose(default_pose_for_params(p), g_editor_solo);
            }
        } else {
            if (ImGui::Button("Close Expression Editor")) {
                g_editor_open = false;
                face_editor_close();
            }
        }
    }
}

void draw_pose_tab()
{
    const FaceUiStatus fst = face_get_status();
    if (fst.unsupported_pawn) {
        ImGui::TextDisabled("Character: %s (%s)", fst.char_name[0] ? fst.char_name : "Unknown",
                            fst.skel_name[0] ? fst.skel_name : "-");
        ImGui::Spacing();
        ImGui::TextWrapped("Cutscene poses are only supported for playable humanoid characters.");
        return;
    }
    if (!fst.rig_ready) {
        ImGui::TextDisabled("Waiting for playable character rig...");
        return;
    }

    face_cutscene_ensure_scanned();
    const CutscenePlayerStatus cs = face_cutscene_get_status();

    ImGui::Text("%s", fst.char_name[0] ? fst.char_name : "Playable Character");
    ImGui::SameLine();
    ImGui::TextDisabled("(%d cutscene AnimSet%s)", cs.animset_count, cs.animset_count == 1 ? "" : "s");
    ImGui::SameLine();
    if (ImGui::SmallButton("Rescan")) {
        face_cutscene_rescan();
        return;
    }

    ImGui::Separator();

    // Character Rotation (spins the character around vertical Z axis)
    FaceParams p = face_get_params();
    if (ImGui::SliderFloat("Character Rotation", &p.char_yaw_deg, -180.0f, 180.0f, "%.1f deg")) {
        face_set_params(p);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("0##char_yaw")) {
        p.char_yaw_deg = 0.0f;
        face_set_params(p);
    }

    ImGui::Separator();

    // 1. Cutscene Animation Player
    ImGui::TextUnformatted("Cutscene Player (*_SP.umap)");

    const float arrow_w = ImGui::GetFrameHeight();
    const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
    const float combo_w = ImGui::CalcItemWidth() - (arrow_w + spacing) * 2.0f;

    const char* cur_as = cs.animset_label[0] ? cs.animset_label : "(Select cutscene...)";
    ImGui::SetNextItemWidth(combo_w > 80.0f ? combo_w : 80.0f);
    if (ImGui::BeginCombo("##CutsceneCombo", cur_as)) {
        for (int i = 0; i < cs.animset_count; i++) {
            char lbl[160] = {};
            if (!face_cutscene_animset_label(i, lbl, sizeof(lbl))) continue;
            const bool sel = (cs.selected_animset == i);
            if (ImGui::Selectable(lbl, sel)) {
                face_cutscene_select_animset(i);
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::BeginDisabled(cs.animset_count <= 0);
    ImGui::SameLine(0.0f, spacing);
    if (ImGui::ArrowButton("##prev_as", ImGuiDir_Left)) {
        const int next_i = (cs.selected_animset <= 0) ? (cs.animset_count - 1) : (cs.selected_animset - 1);
        face_cutscene_select_animset(next_i);
    }
    ImGui::SameLine(0.0f, spacing);
    if (ImGui::ArrowButton("##next_as", ImGuiDir_Right)) {
        const int next_i = (cs.selected_animset < 0 || cs.selected_animset + 1 >= cs.animset_count)
                               ? 0
                               : (cs.selected_animset + 1);
        face_cutscene_select_animset(next_i);
    }
    ImGui::EndDisabled();
    ImGui::SameLine(0.0f, spacing);
    ImGui::TextUnformatted("Cutscene");

    if (cs.seq_count > 0) {
        char cur_seq[128] = "(Select cut...)";
        if (cs.selected_seq >= 0) {
            face_cutscene_seq_label(cs.selected_seq, cur_seq, sizeof(cur_seq));
        }
        ImGui::SetNextItemWidth(combo_w > 80.0f ? combo_w : 80.0f);
        if (ImGui::BeginCombo("##CutCombo", cur_seq)) {
            for (int i = 0; i < cs.seq_count; i++) {
                char lbl[128] = {};
                if (!face_cutscene_seq_label(i, lbl, sizeof(lbl))) continue;
                const bool sel = (cs.selected_seq == i);
                if (ImGui::Selectable(lbl, sel)) {
                    face_cutscene_select_seq(i);
                }
                if (sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine(0.0f, spacing);
        if (ImGui::ArrowButton("##prev_seq", ImGuiDir_Left)) {
            const int next_i = (cs.selected_seq <= 0) ? (cs.seq_count - 1) : (cs.selected_seq - 1);
            face_cutscene_select_seq(next_i);
        }
        ImGui::SameLine(0.0f, spacing);
        if (ImGui::ArrowButton("##next_seq", ImGuiDir_Right)) {
            const int next_i = (cs.selected_seq < 0 || cs.selected_seq + 1 >= cs.seq_count)
                                   ? 0
                                   : (cs.selected_seq + 1);
            face_cutscene_select_seq(next_i);
        }
        ImGui::SameLine(0.0f, spacing);
        ImGui::TextUnformatted("Cut");
    }

    static constexpr const char* kModeNames[] = { "Full Body + Face", "Body Only", "Face Only" };
    int mode_i = static_cast<int>(cs.mode);
    if (mode_i < 0 || mode_i > 2) mode_i = 0;
    if (ImGui::Combo("Apply Mode", &mode_i, kModeNames, 3)) {
        face_cutscene_set_mode(static_cast<CutscenePoseMode>(mode_i));
    }

    const bool has_seq = (cs.selected_seq >= 0 && cs.num_frames > 0);
    ImGui::BeginDisabled(!has_seq);

    // Transport buttons
    if (ImGui::Button(cs.playing ? "Pause" : "Play")) {
        face_cutscene_set_playing(!cs.playing);
    }
    ImGui::SameLine();
    if (ImGui::Button("<<")) face_cutscene_step_frame(-10.0f);
    ImGui::SameLine();
    if (ImGui::Button("<")) face_cutscene_step_frame(-1.0f);
    ImGui::SameLine();
    if (ImGui::Button(">")) face_cutscene_step_frame(1.0f);
    ImGui::SameLine();
    if (ImGui::Button(">>")) face_cutscene_step_frame(10.0f);
    ImGui::SameLine();
    if (ImGui::Button("Stop")) {
        face_cutscene_stop();
    }

    // Frame scrubber
    const float max_f = static_cast<float>(cs.num_frames > 1 ? cs.num_frames - 1 : 0);
    float f = cs.frame;
    char fmt_buf[32];
    snprintf(fmt_buf, sizeof(fmt_buf), "%%.1f / %d", cs.num_frames > 0 ? cs.num_frames - 1 : 0);
    if (ImGui::SliderFloat("Frame", &f, 0.0f, max_f > 0.0f ? max_f : 1.0f, fmt_buf)) {
        face_cutscene_set_frame(f);
    }

    float spd = cs.speed;
    if (ImGui::SliderFloat("Speed", &spd, 0.10f, 2.00f, "%.2fx")) {
        face_cutscene_set_speed(spd);
    }
    bool loop = cs.loop;
    if (ImGui::Checkbox("Loop", &loop)) {
        face_cutscene_set_loop(loop);
    }
    ImGui::SameLine();
    bool active = cs.active;
    if (ImGui::Checkbox("Active", &active)) {
        face_cutscene_set_active(active);
    }

    // 2. Capture Current Frame
    if (ImGui::CollapsingHeader("Capture Frame")) {
        ImGui::InputTextWithHint("Pose Name", "Auto (<Cut>_F<frame>)", g_pose_capture_name, sizeof(g_pose_capture_name));
        if (ImGui::Button("Save Body Pose")) {
            face_cutscene_capture_body_pose(g_pose_capture_name, g_pose_status_msg, sizeof(g_pose_status_msg));
        }

        ImGui::Spacing();
        const int ep_cnt = face_editor_pose_count();
        if (g_pose_capture_face_idx < 0 || g_pose_capture_face_idx >= ep_cnt) g_pose_capture_face_idx = 0;
        const char* cur_ep = face_editor_pose_name(g_pose_capture_face_idx);
        if (ImGui::BeginCombo("Face Slot", cur_ep)) {
            for (int i = 0; i < ep_cnt; i++) {
                const char* nm = face_editor_pose_name(i);
                const bool sel = (g_pose_capture_face_idx == i);
                if (ImGui::Selectable(nm, sel)) {
                    g_pose_capture_face_idx = i;
                }
                if (sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (ImGui::Button("Capture Face Override")) {
            face_cutscene_capture_face_override(face_editor_pose_name(g_pose_capture_face_idx),
                                                g_pose_status_msg, sizeof(g_pose_status_msg));
        }
    }

    ImGui::EndDisabled();

    if (g_pose_status_msg[0]) {
        ImGui::TextWrapped("%s", g_pose_status_msg);
    } else if (cs.status_msg[0]) {
        ImGui::TextDisabled("%s", cs.status_msg);
    }

    ImGui::Separator();

    // 3. Saved Body Poses (dod3_poses.ini)
    const int bp_cnt = face_body_pose_count();
    ImGui::TextUnformatted("Saved Poses (dod3_poses.ini)");
    ImGui::SameLine();
    if (ImGui::SmallButton("Reload##body_poses")) {
        face_reload_body_poses();
    }
    if (bp_cnt > 0) {
        char cur_bp[96] = "None (Game Default)";
        if (p.body_pose_idx >= 0 && p.body_pose_idx < bp_cnt) {
            face_body_pose_name(p.body_pose_idx, cur_bp, sizeof(cur_bp));
        } else if (p.body_pose_idx >= bp_cnt) {
            p.body_pose_idx = -1;
            face_set_params(p);
        }
        if (ImGui::BeginCombo("Saved Pose", cur_bp)) {
            if (ImGui::Selectable("None (Game Default)", p.body_pose_idx < 0)) {
                p.body_pose_idx = -1;
                face_set_params(p);
            }
            for (int i = 0; i < bp_cnt; i++) {
                char nm[96] = {};
                if (!face_body_pose_name(i, nm, sizeof(nm))) continue;
                const bool sel = (p.body_pose_idx == i);
                if (ImGui::Selectable(nm, sel)) {
                    face_cutscene_stop();
                    p.body_pose_idx = i;
                    face_set_params(p);
                }
                if (sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
    } else {
        ImGui::TextDisabled("No saved poses for %s yet.", fst.char_name[0] ? fst.char_name : "this character");
    }
}

void draw_dof_tab()
{
    const DofUiStatus st = dof_get_status();
    if (!st.ready) {
        ImGui::TextDisabled("Waiting for UE3 post-process reflection...");
        return;
    }

    DofParams p = dof_get_params();
    bool changed = false;

    // 1. Mode selector
    ImGui::TextUnformatted("Depth of Field Mode");
    int mode = static_cast<int>(p.mode);
    if (ImGui::RadioButton("Game Default", &mode, static_cast<int>(DofMode::GameDefault))) changed = true;
    ImGui::SameLine();
    if (ImGui::RadioButton("Off", &mode, static_cast<int>(DofMode::Disabled))) changed = true;
    ImGui::SameLine();
    if (ImGui::RadioButton("Custom", &mode, static_cast<int>(DofMode::Custom))) changed = true;
    if (changed) {
        p.mode = static_cast<DofMode>(mode);
    }

    ImGui::Separator();

    // 2. Quick Presets & Actions
    ImGui::TextUnformatted("Presets");
    if (ImGui::Button("Portrait")) {
        dof_apply_preset(DofPreset::Portrait);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Cinematic")) {
        dof_apply_preset(DofPreset::Cinematic);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Macro")) {
        dof_apply_preset(DofPreset::Macro);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Off##preset")) {
        dof_apply_preset(DofPreset::Off);
        return;
    }

    if (ImGui::Button("Sample Game DOF")) {
        dof_request_sample_game();
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset##dof")) {
        dof_reset();
        return;
    }

    ImGui::Separator();

    // 3. Focus controls (active only in Custom mode)
    const bool custom = (p.mode == DofMode::Custom);
    ImGui::BeginDisabled(!custom);

    ImGui::TextUnformatted("Focus");
    if (ImGui::Checkbox("Auto-Focus on Character", &p.auto_focus)) {
        // When disabling Auto-Focus, seed manual distance with the current live focus distance
        if (!p.auto_focus && st.live_focus_distance >= 10.0f) {
            p.focus_distance = st.live_focus_distance;
        }
        changed = true;
    }

    if (p.auto_focus) {
        if (st.auto_focus_has_target) {
            ImGui::TextDisabled("Target: %s (%.1f u)", st.auto_focus_using_head ? "Head" : "Character",
                                st.live_focus_distance);
        } else {
            ImGui::TextDisabled("Target: None (using manual distance %.1f u)", p.focus_distance);
        }
        if (ImGui::SliderFloat("Focus Offset", &p.focus_offset, -500.0f, 500.0f, "%+.1f")) changed = true;
        ImGui::SameLine();
        if (ImGui::SmallButton("0##dof_offset")) {
            p.focus_offset = 0.0f;
            changed = true;
        }
    } else {
        if (ImGui::SliderFloat("Focus Distance", &p.focus_distance, 10.0f, 10000.0f, "%.1f",
                               ImGuiSliderFlags_Logarithmic)) {
            changed = true;
        }
    }

    if (ImGui::SliderFloat("Focus Inner Radius", &p.focus_inner_radius, 5.0f, 5000.0f, "%.1f",
                           ImGuiSliderFlags_Logarithmic)) {
        changed = true;
    }

    ImGui::Separator();

    // 4. Blur & Bokeh controls
    ImGui::TextUnformatted("Blur & Bokeh");
    if (ImGui::SliderFloat("Blur Kernel Size", &p.blur_kernel_size, 0.0f, 64.0f, "%.1f")) changed = true;
    if (ImGui::SliderFloat("Falloff Exponent", &p.falloff_exponent, 0.5f, 8.0f, "%.2f")) changed = true;
    if (ImGui::SliderFloat("Max Far Blur", &p.max_far_blur, 0.0f, 1.0f, "%.2f")) changed = true;
    if (ImGui::SliderFloat("Max Near Blur", &p.max_near_blur, 0.0f, 1.0f, "%.2f")) changed = true;
    if (ImGui::SliderFloat("Min Blur", &p.min_blur, 0.0f, 1.0f, "%.2f")) changed = true;

    ImGui::EndDisabled();

    if (changed) {
        dof_set_params(p);
    }

    ImGui::Separator();
    ImGui::TextDisabled("Game DOF: %s | Dist %.0f | Rad %.0f | Kernel %.1f", st.game_dof_enabled ? "ON" : "OFF",
                        st.game_focus_distance, st.game_inner_radius, st.game_blur_kernel);
    ImGui::TextDisabled("Note: Requires DOF enabled in game graphics settings.");
}

void draw_bloom_tab()
{
    const BloomUiStatus st = bloom_get_status();
    if (!st.ready) {
        ImGui::TextDisabled("Waiting for UE3 post-process reflection...");
        return;
    }

    BloomParams p = bloom_get_params();
    bool changed = false;

    // 1. Mode selector
    ImGui::TextUnformatted("Bloom Mode");
    int mode = static_cast<int>(p.mode);
    if (ImGui::RadioButton("Game Default##bloom", &mode, static_cast<int>(BloomMode::GameDefault))) changed = true;
    ImGui::SameLine();
    if (ImGui::RadioButton("Off##bloom_mode", &mode, static_cast<int>(BloomMode::Disabled))) changed = true;
    ImGui::SameLine();
    if (ImGui::RadioButton("Custom##bloom", &mode, static_cast<int>(BloomMode::Custom))) changed = true;
    if (changed) {
        p.mode = static_cast<BloomMode>(mode);
    }

    ImGui::Separator();

    // 2. Quick Presets & Actions
    ImGui::TextUnformatted("Presets");
    if (ImGui::Button("Subtle")) {
        bloom_apply_preset(BloomPreset::Subtle);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Dreamy")) {
        bloom_apply_preset(BloomPreset::Dreamy);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Radiant")) {
        bloom_apply_preset(BloomPreset::Radiant);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Off##bloom_preset")) {
        bloom_apply_preset(BloomPreset::Off);
        return;
    }

    if (ImGui::Button("Sample Game Bloom")) {
        bloom_request_sample_game();
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset##bloom")) {
        bloom_reset();
        return;
    }

    ImGui::Separator();

    // 3. Bloom parameters (active only in Custom mode)
    const bool custom = (p.mode == BloomMode::Custom);
    ImGui::BeginDisabled(!custom);

    ImGui::TextUnformatted("Bloom Parameters");
    if (ImGui::SliderFloat("Bloom Scale", &p.scale, 0.0f, 10.0f, "%.2f")) changed = true;
    if (ImGui::SliderFloat("Bloom Threshold", &p.threshold, 0.0f, 4.0f, "%.2f")) changed = true;

    ImGui::BeginDisabled(!st.has_blur_kernel);
    if (ImGui::SliderFloat("Blur Kernel Size##bloom", &p.blur_kernel_size, 0.0f, 64.0f, "%.1f")) changed = true;
    ImGui::EndDisabled();

    if (ImGui::SliderFloat("Screen Blend Threshold", &p.screen_blend_threshold, 0.0f, 20.0f, "%.2f")) changed = true;

    if (ImGui::ColorEdit3("Bloom Tint", p.tint)) changed = true;
    ImGui::SameLine();
    if (ImGui::SmallButton("White##bloom_tint")) {
        p.tint[0] = p.tint[1] = p.tint[2] = 1.0f;
        changed = true;
    }

    ImGui::EndDisabled();

    if (changed) {
        bloom_set_params(p);
    }

    ImGui::Separator();
    ImGui::TextDisabled("Game Bloom: %s | Scale %.2f | Thresh %.2f | Kernel %.1f",
                        st.game_bloom_enabled ? "ON" : "OFF", st.game_scale, st.game_threshold, st.game_blur_kernel);
    ImGui::TextDisabled("Note: Requires Bloom enabled in game graphics settings.");
}

void draw_color_tab()
{
    const ColorUiStatus st = color_get_status();
    if (!st.ready) {
        ImGui::TextDisabled("Waiting for UE3 post-process reflection...");
        return;
    }

    ColorParams p = color_get_params();
    bool changed = false;

    // 1. Mode selector
    ImGui::TextUnformatted("Color & Tone Mode");
    int mode = static_cast<int>(p.mode);
    if (ImGui::RadioButton("Game Default##color", &mode, static_cast<int>(ColorMode::GameDefault))) changed = true;
    ImGui::SameLine();
    if (ImGui::RadioButton("Neutral / Raw##color", &mode, static_cast<int>(ColorMode::Neutral))) changed = true;
    ImGui::SameLine();
    if (ImGui::RadioButton("Custom##color", &mode, static_cast<int>(ColorMode::Custom))) changed = true;
    if (changed) {
        p.mode = static_cast<ColorMode>(mode);
    }

    ImGui::Separator();

    // 2. Quick Presets & Actions
    ImGui::TextUnformatted("Presets");
    if (ImGui::Button("Neutral")) {
        color_apply_preset(ColorPreset::Neutral);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Vivid")) {
        color_apply_preset(ColorPreset::Vivid);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Warm")) {
        color_apply_preset(ColorPreset::Warm);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Cool")) {
        color_apply_preset(ColorPreset::Cool);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Noir")) {
        color_apply_preset(ColorPreset::Noir);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("No LUT")) {
        color_apply_preset(ColorPreset::NoLut);
        return;
    }

    if (ImGui::Button("Sample Game Color")) {
        color_request_sample_game();
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset##color")) {
        color_reset();
        return;
    }

    ImGui::Separator();

    // 3. Game LUT Strength (active only in Custom mode)
    const bool custom = (p.mode == ColorMode::Custom);
    ImGui::BeginDisabled(!custom);

    ImGui::TextUnformatted("Game LUT");
    ImGui::BeginDisabled(!st.has_lut_blender && !st.has_lut_override);
    float lut_pct = p.lut_strength * 100.0f;
    if (ImGui::SliderFloat("Game LUT Strength", &lut_pct, 0.0f, 100.0f, "%.0f%%")) {
        p.lut_strength = lut_pct * 0.01f;
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("0%##lut")) {
        p.lut_strength = 0.0f;
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("100%##lut")) {
        p.lut_strength = 1.0f;
        changed = true;
    }
    ImGui::EndDisabled();

    if (st.game_lut_active) {
        ImGui::TextDisabled("Active LUT: %s (%s)", st.game_lut_name,
                            st.has_lut_blender ? "Continuous Blend" : "Toggle Fallback");
    } else {
        ImGui::TextDisabled("Active LUT: None");
    }

    ImGui::Separator();

    // 4. Tone & Film
    ImGui::TextUnformatted("Tone & Film");
    ImGui::BeginDisabled(!st.has_tonemapper_scale);
    if (ImGui::SliderFloat("Exposure (Tonemapper)", &p.tonemapper_scale, 0.0f, 4.0f, "%.2f")) changed = true;
    ImGui::SameLine();
    if (ImGui::SmallButton("1.0##tone")) {
        p.tonemapper_scale = 1.0f;
        changed = true;
    }
    ImGui::EndDisabled();

    ImGui::BeginDisabled(!st.has_desaturation);
    if (ImGui::SliderFloat("Desaturation", &p.desaturation, -1.0f, 1.0f, "%.2f")) changed = true;
    ImGui::SameLine();
    if (ImGui::SmallButton("0##desat")) {
        p.desaturation = 0.0f;
        changed = true;
    }
    ImGui::EndDisabled();

    ImGui::BeginDisabled(!st.has_image_grain);
    if (ImGui::SliderFloat("Film Grain", &p.image_grain_scale, 0.0f, 1.0f, "%.2f")) changed = true;
    ImGui::SameLine();
    if (ImGui::SmallButton("0##grain")) {
        p.image_grain_scale = 0.0f;
        changed = true;
    }
    ImGui::EndDisabled();

    ImGui::Separator();

    // 5. Color Grading (RGB balance)
    ImGui::TextUnformatted("Color Grading");
    ImGui::BeginDisabled(!st.has_colorize);
    if (ImGui::ColorEdit3("Colorize", p.colorize, ImGuiColorEditFlags_HDR | ImGuiColorEditFlags_Float)) {
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("1##colorize")) {
        p.colorize[0] = p.colorize[1] = p.colorize[2] = 1.0f;
        changed = true;
    }
    ImGui::EndDisabled();

    ImGui::BeginDisabled(!st.has_shadows);
    if (ImGui::DragFloat3("Shadows", p.shadows, 0.005f, -0.5f, 0.5f, "%.3f")) changed = true;
    ImGui::SameLine();
    if (ImGui::SmallButton("0##shadows")) {
        p.shadows[0] = p.shadows[1] = p.shadows[2] = 0.0f;
        changed = true;
    }
    ImGui::EndDisabled();

    ImGui::BeginDisabled(!st.has_midtones);
    if (ImGui::DragFloat3("MidTones", p.midtones, 0.01f, 0.2f, 3.0f, "%.2f")) changed = true;
    ImGui::SameLine();
    if (ImGui::SmallButton("1##midtones")) {
        p.midtones[0] = p.midtones[1] = p.midtones[2] = 1.0f;
        changed = true;
    }
    ImGui::EndDisabled();

    ImGui::BeginDisabled(!st.has_highlights);
    if (ImGui::DragFloat3("HighLights", p.highlights, 0.01f, 0.2f, 3.0f, "%.2f")) changed = true;
    ImGui::SameLine();
    if (ImGui::SmallButton("1##highlights")) {
        p.highlights[0] = p.highlights[1] = p.highlights[2] = 1.0f;
        changed = true;
    }
    ImGui::EndDisabled();

    ImGui::EndDisabled();

    if (changed) {
        color_set_params(p);
    }

    ImGui::Separator();
    ImGui::TextDisabled("Game Color: %s | Desat %.2f | Tone %.2f | Grain %.2f",
                        st.game_scene_effect_enabled ? "ON" : "OFF", st.game_desaturation, st.game_tonemapper_scale,
                        st.game_image_grain);
}

void draw_face_editor_window()
{
    if (!g_editor_open || !face_is_editor_enabled()) return;

    ImGui::SetNextWindowPos(ImVec2(430.0f, 24.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(430.0f, 640.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(380.0f, 360.0f), ImVec2(640.0f, 920.0f));

    bool open = true;
    if (ImGui::Begin("Face Expression Editor", &open)) {
        FaceEditorSnapshot snap{};
        if (!face_editor_get_snapshot(snap)) {
            ImGui::TextDisabled("Waiting for supported playable character rig...");
            ImGui::End();
            if (!open) {
                g_editor_open = false;
                face_editor_close();
            }
            return;
        }

        // Character & override state header
        const char* badge = snap.is_modified ? "Modified (Unsaved)"
                                             : (snap.has_saved_override ? "Saved Override" : "Stock FaceFX");
        ImGui::Text("%s (%s)", snap.char_name, snap.char_key);
        ImGui::SameLine();
        ImGui::TextDisabled("[%s]", badge);

        // Pose selector dropdown
        if (ImGui::BeginCombo("Pose", snap.pose_name)) {
            const int cnt = face_editor_pose_count();
            for (int i = 0; i < cnt; i++) {
                const char* pn = face_editor_pose_name(i);
                if (!snap.two_eyes && _stricmp(pn, "Blink_Right") == 0) continue;
                const bool sel = (_stricmp(pn, snap.pose_name) == 0);
                if (ImGui::Selectable(pn, sel)) {
                    g_editor_status_msg[0] = '\0';
                    face_editor_open_pose(pn, g_editor_solo);
                }
                if (sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }

        if (ImGui::Checkbox("Solo Preview Pose", &g_editor_solo)) {
            face_editor_set_solo(g_editor_solo);
        }

        // Save / Reload / Revert action bar
        if (ImGui::Button("Save to INI")) {
            face_editor_save_overrides(g_editor_status_msg, sizeof(g_editor_status_msg));
        }
        ImGui::SameLine();
        if (ImGui::Button("Reload INI")) {
            face_editor_reload_overrides(g_editor_status_msg, sizeof(g_editor_status_msg));
        }
        ImGui::SameLine();
        if (ImGui::Button("Revert Pose")) {
            face_editor_revert_pose(g_editor_status_msg, sizeof(g_editor_status_msg));
        }
        if (g_editor_status_msg[0]) {
            ImGui::TextDisabled("%s", g_editor_status_msg);
        }

        ImGui::Separator();

        // Tier 1: Region Quick-Scale (fast pass)
        if (ImGui::CollapsingHeader("Region Quick-Scale", ImGuiTreeNodeFlags_DefaultOpen)) {
            const char* cur_reg_lbl = (g_editor_region < 0) ? "All Facial" : facefx::facial_region_name(g_editor_region);
            if (ImGui::BeginCombo("Region", cur_reg_lbl)) {
                if (ImGui::Selectable("All Facial", g_editor_region < 0)) g_editor_region = -1;
                for (int r = 0; r < facefx::FBR_Count; r++) {
                    if (ImGui::Selectable(facefx::facial_region_name(r), g_editor_region == r)) g_editor_region = r;
                }
                ImGui::EndCombo();
            }
            ImGui::SliderFloat("Pos Scale", &g_editor_pos_scale, 0.0f, 2.0f, "%.2fx");
            ImGui::SliderFloat("Rot Scale", &g_editor_rot_scale, 0.0f, 2.0f, "%.2fx");
            ImGui::DragFloat3("Nudge (Out/Up/Fwd)", g_editor_nudge, 0.01f, -1.5f, 1.5f, "%.3f");
            if (ImGui::Button("Apply Region Tweak")) {
                face_editor_apply_region(g_editor_region, g_editor_pos_scale, g_editor_rot_scale, g_editor_nudge);
                g_editor_pos_scale = 1.0f;
                g_editor_rot_scale = 1.0f;
                g_editor_nudge[0] = g_editor_nudge[1] = g_editor_nudge[2] = 0.0f;
            }
            ImGui::SameLine();
            if (ImGui::Button("Reset Controls")) {
                g_editor_pos_scale = 1.0f;
                g_editor_rot_scale = 1.0f;
                g_editor_nudge[0] = g_editor_nudge[1] = g_editor_nudge[2] = 0.0f;
            }
        }

        ImGui::Separator();

        // Tier 2: Per-Bone Precision Editor
        ImGui::TextUnformatted("Per-Bone Tweaks");
        ImGui::Checkbox("Mirror L <-> R", &g_editor_mirror);
        ImGui::SameLine();
        ImGui::Checkbox("Active Bones Only", &g_editor_active_only);

        // Clamp selected bone if hidden by 1-eye mode
        if (!snap.two_eyes && facefx::is_right_eye_socket_bone(g_editor_selected_bone)) {
            g_editor_selected_bone = facefx::FB_L_BROW1;
        }

        if (ImGui::BeginChild("BoneList", ImVec2(0.0f, 170.0f), true)) {
            for (int r = 0; r < facefx::FBR_Count; r++) {
                bool any_in_region = false;
                for (int b = 0; b < facefx::FB_Count; b++) {
                    if (facefx::facial_bone_region(b) != r) continue;
                    if (!snap.two_eyes && facefx::is_right_eye_socket_bone(b)) continue;
                    if (g_editor_active_only && !snap.bones[b].has_delta && !snap.stock_bones[b].has_delta) continue;
                    any_in_region = true;
                    break;
                }
                if (!any_in_region) continue;

                ImGui::TextDisabled("-- %s --", facefx::facial_region_name(r));
                for (int b = 0; b < facefx::FB_Count; b++) {
                    if (facefx::facial_bone_region(b) != r) continue;
                    if (!snap.two_eyes && facefx::is_right_eye_socket_bone(b)) continue;
                    if (g_editor_active_only && !snap.bones[b].has_delta && !snap.stock_bones[b].has_delta) continue;

                    char lbl[64];
                    snprintf(lbl, sizeof(lbl), "%s%s", facefx::facial_bone_name(b),
                             snap.bones[b].has_delta ? " *" : "");
                    if (ImGui::Selectable(lbl, g_editor_selected_bone == b)) {
                        g_editor_selected_bone = b;
                    }
                }
            }
        }
        ImGui::EndChild();

        // Selected bone sliders
        if (g_editor_selected_bone >= 0 && g_editor_selected_bone < facefx::FB_Count) {
            const int bid = g_editor_selected_bone;
            const int mir = facefx::facial_bone_mirror(bid);
            const bool will_mirror = g_editor_mirror && mir >= 0 &&
                                     (snap.two_eyes || !facefx::is_right_eye_socket_bone(mir));
            if (will_mirror) {
                ImGui::Text("Bone: %s", facefx::facial_bone_name(bid));
                ImGui::SameLine();
                ImGui::TextDisabled("(mirrors -> %s)", facefx::facial_bone_name(mir));
            } else {
                ImGui::Text("Bone: %s", facefx::facial_bone_name(bid));
            }

            float pos[3] = { snap.bones[bid].pos[0], snap.bones[bid].pos[1], snap.bones[bid].pos[2] };
            float rot[3] = { snap.bones[bid].rot_deg[0], snap.bones[bid].rot_deg[1], snap.bones[bid].rot_deg[2] };
            bool b_changed = false;

            if (ImGui::SliderFloat("Pos X (L/R)", &pos[0], -2.5f, 2.5f, "%.3f")) b_changed = true;
            if (ImGui::SliderFloat("Pos Y (Up/Dn)", &pos[1], -2.5f, 2.5f, "%.3f")) b_changed = true;
            if (ImGui::SliderFloat("Pos Z (Fwd/Bk)", &pos[2], -2.5f, 2.5f, "%.3f")) b_changed = true;
            if (ImGui::SliderFloat("Rot Pitch (X)", &rot[0], -90.0f, 90.0f, "%.1f deg")) b_changed = true;
            if (ImGui::SliderFloat("Rot Yaw (Y)", &rot[1], -90.0f, 90.0f, "%.1f deg")) b_changed = true;
            if (ImGui::SliderFloat("Rot Roll (Z)", &rot[2], -90.0f, 90.0f, "%.1f deg")) b_changed = true;

            if (b_changed) {
                face_editor_set_bone(bid, pos, rot, g_editor_mirror);
            }

            if (ImGui::Button("Zero Bone")) {
                face_editor_reset_bone(bid, false, g_editor_mirror);
            }
            ImGui::SameLine();
            if (ImGui::Button("Reset Bone to Stock")) {
                face_editor_reset_bone(bid, true, g_editor_mirror);
            }
        }
    }
    ImGui::End();

    if (!open) {
        g_editor_open = false;
        face_editor_close();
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
            if (ImGui::BeginTabItem("Pose")) {
                draw_pose_tab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("DOF")) {
                draw_dof_tab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Bloom")) {
                draw_bloom_tab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Color")) {
                draw_color_tab();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::End();

    if (!open) {
        g_editor_open = false;
        set_photomode_active(false);
        return;
    }

    draw_face_editor_window();
}

}  // namespace dod3
