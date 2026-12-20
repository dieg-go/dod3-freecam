#include "ue3/face.h"
#include "ue3/cutscene_anim.h"
#include "ue3/facefx_loader.h"
#include "ue3/reflect.h"
#include "ue3/scanner.h"
#include "log.h"
#include <windows.h>
#include <MinHook.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace dod3 {

const char* face_expression_name(FaceExpression expr)
{
    switch (expr) {
        case FaceExpression::None:        return "None (Game Default)";
        case FaceExpression::NeutralOpen: return "Neutral (Eyes Open)";
        case FaceExpression::Idle:        return "Idle";
        case FaceExpression::Smile1:      return "Smile 1";
        case FaceExpression::Smile2:      return "Smile 2";
        case FaceExpression::Laugh:       return "Laugh";
        case FaceExpression::Sad:         return "Sad";
        case FaceExpression::Shout:       return "Shout";
        case FaceExpression::Angry:       return "Angry";
        case FaceExpression::Furious:     return "Furious";
        case FaceExpression::Disgusted:   return "Disgusted";
        case FaceExpression::Surprised:   return "Surprised";
        case FaceExpression::Happy:       return "Happy";
        case FaceExpression::Smirk:       return "Smirk";
        case FaceExpression::Joyful:      return "Joyful";
        default:                          return "Unknown";
    }
}

const char* face_eye_preset_name(FaceEyePreset eye)
{
    switch (eye) {
        case FaceEyePreset::None:     return "None";
        case FaceEyePreset::Happy:    return "Happy";
        case FaceEyePreset::Angry:    return "Angry";
        case FaceEyePreset::Sad:      return "Sad";
        case FaceEyePreset::Surprise: return "Surprised";
        case FaceEyePreset::Disgust:  return "Disgusted";
        default:                      return "Unknown";
    }
}

const char* face_mouth_preset_name(FaceMouthPreset mouth)
{
    switch (mouth) {
        case FaceMouthPreset::None:    return "None";
        case FaceMouthPreset::Smile1:  return "Smile 1";
        case FaceMouthPreset::Smile2:  return "Smile 2";
        case FaceMouthPreset::Smile3:  return "Smile 3";
        case FaceMouthPreset::Laugh1:  return "Laugh 1";
        case FaceMouthPreset::Laugh2:  return "Laugh 2";
        case FaceMouthPreset::Shout:   return "Shout";
        case FaceMouthPreset::Clench:  return "Clench";
        case FaceMouthPreset::Disgust: return "Disgusted";
        default:                       return "Unknown";
    }
}

namespace ue3 {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;

// Verified UE3 runtime struct layouts in Sqex03Game.exe (Win64)
constexpr size_t kMeshBoneSize = 0x50;
constexpr size_t kMeshBoneOrientOff = 0x10;
constexpr size_t kMeshBonePosOff = 0x20;

struct alignas(16) FBoneAtom {
    float rot[4];    // FQuat (x, y, z, w)
    float trans[3];  // FVector (x, y, z)
    float scale;     // uniform scale
};
static_assert(sizeof(FBoneAtom) == 0x20, "FBoneAtom must be 32 bytes");

#pragma pack(push, 4)
struct FActiveMorph {
    void* target;  // UMorphTarget*
    float weight;  // blend weight
};
#pragma pack(pop)
static_assert(sizeof(FActiveMorph) == 0x0C, "FActiveMorph must be 12 bytes");

struct Vec3 {
    float x, y, z;
};

float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

void qmul_wxyz(const float a[4], const float b[4], float out[4])
{
    const float aw = a[0], ax = a[1], ay = a[2], az = a[3];
    const float bw = b[0], bx = b[1], by = b[2], bz = b[3];
    out[0] = aw * bw - ax * bx - ay * by - az * bz;
    out[1] = aw * bx + ax * bw + ay * bz - az * by;
    out[2] = aw * by - ax * bz + ay * bw + az * bx;
    out[3] = aw * bz + ax * by - ay * bx + az * bw;
}

void qnormalize_wxyz(float q[4])
{
    const float n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (n2 < 1e-12f) {
        q[0] = 1.0f;
        q[1] = q[2] = q[3] = 0.0f;
        return;
    }
    const float inv = 1.0f / sqrtf(n2);
    q[0] *= inv;
    q[1] *= inv;
    q[2] *= inv;
    q[3] *= inv;
}

// Raise canonicalized (w >= 0) unit quaternion to power `t` (supports t in [0, 1.5])
void qpow_wxyz(const float q[4], float t, float out[4])
{
    const float vlen = sqrtf(q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (vlen < 1e-6f || fabsf(t) < 1e-5f) {
        out[0] = 1.0f;
        out[1] = out[2] = out[3] = 0.0f;
        return;
    }
    const float half_ang = atan2f(vlen, clampf(q[0], -1.0f, 1.0f));
    const float scaled = half_ang * t;
    const float s = sinf(scaled) / vlen;
    out[0] = cosf(scaled);
    out[1] = q[1] * s;
    out[2] = q[2] * s;
    out[3] = q[3] * s;
}

// Rotate vector v by unit quaternion q (w, x, y, z): q * (0, v) * q^-1
Vec3 qrot_wxyz(const float q[4], const Vec3& v)
{
    const float w = q[0], qx = q[1], qy = q[2], qz = q[3];
    const float tx = 2.0f * (qy * v.z - qz * v.y);
    const float ty = 2.0f * (qz * v.x - qx * v.z);
    const float tz = 2.0f * (qx * v.y - qy * v.x);
    return {
        v.x + w * tx + (qy * tz - qz * ty),
        v.y + w * ty + (qz * tx - qx * tz),
        v.z + w * tz + (qx * ty - qy * tx),
    };
}

// Build additive local-space HEAD rotation quaternion (w, x, y, z) in UE3 HEAD axes:
//   +X = char left, +Y = char down (-Y = char up), +Z = char forward.
// Intrinsic Yaw (Y) -> Pitch (X) -> Roll (Z):
//   yaw > 0: turn char left, pitch > 0: nod up, roll > 0: tilt toward char left.
void build_head_delta_quat_wxyz(float yaw_deg, float pitch_deg, float roll_deg, float out_q[4])
{
    const float hy = yaw_deg * kDegToRad * 0.5f;
    const float hp = pitch_deg * kDegToRad * 0.5f;
    const float hr = roll_deg * kDegToRad * 0.5f;

    const float q_yaw[4]   = { cosf(hy), 0.0f, sinf(hy), 0.0f };
    const float q_pitch[4] = { cosf(hp), sinf(hp), 0.0f, 0.0f };
    const float q_roll[4]  = { cosf(hr), 0.0f, 0.0f, sinf(hr) };

    float q_pr[4] = {};
    qmul_wxyz(q_pitch, q_roll, q_pr);
    qmul_wxyz(q_yaw, q_pr, out_q);
    qnormalize_wxyz(out_q);
}

// ============================================================================
// Playable character identification & FaceFX library cache
// ============================================================================

enum class CharId : int {
    Unknown = 0,
    Zero,
    ZeroPrologue,
    One,
    Two,
    Three,
    Four,
    Five,
    BrotherOne,
    Dragon,
    Count
};

struct CharDescriptor {
    CharId id = CharId::Unknown;
    const char* key = "Unknown";
    const char* display_name = "Unknown";
    bool two_eyes = false;
    bool unsupported = false;
    const wchar_t* native_rel_path = nullptr;
    const char* native_export = nullptr;
};

const CharDescriptor kCharTable[static_cast<int>(CharId::Count)] = {
    { CharId::Unknown,      "Unknown",      "Unknown",          true,  false, nullptr, nullptr },
    { CharId::Zero,         "Zero",         "Zero",             false, false, L"Sqex03Game\\CookedPCConsole\\Sqex03GameData.upk",     "FaceFX_PL_00" },
    { CharId::ZeroPrologue, "ZeroPrologue", "Zero (Prologue)",  true,  false, L"Sqex03Game\\CookedPCConsole\\PL_01_SF.upk",           "FaceFX_PL_01" },
    { CharId::One,          "One",          "One",              true,  false, L"DLC\\ADDSCENARIO00001\\SS_000_DLC_SF.upk",            "FaceFX_SS_00" },
    { CharId::Two,          "Two",          "Two",              true,  false, L"DLC\\ADDSCENARIO00002\\SS_002_DLC_SF.upk",            "FaceFX_SS_02" },
    { CharId::Three,        "Three",        "Three",            true,  false, L"DLC\\ADDSCENARIO00003\\SS_003_DLC_SF.upk",            "FaceFX_SS_03" },
    { CharId::Four,         "Four",         "Four",             true,  false, L"DLC\\ADDSCENARIO00004\\SS_004_DLC_SF.upk",            "FaceFX_SS_04" },
    { CharId::Five,         "Five",         "Five",             true,  false, L"DLC\\ADDSCENARIO00005\\SS_005_DLC_SF.upk",            "FaceFX_SS_05" },
    { CharId::BrotherOne,   "BrotherOne",   "Brother One",      true,  false, L"DLC\\ADDSCENARIO00001\\SS_001_DLC_SF.upk",            "FaceFX_SS_01" },
    { CharId::Dragon,       "Dragon",       "Dragon",           true,  true,  nullptr, nullptr },
};

constexpr const char* kEditablePoses[] = {
    "Idle_1",
    "Smile_All1",
    "Smile_All2",
    "Laugh_All1",
    "Sad_All1",
    "Shout_All1",
    "Eye_Happy",
    "Eye_Angry",
    "Eye_Sad",
    "Eye_Surprise",
    "Eye_Disgust",
    "Mouth_Smile1",
    "Mouth_Smile2",
    "Mouth_Smile3",
    "Mouth_Laugh1",
    "Mouth_Laugh2",
    "Mouth_Shout",
    "Mouth_Clench",
    "Mouth_Disgust",
    "open",
    "Blink_Left",
    "Blink_Right",
    "Eye_Right_Left_Left",
    "Eye_Right_Left_Right",
    "Eye_Up_Down_Up",
    "Eye_Up_Down_Down",
};
constexpr int kEditablePoseCount = static_cast<int>(sizeof(kEditablePoses) / sizeof(kEditablePoses[0]));

std::wstring g_overrides_path;
std::wstring g_poses_path;
std::atomic<bool> g_editor_enabled{ false };
facefx::OverrideMap g_overrides;  // guarded by g_mu

struct BodyPoseBone {
    std::string bone_name;
    float rot[4] = { 0.0f, 0.0f, 0.0f, 1.0f };  // UE3 FBoneAtom FQuat (x, y, z, w)
    float dp_ue[3] = {};                        // Optional UE3 local translation delta (facial bones)
    bool has_dp = false;
};

struct BodyPoseDef {
    std::string char_key;
    std::string name;
    std::vector<BodyPoseBone> bones;
};

std::vector<BodyPoseDef> g_body_poses;  // guarded by g_mu

struct CutscenePlayerState {
    bool scanned = false;
    std::string scanned_char_key;
    std::vector<cutscene::AnimSetRef> animsets;
    int selected_animset = -1;
    cutscene::AnimSetData cur_animset;
    int selected_seq = -1;
    cutscene::LoadedSeq loaded_seq;
    bool active = false;
    bool playing = false;
    bool loop = true;
    float frame = 0.0f;
    float speed = 1.0f;
    CutscenePoseMode mode = CutscenePoseMode::FullBodyAndFace;
    std::string status_msg;

    void clear_loaded()
    {
        selected_animset = -1;
        cur_animset = cutscene::AnimSetData{};
        selected_seq = -1;
        loaded_seq = cutscene::LoadedSeq{};
        active = false;
        playing = false;
        frame = 0.0f;
    }

    void clear_all()
    {
        scanned = false;
        scanned_char_key.clear();
        animsets.clear();
        clear_loaded();
        status_msg.clear();
    }
};

CutscenePlayerState g_cs;  // guarded by g_mu
LARGE_INTEGER g_cs_qpc_freq{};
LARGE_INTEGER g_cs_last_qpc{};
bool g_cs_qpc_init = false;

bool save_body_poses_ini_locked()
{
    if (g_poses_path.empty()) return false;
    FILE* fp = _wfopen(g_poses_path.c_str(), L"w");
    if (!fp) return false;

    fprintf(fp, "# Drakengard 3 Photo Mode - Full-Body Cutscene Poses\n");
    fprintf(fp, "# Format: [CharacterKey:PoseName]\n");
    fprintf(fp, "# BoneName = qx qy qz qw [dp_x dp_y dp_z]  (UE3 FBoneAtom local space)\n\n");

    for (const auto& def : g_body_poses) {
        fprintf(fp, "[%s:%s]\n", def.char_key.c_str(), def.name.c_str());
        for (const auto& b : def.bones) {
            if (b.has_dp) {
                fprintf(fp, "%s = %.6f %.6f %.6f %.6f %.4f %.4f %.4f\n",
                        b.bone_name.c_str(),
                        (double)b.rot[0], (double)b.rot[1], (double)b.rot[2], (double)b.rot[3],
                        (double)b.dp_ue[0], (double)b.dp_ue[1], (double)b.dp_ue[2]);
            } else {
                fprintf(fp, "%s = %.6f %.6f %.6f %.6f\n",
                        b.bone_name.c_str(),
                        (double)b.rot[0], (double)b.rot[1], (double)b.rot[2], (double)b.rot[3]);
            }
        }
        fprintf(fp, "\n");
    }
    fclose(fp);
    return true;
}

bool load_body_poses_ini_locked()
{
    g_body_poses.clear();
    if (g_poses_path.empty()) return false;
    FILE* fp = _wfopen(g_poses_path.c_str(), L"r");
    if (!fp) return false;

    auto trim = [](std::string s) {
        size_t a = 0;
        while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
        size_t b = s.size();
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
        return s.substr(a, b - a);
    };

    BodyPoseDef* cur = nullptr;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        std::string s(line);
        const size_t cmt = s.find_first_of("#;");
        if (cmt != std::string::npos) s.resize(cmt);
        s = trim(std::move(s));
        if (s.empty()) continue;

        if (s.front() == '[' && s.back() == ']') {
            const std::string sec = trim(s.substr(1, s.size() - 2));
            const size_t colon = sec.find(':');
            if (colon != std::string::npos && colon > 0 && colon + 1 < sec.size()) {
                BodyPoseDef def{};
                def.char_key = trim(sec.substr(0, colon));
                def.name = trim(sec.substr(colon + 1));
                g_body_poses.push_back(std::move(def));
                cur = &g_body_poses.back();
            } else {
                cur = nullptr;
            }
            continue;
        }

        if (!cur) continue;
        const size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        const std::string bname = trim(s.substr(0, eq));
        const std::string vals = trim(s.substr(eq + 1));
        if (bname.empty()) continue;

        BodyPoseBone b{};
        b.bone_name = bname;
        const int n = sscanf(vals.c_str(), "%f %f %f %f %f %f %f",
                             &b.rot[0], &b.rot[1], &b.rot[2], &b.rot[3],
                             &b.dp_ue[0], &b.dp_ue[1], &b.dp_ue[2]);
        if (n == 4 || n == 7) {
            b.has_dp = (n == 7);
            cur->bones.push_back(std::move(b));
        }
    }
    fclose(fp);
    return true;
}

struct EditorState {
    bool open = false;
    bool solo_preview = true;
    bool is_modified = false;
    std::string char_key;
    std::string pose_name;
    FaceBoneEdit bones[facefx::FB_Count] = {};
    FaceBoneEdit stock_bones[facefx::FB_Count] = {};
};
EditorState g_editor;  // guarded by g_mu
static_assert(kFaceBoneCount == facefx::FB_Count, "kFaceBoneCount must match facefx::FB_Count");

std::wstring g_game_root;
bool g_game_root_init = false;

void ensure_game_root()
{
    if (g_game_root_init) return;
    g_game_root_init = true;

    wchar_t exe_path[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) == 0) return;

    // Strip "\Binaries\Win64\Sqex03Game.exe" -> "<game_root>\"
    std::wstring p(exe_path);
    for (int strip = 0; strip < 3; strip++) {
        const size_t slash = p.find_last_of(L"\\/");
        if (slash == std::wstring::npos) return;
        p.resize(slash);
    }
    p.push_back(L'\\');
    g_game_root = p;
}

bool g_demo_1eye_tried = false;
bool g_demo_2eye_tried = false;
facefx::PoseLibrary g_demo_1eye;
facefx::PoseLibrary g_demo_2eye;

bool g_native_tried[static_cast<int>(CharId::Count)] = {};
facefx::PoseLibrary g_native_libs[static_cast<int>(CharId::Count)];

const facefx::PoseLibrary* get_demo_library(bool two_eyes)
{
    ensure_game_root();
    if (g_game_root.empty()) return nullptr;

    if (!two_eyes) {
        if (!g_demo_1eye_tried) {
            g_demo_1eye_tried = true;
            const std::wstring path = g_game_root + L"Sqex03Game\\CookedPCConsole\\PL_ALL_SF.upk";
            std::string err;
            const ULONGLONG t0 = GetTickCount64();
            if (facefx::load_facefx_from_upk(path.c_str(), "PL_00_demo_FaceFX_Asset", g_demo_1eye, &err)) {
                log_printf("[ue3/face] Loaded PL_00_demo_FaceFX_Asset (%zu poses, %llums)",
                           g_demo_1eye.poses.size(), (unsigned long long)(GetTickCount64() - t0));
            } else {
                log_printf("[ue3/face] Warning: Failed to load PL_00_demo_FaceFX_Asset: %s", err.c_str());
            }
        }
        return g_demo_1eye.poses.empty() ? nullptr : &g_demo_1eye;
    }

    if (!g_demo_2eye_tried) {
        g_demo_2eye_tried = true;
        const std::wstring path = g_game_root + L"Sqex03Game\\CookedPCConsole\\BG00_20_M0020_E0900_SP.umap";
        std::string err;
        const ULONGLONG t0 = GetTickCount64();
        if (facefx::load_facefx_from_upk(path.c_str(), "PL_01_NO_L_ARM_FaceFX_Asset", g_demo_2eye, &err)) {
            log_printf("[ue3/face] Loaded PL_01_NO_L_ARM_FaceFX_Asset (%zu poses, %llums)",
                       g_demo_2eye.poses.size(), (unsigned long long)(GetTickCount64() - t0));
        } else {
            log_printf("[ue3/face] Warning: Failed to load PL_01_NO_L_ARM_FaceFX_Asset: %s (falling back to PL_00_demo)",
                       err.c_str());
        }
    }
    if (!g_demo_2eye.poses.empty()) return &g_demo_2eye;
    return get_demo_library(false);
}

// SEH helper: try reading live UFaceFXAsset::RawFaceFXActorBytes directly from RAM
bool read_live_facefx_bytes(void* skel_mesh, const uint8_t** out_data, size_t* out_size)
{
    *out_data = nullptr;
    *out_size = 0;
    const auto& off = offsets();
    if (!is_valid_uobject(skel_mesh) || off.skel_mesh_facefx_asset_off < 0 || off.facefx_raw_actor_bytes_off < 0)
        return false;

    __try {
        void* ffx_asset = nullptr;
        memcpy(&ffx_asset, reinterpret_cast<const uint8_t*>(skel_mesh) + off.skel_mesh_facefx_asset_off,
               sizeof(ffx_asset));
        if (!is_valid_uobject(ffx_asset)) return false;

        TArray<uint8_t> raw{};
        memcpy(&raw, reinterpret_cast<const uint8_t*>(ffx_asset) + off.facefx_raw_actor_bytes_off, sizeof(raw));
        if (!ptr_plausible_unaligned(raw.Data) || raw.Count < 64 || raw.Count > 4 * 1024 * 1024) return false;
        *out_data = raw.Data;
        *out_size = static_cast<size_t>(raw.Count);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const facefx::PoseLibrary* get_native_library(CharId cid, void* skel_mesh, facefx::PoseLibrary& live_buf)
{
    // Prefer the equipped SkeletalMesh's own live UFaceFXAsset in RAM if RawFaceFXActorBytes is populated
    const uint8_t* raw_data = nullptr;
    size_t raw_size = 0;
    if (read_live_facefx_bytes(skel_mesh, &raw_data, &raw_size)) {
        std::string err;
        if (facefx::parse_facb(raw_data, raw_size, live_buf, &err)) {
            log_printf("[ue3/face] Parsed live UFaceFXAsset '%s' from RAM (%zu poses, 2eye_blink=%d)",
                       live_buf.actor_name.c_str(), live_buf.poses.size(), live_buf.has_right_eye_blink ? 1 : 0);
            return &live_buf;
        }
    }

    const int idx = static_cast<int>(cid);
    if (idx <= 0 || idx >= static_cast<int>(CharId::Count)) return nullptr;
    const auto& desc = kCharTable[idx];
    if (!desc.native_rel_path || !desc.native_export) return nullptr;

    if (!g_native_tried[idx]) {
        g_native_tried[idx] = true;
        ensure_game_root();
        if (!g_game_root.empty()) {
            const std::wstring path = g_game_root + desc.native_rel_path;
            std::string err;
            if (facefx::load_facefx_from_upk(path.c_str(), desc.native_export, g_native_libs[idx], &err)) {
                log_printf("[ue3/face] Loaded native %s from disk (%zu poses, 2eye_blink=%d)",
                           desc.native_export, g_native_libs[idx].poses.size(),
                           g_native_libs[idx].has_right_eye_blink ? 1 : 0);
            } else {
                log_printf("[ue3/face] Warning: Failed loading native %s: %s", desc.native_export, err.c_str());
            }
        }
    }
    return g_native_libs[idx].poses.empty() ? nullptr : &g_native_libs[idx];
}

CharId detect_character(void* pawn, const char* skel_name)
{
    char pawn_cls[96] = {};
    if (is_valid_uobject(pawn)) {
        if (void* cls = get_obj_class(pawn)) {
            get_obj_name(cls, pawn_cls, sizeof(pawn_cls));
        }
    }

    if (str_icontains(pawn_cls, "Dragon") || str_icontains(skel_name, "dr_0") || str_icontains(skel_name, "dr0"))
        return CharId::Dragon;
    if (str_icontains(pawn_cls, "SS00") || str_icontains(skel_name, "ss_000")) return CharId::One;
    if (str_icontains(pawn_cls, "SS01") || str_icontains(skel_name, "ss_001")) return CharId::BrotherOne;
    if (str_icontains(pawn_cls, "SS02") || str_icontains(skel_name, "ss_002")) return CharId::Two;
    if (str_icontains(pawn_cls, "SS03") || str_icontains(skel_name, "ss_003")) return CharId::Three;
    if (str_icontains(pawn_cls, "SS04") || str_icontains(skel_name, "ss_004")) return CharId::Four;
    if (str_icontains(pawn_cls, "SS05") || str_icontains(skel_name, "ss_005")) return CharId::Five;
    if (str_icontains(skel_name, "pl_01")) return CharId::ZeroPrologue;
    if (str_icontains(skel_name, "pl_00") || str_icontains(pawn_cls, "PawnPlayer")) return CharId::Zero;
    return CharId::Unknown;
}

// ============================================================================
// Scanned character rig & evaluation state (game thread only)
// ============================================================================

constexpr int kMaxWinkTargets = 8;
constexpr int kMaxActivePoses = 16;

struct RigBoneRef {
    std::string name;
    int32_t idx = -1;
    float ref_pos_ue[3] = {};
};

struct ScannedRig {
    void* mesh_comp = nullptr;
    void* skel_mesh = nullptr;
    void* anim_tree = nullptr;
    void* root_morph_node = nullptr;

    CharId char_id = CharId::Unknown;
    bool two_eyes = false;
    bool unsupported_pawn = false;
    char skel_name[64] = {};

    int root_bone_idx = -1;
    int head_bone_idx = -1;
    int bone_idx[facefx::FB_Count];
    float ref_pos_ue[facefx::FB_Count][3];
    float ref_rot_ue[facefx::FB_Count][4];  // FQuat (x, y, z, w)
    float ref_rot_fx[facefx::FB_Count][4];  // FxQuat (w, x, y, z)
    int facial_bones_found = 0;
    float mcenter_len = 0.0f;
    std::vector<RigBoneRef> all_bones;

    void* wink_targets[kMaxWinkTargets] = {};
    int wink_target_count = 0;

    facefx::PoseLibrary live_native_buf;
    const facefx::PoseLibrary* demo_lib = nullptr;
    const facefx::PoseLibrary* native_lib = nullptr;

    void clear()
    {
        mesh_comp = nullptr;
        skel_mesh = nullptr;
        anim_tree = nullptr;
        root_morph_node = nullptr;
        char_id = CharId::Unknown;
        two_eyes = false;
        unsupported_pawn = false;
        skel_name[0] = '\0';
        root_bone_idx = -1;
        head_bone_idx = -1;
        for (int i = 0; i < facefx::FB_Count; i++) {
            bone_idx[i] = -1;
            ref_pos_ue[i][0] = ref_pos_ue[i][1] = ref_pos_ue[i][2] = 0.0f;
            ref_rot_ue[i][0] = ref_rot_ue[i][1] = ref_rot_ue[i][2] = 0.0f;
            ref_rot_ue[i][3] = 1.0f;
            ref_rot_fx[i][0] = 1.0f;
            ref_rot_fx[i][1] = ref_rot_fx[i][2] = ref_rot_fx[i][3] = 0.0f;
        }
        facial_bones_found = 0;
        mcenter_len = 0.0f;
        all_bones.clear();
        wink_target_count = 0;
        for (int i = 0; i < kMaxWinkTargets; i++) wink_targets[i] = nullptr;
        live_native_buf = facefx::PoseLibrary{};
        demo_lib = nullptr;
        native_lib = nullptr;
    }
};

struct ActivePoseEntry {
    facefx::PoseData pose;
    float weight = 0.0f;
};

struct ResolvedBodyBone {
    int32_t bone_idx = -1;
    float rot[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    float pos_ue[3] = {};
    bool has_pos = false;
};

struct EvalFaceState {
    bool active = false;
    bool body_pose_active = false;
    bool char_yaw_active = false;
    bool face_active = false;
    bool head_active = false;
    bool suppress_cloth_physics = false;
    bool two_eyes = false;
    float eyes_close = 0.0f;
    float char_yaw_deg = 0.0f;
    float head_yaw_deg = 0.0f;
    float head_pitch_deg = 0.0f;
    float head_roll_deg = 0.0f;
    int pose_count = 0;
    ActivePoseEntry poses[kMaxActivePoses] = {};
    std::vector<ResolvedBodyBone> body_bones;
};

std::mutex g_mu;
FaceParams g_params{};
FaceUiStatus g_status{};
std::atomic<uint64_t> g_params_gen{ 0 };
std::atomic<bool> g_req_exit_flush{ false };

ScannedRig g_rig{};
EvalFaceState g_eval{};
uint64_t g_applied_gen = 0;
bool g_was_active = false;
float g_look_yaw = 0.0f;
float g_look_pitch = 0.0f;
bool g_look_valid = false;
float g_head_look_yaw = 0.0f;
float g_head_look_pitch = 0.0f;
bool g_head_look_valid = false;
float g_head_applied_q[4] = { 1.0f, 0.0f, 0.0f, 0.0f };  // Last q_delta written to HEAD atom (w, x, y, z)

// ============================================================================
// Hooks: UAnimTree::GetBoneAtoms & UAnimTree::GetActiveMorphs
// ============================================================================

using FnGetBoneAtoms = void(__fastcall*)(void* anim_node, TArray<FBoneAtom>* atoms, void* required_bones,
                                         void* out_root_motion, void* b_has_root_motion, void* out_curve);
using FnGetActiveMorphs = void(__fastcall*)(void* obj, TArray<FActiveMorph>* out_morphs);
using FnMallocRealloc = void*(__fastcall*)(void* fmalloc, void* original, size_t count, uint32_t alignment);

constexpr int kMaxBoneHookSlots = 8;
void* g_bone_hook_targets[kMaxBoneHookSlots] = {};
FnGetBoneAtoms g_bone_hook_origs[kMaxBoneHookSlots] = {};

FnGetActiveMorphs g_orig_animtree_get_active_morphs = nullptr;
bool g_animtree_morph_hooked = false;

constexpr int kMaxMorphHookSlots = 4;
void* g_morph_hook_targets[kMaxMorphHookSlots] = {};
FnGetActiveMorphs g_morph_hook_origs[kMaxMorphHookSlots] = {};

struct ClothOverrideState {
    void* mesh_comp = nullptr;
    bool active = false;
    bool has_saved_blend = false;
    bool has_saved_dyn_blend = false;
    float saved_blend_weight = 0.0f;
    float saved_dyn_blend_weight = 0.0f;
};

ClothOverrideState g_cloth_override{};

bool is_valid_rig_mesh(void* mesh_comp);

void safe_set_ignore_controllers(void* mesh_comp, int32_t value)
{
    const auto& off = offsets();
    if (off.skel_comp_ignore_controllers_off < 0 || !is_valid_uobject(mesh_comp)) return;
    __try {
        memcpy(reinterpret_cast<uint8_t*>(mesh_comp) + off.skel_comp_ignore_controllers_off, &value, sizeof(value));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void safe_zero_cloth_blend_weights(void* mesh_comp)
{
    const auto& off = offsets();
    if (!is_valid_uobject(mesh_comp)) return;
    const float zero = 0.0f;
    __try {
        if (off.skel_comp_cloth_blend_weight_off >= 0) {
            memcpy(reinterpret_cast<uint8_t*>(mesh_comp) + off.skel_comp_cloth_blend_weight_off, &zero, sizeof(zero));
        }
        if (off.skel_comp_cloth_dyn_blend_weight_off >= 0) {
            memcpy(reinterpret_cast<uint8_t*>(mesh_comp) + off.skel_comp_cloth_dyn_blend_weight_off, &zero,
                   sizeof(zero));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void restore_cloth_override()
{
    if (!g_cloth_override.active) return;
    void* mc = g_cloth_override.mesh_comp;
    const auto& off = offsets();
    if (is_valid_uobject(mc)) {
        __try {
            if (g_cloth_override.has_saved_blend && off.skel_comp_cloth_blend_weight_off >= 0) {
                memcpy(reinterpret_cast<uint8_t*>(mc) + off.skel_comp_cloth_blend_weight_off,
                       &g_cloth_override.saved_blend_weight, sizeof(float));
            }
            if (g_cloth_override.has_saved_dyn_blend && off.skel_comp_cloth_dyn_blend_weight_off >= 0) {
                memcpy(reinterpret_cast<uint8_t*>(mc) + off.skel_comp_cloth_dyn_blend_weight_off,
                       &g_cloth_override.saved_dyn_blend_weight, sizeof(float));
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    g_cloth_override = ClothOverrideState{};
}

void apply_cloth_override(void* mesh_comp)
{
    if (!is_valid_uobject(mesh_comp)) return;
    if (g_cloth_override.active && g_cloth_override.mesh_comp != mesh_comp) {
        restore_cloth_override();
    }
    const auto& off = offsets();
    if (!g_cloth_override.active) {
        g_cloth_override.mesh_comp = mesh_comp;
        g_cloth_override.active = true;
        __try {
            if (off.skel_comp_cloth_blend_weight_off >= 0) {
                memcpy(&g_cloth_override.saved_blend_weight,
                       reinterpret_cast<const uint8_t*>(mesh_comp) + off.skel_comp_cloth_blend_weight_off,
                       sizeof(float));
                g_cloth_override.has_saved_blend = true;
            }
            if (off.skel_comp_cloth_dyn_blend_weight_off >= 0) {
                memcpy(&g_cloth_override.saved_dyn_blend_weight,
                       reinterpret_cast<const uint8_t*>(mesh_comp) + off.skel_comp_cloth_dyn_blend_weight_off,
                       sizeof(float));
                g_cloth_override.has_saved_dyn_blend = true;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_cloth_override = ClothOverrideState{};
            return;
        }
    }
    safe_zero_cloth_blend_weights(mesh_comp);
}

void reset_head_applied_quat()
{
    g_head_applied_q[0] = 1.0f;
    g_head_applied_q[1] = g_head_applied_q[2] = g_head_applied_q[3] = 0.0f;
}

void apply_head_rotation(TArray<FBoneAtom>* atoms)
{
    const int idx = g_rig.head_bone_idx;
    if (!g_eval.head_active || idx < 0 || idx >= atoms->Count) {
        reset_head_applied_quat();
        return;
    }

    float q_delta[4] = {};
    build_head_delta_quat_wxyz(g_eval.head_yaw_deg, g_eval.head_pitch_deg, g_eval.head_roll_deg, q_delta);

    FBoneAtom& atom = atoms->Data[idx];
    // FBoneAtom::rot is UE3 FQuat (x, y, z, w) -> convert to (w, x, y, z)
    float q_anim[4] = { atom.rot[3], atom.rot[0], atom.rot[1], atom.rot[2] };
    qnormalize_wxyz(q_anim);

    // Row-vector UE3 convention: M(q_anim * q_delta) = M(q_delta) * M(q_anim),
    // applying q_delta in HEAD's own local axes before transforming into NECK space.
    float q_final[4] = {};
    qmul_wxyz(q_anim, q_delta, q_final);
    qnormalize_wxyz(q_final);

    const float dot = q_final[0] * q_anim[0] + q_final[1] * q_anim[1] +
                      q_final[2] * q_anim[2] + q_final[3] * q_anim[3];
    if (dot < 0.0f) {
        q_final[0] = -q_final[0];
        q_final[1] = -q_final[1];
        q_final[2] = -q_final[2];
        q_final[3] = -q_final[3];
    }

    atom.rot[0] = q_final[1];
    atom.rot[1] = q_final[2];
    atom.rot[2] = q_final[3];
    atom.rot[3] = q_final[0];

    memcpy(g_head_applied_q, q_delta, sizeof(g_head_applied_q));
}

void apply_body_pose(TArray<FBoneAtom>* atoms)
{
    if (!g_eval.body_pose_active || g_eval.body_bones.empty()) return;
    for (const auto& b : g_eval.body_bones) {
        if (b.bone_idx < 0 || b.bone_idx >= atoms->Count) continue;
        FBoneAtom& atom = atoms->Data[b.bone_idx];
        atom.rot[0] = b.rot[0];
        atom.rot[1] = b.rot[1];
        atom.rot[2] = b.rot[2];
        atom.rot[3] = b.rot[3];
        if (b.has_pos) {
            atom.trans[0] = b.pos_ue[0];
            atom.trans[1] = b.pos_ue[1];
            atom.trans[2] = b.pos_ue[2];
        }
    }
}

void apply_char_yaw(TArray<FBoneAtom>* atoms)
{
    const int idx = g_rig.root_bone_idx;
    if (!g_eval.char_yaw_active || idx < 0 || idx >= atoms->Count) return;

    const float half = g_eval.char_yaw_deg * kDegToRad * 0.5f;
    const float q_yaw_z[4] = { cosf(half), 0.0f, 0.0f, sinf(half) };

    FBoneAtom& atom = atoms->Data[idx];
    float q_root[4] = { atom.rot[3], atom.rot[0], atom.rot[1], atom.rot[2] };
    qnormalize_wxyz(q_root);

    // UE3 row-vector convention: M(q_yaw_z * q_root) = M(q_root) * M(q_yaw_z),
    // rotating the entire character around Component/World vertical Z-axis in place.
    float q_final[4] = {};
    qmul_wxyz(q_yaw_z, q_root, q_final);
    qnormalize_wxyz(q_final);

    const float dot = q_final[0] * q_root[0] + q_final[1] * q_root[1] +
                      q_final[2] * q_root[2] + q_final[3] * q_root[3];
    if (dot < 0.0f) {
        q_final[0] = -q_final[0];
        q_final[1] = -q_final[1];
        q_final[2] = -q_final[2];
        q_final[3] = -q_final[3];
    }

    atom.rot[0] = q_final[1];
    atom.rot[1] = q_final[2];
    atom.rot[2] = q_final[3];
    atom.rot[3] = q_final[0];
}

void apply_facial_bones(TArray<FBoneAtom>* atoms)
{
    if (!g_eval.active || !atoms || !ptr_plausible(atoms->Data) || atoms->Count <= 0) return;

    // Apply full-body cutscene pose & character yaw rotation first (head & face overrides layer cleanly on top)
    apply_body_pose(atoms);
    apply_char_yaw(atoms);

    // Apply additive HEAD rotation & tilt (independent of facial expression overrides)
    apply_head_rotation(atoms);

    if (!g_eval.face_active) return;

    float dp_accum[facefx::FB_Count][3] = {};
    float dq_accum[facefx::FB_Count][4];
    for (int b = 0; b < facefx::FB_Count; b++) {
        dq_accum[b][0] = 1.0f;
        dq_accum[b][1] = dq_accum[b][2] = dq_accum[b][3] = 0.0f;
    }

    for (int pi = 0; pi < g_eval.pose_count; pi++) {
        const facefx::PoseData& pose = g_eval.poses[pi].pose;
        const float w = g_eval.poses[pi].weight;
        if (pose.deltas.empty() || w <= 1e-4f) continue;

        for (const auto& d : pose.deltas) {
            const int b = d.bone_id;
            if (b < 0 || b >= facefx::FB_Count) continue;
            if (!g_eval.two_eyes && facefx::is_right_eye_socket_bone(b)) continue;
            if (g_rig.bone_idx[b] < 0) continue;

            dp_accum[b][0] += w * d.dp_fx[0];
            dp_accum[b][1] += w * d.dp_fx[1];
            dp_accum[b][2] += w * d.dp_fx[2];

            float q_scaled[4] = {};
            qpow_wxyz(d.dq_parent_fx, w, q_scaled);
            float q_next[4] = {};
            qmul_wxyz(dq_accum[b], q_scaled, q_next);
            qnormalize_wxyz(q_next);
            memcpy(dq_accum[b], q_next, sizeof(q_next));
        }
    }

    for (int b = 0; b < facefx::FB_Count; b++) {
        if (!g_eval.two_eyes && facefx::is_right_eye_socket_bone(b)) continue;
        const int idx = g_rig.bone_idx[b];
        if (idx < 0 || idx >= atoms->Count) continue;

        FBoneAtom& atom = atoms->Data[idx];

        // Compute final rotation in FaceFX space: ref_rot_fx * dq_accum
        float final_fx[4] = {};
        qmul_wxyz(g_rig.ref_rot_fx[b], dq_accum[b], final_fx);
        qnormalize_wxyz(final_fx);

        // Convert FaceFX (w, x, y, z) -> UE3 FQuat (x, y, z, w) via Y-reflection: (fx.x, -fx.y, fx.z, fx.w)
        float ue_q[4] = { final_fx[1], -final_fx[2], final_fx[3], final_fx[0] };
        const float dot = ue_q[0] * g_rig.ref_rot_ue[b][0] + ue_q[1] * g_rig.ref_rot_ue[b][1] +
                          ue_q[2] * g_rig.ref_rot_ue[b][2] + ue_q[3] * g_rig.ref_rot_ue[b][3];
        if (dot < 0.0f) {
            ue_q[0] = -ue_q[0];
            ue_q[1] = -ue_q[1];
            ue_q[2] = -ue_q[2];
            ue_q[3] = -ue_q[3];
        }

        atom.rot[0] = ue_q[0];
        atom.rot[1] = ue_q[1];
        atom.rot[2] = ue_q[2];
        atom.rot[3] = ue_q[3];

        // Convert FaceFX translation delta -> UE3 via Y-reflection: (dx, -dy, dz)
        atom.trans[0] = g_rig.ref_pos_ue[b][0] + dp_accum[b][0];
        atom.trans[1] = g_rig.ref_pos_ue[b][1] - dp_accum[b][1];
        atom.trans[2] = g_rig.ref_pos_ue[b][2] + dp_accum[b][2];
    }
}

bool ensure_morph_capacity(TArray<FActiveMorph>* arr, int32_t needed)
{
    if (!arr) return false;
    if (needed <= arr->Max && arr->Data) return true;

    void** gm_ptr = globals().gmalloc_ptr;
    if (!gm_ptr || !ptr_plausible(*gm_ptr)) return false;
    void* gm = *gm_ptr;
    void** vtbl = nullptr;
    memcpy(&vtbl, gm, sizeof(vtbl));
    if (!ptr_plausible(vtbl)) return false;

    auto fn_realloc = reinterpret_cast<FnMallocRealloc>(vtbl[0x18 / sizeof(void*)]);
    if (!in_text_section(reinterpret_cast<void*>(fn_realloc))) return false;

    const int32_t new_max = (needed < 8) ? 8 : (needed + 4);
    void* new_data = fn_realloc(gm, arr->Data, static_cast<size_t>(new_max) * sizeof(FActiveMorph), 8);
    if (!new_data) return false;
    arr->Data = reinterpret_cast<FActiveMorph*>(new_data);
    arr->Max = new_max;
    return true;
}

void apply_facial_morphs(TArray<FActiveMorph>* out_morphs)
{
    if (!g_eval.face_active || !out_morphs || g_rig.wink_target_count <= 0) return;

    const float want = clampf(g_eval.eyes_close, 0.0f, 1.0f);

    for (int t = 0; t < g_rig.wink_target_count; t++) {
        void* tgt = g_rig.wink_targets[t];
        if (!tgt) continue;

        bool found = false;
        if (out_morphs->Data && out_morphs->Count > 0) {
            for (int32_t i = 0; i < out_morphs->Count; i++) {
                if (out_morphs->Data[i].target == tgt) {
                    out_morphs->Data[i].weight = want;
                    found = true;
                    break;
                }
            }
        }
        if (!found && want > 0.001f) {
            if (ensure_morph_capacity(out_morphs, out_morphs->Count + 1)) {
                out_morphs->Data[out_morphs->Count].target = tgt;
                out_morphs->Data[out_morphs->Count].weight = want;
                out_morphs->Count++;
            }
        }
    }
}

template <int Slot>
void __fastcall hook_get_bone_atoms(void* anim_node, TArray<FBoneAtom>* atoms, void* required_bones,
                                    void* out_root_motion, void* b_has_root_motion, void* out_curve)
{
    g_bone_hook_origs[Slot](anim_node, atoms, required_bones, out_root_motion, b_has_root_motion, out_curve);
    if (anim_node && anim_node == g_rig.anim_tree) {
        if (g_eval.active) {
            apply_facial_bones(atoms);
            if (g_eval.suppress_cloth_physics && is_valid_rig_mesh(g_rig.mesh_comp)) {
                // Skip frozen USqex03AnimSkelCtrl_Cloth / Neck SkelControls during ComposeSkeleton
                // (UpdateSkelPose clears bIgnoreControllers back to 0 right after ComposeSkeleton)
                // and keep PhysX cloth blend weights at 0 so capes/hair/sleeves use posed bone skinning.
                safe_set_ignore_controllers(g_rig.mesh_comp, 1);
                safe_zero_cloth_blend_weights(g_rig.mesh_comp);
            }
        } else {
            reset_head_applied_quat();
        }
    }
}

void* get_bone_hook_fn(int slot)
{
    switch (slot) {
        case 0: return reinterpret_cast<void*>(&hook_get_bone_atoms<0>);
        case 1: return reinterpret_cast<void*>(&hook_get_bone_atoms<1>);
        case 2: return reinterpret_cast<void*>(&hook_get_bone_atoms<2>);
        case 3: return reinterpret_cast<void*>(&hook_get_bone_atoms<3>);
        case 4: return reinterpret_cast<void*>(&hook_get_bone_atoms<4>);
        case 5: return reinterpret_cast<void*>(&hook_get_bone_atoms<5>);
        case 6: return reinterpret_cast<void*>(&hook_get_bone_atoms<6>);
        case 7: return reinterpret_cast<void*>(&hook_get_bone_atoms<7>);
        default: return nullptr;
    }
}

void ensure_bone_atoms_hooked(void* anim_tree)
{
    if (!ptr_plausible(anim_tree)) return;
    const int vtoff = globals().anim_node_get_bone_atoms_vtoff;
    if (vtoff <= 0) return;

    void** vtbl = nullptr;
    memcpy(&vtbl, anim_tree, sizeof(vtbl));
    if (!ptr_plausible(vtbl)) return;
    void* fn = vtbl[vtoff / sizeof(void*)];
    if (!in_text_section(fn)) return;

    for (int i = 0; i < kMaxBoneHookSlots; i++) {
        if (g_bone_hook_targets[i] == fn) return;
    }
    for (int i = 0; i < kMaxBoneHookSlots; i++) {
        if (g_bone_hook_targets[i] == nullptr) {
            void* detour = get_bone_hook_fn(i);
            if (MH_CreateHook(fn, detour, reinterpret_cast<void**>(&g_bone_hook_origs[i])) == MH_OK &&
                MH_EnableHook(fn) == MH_OK) {
                g_bone_hook_targets[i] = fn;
                log_printf("[ue3/face] Hooked AnimTree::GetBoneAtoms at %p (slot %d)", fn, i);
            } else {
                log_printf("[ue3/face] Warning: Failed to hook AnimTree::GetBoneAtoms at %p", fn);
            }
            return;
        }
    }
}

void __fastcall hook_animtree_get_active_morphs(void* anim_tree, TArray<FActiveMorph>* out_morphs)
{
    g_orig_animtree_get_active_morphs(anim_tree, out_morphs);
    if (g_eval.face_active && anim_tree && anim_tree == g_rig.anim_tree) {
        apply_facial_morphs(out_morphs);
    }
}

template <int Slot>
void __fastcall hook_morph_node_get_active_morphs(void* morph_node, TArray<FActiveMorph>* out_morphs)
{
    g_morph_hook_origs[Slot](morph_node, out_morphs);
    if (g_eval.face_active && morph_node && morph_node == g_rig.root_morph_node) {
        apply_facial_morphs(out_morphs);
    }
}

void* get_morph_hook_fn(int slot)
{
    switch (slot) {
        case 0: return reinterpret_cast<void*>(&hook_morph_node_get_active_morphs<0>);
        case 1: return reinterpret_cast<void*>(&hook_morph_node_get_active_morphs<1>);
        case 2: return reinterpret_cast<void*>(&hook_morph_node_get_active_morphs<2>);
        case 3: return reinterpret_cast<void*>(&hook_morph_node_get_active_morphs<3>);
        default: return nullptr;
    }
}

void ensure_morph_node_hooked(void* root_morph_node)
{
    if (g_animtree_morph_hooked || !ptr_plausible(root_morph_node)) return;
    const int vtoff = globals().morph_node_get_active_morphs_vtoff;
    if (vtoff <= 0) return;

    void** vtbl = nullptr;
    memcpy(&vtbl, root_morph_node, sizeof(vtbl));
    if (!ptr_plausible(vtbl)) return;
    void* fn = vtbl[vtoff / sizeof(void*)];
    if (!in_text_section(fn)) return;

    for (int i = 0; i < kMaxMorphHookSlots; i++) {
        if (g_morph_hook_targets[i] == fn) return;
    }
    for (int i = 0; i < kMaxMorphHookSlots; i++) {
        if (g_morph_hook_targets[i] == nullptr) {
            void* detour = get_morph_hook_fn(i);
            if (MH_CreateHook(fn, detour, reinterpret_cast<void**>(&g_morph_hook_origs[i])) == MH_OK &&
                MH_EnableHook(fn) == MH_OK) {
                g_morph_hook_targets[i] = fn;
                log_printf("[ue3/face] Hooked MorphNode::GetActiveMorphs at %p (slot %d)", fn, i);
            }
            return;
        }
    }
}

// ============================================================================
// Rig scanning & MorphTarget discovery
// ============================================================================

void collect_wink_targets_from_set(void* morph_set, ScannedRig& rig)
{
    const auto& off = offsets();
    if (!is_valid_uobject(morph_set) || off.morph_set_targets_off < 0) return;

    TArray<void*> targets{};
    memcpy(&targets, reinterpret_cast<const uint8_t*>(morph_set) + off.morph_set_targets_off, sizeof(targets));
    if (!ptr_plausible(targets.Data) || targets.Count <= 0 || targets.Count > 512) return;

    char set_name[128] = "?";
    get_obj_name(morph_set, set_name, sizeof(set_name));

    char name_buf[128];
    char existing_buf[128];
    for (int32_t i = 0; i < targets.Count && rig.wink_target_count < kMaxWinkTargets; i++) {
        void* mt = targets.Data[i];
        if (!is_valid_uobject(mt)) continue;
        if (!get_obj_name(mt, name_buf, sizeof(name_buf))) continue;
        if (str_icontains(name_buf, "Wink")) {
            bool dup = false;
            for (int k = 0; k < rig.wink_target_count; k++) {
                if (rig.wink_targets[k] == mt ||
                    (get_obj_name(rig.wink_targets[k], existing_buf, sizeof(existing_buf)) &&
                     _stricmp(existing_buf, name_buf) == 0)) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                rig.wink_targets[rig.wink_target_count++] = mt;
                log_printf("[ue3/face]   morph: %s.%s", set_name, name_buf);
            }
        }
    }
}

void* get_morph_set_base_mesh(void* morph_set)
{
    const auto& off = offsets();
    if (!is_valid_uobject(morph_set) || off.morph_set_base_mesh_off < 0) return nullptr;
    void* base_mesh = nullptr;
    memcpy(&base_mesh, reinterpret_cast<const uint8_t*>(morph_set) + off.morph_set_base_mesh_off, sizeof(base_mesh));
    return base_mesh;
}

void scan_rig_impl(void* pawn, void* mesh_comp, void* skel_mesh, void* anim_tree)
{
    const auto& off = offsets();
    const int ref_skel_off = globals().skel_mesh_ref_skeleton_off;

    g_rig.clear();
    g_rig.mesh_comp = mesh_comp;
    g_rig.skel_mesh = skel_mesh;
    g_rig.anim_tree = anim_tree;

    get_obj_name(skel_mesh, g_rig.skel_name, sizeof(g_rig.skel_name));

    g_rig.char_id = detect_character(pawn, g_rig.skel_name);
    const auto& cdesc = kCharTable[static_cast<int>(g_rig.char_id)];
    g_rig.two_eyes = cdesc.two_eyes;
    g_rig.unsupported_pawn = cdesc.unsupported;

    if (g_rig.unsupported_pawn) {
        log_printf("[ue3/face] Unsupported playable pawn (%s, skel=%s)", cdesc.display_name, g_rig.skel_name);
        return;
    }

    // 1. Scan USkeletalMesh::RefSkeleton (TArray<FMeshBone>, stride 0x50)
    if (ref_skel_off >= 0) {
        TArray<uint8_t> ref_skel{};
        memcpy(&ref_skel, reinterpret_cast<const uint8_t*>(skel_mesh) + ref_skel_off, sizeof(ref_skel));
        if (ptr_plausible(ref_skel.Data) && ref_skel.Count > 0 && ref_skel.Count < 1024) {
            char bname[128];
            for (int32_t i = 0; i < ref_skel.Count; i++) {
                const uint8_t* bone_ptr = ref_skel.Data + static_cast<size_t>(i) * kMeshBoneSize;
                FName fn{};
                memcpy(&fn, bone_ptr, sizeof(fn));
                if (!read_fname(fn, bname, sizeof(bname))) continue;

                RigBoneRef rref{};
                rref.name = bname;
                rref.idx = i;
                memcpy(rref.ref_pos_ue, bone_ptr + kMeshBonePosOff, 12);
                if (_stricmp(bname, "M_ROOT") == 0) {
                    g_rig.root_bone_idx = i;
                } else if (_stricmp(bname, "M_CENTER") == 0) {
                    g_rig.mcenter_len = sqrtf(rref.ref_pos_ue[0] * rref.ref_pos_ue[0] +
                                              rref.ref_pos_ue[1] * rref.ref_pos_ue[1] +
                                              rref.ref_pos_ue[2] * rref.ref_pos_ue[2]);
                }
                g_rig.all_bones.push_back(std::move(rref));

                if (_stricmp(bname, "HEAD") == 0) {
                    g_rig.head_bone_idx = i;
                    continue;
                }

                const int fb_id = facefx::find_facial_bone_id(bname);
                if (fb_id >= 0 && g_rig.bone_idx[fb_id] < 0) {
                    g_rig.bone_idx[fb_id] = i;
                    memcpy(g_rig.ref_rot_ue[fb_id], bone_ptr + kMeshBoneOrientOff, 16);
                    memcpy(g_rig.ref_pos_ue[fb_id], bone_ptr + kMeshBonePosOff, 12);
                    // Precompute FaceFX-space rest rotation: FxQuat(w, x, -y, z)
                    g_rig.ref_rot_fx[fb_id][0] = g_rig.ref_rot_ue[fb_id][3];
                    g_rig.ref_rot_fx[fb_id][1] = g_rig.ref_rot_ue[fb_id][0];
                    g_rig.ref_rot_fx[fb_id][2] = -g_rig.ref_rot_ue[fb_id][1];
                    g_rig.ref_rot_fx[fb_id][3] = g_rig.ref_rot_ue[fb_id][2];
                    qnormalize_wxyz(g_rig.ref_rot_fx[fb_id]);
                    g_rig.facial_bones_found++;
                }
            }
        }
    }

    // 2. Scan native Wink_* morph targets (vertex-matched to this exact mesh/costume)
    if (off.skel_comp_morph_sets_off >= 0) {
        TArray<void*> morph_sets{};
        memcpy(&morph_sets, reinterpret_cast<const uint8_t*>(mesh_comp) + off.skel_comp_morph_sets_off,
               sizeof(morph_sets));
        if (ptr_plausible(morph_sets.Data) && morph_sets.Count > 0 && morph_sets.Count < 64) {
            for (int32_t i = 0; i < morph_sets.Count; i++) {
                collect_wink_targets_from_set(morph_sets.Data[i], g_rig);
            }
        }
    }
    if (g_rig.wink_target_count == 0 && globals().objects && ptr_plausible(globals().objects->Data)) {
        char cls_buf[64];
        for (int32_t i = 0; i < globals().objects->Count; i++) {
            void* obj = globals().objects->Data[i];
            if (!ptr_plausible(obj) || (get_obj_flags(obj) & kRF_ClassDefaultObject)) continue;
            void* cls = get_obj_class(obj);
            if (!cls || !get_obj_name(cls, cls_buf, sizeof(cls_buf)) || strcmp(cls_buf, "MorphTargetSet") != 0) continue;
            if (get_morph_set_base_mesh(obj) == skel_mesh) {
                collect_wink_targets_from_set(obj, g_rig);
            }
        }
    }

    // 3. Hook AnimTree::GetBoneAtoms and optional MorphNode::GetActiveMorphs fallback
    ensure_bone_atoms_hooked(anim_tree);
    if (off.anim_tree_root_morph_nodes_off >= 0 && is_valid_uobject(anim_tree)) {
        TArray<void*> roots{};
        memcpy(&roots, reinterpret_cast<const uint8_t*>(anim_tree) + off.anim_tree_root_morph_nodes_off, sizeof(roots));
        if (ptr_plausible(roots.Data) && roots.Count > 0 && is_valid_uobject(roots.Data[0])) {
            g_rig.root_morph_node = roots.Data[0];
            ensure_morph_node_hooked(g_rig.root_morph_node);
        }
    }

    // 4. Load native per-character gameplay FaceFXAsset + hybrid cutscene FaceFXAsset
    g_rig.native_lib = get_native_library(g_rig.char_id, skel_mesh, g_rig.live_native_buf);
    if (g_rig.native_lib && g_rig.char_id == CharId::Zero && g_rig.native_lib->has_right_eye_blink) {
        // Respect modded/two-eyed Zero meshes if their live FaceFXAsset authors Blink_Right
        g_rig.two_eyes = true;
    }
    g_rig.demo_lib = get_demo_library(g_rig.two_eyes);

    log_printf("[ue3/face] Rig scanned: char=%s skel=%s eyes=%s bones=%d/%d wink_morphs=%d demo_poses=%zu native_poses=%zu",
               cdesc.display_name, g_rig.skel_name, g_rig.two_eyes ? "2-eye" : "1-eye",
               g_rig.facial_bones_found, facefx::FB_Count, g_rig.wink_target_count,
               g_rig.demo_lib ? g_rig.demo_lib->poses.size() : 0,
               g_rig.native_lib ? g_rig.native_lib->poses.size() : 0);
}

void safe_scan_rig(void* pawn, void* mesh_comp, void* skel_mesh, void* anim_tree)
{
    __try {
        scan_rig_impl(pawn, mesh_comp, skel_mesh, anim_tree);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log_printf("[ue3/face] Exception 0x%08X during rig scan", GetExceptionCode());
        g_rig.clear();
    }
}

void safe_force_skel_update(void* mesh_comp)
{
    auto fn = globals().force_skel_update;
    if (!fn || !is_valid_uobject(mesh_comp)) return;
    __try {
        fn(mesh_comp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log_printf("[ue3/face] Exception 0x%08X in ForceSkelUpdate", GetExceptionCode());
    }
}

bool is_valid_rig_mesh(void* mesh_comp)
{
    if (!is_valid_uobject(mesh_comp)) return false;
    void* cls = get_obj_class(mesh_comp);
    char cls_name[64] = {};
    if (!cls || !get_obj_name(cls, cls_name, sizeof(cls_name))) return false;
    if (!str_icontains(cls_name, "SkeletalMeshComponent")) return false;

    const auto& off = offsets();
    if (off.skel_comp_mesh_off < 0) return false;
    void* cur_skel = nullptr;
    memcpy(&cur_skel, reinterpret_cast<const uint8_t*>(mesh_comp) + off.skel_comp_mesh_off, sizeof(cur_skel));
    return cur_skel != nullptr && cur_skel == g_rig.skel_mesh && is_valid_uobject(cur_skel);
}

bool safe_get_bone_matrix(void* mesh_comp, int32_t bone_idx, FMatrix& out_m)
{
    auto fn = globals().get_bone_matrix;
    if (!fn || bone_idx < 0 || !is_valid_rig_mesh(mesh_comp)) return false;
    __try {
        fn(mesh_comp, &out_m, bone_idx);
        return isfinite(out_m.M[3][0]) && isfinite(out_m.M[3][1]) && isfinite(out_m.M[3][2]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool compute_eyes_look_at_camera(void* mesh_comp, const float cam_loc[3], float& out_yaw_deg, float& out_pitch_deg)
{
    if (!cam_loc || g_rig.head_bone_idx < 0) return false;
    if (g_rig.bone_idx[facefx::FB_L_EYE] < 0 && g_rig.bone_idx[facefx::FB_R_EYE] < 0) return false;

    FMatrix head_m{};
    if (!safe_get_bone_matrix(mesh_comp, g_rig.head_bone_idx, head_m)) return false;

    auto vlen = [](float x, float y, float z) { return sqrtf(x * x + y * y + z * z); };
    const float sx = vlen(head_m.M[0][0], head_m.M[0][1], head_m.M[0][2]);
    const float sy = vlen(head_m.M[1][0], head_m.M[1][1], head_m.M[1][2]);
    const float sz = vlen(head_m.M[2][0], head_m.M[2][1], head_m.M[2][2]);
    if (sx < 1e-4f || sy < 1e-4f || sz < 1e-4f) return false;

    const float hx[3] = { head_m.M[0][0] / sx, head_m.M[0][1] / sx, head_m.M[0][2] / sx };
    const float hy[3] = { head_m.M[1][0] / sy, head_m.M[1][1] / sy, head_m.M[1][2] / sy };
    const float hz[3] = { head_m.M[2][0] / sz, head_m.M[2][1] / sz, head_m.M[2][2] / sz };

    const float dx = cam_loc[0] - head_m.M[3][0];
    const float dy = cam_loc[1] - head_m.M[3][1];
    const float dz = cam_loc[2] - head_m.M[3][2];

    const Vec3 cam_head{
        (dx * hx[0] + dy * hx[1] + dz * hx[2]) / sx,
        (dx * hy[0] + dy * hy[1] + dz * hy[2]) / sy,
        (dx * hz[0] + dy * hz[1] + dz * hz[2]) / sz,
    };

    // Average eye center (for flower-eye Zero, use L_EYE directly)
    Vec3 eye_c{};
    if (g_rig.two_eyes && g_rig.bone_idx[facefx::FB_L_EYE] >= 0 && g_rig.bone_idx[facefx::FB_R_EYE] >= 0) {
        eye_c.x = 0.5f * (g_rig.ref_pos_ue[facefx::FB_L_EYE][0] + g_rig.ref_pos_ue[facefx::FB_R_EYE][0]);
        eye_c.y = 0.5f * (g_rig.ref_pos_ue[facefx::FB_L_EYE][1] + g_rig.ref_pos_ue[facefx::FB_R_EYE][1]);
        eye_c.z = 0.5f * (g_rig.ref_pos_ue[facefx::FB_L_EYE][2] + g_rig.ref_pos_ue[facefx::FB_R_EYE][2]);
    } else if (g_rig.bone_idx[facefx::FB_L_EYE] >= 0) {
        eye_c = { g_rig.ref_pos_ue[facefx::FB_L_EYE][0], g_rig.ref_pos_ue[facefx::FB_L_EYE][1],
                  g_rig.ref_pos_ue[facefx::FB_L_EYE][2] };
    } else {
        eye_c = { g_rig.ref_pos_ue[facefx::FB_R_EYE][0], g_rig.ref_pos_ue[facefx::FB_R_EYE][1],
                  g_rig.ref_pos_ue[facefx::FB_R_EYE][2] };
    }

    const float vx = cam_head.x - eye_c.x;
    const float vy = cam_head.y - eye_c.y;
    const float vz = cam_head.z - eye_c.z;
    const float dist = sqrtf(vx * vx + vy * vy + vz * vz);
    if (dist < 1e-3f) {
        out_yaw_deg = 0.0f;
        out_pitch_deg = 0.0f;
        return true;
    }

    // UE3 HEAD local axes: +X = char left, -Y = char up, +Z = char forward
    const float nx = vx / dist;
    const float ny = vy / dist;
    const float nz = vz / dist;

    float fade = 1.0f;
    if (nz < 0.05f) {
        fade = clampf((nz + 0.45f) / 0.50f, 0.0f, 1.0f);
    }

    const float fwd = fmaxf(nz, 0.05f);
    const float horiz = sqrtf(nx * nx + fwd * fwd);
    out_yaw_deg = clampf(atan2f(nx, fwd) * kRadToDeg, -26.0f, 26.0f) * fade;
    out_pitch_deg = clampf(atan2f(-ny, fmaxf(horiz, 0.05f)) * kRadToDeg, -22.0f, 15.0f) * fade;
    return true;
}

bool compute_head_look_at_camera(void* mesh_comp, const float cam_loc[3], float& out_yaw_deg, float& out_pitch_deg)
{
    if (!cam_loc || g_rig.head_bone_idx < 0) return false;

    FMatrix head_m{};
    if (!safe_get_bone_matrix(mesh_comp, g_rig.head_bone_idx, head_m)) return false;

    auto vlen = [](float x, float y, float z) { return sqrtf(x * x + y * y + z * z); };
    const float sx = vlen(head_m.M[0][0], head_m.M[0][1], head_m.M[0][2]);
    const float sy = vlen(head_m.M[1][0], head_m.M[1][1], head_m.M[1][2]);
    const float sz = vlen(head_m.M[2][0], head_m.M[2][1], head_m.M[2][2]);
    if (sx < 1e-4f || sy < 1e-4f || sz < 1e-4f) return false;

    const float hx[3] = { head_m.M[0][0] / sx, head_m.M[0][1] / sx, head_m.M[0][2] / sx };
    const float hy[3] = { head_m.M[1][0] / sy, head_m.M[1][1] / sy, head_m.M[1][2] / sy };
    const float hz[3] = { head_m.M[2][0] / sz, head_m.M[2][1] / sz, head_m.M[2][2] / sz };

    const float dx = cam_loc[0] - head_m.M[3][0];
    const float dy = cam_loc[1] - head_m.M[3][1];
    const float dz = cam_loc[2] - head_m.M[3][2];

    // Camera vector in the CURRENT (possibly overridden) HEAD frame
    const Vec3 cam_head_cur{
        (dx * hx[0] + dy * hx[1] + dz * hx[2]) / sx,
        (dx * hy[0] + dy * hy[1] + dz * hy[2]) / sy,
        (dx * hz[0] + dy * hz[1] + dz * hz[2]) / sz,
    };

    // Undo the last applied head delta (M_cur = M(q_applied) * M_base -> v_base = v_cur * M(q_applied))
    // so head tracking computes against the unrotated animated HEAD frame without feedback oscillation.
    const Vec3 cam_head_base = qrot_wxyz(g_head_applied_q, cam_head_cur);

    const float dist = sqrtf(cam_head_base.x * cam_head_base.x +
                             cam_head_base.y * cam_head_base.y +
                             cam_head_base.z * cam_head_base.z);
    if (dist < 1e-3f) {
        out_yaw_deg = 0.0f;
        out_pitch_deg = 0.0f;
        return true;
    }

    // UE3 HEAD local axes: +X = char left, -Y = char up, +Z = char forward
    const float nx = cam_head_base.x / dist;
    const float ny = cam_head_base.y / dist;
    const float nz = cam_head_base.z / dist;

    float fade = 1.0f;
    if (nz < -0.10f) {
        fade = clampf((nz + 0.60f) / 0.50f, 0.0f, 1.0f);
    }

    const float horiz = sqrtf(nx * nx + nz * nz);
    out_yaw_deg = clampf(atan2f(nx, nz) * kRadToDeg, -65.0f, 65.0f) * fade;
    out_pitch_deg = clampf(atan2f(-ny, fmaxf(horiz, 0.05f)) * kRadToDeg, -38.0f, 38.0f) * fade;
    return true;
}

// ============================================================================
// Build EvalFaceState from FaceParams + loaded FaceFX libraries
// ============================================================================

bool is_bone_nonzero(const FaceBoneEdit& b)
{
    return fabsf(b.pos[0]) > 1e-5f || fabsf(b.pos[1]) > 1e-5f || fabsf(b.pos[2]) > 1e-5f ||
           fabsf(b.rot_deg[0]) > 1e-3f || fabsf(b.rot_deg[1]) > 1e-3f || fabsf(b.rot_deg[2]) > 1e-3f;
}

void pose_data_to_edits(const facefx::PoseData* pd, FaceBoneEdit out_bones[facefx::FB_Count])
{
    for (int i = 0; i < facefx::FB_Count; i++) out_bones[i] = FaceBoneEdit{};
    if (!pd) return;
    for (const auto& d : pd->deltas) {
        if (d.bone_id >= facefx::FB_Count) continue;
        auto& b = out_bones[d.bone_id];
        memcpy(b.pos, d.dp_fx, sizeof(b.pos));
        facefx::quat_wxyz_to_euler_deg(d.dq_parent_fx, b.rot_deg);
        b.has_delta = is_bone_nonzero(b);
    }
}

facefx::PoseData edits_to_pose_data(const char* name, const FaceBoneEdit bones[facefx::FB_Count])
{
    facefx::PoseData pd{};
    pd.name = name ? name : "";
    for (int i = 0; i < facefx::FB_Count; i++) {
        if (!is_bone_nonzero(bones[i])) continue;
        facefx::BonePoseDelta d{};
        d.bone_id = static_cast<uint8_t>(i);
        memcpy(d.dp_fx, bones[i].pos, sizeof(d.dp_fx));
        facefx::euler_deg_to_quat_wxyz(bones[i].rot_deg, d.dq_parent_fx);
        pd.deltas.push_back(d);
    }
    return pd;
}

const facefx::PoseData* find_stock_pose(const char* name, bool native_first)
{
    if (native_first) {
        if (g_rig.native_lib) {
            if (const auto* p = g_rig.native_lib->find_pose(name)) return p;
        }
        if (g_rig.demo_lib) {
            if (const auto* p = g_rig.demo_lib->find_pose(name)) return p;
        }
        return nullptr;
    }
    if (g_rig.demo_lib) {
        if (const auto* p = g_rig.demo_lib->find_pose(name)) return p;
    }
    if (g_rig.native_lib) {
        if (const auto* p = g_rig.native_lib->find_pose(name)) return p;
    }
    return nullptr;
}

bool is_native_preferred_pose(const char* name)
{
    return name && (_stricmp(name, "Blink_Left") == 0 || _stricmp(name, "Blink_Right") == 0);
}

// Caller must hold g_mu
void load_editor_pose_locked(const char* pose_name)
{
    const char* ckey = kCharTable[static_cast<int>(g_rig.char_id)].key;
    g_editor.char_key = ckey;
    g_editor.pose_name = pose_name ? pose_name : "";
    g_editor.is_modified = false;

    const facefx::PoseData* stock = find_stock_pose(g_editor.pose_name.c_str(), is_native_preferred_pose(pose_name));
    pose_data_to_edits(stock, g_editor.stock_bones);

    auto it = g_overrides.find({ g_editor.char_key, g_editor.pose_name });
    if (it != g_overrides.end()) {
        pose_data_to_edits(&it->second, g_editor.bones);
    } else {
        memcpy(g_editor.bones, g_editor.stock_bones, sizeof(g_editor.bones));
    }
}

// Resolve pose with priority: 1) live editor draft, 2) saved per-character override, 3) stock FaceFX.
// Caller must hold g_mu.
bool resolve_pose_locked(const char* name, bool native_first, facefx::PoseData& out_pose)
{
    if (!name || !name[0]) return false;
    const char* ckey = kCharTable[static_cast<int>(g_rig.char_id)].key;

    if (g_editor.open && g_editor.char_key == ckey && _stricmp(g_editor.pose_name.c_str(), name) == 0) {
        out_pose = edits_to_pose_data(name, g_editor.bones);
        return true;
    }

    auto it = g_overrides.find({ ckey, name });
    if (it != g_overrides.end()) {
        out_pose = it->second;
        return true;
    }

    if (const facefx::PoseData* stock = find_stock_pose(name, native_first)) {
        out_pose = *stock;
        return true;
    }
    return false;
}

EvalFaceState build_eval_state(const FaceParams& p, bool look_active, float look_yaw, float look_pitch,
                               bool head_look_active, float head_look_yaw, float head_look_pitch)
{
    EvalFaceState e{};
    e.two_eyes = g_rig.two_eyes;
    e.eyes_close = clampf(p.eyes_close, 0.0f, 1.0f);

    std::lock_guard<std::mutex> lk(g_mu);

    auto add_pose_name = [&](const char* name, float weight, bool native_first = false) {
        if (!name || weight <= 1e-4f || e.pose_count >= kMaxActivePoses) return;
        facefx::PoseData pd{};
        if (resolve_pose_locked(name, native_first, pd)) {
            e.poses[e.pose_count].pose = std::move(pd);
            e.poses[e.pose_count].weight = weight;
            e.pose_count++;
        }
    };

    // When the Expression Editor is open with Solo Preview enabled, preview ONLY the pose being edited.
    if (g_editor.open && g_editor.solo_preview && !g_editor.pose_name.empty()) {
        e.eyes_close = 0.0f;
        add_pose_name(g_editor.pose_name.c_str(), 1.0f, is_native_preferred_pose(g_editor.pose_name.c_str()));
        e.face_active = true;
        e.head_active = false;
        e.active = true;
        return e;
    }

    const float expr_w = clampf(p.expression_intensity, 0.0f, 1.5f);
    switch (p.expression) {
        case FaceExpression::None:        break;
        case FaceExpression::NeutralOpen: break;
        case FaceExpression::Idle:        add_pose_name("Idle_1", expr_w); break;
        case FaceExpression::Smile1:      add_pose_name("Smile_All1", expr_w); break;
        case FaceExpression::Smile2:      add_pose_name("Smile_All2", expr_w); break;
        case FaceExpression::Laugh:       add_pose_name("Laugh_All1", expr_w); break;
        case FaceExpression::Sad:         add_pose_name("Sad_All1", expr_w); break;
        case FaceExpression::Shout:       add_pose_name("Shout_All1", expr_w); break;
        case FaceExpression::Angry:
            add_pose_name("Eye_Angry", expr_w);
            add_pose_name("Mouth_Clench", expr_w);
            break;
        case FaceExpression::Furious:
            add_pose_name("Eye_Angry", expr_w);
            add_pose_name("Mouth_Shout", expr_w);
            break;
        case FaceExpression::Disgusted:
            add_pose_name("Eye_Disgust", expr_w);
            add_pose_name("Mouth_Disgust", expr_w);
            break;
        case FaceExpression::Surprised:
            add_pose_name("Eye_Surprise", expr_w);
            add_pose_name("open", expr_w);
            break;
        case FaceExpression::Happy:
            add_pose_name("Eye_Happy", expr_w);
            add_pose_name("Mouth_Smile1", expr_w);
            break;
        case FaceExpression::Smirk:
            add_pose_name("Eye_Happy", expr_w);
            add_pose_name("Mouth_Smile3", expr_w);
            break;
        case FaceExpression::Joyful:
            add_pose_name("Eye_Happy", expr_w);
            add_pose_name("Mouth_Laugh2", expr_w);
            break;
        default: break;
    }

    // Mix & Match Eye override
    const float eye_w = clampf(p.eye_intensity, 0.0f, 1.5f);
    switch (p.eye_preset) {
        case FaceEyePreset::Happy:    add_pose_name("Eye_Happy", eye_w); break;
        case FaceEyePreset::Angry:    add_pose_name("Eye_Angry", eye_w); break;
        case FaceEyePreset::Sad:      add_pose_name("Eye_Sad", eye_w); break;
        case FaceEyePreset::Surprise: add_pose_name("Eye_Surprise", eye_w); break;
        case FaceEyePreset::Disgust:  add_pose_name("Eye_Disgust", eye_w); break;
        default: break;
    }

    // Mix & Match Mouth override
    const float mouth_w = clampf(p.mouth_intensity, 0.0f, 1.5f);
    switch (p.mouth_preset) {
        case FaceMouthPreset::Smile1:  add_pose_name("Mouth_Smile1", mouth_w); break;
        case FaceMouthPreset::Smile2:  add_pose_name("Mouth_Smile2", mouth_w); break;
        case FaceMouthPreset::Smile3:  add_pose_name("Mouth_Smile3", mouth_w); break;
        case FaceMouthPreset::Laugh1:  add_pose_name("Mouth_Laugh1", mouth_w); break;
        case FaceMouthPreset::Laugh2:  add_pose_name("Mouth_Laugh2", mouth_w); break;
        case FaceMouthPreset::Shout:   add_pose_name("Mouth_Shout", mouth_w); break;
        case FaceMouthPreset::Clench:  add_pose_name("Mouth_Clench", mouth_w); break;
        case FaceMouthPreset::Disgust: add_pose_name("Mouth_Disgust", mouth_w); break;
        default: break;
    }

    // Native per-character Blink_Left / Blink_Right
    const float bl = clampf(p.blink_left, 0.0f, 1.0f);
    if (bl > 1e-4f) {
        add_pose_name("Blink_Left", bl, true);
    }
    if (g_rig.two_eyes) {
        const float br = clampf(p.blink_right, 0.0f, 1.0f);
        if (br > 1e-4f) {
            add_pose_name("Blink_Right", br, true);
        }
    }

    // Eye Gaze (Look at Camera + manual offset) via artist-authored FaceFX gaze poses
    const float total_yaw = (look_active ? look_yaw : 0.0f) + clampf(p.gaze_x, -1.0f, 1.0f) * 24.0f;
    const float total_pitch = (look_active ? look_pitch : 0.0f) + clampf(p.gaze_y, -1.0f, 1.0f) * 20.0f;
    if (total_yaw > 0.1f) {
        add_pose_name("Eye_Right_Left_Left", clampf(total_yaw / 24.0f, 0.0f, 1.25f));
    } else if (total_yaw < -0.1f) {
        add_pose_name("Eye_Right_Left_Right", clampf(-total_yaw / 24.0f, 0.0f, 1.25f));
    }
    if (total_pitch > 0.1f) {
        add_pose_name("Eye_Up_Down_Up", clampf(total_pitch / 12.9f, 0.0f, 1.25f));
    } else if (total_pitch < -0.1f) {
        add_pose_name("Eye_Up_Down_Down", clampf(-total_pitch / 25.0f, 0.0f, 1.25f));
    }

    // Head Rotation & Tilt (Head Look at Camera + manual offsets)
    const float total_head_yaw = clampf((head_look_active ? head_look_yaw : 0.0f) + clampf(p.head_yaw, -80.0f, 80.0f),
                                        -85.0f, 85.0f);
    const float total_head_pitch = clampf(
        (head_look_active ? head_look_pitch : 0.0f) + clampf(p.head_pitch, -55.0f, 55.0f), -60.0f, 60.0f);
    const float total_head_roll = clampf(p.head_roll, -45.0f, 45.0f);
    e.head_yaw_deg = total_head_yaw;
    e.head_pitch_deg = total_head_pitch;
    e.head_roll_deg = total_head_roll;

    // Resolve live cutscene animation player OR saved full-body pose (g_mu already held)
    if (g_cs.active && !g_cs.loaded_seq.track_bones.empty() && !g_rig.all_bones.empty()) {
        const float scale_ratio =
            (g_rig.mcenter_len > 1.0f && g_cs.loaded_seq.demo_mcenter_len > 1.0f)
                ? (g_cs.loaded_seq.demo_mcenter_len / g_rig.mcenter_len)
                : 1.0f;
        std::vector<cutscene::SampledBone> sampled;
        cutscene::sample_sequence_frame(g_cs.loaded_seq, g_cs.frame, scale_ratio,
                                        static_cast<cutscene::SampleMode>(g_cs.mode), sampled);
        e.body_bones.reserve(sampled.size());
        for (const auto& sb : sampled) {
            if (!sb.bone_name) continue;
            for (const auto& rb : g_rig.all_bones) {
                if (_stricmp(rb.name.c_str(), sb.bone_name) == 0) {
                    ResolvedBodyBone r{};
                    r.bone_idx = rb.idx;
                    memcpy(r.rot, sb.rot_ue, sizeof(r.rot));
                    if (sb.has_dp) {
                        r.has_pos = true;
                        r.pos_ue[0] = rb.ref_pos_ue[0] + sb.dp_ue[0];
                        r.pos_ue[1] = rb.ref_pos_ue[1] + sb.dp_ue[1];
                        r.pos_ue[2] = rb.ref_pos_ue[2] + sb.dp_ue[2];
                    }
                    e.body_bones.push_back(r);
                    break;
                }
            }
        }
        e.body_pose_active = !e.body_bones.empty();
    } else if (p.body_pose_idx >= 0 && !g_rig.all_bones.empty()) {
        const char* ckey = kCharTable[static_cast<int>(g_rig.char_id)].key;
        int match_i = 0;
        for (const auto& def : g_body_poses) {
            if (_stricmp(def.char_key.c_str(), ckey) != 0 && _stricmp(def.char_key.c_str(), "All") != 0) continue;
            if (match_i == p.body_pose_idx) {
                e.body_bones.reserve(def.bones.size());
                for (const auto& bb : def.bones) {
                    for (const auto& rb : g_rig.all_bones) {
                        if (_stricmp(rb.name.c_str(), bb.bone_name.c_str()) == 0) {
                            ResolvedBodyBone r{};
                            r.bone_idx = rb.idx;
                            memcpy(r.rot, bb.rot, sizeof(r.rot));
                            if (bb.has_dp) {
                                r.has_pos = true;
                                r.pos_ue[0] = rb.ref_pos_ue[0] + bb.dp_ue[0];
                                r.pos_ue[1] = rb.ref_pos_ue[1] + bb.dp_ue[1];
                                r.pos_ue[2] = rb.ref_pos_ue[2] + bb.dp_ue[2];
                            }
                            e.body_bones.push_back(r);
                            break;
                        }
                    }
                }
                e.body_pose_active = !e.body_bones.empty();
                break;
            }
            match_i++;
        }
    }

    e.char_yaw_deg = clampf(p.char_yaw_deg, -180.0f, 180.0f);
    e.char_yaw_active = (g_rig.root_bone_idx >= 0) && (fabsf(e.char_yaw_deg) > 1e-3f);

    e.head_active = (g_rig.head_bone_idx >= 0) &&
                    (head_look_active || fabsf(total_head_yaw) > 1e-3f ||
                     fabsf(total_head_pitch) > 1e-3f || fabsf(total_head_roll) > 1e-3f);
    // When cutscene playback is driving the face (Full Body + Face or Face Only),
    // don't let Face tab overrides clobber the cutscene's 38 facial bones.
    const bool cs_owns_face = g_cs.active && e.body_pose_active && (g_cs.mode != CutscenePoseMode::BodyOnly);
    e.face_active = !cs_owns_face &&
                    ((p.expression != FaceExpression::None) || (e.pose_count > 0) ||
                     (e.eyes_close > 1e-4f) || look_active);
    // Suppress frozen SkelControl cloth controllers & PhysX cloth blend whenever body, yaw, or head moves
    // (leave untouched when only facial expressions / Face-Only cutscene mode are active).
    const bool body_moved = e.body_pose_active && !(g_cs.active && g_cs.mode == CutscenePoseMode::FaceOnly);
    e.suppress_cloth_physics = body_moved || e.char_yaw_active || e.head_active;
    e.active = e.body_pose_active || e.char_yaw_active || e.face_active || e.head_active;
    return e;
}

void publish_status(bool look_active, bool head_look_active)
{
    std::lock_guard<std::mutex> lk(g_mu);
    const auto& cdesc = kCharTable[static_cast<int>(g_rig.char_id)];
    g_status.unsupported_pawn = g_rig.unsupported_pawn;
    g_status.rig_ready = !g_rig.unsupported_pawn && g_rig.mesh_comp != nullptr &&
                         (g_rig.facial_bones_found > 0 || g_rig.wink_target_count > 0 || g_rig.head_bone_idx >= 0);
    g_status.two_eyes = g_rig.two_eyes;
    g_status.has_morphs = (g_rig.wink_target_count > 0);
    g_status.has_eyes = (g_rig.bone_idx[facefx::FB_L_EYE] >= 0 || g_rig.bone_idx[facefx::FB_R_EYE] >= 0) &&
                        g_rig.head_bone_idx >= 0;
    g_status.has_head = (g_rig.head_bone_idx >= 0);
    g_status.look_at_active = look_active;
    g_status.head_look_at_active = head_look_active;
    g_status.facial_bones_found = g_rig.facial_bones_found;
    g_status.wink_morphs_found = g_rig.wink_target_count;
    g_status.demo_poses_loaded = g_rig.demo_lib ? static_cast<int>(g_rig.demo_lib->poses.size()) : 0;
    g_status.native_poses_loaded = g_rig.native_lib ? static_cast<int>(g_rig.native_lib->poses.size()) : 0;

    snprintf(g_status.char_name, sizeof(g_status.char_name), "%s", cdesc.display_name);
    snprintf(g_status.skel_name, sizeof(g_status.skel_name), "%s", g_rig.skel_name);
    if (g_rig.demo_lib && g_rig.native_lib) {
        snprintf(g_status.source_label, sizeof(g_status.source_label), "%s + %s",
                 g_rig.native_lib->actor_name.c_str(), g_rig.demo_lib->actor_name.c_str());
    } else if (g_rig.demo_lib) {
        snprintf(g_status.source_label, sizeof(g_status.source_label), "%s", g_rig.demo_lib->actor_name.c_str());
    } else if (g_rig.native_lib) {
        snprintf(g_status.source_label, sizeof(g_status.source_label), "%s", g_rig.native_lib->actor_name.c_str());
    } else {
        g_status.source_label[0] = '\0';
    }
}

}  // namespace

void face_install_hooks()
{
    void* addr = globals().anim_tree_get_active_morphs_addr;
    if (addr && !g_animtree_morph_hooked) {
        if (MH_CreateHook(addr, reinterpret_cast<void*>(&hook_animtree_get_active_morphs),
                          reinterpret_cast<void**>(&g_orig_animtree_get_active_morphs)) == MH_OK &&
            MH_EnableHook(addr) == MH_OK) {
            g_animtree_morph_hooked = true;
            log_printf("[ue3/face] Hooked UAnimTree::GetActiveMorphs at %p", addr);
        } else {
            log_printf("[ue3/face] Warning: Failed to hook UAnimTree::GetActiveMorphs (will fallback to MorphNode)");
        }
    }
}

void face_remove_hooks()
{
    g_eval.active = false;
    g_eval.face_active = false;
    g_eval.head_active = false;
    g_eval.suppress_cloth_physics = false;
    restore_cloth_override();
    reset_head_applied_quat();
    if (g_animtree_morph_hooked && globals().anim_tree_get_active_morphs_addr) {
        MH_DisableHook(globals().anim_tree_get_active_morphs_addr);
        g_animtree_morph_hooked = false;
    }
    for (int i = 0; i < kMaxBoneHookSlots; i++) {
        if (g_bone_hook_targets[i]) {
            MH_DisableHook(g_bone_hook_targets[i]);
            g_bone_hook_targets[i] = nullptr;
        }
    }
    for (int i = 0; i < kMaxMorphHookSlots; i++) {
        if (g_morph_hook_targets[i]) {
            MH_DisableHook(g_morph_hook_targets[i]);
            g_morph_hook_targets[i] = nullptr;
        }
    }
    g_rig.clear();
}

void face_on_photomode_exit()
{
    face_editor_close();
    face_cutscene_stop();
    face_reset_all();
    g_req_exit_flush.store(true, std::memory_order_release);
}

bool face_get_head_world_pos(float out_pos[3])
{
    if (!out_pos) return false;
    if (g_rig.unsupported_pawn || g_rig.head_bone_idx < 0 || !is_valid_rig_mesh(g_rig.mesh_comp)) return false;
    FMatrix head_m{};
    if (!safe_get_bone_matrix(g_rig.mesh_comp, g_rig.head_bone_idx, head_m)) return false;
    out_pos[0] = head_m.M[3][0];
    out_pos[1] = head_m.M[3][1];
    out_pos[2] = head_m.M[3][2];
    return true;
}

void face_tick(void* pawn, const float cam_loc[3], bool photomode_active, bool world_frozen)
{
    const bool exit_flush = g_req_exit_flush.exchange(false, std::memory_order_acq_rel);
    if (!photomode_active && !exit_flush && !g_was_active) return;

    if (!is_reflection_ready()) return;

    const auto& off = offsets();
    if (off.pawn_mesh_off < 0 || off.skel_comp_mesh_off < 0 || off.skel_comp_anims_off < 0) return;

    void* cur_pawn = is_valid_uobject(pawn) ? pawn : find_player_pawn();
    void* mesh_comp = nullptr;
    void* skel_mesh = nullptr;
    void* anim_tree = nullptr;

    if (is_valid_uobject(cur_pawn)) {
        memcpy(&mesh_comp, reinterpret_cast<const uint8_t*>(cur_pawn) + off.pawn_mesh_off, sizeof(mesh_comp));
        if (is_valid_uobject(mesh_comp)) {
            memcpy(&skel_mesh, reinterpret_cast<const uint8_t*>(mesh_comp) + off.skel_comp_mesh_off, sizeof(skel_mesh));
            memcpy(&anim_tree, reinterpret_cast<const uint8_t*>(mesh_comp) + off.skel_comp_anims_off, sizeof(anim_tree));
            if (!is_valid_uobject(skel_mesh)) skel_mesh = nullptr;
            if (!is_valid_uobject(anim_tree)) anim_tree = nullptr;
        } else {
            mesh_comp = nullptr;
        }
    }

    bool rig_changed = false;
    if (mesh_comp != g_rig.mesh_comp || skel_mesh != g_rig.skel_mesh || anim_tree != g_rig.anim_tree) {
        restore_cloth_override();
        reset_head_applied_quat();
        g_head_look_valid = false;
        if (mesh_comp && skel_mesh && anim_tree) {
            safe_scan_rig(cur_pawn, mesh_comp, skel_mesh, anim_tree);
            // If switching to a 1-eyed character, clear right-eye blink param; reload editor pose for new char
            {
                std::lock_guard<std::mutex> lk(g_mu);
                if (!g_rig.two_eyes && g_params.blink_right != 0.0f) {
                    g_params.blink_right = 0.0f;
                    g_params_gen.fetch_add(1, std::memory_order_release);
                }
                if (g_editor.open && !g_editor.pose_name.empty()) {
                    const std::string cur_pose = g_editor.pose_name;
                    load_editor_pose_locked(cur_pose.c_str());
                    g_params_gen.fetch_add(1, std::memory_order_release);
                }
                const char* new_ckey = kCharTable[static_cast<int>(g_rig.char_id)].key;
                if (g_cs.scanned && _stricmp(g_cs.scanned_char_key.c_str(), new_ckey) != 0) {
                    g_cs.clear_all();
                    g_params.body_pose_idx = -1;
                    g_params_gen.fetch_add(1, std::memory_order_release);
                }
            }
        } else {
            g_rig.clear();
        }
        rig_changed = true;
    }

    FaceParams params{};
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        params = g_params;
        gen = g_params_gen.load(std::memory_order_acquire);
    }

    const bool rig_ok = !g_rig.unsupported_pawn && g_rig.mesh_comp != nullptr && g_rig.mesh_comp == mesh_comp &&
                        (g_rig.facial_bones_found > 0 || g_rig.wink_target_count > 0 || g_rig.head_bone_idx >= 0);

    bool dirty = (gen != g_applied_gen) || rig_changed || exit_flush;

    // Advance live cutscene playback using wall-clock dt (works even while world is frozen)
    if (rig_ok && photomode_active) {
        if (!g_cs_qpc_init) {
            QueryPerformanceFrequency(&g_cs_qpc_freq);
            QueryPerformanceCounter(&g_cs_last_qpc);
            g_cs_qpc_init = true;
        }
        LARGE_INTEGER now_qpc{};
        QueryPerformanceCounter(&now_qpc);
        float dt = (g_cs_qpc_freq.QuadPart > 0)
                       ? static_cast<float>(now_qpc.QuadPart - g_cs_last_qpc.QuadPart) /
                             static_cast<float>(g_cs_qpc_freq.QuadPart)
                       : 0.0f;
        g_cs_last_qpc = now_qpc;
        if (dt < 0.0f) dt = 0.0f;
        if (dt > 0.1f) dt = 0.1f;

        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cs.active && g_cs.playing && g_cs.loaded_seq.num_frames > 1) {
            const float max_f = static_cast<float>(g_cs.loaded_seq.num_frames - 1);
            float fps = (g_cs.loaded_seq.length > 1e-3f) ? (max_f / g_cs.loaded_seq.length) : 30.0f;
            fps = clampf(fps, 1.0f, 120.0f);
            g_cs.frame += dt * fps * g_cs.speed;
            if (g_cs.frame >= max_f) {
                if (g_cs.loop) {
                    g_cs.frame = fmodf(g_cs.frame, max_f);
                } else {
                    g_cs.frame = max_f;
                    g_cs.playing = false;
                }
            } else if (g_cs.frame < 0.0f) {
                g_cs.frame = 0.0f;
            }
            dirty = true;
        }
    } else {
        g_cs_qpc_init = false;
    }

    bool head_look_active = false;
    if (rig_ok && params.head_look_at_camera && cam_loc) {
        float hyaw = 0.0f, hpitch = 0.0f;
        if (compute_head_look_at_camera(mesh_comp, cam_loc, hyaw, hpitch)) {
            head_look_active = true;
            if (!g_head_look_valid || fabsf(hyaw - g_head_look_yaw) > 0.08f ||
                fabsf(hpitch - g_head_look_pitch) > 0.08f) {
                g_head_look_yaw = hyaw;
                g_head_look_pitch = hpitch;
                g_head_look_valid = true;
                dirty = true;
            }
        }
    } else if (g_head_look_valid) {
        g_head_look_valid = false;
        dirty = true;
    }

    bool look_active = false;
    if (rig_ok && params.look_at_camera && cam_loc) {
        float yaw = 0.0f, pitch = 0.0f;
        if (compute_eyes_look_at_camera(mesh_comp, cam_loc, yaw, pitch)) {
            look_active = true;
            if (!g_look_valid || fabsf(yaw - g_look_yaw) > 0.08f || fabsf(pitch - g_look_pitch) > 0.08f) {
                g_look_yaw = yaw;
                g_look_pitch = pitch;
                g_look_valid = true;
                dirty = true;
            }
        }
    } else if (g_look_valid) {
        g_look_valid = false;
        dirty = true;
    }

    if (rig_ok) {
        g_eval = build_eval_state(params, look_active, g_look_yaw, g_look_pitch,
                                  head_look_active, g_head_look_yaw, g_head_look_pitch);
    } else {
        g_eval.active = false;
        g_eval.body_pose_active = false;
        g_eval.char_yaw_active = false;
        g_eval.body_bones.clear();
        g_eval.face_active = false;
        g_eval.head_active = false;
        g_eval.suppress_cloth_physics = false;
    }

    const bool was_cloth_suppressed = g_cloth_override.active;
    if (rig_ok && g_eval.suppress_cloth_physics) {
        apply_cloth_override(mesh_comp);
    } else if (g_cloth_override.active) {
        restore_cloth_override();
    }
    if (was_cloth_suppressed != g_cloth_override.active) {
        dirty = true;
    }

    if (photomode_active || exit_flush) {
        publish_status(look_active, head_look_active);
    }

    const bool need_flush = rig_ok && dirty && (g_eval.active || g_was_active || was_cloth_suppressed || exit_flush);
    if (need_flush && (world_frozen || exit_flush)) {
        safe_force_skel_update(mesh_comp);
    }

    g_applied_gen = gen;
    g_was_active = g_eval.active;

    if (!photomode_active && !g_eval.active) {
        reset_head_applied_quat();
        g_head_look_valid = false;
        g_rig.clear();
    }
}

}  // namespace ue3

FaceParams face_get_params()
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    return ue3::g_params;
}

void face_set_params(const FaceParams& params)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    ue3::g_params = params;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

void face_reset_overrides()
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    const FaceExpression keep_expr = ue3::g_params.expression;
    const float keep_int = ue3::g_params.expression_intensity;
    const int32_t keep_body = ue3::g_params.body_pose_idx;
    const float keep_yaw = ue3::g_params.char_yaw_deg;
    ue3::g_params = FaceParams{};
    ue3::g_params.expression = keep_expr;
    ue3::g_params.expression_intensity = keep_int;
    ue3::g_params.body_pose_idx = keep_body;
    ue3::g_params.char_yaw_deg = keep_yaw;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

void face_reset_all()
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    ue3::g_params = FaceParams{};
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

FaceUiStatus face_get_status()
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    return ue3::g_status;
}

void face_init(const wchar_t* exe_dir, bool editor_enabled)
{
    ue3::g_editor_enabled.store(editor_enabled, std::memory_order_release);
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    const std::wstring base_dir = (exe_dir && exe_dir[0]) ? exe_dir : L".";
    ue3::g_overrides_path = base_dir + L"\\dod3_face_overrides.ini";
    ue3::g_poses_path = base_dir + L"\\dod3_poses.ini";
    std::string err;
    if (facefx::load_overrides_ini(ue3::g_overrides_path.c_str(), ue3::g_overrides, &err)) {
        log_printf("[ue3/face] Loaded %zu pose override(s) from dod3_face_overrides.ini (editor=%d)",
                   ue3::g_overrides.size(), editor_enabled ? 1 : 0);
    } else if (editor_enabled) {
        log_printf("[ue3/face] Face Expression Editor enabled (no dod3_face_overrides.ini yet)");
    }
    if (ue3::load_body_poses_ini_locked()) {
        log_printf("[ue3/face] Loaded %zu full-body pose(s) from dod3_poses.ini", ue3::g_body_poses.size());
    }
}

int face_body_pose_count()
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    const char* ckey = ue3::kCharTable[static_cast<int>(ue3::g_rig.char_id)].key;
    int cnt = 0;
    for (const auto& def : ue3::g_body_poses) {
        if (_stricmp(def.char_key.c_str(), ckey) == 0 || _stricmp(def.char_key.c_str(), "All") == 0) cnt++;
    }
    return cnt;
}

bool face_body_pose_name(int index, char* out, size_t out_sz)
{
    if (!out || out_sz == 0) return false;
    out[0] = '\0';
    if (index < 0) return false;
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    const char* ckey = ue3::kCharTable[static_cast<int>(ue3::g_rig.char_id)].key;
    int match_i = 0;
    for (const auto& def : ue3::g_body_poses) {
        if (_stricmp(def.char_key.c_str(), ckey) != 0 && _stricmp(def.char_key.c_str(), "All") != 0) continue;
        if (match_i == index) {
            snprintf(out, out_sz, "%s", def.name.c_str());
            return true;
        }
        match_i++;
    }
    return false;
}

int face_reload_body_poses()
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    ue3::load_body_poses_ini_locked();
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
    log_printf("[ue3/face] Reloaded %zu full-body pose(s) from dod3_poses.ini", ue3::g_body_poses.size());
    return static_cast<int>(ue3::g_body_poses.size());
}

void face_cutscene_rescan()
{
    ue3::ensure_game_root();
    std::string ckey;
    std::wstring root;
    {
        std::lock_guard<std::mutex> lk(ue3::g_mu);
        ckey = ue3::kCharTable[static_cast<int>(ue3::g_rig.char_id)].key;
        root = ue3::g_game_root;
    }

    std::vector<cutscene::AnimSetRef> found;
    if (!root.empty() && !ckey.empty() && _stricmp(ckey.c_str(), "Unknown") != 0) {
        cutscene::scan_character_animsets(root.c_str(), ckey.c_str(), found);
    }

    std::lock_guard<std::mutex> lk(ue3::g_mu);
    ue3::g_cs.clear_loaded();
    ue3::g_cs.scanned = true;
    ue3::g_cs.scanned_char_key = ckey;
    ue3::g_cs.animsets = std::move(found);
    char buf[128];
    snprintf(buf, sizeof(buf), "Found %zu cutscene AnimSet(s) for %s", ue3::g_cs.animsets.size(), ckey.c_str());
    ue3::g_cs.status_msg = buf;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
    log_printf("[ue3/face] %s", buf);
}

void face_cutscene_ensure_scanned()
{
    bool need = false;
    {
        std::lock_guard<std::mutex> lk(ue3::g_mu);
        const char* ckey = ue3::kCharTable[static_cast<int>(ue3::g_rig.char_id)].key;
        if (!ue3::g_cs.scanned || _stricmp(ue3::g_cs.scanned_char_key.c_str(), ckey) != 0) {
            need = true;
        }
    }
    if (need) face_cutscene_rescan();
}

CutscenePlayerStatus face_cutscene_get_status()
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    CutscenePlayerStatus s{};
    s.scanned = ue3::g_cs.scanned;
    s.active = ue3::g_cs.active;
    s.playing = ue3::g_cs.playing;
    s.loop = ue3::g_cs.loop;
    s.mode = ue3::g_cs.mode;
    s.animset_count = static_cast<int>(ue3::g_cs.animsets.size());
    s.selected_animset = ue3::g_cs.selected_animset;
    s.seq_count = static_cast<int>(ue3::g_cs.cur_animset.sequences.size());
    s.selected_seq = ue3::g_cs.selected_seq;
    s.num_frames = ue3::g_cs.loaded_seq.num_frames;
    s.frame = ue3::g_cs.frame;
    s.length = ue3::g_cs.loaded_seq.length;
    s.speed = ue3::g_cs.speed;
    snprintf(s.char_key, sizeof(s.char_key), "%s", ue3::g_cs.scanned_char_key.c_str());
    if (ue3::g_cs.selected_animset >= 0 &&
        static_cast<size_t>(ue3::g_cs.selected_animset) < ue3::g_cs.animsets.size()) {
        const auto& a = ue3::g_cs.animsets[static_cast<size_t>(ue3::g_cs.selected_animset)];
        snprintf(s.animset_label, sizeof(s.animset_label), "%s  (%s)", a.map_name.c_str(), a.animset_name.c_str());
    }
    snprintf(s.seq_name, sizeof(s.seq_name), "%s", ue3::g_cs.loaded_seq.seq_name.c_str());
    snprintf(s.status_msg, sizeof(s.status_msg), "%s", ue3::g_cs.status_msg.c_str());
    return s;
}

bool face_cutscene_animset_label(int index, char* out, size_t out_sz)
{
    if (!out || out_sz == 0) return false;
    out[0] = '\0';
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (index < 0 || static_cast<size_t>(index) >= ue3::g_cs.animsets.size()) return false;
    const auto& a = ue3::g_cs.animsets[static_cast<size_t>(index)];
    snprintf(out, out_sz, "%s  (%s)", a.map_name.c_str(), a.animset_name.c_str());
    return true;
}

bool face_cutscene_seq_label(int index, char* out, size_t out_sz)
{
    if (!out || out_sz == 0) return false;
    out[0] = '\0';
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (index < 0 || static_cast<size_t>(index) >= ue3::g_cs.cur_animset.sequences.size()) return false;
    const auto& seq = ue3::g_cs.cur_animset.sequences[static_cast<size_t>(index)];
    snprintf(out, out_sz, "%s  (%df, %.1fs)%s", seq.name.c_str(), seq.num_frames, (double)seq.length,
             seq.has_facial_anim ? " [Face]" : "");
    return true;
}

bool face_cutscene_select_animset(int index)
{
    cutscene::AnimSetRef ref{};
    {
        std::lock_guard<std::mutex> lk(ue3::g_mu);
        if (index < 0 || static_cast<size_t>(index) >= ue3::g_cs.animsets.size()) return false;
        ref = ue3::g_cs.animsets[static_cast<size_t>(index)];
    }

    cutscene::AnimSetData data{};
    std::string err;
    if (!cutscene::load_animset_data(ref, data, &err)) {
        std::lock_guard<std::mutex> lk(ue3::g_mu);
        ue3::g_cs.status_msg = "Load AnimSet failed: " + err;
        return false;
    }

    // Automatically load the first sequence with facial animation (or 0 if none)
    int pick_idx = 0;
    for (size_t i = 0; i < data.sequences.size(); i++) {
        if (data.sequences[i].has_facial_anim) {
            pick_idx = static_cast<int>(i);
            break;
        }
    }
    cutscene::LoadedSeq first_seq{};
    bool has_first = false;
    if (!data.sequences.empty()) {
        has_first = cutscene::load_anim_sequence(data, pick_idx, first_seq, &err);
    }

    std::lock_guard<std::mutex> lk(ue3::g_mu);
    ue3::g_cs.selected_animset = index;
    ue3::g_cs.cur_animset = std::move(data);
    if (has_first) {
        ue3::g_cs.selected_seq = pick_idx;
        ue3::g_cs.loaded_seq = std::move(first_seq);
        ue3::g_cs.frame = 0.0f;
        ue3::g_cs.active = true;
        ue3::g_cs.playing = false;
        ue3::g_cs.status_msg = "Loaded " + ue3::g_cs.loaded_seq.seq_name + " (" +
                               std::to_string(ue3::g_cs.loaded_seq.animated_facial_bones) + " facial tracks)";
        log_printf("[ue3/face] Cutscene seq '%s': frames=%d anim_facial=%d demo_mcenter=%.2f rig_mcenter=%.2f rot96=%d",
                   ue3::g_cs.loaded_seq.seq_name.c_str(), ue3::g_cs.loaded_seq.num_frames,
                   ue3::g_cs.loaded_seq.animated_facial_bones, (double)ue3::g_cs.loaded_seq.demo_mcenter_len,
                   (double)ue3::g_rig.mcenter_len, ue3::g_cs.loaded_seq.rot_is_float96 ? 1 : 0);
    } else {
        ue3::g_cs.selected_seq = -1;
        ue3::g_cs.loaded_seq = cutscene::LoadedSeq{};
        ue3::g_cs.active = false;
        ue3::g_cs.playing = false;
        ue3::g_cs.status_msg = "Loaded AnimSet (" + std::to_string(ue3::g_cs.cur_animset.sequences.size()) + " cuts)";
    }
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
    return true;
}

bool face_cutscene_select_seq(int index)
{
    cutscene::AnimSetData copy_as{};
    {
        std::lock_guard<std::mutex> lk(ue3::g_mu);
        if (index < 0 || static_cast<size_t>(index) >= ue3::g_cs.cur_animset.sequences.size()) return false;
        copy_as = ue3::g_cs.cur_animset;
    }

    cutscene::LoadedSeq seq{};
    std::string err;
    if (!cutscene::load_anim_sequence(copy_as, index, seq, &err)) {
        std::lock_guard<std::mutex> lk(ue3::g_mu);
        ue3::g_cs.status_msg = "Load sequence failed: " + err;
        return false;
    }

    std::lock_guard<std::mutex> lk(ue3::g_mu);
    ue3::g_cs.selected_seq = index;
    ue3::g_cs.loaded_seq = std::move(seq);
    ue3::g_cs.frame = 0.0f;
    ue3::g_cs.active = true;
    ue3::g_cs.status_msg = "Loaded " + ue3::g_cs.loaded_seq.seq_name + " (" +
                           std::to_string(ue3::g_cs.loaded_seq.animated_facial_bones) + " facial tracks)";
    log_printf("[ue3/face] Cutscene seq '%s': frames=%d anim_facial=%d demo_mcenter=%.2f rig_mcenter=%.2f rot96=%d",
               ue3::g_cs.loaded_seq.seq_name.c_str(), ue3::g_cs.loaded_seq.num_frames,
               ue3::g_cs.loaded_seq.animated_facial_bones, (double)ue3::g_cs.loaded_seq.demo_mcenter_len,
               (double)ue3::g_rig.mcenter_len, ue3::g_cs.loaded_seq.rot_is_float96 ? 1 : 0);
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
    return true;
}

void face_cutscene_set_active(bool active)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (ue3::g_cs.loaded_seq.track_bones.empty()) active = false;
    ue3::g_cs.active = active;
    if (!active) ue3::g_cs.playing = false;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

void face_cutscene_set_playing(bool playing)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (ue3::g_cs.loaded_seq.track_bones.empty()) return;
    if (playing) {
        ue3::g_cs.active = true;
        const float max_f = static_cast<float>(ue3::g_cs.loaded_seq.num_frames > 1 ? ue3::g_cs.loaded_seq.num_frames - 1 : 0);
        if (ue3::g_cs.frame >= max_f - 0.01f) ue3::g_cs.frame = 0.0f;
    }
    ue3::g_cs.playing = playing;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

void face_cutscene_set_loop(bool loop)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    ue3::g_cs.loop = loop;
}

void face_cutscene_set_speed(float speed)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    ue3::g_cs.speed = ue3::clampf(speed, 0.05f, 3.0f);
}

void face_cutscene_set_frame(float frame)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (ue3::g_cs.loaded_seq.track_bones.empty()) return;
    const float max_f = static_cast<float>(ue3::g_cs.loaded_seq.num_frames > 1 ? ue3::g_cs.loaded_seq.num_frames - 1 : 0);
    ue3::g_cs.frame = ue3::clampf(frame, 0.0f, max_f);
    ue3::g_cs.active = true;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

void face_cutscene_step_frame(float delta)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (ue3::g_cs.loaded_seq.track_bones.empty()) return;
    const float max_f = static_cast<float>(ue3::g_cs.loaded_seq.num_frames > 1 ? ue3::g_cs.loaded_seq.num_frames - 1 : 0);
    ue3::g_cs.playing = false;
    ue3::g_cs.active = true;
    ue3::g_cs.frame = ue3::clampf(ue3::g_cs.frame + delta, 0.0f, max_f);
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

void face_cutscene_set_mode(CutscenePoseMode mode)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    ue3::g_cs.mode = mode;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

void face_cutscene_stop()
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    ue3::g_cs.active = false;
    ue3::g_cs.playing = false;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

bool face_cutscene_capture_body_pose(const char* pose_name, char* out_msg, size_t out_msg_sz)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (ue3::g_cs.loaded_seq.track_bones.empty()) {
        if (out_msg && out_msg_sz) snprintf(out_msg, out_msg_sz, "No cutscene animation loaded");
        return false;
    }

    const char* ckey = ue3::kCharTable[static_cast<int>(ue3::g_rig.char_id)].key;
    char auto_name[96];
    if (!pose_name || !pose_name[0]) {
        snprintf(auto_name, sizeof(auto_name), "%s_F%d", ue3::g_cs.loaded_seq.seq_name.c_str(),
                 static_cast<int>(roundf(ue3::g_cs.frame)));
        pose_name = auto_name;
    }

    const float scale_ratio =
        (ue3::g_rig.mcenter_len > 1.0f && ue3::g_cs.loaded_seq.demo_mcenter_len > 1.0f)
            ? (ue3::g_cs.loaded_seq.demo_mcenter_len / ue3::g_rig.mcenter_len)
            : 1.0f;

    std::vector<cutscene::SampledBone> sampled;
    cutscene::sample_sequence_frame(ue3::g_cs.loaded_seq, ue3::g_cs.frame, scale_ratio,
                                    static_cast<cutscene::SampleMode>(ue3::g_cs.mode), sampled);

    ue3::BodyPoseDef def{};
    def.char_key = ckey;
    def.name = pose_name;
    for (const auto& sb : sampled) {
        if (!sb.bone_name) continue;
        // Keep only bones present on the current playable rig
        bool on_rig = false;
        for (const auto& rb : ue3::g_rig.all_bones) {
            if (_stricmp(rb.name.c_str(), sb.bone_name) == 0) {
                on_rig = true;
                break;
            }
        }
        if (!on_rig) continue;

        ue3::BodyPoseBone b{};
        b.bone_name = sb.bone_name;
        memcpy(b.rot, sb.rot_ue, sizeof(b.rot));
        if (sb.has_dp) {
            b.has_dp = true;
            memcpy(b.dp_ue, sb.dp_ue, sizeof(b.dp_ue));
        }
        def.bones.push_back(std::move(b));
    }

    bool replaced = false;
    for (auto& existing : ue3::g_body_poses) {
        if (_stricmp(existing.char_key.c_str(), def.char_key.c_str()) == 0 &&
            _stricmp(existing.name.c_str(), def.name.c_str()) == 0) {
            existing = std::move(def);
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        ue3::g_body_poses.push_back(std::move(def));
    }

    const bool ok = ue3::save_body_poses_ini_locked();
    if (out_msg && out_msg_sz) {
        if (ok) snprintf(out_msg, out_msg_sz, "Saved [%s:%s] to dod3_poses.ini", ckey, pose_name);
        else snprintf(out_msg, out_msg_sz, "Failed writing dod3_poses.ini");
    }
    return ok;
}

bool face_cutscene_capture_face_override(const char* expr_pose_name, char* out_msg, size_t out_msg_sz)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (ue3::g_cs.loaded_seq.track_bones.empty() || !expr_pose_name || !expr_pose_name[0]) {
        if (out_msg && out_msg_sz) snprintf(out_msg, out_msg_sz, "No cutscene animation loaded");
        return false;
    }

    const char* ckey = ue3::kCharTable[static_cast<int>(ue3::g_rig.char_id)].key;
    const float scale_ratio =
        (ue3::g_rig.mcenter_len > 1.0f && ue3::g_cs.loaded_seq.demo_mcenter_len > 1.0f)
            ? (ue3::g_cs.loaded_seq.demo_mcenter_len / ue3::g_rig.mcenter_len)
            : 1.0f;

    std::vector<cutscene::SampledBone> sampled;
    cutscene::sample_sequence_frame(ue3::g_cs.loaded_seq, ue3::g_cs.frame, scale_ratio,
                                    cutscene::SampleMode::FaceOnly, sampled);

    facefx::PoseData pd{};
    pd.name = expr_pose_name;
    for (const auto& sb : sampled) {
        if (!sb.bone_name) continue;
        const int bid = facefx::find_facial_bone_id(sb.bone_name);
        if (bid < 0 || bid >= facefx::FB_Count) continue;
        if (!ue3::g_rig.two_eyes && facefx::is_right_eye_socket_bone(bid)) continue;
        if (ue3::g_rig.bone_idx[bid] < 0) continue;

        // Convert UE3 rot (x, y, z, w) -> FaceFX quat (w, x, -y, z)
        float pose_fx[4] = { sb.rot_ue[3], sb.rot_ue[0], -sb.rot_ue[1], sb.rot_ue[2] };
        ue3::qnormalize_wxyz(pose_fx);

        // dq_parent_fx = conj(ref_rot_fx) * pose_fx
        const float* ref_fx = ue3::g_rig.ref_rot_fx[bid];
        const float ref_conj[4] = { ref_fx[0], -ref_fx[1], -ref_fx[2], -ref_fx[3] };
        float dq[4] = {};
        ue3::qmul_wxyz(ref_conj, pose_fx, dq);
        ue3::qnormalize_wxyz(dq);
        if (dq[0] < 0.0f) {
            dq[0] = -dq[0]; dq[1] = -dq[1]; dq[2] = -dq[2]; dq[3] = -dq[3];
        }

        // Convert UE3 dp (dx, dy, dz) -> FaceFX dp (dx, -dy, dz)
        facefx::BonePoseDelta d{};
        d.bone_id = static_cast<uint8_t>(bid);
        if (sb.has_dp) {
            d.dp_fx[0] = sb.dp_ue[0];
            d.dp_fx[1] = -sb.dp_ue[1];
            d.dp_fx[2] = sb.dp_ue[2];
        }
        memcpy(d.dq_parent_fx, dq, sizeof(dq));

        const float dp2 = d.dp_fx[0] * d.dp_fx[0] + d.dp_fx[1] * d.dp_fx[1] + d.dp_fx[2] * d.dp_fx[2];
        const float sin2 = dq[1] * dq[1] + dq[2] * dq[2] + dq[3] * dq[3];
        if (dp2 > 1e-8f || sin2 > 1e-8f) {
            pd.deltas.push_back(d);
        }
    }

    ue3::g_overrides[{ ckey, expr_pose_name }] = std::move(pd);
    std::string err;
    const bool ok = facefx::save_overrides_ini(ue3::g_overrides_path.c_str(), ue3::g_overrides, &err);
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
    if (out_msg && out_msg_sz) {
        if (ok) snprintf(out_msg, out_msg_sz, "Captured [%s:%s] to dod3_face_overrides.ini", ckey, expr_pose_name);
        else snprintf(out_msg, out_msg_sz, "Save failed: %s", err.c_str());
    }
    return ok;
}

bool face_is_editor_enabled()
{
    return ue3::g_editor_enabled.load(std::memory_order_acquire);
}

int face_editor_pose_count() { return ue3::kEditablePoseCount; }

const char* face_editor_pose_name(int index)
{
    if (index < 0 || index >= ue3::kEditablePoseCount) return "";
    return ue3::kEditablePoses[index];
}

void face_editor_open_pose(const char* pose_name, bool solo_preview)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    ue3::g_editor.open = true;
    ue3::g_editor.solo_preview = solo_preview;
    ue3::load_editor_pose_locked(pose_name && pose_name[0] ? pose_name : ue3::kEditablePoses[0]);
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

void face_editor_close()
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (!ue3::g_editor.open) return;
    ue3::g_editor.open = false;
    ue3::g_editor.is_modified = false;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

void face_editor_set_solo(bool solo_preview)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (ue3::g_editor.solo_preview == solo_preview) return;
    ue3::g_editor.solo_preview = solo_preview;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

bool face_editor_get_snapshot(FaceEditorSnapshot& out)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    out = FaceEditorSnapshot{};
    if (!ue3::g_editor.open || ue3::g_rig.unsupported_pawn || ue3::g_rig.mesh_comp == nullptr) return false;

    const auto& cdesc = ue3::kCharTable[static_cast<int>(ue3::g_rig.char_id)];
    out.active = true;
    out.solo_preview = ue3::g_editor.solo_preview;
    out.is_modified = ue3::g_editor.is_modified;
    out.two_eyes = ue3::g_rig.two_eyes;
    out.has_saved_override = ue3::g_overrides.count({ ue3::g_editor.char_key, ue3::g_editor.pose_name }) > 0;
    snprintf(out.char_key, sizeof(out.char_key), "%s", ue3::g_editor.char_key.c_str());
    snprintf(out.char_name, sizeof(out.char_name), "%s", cdesc.display_name);
    snprintf(out.pose_name, sizeof(out.pose_name), "%s", ue3::g_editor.pose_name.c_str());
    memcpy(out.bones, ue3::g_editor.bones, sizeof(out.bones));
    memcpy(out.stock_bones, ue3::g_editor.stock_bones, sizeof(out.stock_bones));
    return true;
}

void face_editor_set_bone(int bone_id, const float pos[3], const float rot_deg[3], bool mirror_lr)
{
    if (bone_id < 0 || bone_id >= facefx::FB_Count || !pos || !rot_deg) return;
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (!ue3::g_editor.open) return;

    auto& b = ue3::g_editor.bones[bone_id];
    memcpy(b.pos, pos, sizeof(b.pos));
    memcpy(b.rot_deg, rot_deg, sizeof(b.rot_deg));
    b.has_delta = ue3::is_bone_nonzero(b);

    if (mirror_lr) {
        const int mir = facefx::facial_bone_mirror(bone_id);
        if (mir >= 0 && (ue3::g_rig.two_eyes || !facefx::is_right_eye_socket_bone(mir))) {
            auto& mb = ue3::g_editor.bones[mir];
            mb.pos[0] = -pos[0];
            mb.pos[1] = pos[1];
            mb.pos[2] = pos[2];
            mb.rot_deg[0] = rot_deg[0];
            mb.rot_deg[1] = -rot_deg[1];
            mb.rot_deg[2] = -rot_deg[2];
            mb.has_delta = ue3::is_bone_nonzero(mb);
        }
    }

    ue3::g_editor.is_modified = true;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

void face_editor_reset_bone(int bone_id, bool to_stock, bool mirror_lr)
{
    if (bone_id < 0 || bone_id >= facefx::FB_Count) return;
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (!ue3::g_editor.open) return;

    auto apply_one = [&](int id) {
        if (to_stock) {
            ue3::g_editor.bones[id] = ue3::g_editor.stock_bones[id];
        } else {
            ue3::g_editor.bones[id] = FaceBoneEdit{};
        }
    };
    apply_one(bone_id);
    if (mirror_lr) {
        const int mir = facefx::facial_bone_mirror(bone_id);
        if (mir >= 0 && (ue3::g_rig.two_eyes || !facefx::is_right_eye_socket_bone(mir))) {
            apply_one(mir);
        }
    }

    ue3::g_editor.is_modified = true;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

void face_editor_apply_region(int region_or_all, float pos_scale, float rot_scale, const float nudge[3])
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (!ue3::g_editor.open) return;

    const float nx = nudge ? nudge[0] : 0.0f;
    const float ny = nudge ? nudge[1] : 0.0f;
    const float nz = nudge ? nudge[2] : 0.0f;

    for (int i = 0; i < facefx::FB_Count; i++) {
        if (!ue3::g_rig.two_eyes && facefx::is_right_eye_socket_bone(i)) continue;
        if (region_or_all >= 0 && facefx::facial_bone_region(i) != region_or_all) continue;

        auto& b = ue3::g_editor.bones[i];
        if (!b.has_delta && fabsf(nx) < 1e-5f && fabsf(ny) < 1e-5f && fabsf(nz) < 1e-5f) continue;

        // Symmetric X nudge: positive nx pushes outer sides outward (L:+nx, R:-nx)
        float sx = nx;
        const char* bn = facefx::facial_bone_name(i);
        if (bn[0] == 'R' && bn[1] == '_') sx = -nx;
        else if (bn[0] != 'L' || bn[1] != '_') sx = 0.0f;

        b.pos[0] = b.pos[0] * pos_scale + sx;
        b.pos[1] = b.pos[1] * pos_scale + ny;
        b.pos[2] = b.pos[2] * pos_scale + nz;
        b.rot_deg[0] *= rot_scale;
        b.rot_deg[1] *= rot_scale;
        b.rot_deg[2] *= rot_scale;
        b.has_delta = ue3::is_bone_nonzero(b);
    }

    ue3::g_editor.is_modified = true;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
}

bool face_editor_save_overrides(char* out_msg, size_t out_msg_sz)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (!ue3::g_editor.open || ue3::g_editor.char_key.empty() || ue3::g_editor.pose_name.empty()) {
        if (out_msg && out_msg_sz) snprintf(out_msg, out_msg_sz, "No active pose to save");
        return false;
    }

    ue3::g_overrides[{ ue3::g_editor.char_key, ue3::g_editor.pose_name }] =
        ue3::edits_to_pose_data(ue3::g_editor.pose_name.c_str(), ue3::g_editor.bones);

    std::string err;
    if (!facefx::save_overrides_ini(ue3::g_overrides_path.c_str(), ue3::g_overrides, &err)) {
        if (out_msg && out_msg_sz) snprintf(out_msg, out_msg_sz, "Save failed: %s", err.c_str());
        return false;
    }

    ue3::g_editor.is_modified = false;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
    log_printf("[ue3/face] Saved override [%s:%s] (%zu total overrides)", ue3::g_editor.char_key.c_str(),
               ue3::g_editor.pose_name.c_str(), ue3::g_overrides.size());
    if (out_msg && out_msg_sz) {
        snprintf(out_msg, out_msg_sz, "Saved [%s:%s] (%zu total)", ue3::g_editor.char_key.c_str(),
                 ue3::g_editor.pose_name.c_str(), ue3::g_overrides.size());
    }
    return true;
}

bool face_editor_reload_overrides(char* out_msg, size_t out_msg_sz)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    std::string err;
    const bool ok = facefx::load_overrides_ini(ue3::g_overrides_path.c_str(), ue3::g_overrides, &err);
    if (ue3::g_editor.open && !ue3::g_editor.pose_name.empty()) {
        const std::string cur = ue3::g_editor.pose_name;
        ue3::load_editor_pose_locked(cur.c_str());
    }
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);
    if (out_msg && out_msg_sz) {
        if (ok) snprintf(out_msg, out_msg_sz, "Reloaded %zu override(s)", ue3::g_overrides.size());
        else snprintf(out_msg, out_msg_sz, "Reload: %s", err.c_str());
    }
    return ok;
}

bool face_editor_revert_pose(char* out_msg, size_t out_msg_sz)
{
    std::lock_guard<std::mutex> lk(ue3::g_mu);
    if (!ue3::g_editor.open || ue3::g_editor.char_key.empty() || ue3::g_editor.pose_name.empty()) return false;

    const bool had = ue3::g_overrides.erase({ ue3::g_editor.char_key, ue3::g_editor.pose_name }) > 0;
    memcpy(ue3::g_editor.bones, ue3::g_editor.stock_bones, sizeof(ue3::g_editor.bones));
    ue3::g_editor.is_modified = false;
    ue3::g_params_gen.fetch_add(1, std::memory_order_release);

    if (had) {
        std::string err;
        facefx::save_overrides_ini(ue3::g_overrides_path.c_str(), ue3::g_overrides, &err);
    }
    if (out_msg && out_msg_sz) {
        snprintf(out_msg, out_msg_sz, "Reverted [%s:%s] to stock", ue3::g_editor.char_key.c_str(),
                 ue3::g_editor.pose_name.c_str());
    }
    return true;
}

}  // namespace dod3
