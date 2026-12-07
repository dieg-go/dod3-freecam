#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string>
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

// Parse an in-memory buffer containing a "FACB" v1740 archive (supports multi-entry class hash buckets).
bool parse_facb(const uint8_t* data, size_t size, PoseLibrary& out_lib, std::string* out_err = nullptr);

// Stream-read and zlib-inflate ONLY the header + target export chunk(s) of a UE3 v860 .upk/.umap,
// locate the named FaceFXAsset export, and parse its embedded FACB payload.
bool load_facefx_from_upk(const wchar_t* pkg_path, const char* export_name,
                          PoseLibrary& out_lib, std::string* out_err = nullptr);

const char* facial_bone_name(int bone_id);
int find_facial_bone_id(const char* name);  // case-insensitive, returns -1 if not a whitelisted facial bone
bool is_right_eye_socket_bone(int bone_id); // R_ELID, R_LLID, R_LASH, R_EYE, R_LIGHT

}  // namespace dod3::facefx
