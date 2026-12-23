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
    bool stop_vanilla_blink = false;    // Suppress game's vanilla blinking animation (Wink_* morphs + eyelid bones)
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

    // Full-Body Cutscene Pose (-1 = None, 0..N-1 = index in current character's dod3_poses.ini list)
    int32_t body_pose_idx = -1;

    // Character Yaw Rotation (degrees around vertical Z axis on M_ROOT, -180 .. +180)
    float char_yaw_deg = 0.0f;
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

// Full-Body Cutscene Pose API (loaded from dod3_poses.ini)
int face_body_pose_count();
bool face_body_pose_name(int index, char* out, size_t out_sz);
int face_reload_body_poses();

// Live Cutscene Animation Player API (reads *_SP.umap directly from CookedPCConsole)
enum class CutscenePoseMode : int32_t {
    FullBodyAndFace = 0,
    BodyOnly = 1,
    FaceOnly = 2,
};

struct CutscenePlayerStatus {
    bool scanned = false;
    bool active = false;
    bool playing = false;
    bool loop = true;
    CutscenePoseMode mode = CutscenePoseMode::FullBodyAndFace;
    int animset_count = 0;
    int selected_animset = -1;
    int seq_count = 0;
    int selected_seq = -1;
    int num_frames = 1;
    float frame = 0.0f;
    float length = 0.0f;
    float speed = 1.0f;
    char char_key[32] = {};
    char animset_label[128] = {};
    char seq_name[96] = {};
    char status_msg[128] = {};
};

void face_cutscene_ensure_scanned();
void face_cutscene_rescan();
CutscenePlayerStatus face_cutscene_get_status();
bool face_cutscene_animset_label(int index, char* out, size_t out_sz);
bool face_cutscene_seq_label(int index, char* out, size_t out_sz);
bool face_cutscene_select_animset(int index);
bool face_cutscene_select_seq(int index);
void face_cutscene_set_active(bool active);
void face_cutscene_set_playing(bool playing);
void face_cutscene_set_loop(bool loop);
void face_cutscene_set_speed(float speed);
void face_cutscene_set_frame(float frame);
void face_cutscene_step_frame(float delta);
void face_cutscene_set_mode(CutscenePoseMode mode);
void face_cutscene_stop();
bool face_cutscene_capture_body_pose(const char* pose_name, char* out_msg, size_t out_msg_sz);
bool face_cutscene_capture_face_override(const char* expr_pose_name, char* out_msg, size_t out_msg_sz);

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
