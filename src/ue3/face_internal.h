#pragma once
#include "ue3/face.h"
#include "ue3/facefx_loader.h"
#include "ue3/reflect.h"
#include "ue3/scanner.h"
#include <math.h>
#include <stdint.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace dod3::ue3::face_detail
{

    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kDegToRad = kPi / 180.0f;
    constexpr float kRadToDeg = 180.0f / kPi;

    constexpr int kMaxWinkTargets = 8;
    constexpr int kMaxEvalBodyBones = 512;

    struct Vec3
    {
        float x, y, z;
    };

    inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi
                                                                                   : v; }

    inline void qmul_wxyz(const float a[4], const float b[4], float out[4])
    {
        const float aw = a[0], ax = a[1], ay = a[2], az = a[3];
        const float bw = b[0], bx = b[1], by = b[2], bz = b[3];
        out[0] = aw * bw - ax * bx - ay * by - az * bz;
        out[1] = aw * bx + ax * bw + ay * bz - az * by;
        out[2] = aw * by - ax * bz + ay * bw + az * bx;
        out[3] = aw * bz + ax * by - ay * bx + az * bw;
    }

    inline void qnormalize_wxyz(float q[4])
    {
        const float n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
        if (n2 < 1e-12f)
        {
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
    inline void qpow_wxyz(const float q[4], float t, float out[4])
    {
        const float vlen = sqrtf(q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (vlen < 1e-6f || fabsf(t) < 1e-5f)
        {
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
    inline Vec3 qrot_wxyz(const float q[4], const Vec3 &v)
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

    // Align quaternion `q` to the same hemisphere as `ref` (shortest-arc interpolation)
    inline void qalign_hemisphere(float q[4], const float ref[4])
    {
        const float dot = q[0] * ref[0] + q[1] * ref[1] + q[2] * ref[2] + q[3] * ref[3];
        if (dot < 0.0f)
        {
            q[0] = -q[0];
            q[1] = -q[1];
            q[2] = -q[2];
            q[3] = -q[3];
        }
    }

    // UE3 FQuat (x, y, z, w) <-> (w, x, y, z)
    inline void ue_quat_to_wxyz(const float ue_xyzw[4], float out_wxyz[4])
    {
        out_wxyz[0] = ue_xyzw[3];
        out_wxyz[1] = ue_xyzw[0];
        out_wxyz[2] = ue_xyzw[1];
        out_wxyz[3] = ue_xyzw[2];
    }

    inline void wxyz_to_ue_quat(const float wxyz[4], float out_ue_xyzw[4])
    {
        out_ue_xyzw[0] = wxyz[1];
        out_ue_xyzw[1] = wxyz[2];
        out_ue_xyzw[2] = wxyz[3];
        out_ue_xyzw[3] = wxyz[0];
    }

    // UE3 FQuat (x, y, z, w) <-> FaceFX FxQuat (w, x, -y, z) via Y-reflection
    inline void ue_quat_to_fx_wxyz(const float ue_xyzw[4], float out_fx_wxyz[4])
    {
        out_fx_wxyz[0] = ue_xyzw[3];
        out_fx_wxyz[1] = ue_xyzw[0];
        out_fx_wxyz[2] = -ue_xyzw[1];
        out_fx_wxyz[3] = ue_xyzw[2];
        qnormalize_wxyz(out_fx_wxyz);
    }

    inline void fx_wxyz_to_ue_quat(const float fx_wxyz[4], float out_ue_xyzw[4])
    {
        out_ue_xyzw[0] = fx_wxyz[1];
        out_ue_xyzw[1] = -fx_wxyz[2];
        out_ue_xyzw[2] = fx_wxyz[3];
        out_ue_xyzw[3] = fx_wxyz[0];
    }

    // ============================================================================
    // Playable character identification & rig state
    // ============================================================================

    enum class CharId : int
    {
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

    struct CharDescriptor
    {
        CharId id = CharId::Unknown;
        const char *key = "Unknown";
        const char *display_name = "Unknown";
        bool two_eyes = false;
        bool unsupported = false;
        const wchar_t *native_rel_path = nullptr;
        const char *native_export = nullptr;
    };

    extern const CharDescriptor kCharTable[static_cast<int>(CharId::Count)];

    struct RigBoneRef
    {
        std::string name;
        int32_t idx = -1;
        float ref_pos_ue[3] = {};
    };

    struct ScannedRig
    {
        void *mesh_comp = nullptr;
        void *skel_mesh = nullptr;
        void *anim_tree = nullptr;
        void *root_morph_node = nullptr;

        CharId char_id = CharId::Unknown;
        bool two_eyes = false;
        bool unsupported_pawn = false;
        char skel_name[64] = {};

        int root_bone_idx = -1;
        int head_bone_idx = -1;
        int bone_idx[facefx::FB_Count];
        float ref_pos_ue[facefx::FB_Count][3];
        float ref_rot_ue[facefx::FB_Count][4]; // FQuat (x, y, z, w)
        float ref_rot_fx[facefx::FB_Count][4]; // FxQuat (w, x, y, z)
        int facial_bones_found = 0;
        float mcenter_len = 0.0f;
        uint64_t rig_gen = 0;
        std::vector<RigBoneRef> all_bones;

        void *wink_targets[kMaxWinkTargets] = {};
        int wink_target_count = 0;

        facefx::PoseLibrary live_native_buf;
        bool native_is_live = false;
        const facefx::PoseLibrary *demo_lib = nullptr;
        const facefx::PoseLibrary *native_disk_lib = nullptr;

        const facefx::PoseLibrary *native_library() const
        {
            return native_is_live ? &live_native_buf : native_disk_lib;
        }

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
            for (int i = 0; i < facefx::FB_Count; i++)
            {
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
            for (int i = 0; i < kMaxWinkTargets; i++)
                wink_targets[i] = nullptr;
            live_native_buf = facefx::PoseLibrary{};
            native_is_live = false;
            demo_lib = nullptr;
            native_disk_lib = nullptr;
        }
    };

    // Thread-safe snapshot of g_rig published under g_mu for DX11 render thread & locked helpers.
    // Contains no raw UObject pointers; safe to copy and read concurrently with game-thread rig scans.
    struct RigSnapshot
    {
        bool ready = false;
        CharId char_id = CharId::Unknown;
        bool two_eyes = false;
        float mcenter_len = 0.0f;
        int bone_idx[facefx::FB_Count] = {};
        float ref_rot_fx[facefx::FB_Count][4] = {};
        std::vector<std::string> bone_names;
        facefx::PoseLibrary live_native_buf;
        bool native_is_live = false;
        const facefx::PoseLibrary *demo_lib = nullptr;
        const facefx::PoseLibrary *native_disk_lib = nullptr;

        const facefx::PoseLibrary *native_library() const
        {
            return native_is_live ? &live_native_buf : native_disk_lib;
        }

        void clear()
        {
            ready = false;
            char_id = CharId::Unknown;
            two_eyes = false;
            mcenter_len = 0.0f;
            for (int i = 0; i < facefx::FB_Count; i++)
            {
                bone_idx[i] = -1;
                ref_rot_fx[i][0] = 1.0f;
                ref_rot_fx[i][1] = ref_rot_fx[i][2] = ref_rot_fx[i][3] = 0.0f;
            }
            bone_names.clear();
            live_native_buf = facefx::PoseLibrary{};
            native_is_live = false;
            demo_lib = nullptr;
            native_disk_lib = nullptr;
        }

        void copy_from(const ScannedRig &rig)
        {
            ready = !rig.unsupported_pawn && rig.mesh_comp != nullptr;
            char_id = rig.char_id;
            two_eyes = rig.two_eyes;
            mcenter_len = rig.mcenter_len;
            for (int i = 0; i < facefx::FB_Count; i++)
            {
                bone_idx[i] = rig.bone_idx[i];
                for (int k = 0; k < 4; k++)
                    ref_rot_fx[i][k] = rig.ref_rot_fx[i][k];
            }
            bone_names.clear();
            bone_names.reserve(rig.all_bones.size());
            for (const auto &rb : rig.all_bones)
                bone_names.push_back(rb.name);
            native_is_live = rig.native_is_live;
            live_native_buf = rig.native_is_live ? rig.live_native_buf : facefx::PoseLibrary{};
            demo_lib = rig.demo_lib;
            native_disk_lib = rig.native_disk_lib;
        }
    };

    struct ResolvedBodyBone
    {
        int32_t bone_idx = -1;
        float rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        float pos_ue[3] = {};
        bool has_pos = false;
    };

    // Shared state defined in face.cpp
    extern std::mutex g_mu;
    extern FaceParams g_params;
    extern std::atomic<uint64_t> g_params_gen;
    extern ScannedRig g_rig;         // game thread only
    extern RigSnapshot g_rig_snap;   // guarded by g_mu (safe for UI & game threads)

    // Hooks implemented in face.cpp (called by face_rig.cpp during scan)
    void ensure_bone_atoms_hooked(void *anim_tree);
    void ensure_morph_node_hooked(void *root_morph_node);

    // Rig & FaceFX cache (face_rig.cpp)
    void ensure_game_root();
    const std::wstring &get_game_root();
    void safe_scan_rig(void *pawn, void *mesh_comp, void *skel_mesh, void *anim_tree);
    void publish_rig_snapshot_locked();
    void clear_rig_and_snapshot();
    bool is_valid_rig_mesh(void *mesh_comp);
    bool safe_get_bone_matrix(void *mesh_comp, int32_t bone_idx, FMatrix &out_m);
    void safe_force_skel_update(void *mesh_comp);
    const facefx::PoseData *find_stock_pose_locked(const char *name, bool native_first);

    // Expression Editor & overrides (face_editor.cpp)
    using PoseDeltaVisitor = void (*)(const facefx::BonePoseDelta &delta, void *user);
    void face_editor_init_locked(const std::wstring &base_dir, bool editor_enabled);
    void face_editor_on_rig_changed_locked();
    const char *face_editor_is_solo_active_locked();
    bool is_native_preferred_pose(const char *name);
    bool visit_pose_deltas_locked(const char *name, bool native_first, PoseDeltaVisitor fn, void *user);
    bool face_editor_save_captured_override_locked(const char *char_key, const char *expr_pose_name,
                                                   facefx::PoseData &&pd, std::string *out_err);

    // Cutscene Pose Player & saved body poses (pose_player.cpp)
    void pose_player_init_locked(const std::wstring &base_dir);
    void pose_player_on_rig_changed_locked(const char *new_char_key);
    bool pose_player_tick_playback(bool rig_ok, bool photomode_active);
    bool pose_player_resolve_body_bones_locked(int32_t body_pose_idx,
                                               ResolvedBodyBone *out_bones, int max_bones, int &out_count);
    bool pose_player_owns_face_locked(bool body_pose_active);
    bool pose_player_is_face_only_locked();

} // namespace dod3::ue3::face_detail
