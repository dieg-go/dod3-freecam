#pragma once
#include <stddef.h>
#include <stdint.h>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace dod3::facefx {

// Canonical 38 facial bones from PL_01_NO_L_ARM_FaceFX_Asset (all children of HEAD / JAW).
// Strictly excludes HEAD, NECK, hair, ribbons, and body/finger bones (filters out SS_03's stray R_FINGER*).
enum FacialBoneId : int {
    FB_C_LLIP1 = 0,
    FB_L_LLIP1,
    FB_R_LLIP1,
    FB_TANGUE,
    FB_L_TEETH,
    FB_JAW,
    FB_C_ULIP1,
    FB_L_ULIP1,
    FB_R_ULIP1,
    FB_L_ULIP2,
    FB_R_ULIP2,
    FB_L_LLIP2,
    FB_R_LLIP2,
    FB_L_MOUTH1,
    FB_R_MOUTH1,
    FB_U_TEETH,
    FB_L_CHEEK1,
    FB_R_CHEEK1,
    FB_L_CHEEK2,
    FB_R_CHEEK2,
    FB_L_NOSE,
    FB_R_NOSE,
    FB_L_BROW1,
    FB_L_BROW2,
    FB_L_BROW3,
    FB_R_BROW1,
    FB_R_BROW2,
    FB_R_BROW3,
    FB_L_ELID,
    FB_L_LLID,
    FB_L_LASH,
    FB_R_ELID,
    FB_R_LLID,
    FB_R_LASH,
    FB_L_EYE,
    FB_R_EYE,
    FB_L_LIGHT,
    FB_R_LIGHT,
    FB_Count
};

struct BonePoseDelta {
    uint8_t bone_id = 0;            // FacialBoneId (0..FB_Count-1)
    float dp_fx[3] = {};            // Translation delta in FaceFX space (UE3: (x, -y, z))
    float dq_parent_fx[4] = {};     // Canonicalized (w >= 0) parent-space rotation delta (w, x, y, z)
};

struct PoseData {
    std::string name;                  // Exact FaceFX compiled node name (e.g. "Smile_All1", "Eye_Angry")
    std::vector<BonePoseDelta> deltas; // Whitelisted facial bone deltas
};

struct PoseLibrary {
    std::string actor_name;
    std::vector<PoseData> poses;
    bool has_right_eye_blink = false;  // True when R_ELID moves meaningfully in Blink_Right

    const PoseData* find_pose(const char* name) const;
};

// Minimal self-contained RFC 1950 (zlib) inflater (shared with cutscene UPK loader).
bool inflate_zlib(const uint8_t* src, size_t src_len, std::vector<uint8_t>& dst, size_t expected_len);

// Parse an in-memory buffer containing a "FACB" v1740 archive (supports multi-entry class hash buckets).
bool parse_facb(const uint8_t* data, size_t size, PoseLibrary& out_lib, std::string* out_err = nullptr);

// Stream-read and zlib-inflate ONLY the header + target export chunk(s) of a UE3 v860 .upk/.umap,
// locate the named FaceFXAsset export, and parse its embedded FACB payload.
bool load_facefx_from_upk(const wchar_t* pkg_path, const char* export_name,
                          PoseLibrary& out_lib, std::string* out_err = nullptr);

enum FacialBoneRegion : int {
    FBR_Brows = 0,
    FBR_Eyelids,
    FBR_MouthLips,
    FBR_JawTeeth,
    FBR_CheeksNose,
    FBR_Eyes,
    FBR_Count
};

// Map of (character_key, pose_name) -> overridden PoseData
using OverrideKey = std::pair<std::string, std::string>;
using OverrideMap = std::map<OverrideKey, PoseData>;

// Load / save human-readable per-character pose overrides (dod3_face_overrides.ini).
bool load_overrides_ini(const wchar_t* path, OverrideMap& out_overrides, std::string* out_err = nullptr);
bool save_overrides_ini(const wchar_t* path, const OverrideMap& overrides, std::string* out_err = nullptr);

// Euler (rx, ry, rz in degrees, ZYX order) <-> canonical unit quaternion (w, x, y, z) with w >= 0.
void euler_deg_to_quat_wxyz(const float euler_deg[3], float out_q[4]);
void quat_wxyz_to_euler_deg(const float q[4], float out_euler_deg[3]);

const char* facial_bone_name(int bone_id);
const char* facial_region_name(int region);
int facial_bone_region(int bone_id);
int facial_bone_mirror(int bone_id);        // returns opposite L<->R bone_id, or -1 for center bones
int find_facial_bone_id(const char* name);  // case-insensitive, returns -1 if not a whitelisted facial bone
bool is_right_eye_socket_bone(int bone_id); // R_ELID, R_LLID, R_LASH, R_EYE, R_LIGHT

}  // namespace dod3::facefx
