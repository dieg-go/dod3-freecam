#pragma once
#include <stddef.h>
#include <stdint.h>

namespace dod3 {

enum class FaceExpression : int32_t {
    None = 0,          // Game default (no override)
    NeutralOpen,       // Resting RefSkeleton pose, forces eyes open (fixes mid-blink freeze)
    Idle,              // FaceFX: Idle_1
    Smile1,            // FaceFX: Smile_All1
    Smile2,            // FaceFX: Smile_All2
    Laugh,             // FaceFX: Laugh_All1
    Sad,               // FaceFX: Sad_All1
    Shout,             // FaceFX: Shout_All1
    Angry,             // FaceFX: Eye_Angry + Mouth_Clench
    Furious,           // FaceFX: Eye_Angry + Mouth_Shout
    Disgusted,         // FaceFX: Eye_Disgust + Mouth_Disgust
    Surprised,         // FaceFX: Eye_Surprise + open
    Happy,             // FaceFX: Eye_Happy + Mouth_Smile1
    Smirk,             // FaceFX: Eye_Happy + Mouth_Smile3
    Joyful,            // FaceFX: Eye_Happy + Mouth_Laugh2
    Count
};

enum class FaceEyePreset : int32_t {
    None = 0,
    Happy,             // FaceFX: Eye_Happy
    Angry,             // FaceFX: Eye_Angry
    Sad,               // FaceFX: Eye_Sad
    Surprise,          // FaceFX: Eye_Surprise
    Disgust,           // FaceFX: Eye_Disgust
    Count
};

enum class FaceMouthPreset : int32_t {
    None = 0,
    Smile1,            // FaceFX: Mouth_Smile1
    Smile2,            // FaceFX: Mouth_Smile2
    Smile3,            // FaceFX: Mouth_Smile3
    Laugh1,            // FaceFX: Mouth_Laugh1
    Laugh2,            // FaceFX: Mouth_Laugh2
    Shout,             // FaceFX: Mouth_Shout
    Clench,            // FaceFX: Mouth_Clench
    Disgust,           // FaceFX: Mouth_Disgust
    Count
};

struct FaceParams {
    FaceExpression expression = FaceExpression::None;
    float expression_intensity = 1.0f;  // 0.0 .. 1.5

    // Mix & Match overrides (additive FaceFX Eye_* / Mouth_* presets)
    FaceEyePreset eye_preset = FaceEyePreset::None;
    float eye_intensity = 1.0f;         // 0.0 .. 1.5
    FaceMouthPreset mouth_preset = FaceMouthPreset::None;
    float mouth_intensity = 1.0f;       // 0.0 .. 1.5

    // Blink & Wink
    float eyes_close = 0.0f;            // 0.0 .. 1.0 (native Wink_* morph targets)
    float blink_left = 0.0f;            // 0.0 .. 1.0 (native FaceFX Blink_Left)
    float blink_right = 0.0f;           // 0.0 .. 1.0 (native FaceFX Blink_Right; 2-eyed only)

    // Eye Gaze
    bool look_at_camera = false;
    float gaze_x = 0.0f;                // -1 (char right) .. +1 (char left)
    float gaze_y = 0.0f;                // -1 (down) .. +1 (up)

    // Head Rotation & Tilt (additive local-space offsets on HEAD bone, degrees)
    bool head_look_at_camera = false;
    float head_yaw = 0.0f;              // -80 (char right) .. +80 (char left)
    float head_pitch = 0.0f;            // -55 (down) .. +55 (up)
    float head_roll = 0.0f;             // -45 (tilt char right) .. +45 (tilt char left)
};

struct FaceUiStatus {
    bool rig_ready = false;
    bool unsupported_pawn = false;
    bool two_eyes = false;
    bool has_morphs = false;
    bool has_eyes = false;
    bool has_head = false;
    bool look_at_active = false;
    bool head_look_at_active = false;
    int facial_bones_found = 0;
    int wink_morphs_found = 0;
    int demo_poses_loaded = 0;
    int native_poses_loaded = 0;
    char char_name[32] = {};
    char skel_name[64] = {};
    char source_label[96] = {};
};

const char* face_expression_name(FaceExpression expr);
const char* face_eye_preset_name(FaceEyePreset eye);
const char* face_mouth_preset_name(FaceMouthPreset mouth);

// Initialize Face subsystem (called from DllMain init_thread with exe_dir & INI flag)
void face_init(const wchar_t* exe_dir, bool editor_enabled);
bool face_is_editor_enabled();

// Thread-safe UI accessors (safe to call from DX11 ImGui render thread)
FaceParams face_get_params();
void face_set_params(const FaceParams& params);
void face_reset_overrides();
void face_reset_all();
FaceUiStatus face_get_status();

// In-game Expression Editor API (gated behind DOD3_FACE_EDITOR=1 in dod3_freecam.ini)
constexpr int kFaceBoneCount = 38;

struct FaceBoneEdit {
    float pos[3] = {};       // FaceFX translation delta (X=left, Y=up, Z=fwd)
    float rot_deg[3] = {};   // FaceFX parent-space delta Euler degrees (rx, ry, rz)
    bool has_delta = false;  // Non-zero delta
};

struct FaceEditorSnapshot {
    bool active = false;
    bool solo_preview = true;
    bool has_saved_override = false;
    bool is_modified = false;
    bool two_eyes = false;
    char char_key[32] = {};
    char char_name[32] = {};
    char pose_name[64] = {};
    FaceBoneEdit bones[kFaceBoneCount] = {};
    FaceBoneEdit stock_bones[kFaceBoneCount] = {};
};

int face_editor_pose_count();
const char* face_editor_pose_name(int index);

void face_editor_open_pose(const char* pose_name, bool solo_preview);
void face_editor_close();
void face_editor_set_solo(bool solo_preview);
bool face_editor_get_snapshot(FaceEditorSnapshot& out);

void face_editor_set_bone(int bone_id, const float pos[3], const float rot_deg[3], bool mirror_lr);
void face_editor_reset_bone(int bone_id, bool to_stock, bool mirror_lr);
void face_editor_apply_region(int region_or_all, float pos_scale, float rot_scale, const float nudge[3]);

bool face_editor_save_overrides(char* out_msg, size_t out_msg_sz);
bool face_editor_reload_overrides(char* out_msg, size_t out_msg_sz);
bool face_editor_revert_pose(char* out_msg, size_t out_msg_sz);

}  // namespace dod3

namespace dod3::ue3 {

void face_install_hooks();
void face_remove_hooks();

// Called once per rendered frame on the game thread from freecam_on_pov.
void face_tick(void* pawn, const float cam_loc[3], bool photomode_active, bool world_frozen);

// Reset overrides on Photo Mode exit (triggers a skeletal refresh if frozen).
void face_on_photomode_exit();

// Read the scanned playable character's head bone world position (game thread only).
// Returns false if no humanoid rig with a head bone is currently active.
bool face_get_head_world_pos(float out_pos[3]);

}  // namespace dod3::ue3
