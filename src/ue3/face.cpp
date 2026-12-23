#include "ue3/face_internal.h"
#include "ue3/reflect.h"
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
#include <type_traits>
#include <vector>

namespace dod3
{

    const char *face_expression_name(FaceExpression expr)
    {
        switch (expr)
        {
        case FaceExpression::None:
            return "None (Game Default)";
        case FaceExpression::NeutralOpen:
            return "Neutral (Eyes Open)";
        case FaceExpression::Idle:
            return "Idle";
        case FaceExpression::Smile1:
            return "Smile 1";
        case FaceExpression::Smile2:
            return "Smile 2";
        case FaceExpression::Laugh:
            return "Laugh";
        case FaceExpression::Sad:
            return "Sad";
        case FaceExpression::Shout:
            return "Shout";
        case FaceExpression::Angry:
            return "Angry";
        case FaceExpression::Furious:
            return "Furious";
        case FaceExpression::Disgusted:
            return "Disgusted";
        case FaceExpression::Surprised:
            return "Surprised";
        case FaceExpression::Happy:
            return "Happy";
        case FaceExpression::Smirk:
            return "Smirk";
        case FaceExpression::Joyful:
            return "Joyful";
        default:
            return "Unknown";
        }
    }

    const char *face_eye_preset_name(FaceEyePreset eye)
    {
        switch (eye)
        {
        case FaceEyePreset::None:
            return "None";
        case FaceEyePreset::Happy:
            return "Happy";
        case FaceEyePreset::Angry:
            return "Angry";
        case FaceEyePreset::Sad:
            return "Sad";
        case FaceEyePreset::Surprise:
            return "Surprised";
        case FaceEyePreset::Disgust:
            return "Disgusted";
        default:
            return "Unknown";
        }
    }

    const char *face_mouth_preset_name(FaceMouthPreset mouth)
    {
        switch (mouth)
        {
        case FaceMouthPreset::None:
            return "None";
        case FaceMouthPreset::Smile1:
            return "Smile 1";
        case FaceMouthPreset::Smile2:
            return "Smile 2";
        case FaceMouthPreset::Smile3:
            return "Smile 3";
        case FaceMouthPreset::Laugh1:
            return "Laugh 1";
        case FaceMouthPreset::Laugh2:
            return "Laugh 2";
        case FaceMouthPreset::Shout:
            return "Shout";
        case FaceMouthPreset::Clench:
            return "Clench";
        case FaceMouthPreset::Disgust:
            return "Disgusted";
        default:
            return "Unknown";
        }
    }

    namespace ue3
    {

        namespace face_detail
        {

            std::mutex g_mu;
            FaceParams g_params{};
            std::atomic<uint64_t> g_params_gen{0};
            ScannedRig g_rig{};
            RigSnapshot g_rig_snap{};

        } // namespace face_detail

        using namespace face_detail;

        namespace
        {

            struct alignas(16) FBoneAtom
            {
                float rot[4];   // FQuat (x, y, z, w)
                float trans[3]; // FVector (x, y, z)
                float scale;    // uniform scale
            };
            static_assert(sizeof(FBoneAtom) == 0x20, "FBoneAtom must be 32 bytes");

#pragma pack(push, 4)
            struct FActiveMorph
            {
                void *target; // UMorphTarget*
                float weight; // blend weight
            };
#pragma pack(pop)
            static_assert(sizeof(FActiveMorph) == 0x0C, "FActiveMorph must be 12 bytes");

            constexpr int kEyeBoneIds[4] = {
                facefx::FB_L_EYE,
                facefx::FB_R_EYE,
                facefx::FB_L_LIGHT,
                facefx::FB_R_LIGHT,
            };

            constexpr int kEyelidBoneIds[6] = {
                facefx::FB_L_ELID,
                facefx::FB_L_LLID,
                facefx::FB_L_LASH,
                facefx::FB_R_ELID,
                facefx::FB_R_LLID,
                facefx::FB_R_LASH,
            };

            struct EvalFaceState
            {
                bool active = false;
                bool body_pose_active = false;
                bool char_yaw_active = false;
                bool face_active = false;
                bool morphs_active = false;
                bool suppress_eyelid_bones = false;
                bool stop_vanilla_blink = false;
                bool eye_gaze_active = false;
                bool head_active = false;
                bool suppress_cloth_physics = false;
                bool two_eyes = false;
                float eyes_close = 0.0f;
                float char_yaw_deg = 0.0f;
                float head_yaw_deg = 0.0f;
                float head_pitch_deg = 0.0f;
                float head_roll_deg = 0.0f;
                float face_dp_fx[facefx::FB_Count][3] = {};
                float face_dq_fx[facefx::FB_Count][4] = {};
                float eye_dp_fx[4][3] = {};
                float eye_dq_fx[4][4] = {};
                int body_bone_count = 0;
                ResolvedBodyBone body_bones[kMaxEvalBodyBones] = {};
            };
            static_assert(std::is_trivially_copyable_v<EvalFaceState>, "EvalFaceState must be trivially copyable");

            FaceUiStatus g_status{};
            std::atomic<bool> g_req_exit_flush{false};

            EvalFaceState g_eval{};
            uint64_t g_applied_gen = 0;
            bool g_was_active = false;
            float g_look_yaw = 0.0f;
            float g_look_pitch = 0.0f;
            bool g_look_valid = false;
            float g_head_look_yaw = 0.0f;
            float g_head_look_pitch = 0.0f;
            bool g_head_look_valid = false;
            float g_head_applied_q[4] = {1.0f, 0.0f, 0.0f, 0.0f}; // Last q_delta written to HEAD atom (w, x, y, z)

            // Build additive local-space HEAD rotation quaternion (w, x, y, z) in UE3 HEAD axes:
            //   +X = char left, +Y = char down (-Y = char up), +Z = char forward.
            // Intrinsic Yaw (Y) -> Pitch (X) -> Roll (Z):
            //   yaw > 0: turn char left, pitch > 0: nod up, roll > 0: tilt toward char left.
            void build_head_delta_quat_wxyz(float yaw_deg, float pitch_deg, float roll_deg, float out_q[4])
            {
                const float hy = yaw_deg * kDegToRad * 0.5f;
                const float hp = pitch_deg * kDegToRad * 0.5f;
                const float hr = roll_deg * kDegToRad * 0.5f;

                const float q_yaw[4] = {cosf(hy), 0.0f, sinf(hy), 0.0f};
                const float q_pitch[4] = {cosf(hp), sinf(hp), 0.0f, 0.0f};
                const float q_roll[4] = {cosf(hr), 0.0f, 0.0f, sinf(hr)};

                float q_pr[4] = {};
                qmul_wxyz(q_pitch, q_roll, q_pr);
                qmul_wxyz(q_yaw, q_pr, out_q);
                qnormalize_wxyz(out_q);
            }

            // ============================================================================
            // Hooks: UAnimTree::GetBoneAtoms & UAnimTree::GetActiveMorphs
            // ============================================================================

            using FnGetBoneAtoms = void(__fastcall *)(void *anim_node, TArray<FBoneAtom> *atoms, void *required_bones,
                                                      void *out_root_motion, void *b_has_root_motion, void *out_curve);
            using FnGetActiveMorphs = void(__fastcall *)(void *obj, TArray<FActiveMorph> *out_morphs);
            using FnUpdateActiveMorphs = void(__fastcall *)(void *skel_mesh_comp);
            using FnUpdateFaceFX = void(__fastcall *)(void *skel_mesh_comp, TArray<FBoneAtom> *atoms, int32_t b_force_update);
            using FnMallocRealloc = void *(__fastcall *)(void *fmalloc, void *original, size_t count, uint32_t alignment);

            template <typename Fn, int MaxSlots>
            struct VtableHookPool
            {
                void *targets[MaxSlots] = {};
                Fn origs[MaxSlots] = {};

                void ensure_hooked(void *obj, int vtoff, void *(*get_detour)(int), const char *label)
                {
                    if (!ptr_plausible(obj) || vtoff <= 0)
                        return;

                    void **vtbl = nullptr;
                    memcpy(&vtbl, obj, sizeof(vtbl));
                    if (!ptr_plausible(vtbl))
                        return;
                    void *fn = vtbl[vtoff / sizeof(void *)];
                    if (!in_text_section(fn))
                        return;

                    for (int i = 0; i < MaxSlots; i++)
                    {
                        if (targets[i] == fn)
                            return;
                    }
                    for (int i = 0; i < MaxSlots; i++)
                    {
                        if (targets[i] == nullptr)
                        {
                            void *detour = get_detour(i);
                            if (MH_CreateHook(fn, detour, reinterpret_cast<void **>(&origs[i])) == MH_OK &&
                                MH_EnableHook(fn) == MH_OK)
                            {
                                targets[i] = fn;
                                log_printf("[ue3/face] Hooked %s at %p (slot %d)", label, fn, i);
                            }
                            else
                            {
                                log_printf("[ue3/face] Warning: Failed to hook %s at %p", label, fn);
                            }
                            return;
                        }
                    }
                }

                void disable_all()
                {
                    for (int i = 0; i < MaxSlots; i++)
                    {
                        if (targets[i])
                        {
                            MH_DisableHook(targets[i]);
                            targets[i] = nullptr;
                        }
                    }
                }
            };

            VtableHookPool<FnGetBoneAtoms, 8> g_bone_hooks;
            VtableHookPool<FnGetActiveMorphs, 4> g_morph_hooks;

            FnGetActiveMorphs g_orig_animtree_get_active_morphs = nullptr;
            bool g_animtree_morph_hooked = false;
            FnUpdateActiveMorphs g_orig_update_active_morphs = nullptr;
            bool g_update_active_morphs_hooked = false;
            FnUpdateFaceFX g_orig_update_facefx = nullptr;
            bool g_update_facefx_hooked = false;

            struct ClothOverrideState
            {
                void *mesh_comp = nullptr;
                bool active = false;
                bool has_saved_blend = false;
                bool has_saved_dyn_blend = false;
                float saved_blend_weight = 0.0f;
                float saved_dyn_blend_weight = 0.0f;
            };

            ClothOverrideState g_cloth_override{};

            void safe_set_ignore_controllers(void *mesh_comp, int32_t value)
            {
                const auto &off = offsets();
                if (off.skel_comp_ignore_controllers_off < 0 || !is_valid_uobject(mesh_comp))
                    return;
                __try
                {
                    memcpy(reinterpret_cast<uint8_t *>(mesh_comp) + off.skel_comp_ignore_controllers_off, &value, sizeof(value));
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                }
            }

            void safe_zero_cloth_blend_weights(void *mesh_comp)
            {
                const auto &off = offsets();
                if (!is_valid_uobject(mesh_comp))
                    return;
                const float zero = 0.0f;
                __try
                {
                    if (off.skel_comp_cloth_blend_weight_off >= 0)
                    {
                        memcpy(reinterpret_cast<uint8_t *>(mesh_comp) + off.skel_comp_cloth_blend_weight_off, &zero, sizeof(zero));
                    }
                    if (off.skel_comp_cloth_dyn_blend_weight_off >= 0)
                    {
                        memcpy(reinterpret_cast<uint8_t *>(mesh_comp) + off.skel_comp_cloth_dyn_blend_weight_off, &zero,
                               sizeof(zero));
                    }
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                }
            }

            void restore_cloth_override()
            {
                if (!g_cloth_override.active)
                    return;
                void *mc = g_cloth_override.mesh_comp;
                const auto &off = offsets();
                if (is_valid_uobject(mc))
                {
                    __try
                    {
                        if (g_cloth_override.has_saved_blend && off.skel_comp_cloth_blend_weight_off >= 0)
                        {
                            memcpy(reinterpret_cast<uint8_t *>(mc) + off.skel_comp_cloth_blend_weight_off,
                                   &g_cloth_override.saved_blend_weight, sizeof(float));
                        }
                        if (g_cloth_override.has_saved_dyn_blend && off.skel_comp_cloth_dyn_blend_weight_off >= 0)
                        {
                            memcpy(reinterpret_cast<uint8_t *>(mc) + off.skel_comp_cloth_dyn_blend_weight_off,
                                   &g_cloth_override.saved_dyn_blend_weight, sizeof(float));
                        }
                    }
                    __except (EXCEPTION_EXECUTE_HANDLER)
                    {
                    }
                }
                g_cloth_override = ClothOverrideState{};
            }

            void apply_cloth_override(void *mesh_comp)
            {
                if (!is_valid_uobject(mesh_comp))
                    return;
                if (g_cloth_override.active && g_cloth_override.mesh_comp != mesh_comp)
                {
                    restore_cloth_override();
                }
                const auto &off = offsets();
                if (!g_cloth_override.active)
                {
                    g_cloth_override.mesh_comp = mesh_comp;
                    g_cloth_override.active = true;
                    __try
                    {
                        if (off.skel_comp_cloth_blend_weight_off >= 0)
                        {
                            memcpy(&g_cloth_override.saved_blend_weight,
                                   reinterpret_cast<const uint8_t *>(mesh_comp) + off.skel_comp_cloth_blend_weight_off,
                                   sizeof(float));
                            g_cloth_override.has_saved_blend = true;
                        }
                        if (off.skel_comp_cloth_dyn_blend_weight_off >= 0)
                        {
                            memcpy(&g_cloth_override.saved_dyn_blend_weight,
                                   reinterpret_cast<const uint8_t *>(mesh_comp) + off.skel_comp_cloth_dyn_blend_weight_off,
                                   sizeof(float));
                            g_cloth_override.has_saved_dyn_blend = true;
                        }
                    }
                    __except (EXCEPTION_EXECUTE_HANDLER)
                    {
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

            void apply_head_rotation(TArray<FBoneAtom> *atoms)
            {
                const int idx = g_rig.head_bone_idx;
                if (!g_eval.head_active || idx < 0 || idx >= atoms->Count)
                {
                    reset_head_applied_quat();
                    return;
                }

                float q_delta[4] = {};
                build_head_delta_quat_wxyz(g_eval.head_yaw_deg, g_eval.head_pitch_deg, g_eval.head_roll_deg, q_delta);

                FBoneAtom &atom = atoms->Data[idx];
                float q_anim[4] = {};
                ue_quat_to_wxyz(atom.rot, q_anim);
                qnormalize_wxyz(q_anim);

                // Row-vector UE3 convention: M(q_anim * q_delta) = M(q_delta) * M(q_anim),
                // applying q_delta in HEAD's own local axes before transforming into NECK space.
                float q_final[4] = {};
                qmul_wxyz(q_anim, q_delta, q_final);
                qnormalize_wxyz(q_final);
                qalign_hemisphere(q_final, q_anim);
                wxyz_to_ue_quat(q_final, atom.rot);

                memcpy(g_head_applied_q, q_delta, sizeof(g_head_applied_q));
            }

            void apply_body_pose(TArray<FBoneAtom> *atoms)
            {
                if (!g_eval.body_pose_active || g_eval.body_bone_count <= 0)
                    return;
                for (int i = 0; i < g_eval.body_bone_count; i++)
                {
                    const ResolvedBodyBone &b = g_eval.body_bones[i];
                    if (b.bone_idx < 0 || b.bone_idx >= atoms->Count)
                        continue;
                    FBoneAtom &atom = atoms->Data[b.bone_idx];
                    atom.rot[0] = b.rot[0];
                    atom.rot[1] = b.rot[1];
                    atom.rot[2] = b.rot[2];
                    atom.rot[3] = b.rot[3];
                    if (b.has_pos)
                    {
                        atom.trans[0] = b.pos_ue[0];
                        atom.trans[1] = b.pos_ue[1];
                        atom.trans[2] = b.pos_ue[2];
                    }
                }
            }

            void apply_char_yaw(TArray<FBoneAtom> *atoms)
            {
                const int idx = g_rig.root_bone_idx;
                if (!g_eval.char_yaw_active || idx < 0 || idx >= atoms->Count)
                    return;

                const float half = g_eval.char_yaw_deg * kDegToRad * 0.5f;
                const float q_yaw_z[4] = {cosf(half), 0.0f, 0.0f, sinf(half)};

                FBoneAtom &atom = atoms->Data[idx];
                float q_root[4] = {};
                ue_quat_to_wxyz(atom.rot, q_root);
                qnormalize_wxyz(q_root);

                // UE3 row-vector convention: M(q_yaw_z * q_root) = M(q_root) * M(q_yaw_z),
                // rotating the entire character around Component/World vertical Z-axis in place.
                float q_final[4] = {};
                qmul_wxyz(q_yaw_z, q_root, q_final);
                qnormalize_wxyz(q_final);
                qalign_hemisphere(q_final, q_root);
                wxyz_to_ue_quat(q_final, atom.rot);
            }

            void write_facial_bone_atom(TArray<FBoneAtom> *atoms, int b, const float dp_fx[3], const float dq_fx[4])
            {
                if (!g_eval.two_eyes && facefx::is_right_eye_socket_bone(b))
                    return;
                const int idx = g_rig.bone_idx[b];
                if (idx < 0 || idx >= atoms->Count)
                    return;

                FBoneAtom &atom = atoms->Data[idx];

                // Compute final rotation in FaceFX space: ref_rot_fx * dq_fx
                float final_fx[4] = {};
                qmul_wxyz(g_rig.ref_rot_fx[b], dq_fx, final_fx);
                qnormalize_wxyz(final_fx);

                // Convert FaceFX (w, x, y, z) -> UE3 FQuat (x, y, z, w) via Y-reflection
                float ue_q[4] = {};
                fx_wxyz_to_ue_quat(final_fx, ue_q);
                qalign_hemisphere(ue_q, g_rig.ref_rot_ue[b]);
                memcpy(atom.rot, ue_q, sizeof(atom.rot));

                // Convert FaceFX translation delta -> UE3 via Y-reflection: (dx, -dy, dz)
                atom.trans[0] = g_rig.ref_pos_ue[b][0] + dp_fx[0];
                atom.trans[1] = g_rig.ref_pos_ue[b][1] - dp_fx[1];
                atom.trans[2] = g_rig.ref_pos_ue[b][2] + dp_fx[2];
            }

            void apply_eye_gaze_bones(TArray<FBoneAtom> *atoms)
            {
                if (!g_eval.eye_gaze_active)
                    return;
                for (int k = 0; k < 4; k++)
                {
                    write_facial_bone_atom(atoms, kEyeBoneIds[k], g_eval.eye_dp_fx[k], g_eval.eye_dq_fx[k]);
                }
            }

            void apply_facial_bones(TArray<FBoneAtom> *atoms)
            {
                if (!g_eval.active || !atoms || !ptr_plausible(atoms->Data) || atoms->Count <= 0)
                    return;

                // Apply full-body cutscene pose & character yaw rotation first (head & face overrides layer cleanly on top)
                apply_body_pose(atoms);
                apply_char_yaw(atoms);

                // Apply additive HEAD rotation & tilt (independent of facial expression overrides)
                apply_head_rotation(atoms);

                if (g_eval.face_active)
                {
                    for (int b = 0; b < facefx::FB_Count; b++)
                    {
                        write_facial_bone_atom(atoms, b, g_eval.face_dp_fx[b], g_eval.face_dq_fx[b]);
                    }
                }
                else if (g_eval.suppress_eyelid_bones)
                {
                    for (int k = 0; k < 6; k++)
                    {
                        const int b = kEyelidBoneIds[k];
                        write_facial_bone_atom(atoms, b, g_eval.face_dp_fx[b], g_eval.face_dq_fx[b]);
                    }
                }

                // Apply Eye Gaze last so Face tab eye position always overrides whatever the current pose has
                apply_eye_gaze_bones(atoms);
            }

            bool ensure_morph_capacity(TArray<FActiveMorph> *arr, int32_t needed)
            {
                if (!arr)
                    return false;
                if (needed <= arr->Max && arr->Data)
                    return true;

                void **gm_ptr = globals().gmalloc_ptr;
                if (!gm_ptr || !ptr_plausible(*gm_ptr))
                    return false;
                void *gm = *gm_ptr;
                void **vtbl = nullptr;
                memcpy(&vtbl, gm, sizeof(vtbl));
                if (!ptr_plausible(vtbl))
                    return false;

                auto fn_realloc = reinterpret_cast<FnMallocRealloc>(vtbl[0x18 / sizeof(void *)]);
                if (!in_text_section(reinterpret_cast<void *>(fn_realloc)))
                    return false;

                const int32_t new_max = (needed < 8) ? 8 : (needed + 4);
                void *new_data = fn_realloc(gm, arr->Data, static_cast<size_t>(new_max) * sizeof(FActiveMorph), 8);
                if (!new_data)
                    return false;
                arr->Data = reinterpret_cast<FActiveMorph *>(new_data);
                arr->Max = new_max;
                return true;
            }

            void apply_facial_morphs(TArray<FActiveMorph> *out_morphs)
            {
                if (!g_eval.morphs_active || !out_morphs || g_rig.wink_target_count <= 0)
                    return;

                const float want = clampf(g_eval.eyes_close, 0.0f, 1.0f);

                for (int t = 0; t < g_rig.wink_target_count; t++)
                {
                    void *tgt = g_rig.wink_targets[t];
                    if (!tgt)
                        continue;

                    bool found = false;
                    if (out_morphs->Data && out_morphs->Count > 0)
                    {
                        for (int32_t i = 0; i < out_morphs->Count; i++)
                        {
                            if (out_morphs->Data[i].target == tgt)
                            {
                                out_morphs->Data[i].weight = want;
                                found = true;
                            }
                        }
                    }
                    if (!found && want > 0.001f)
                    {
                        if (ensure_morph_capacity(out_morphs, out_morphs->Count + 1))
                        {
                            out_morphs->Data[out_morphs->Count].target = tgt;
                            out_morphs->Data[out_morphs->Count].weight = want;
                            out_morphs->Count++;
                        }
                    }
                }
            }

            template <int Slot>
            void __fastcall hook_get_bone_atoms(void *anim_node, TArray<FBoneAtom> *atoms, void *required_bones,
                                                void *out_root_motion, void *b_has_root_motion, void *out_curve)
            {
                g_bone_hooks.origs[Slot](anim_node, atoms, required_bones, out_root_motion, b_has_root_motion, out_curve);
                if (anim_node && anim_node == g_rig.anim_tree)
                {
                    if (g_eval.active)
                    {
                        apply_facial_bones(atoms);
                        if (g_eval.suppress_cloth_physics && is_valid_rig_mesh(g_rig.mesh_comp))
                        {
                            // Skip frozen USqex03AnimSkelCtrl_Cloth / Neck SkelControls during ComposeSkeleton
                            // (UpdateSkelPose clears bIgnoreControllers back to 0 right after ComposeSkeleton)
                            // and keep PhysX cloth blend weights at 0 so capes/hair/sleeves use posed bone skinning.
                            safe_set_ignore_controllers(g_rig.mesh_comp, 1);
                            safe_zero_cloth_blend_weights(g_rig.mesh_comp);
                        }
                    }
                    else
                    {
                        reset_head_applied_quat();
                    }
                }
            }

            void *get_bone_hook_fn(int slot)
            {
                switch (slot)
                {
                case 0:
                    return reinterpret_cast<void *>(&hook_get_bone_atoms<0>);
                case 1:
                    return reinterpret_cast<void *>(&hook_get_bone_atoms<1>);
                case 2:
                    return reinterpret_cast<void *>(&hook_get_bone_atoms<2>);
                case 3:
                    return reinterpret_cast<void *>(&hook_get_bone_atoms<3>);
                case 4:
                    return reinterpret_cast<void *>(&hook_get_bone_atoms<4>);
                case 5:
                    return reinterpret_cast<void *>(&hook_get_bone_atoms<5>);
                case 6:
                    return reinterpret_cast<void *>(&hook_get_bone_atoms<6>);
                case 7:
                    return reinterpret_cast<void *>(&hook_get_bone_atoms<7>);
                default:
                    return nullptr;
                }
            }

            void __fastcall hook_animtree_get_active_morphs(void *anim_tree, TArray<FActiveMorph> *out_morphs)
            {
                g_orig_animtree_get_active_morphs(anim_tree, out_morphs);
                if (!g_update_active_morphs_hooked && g_eval.morphs_active && anim_tree && anim_tree == g_rig.anim_tree)
                {
                    apply_facial_morphs(out_morphs);
                }
            }

            void __fastcall hook_update_active_morphs(void *skel_mesh_comp)
            {
                g_orig_update_active_morphs(skel_mesh_comp);
                if (g_eval.morphs_active && skel_mesh_comp && skel_mesh_comp == g_rig.mesh_comp)
                {
                    const int off = globals().skel_comp_active_morphs_off;
                    if (off >= 0)
                    {
                        auto *active_morphs = reinterpret_cast<TArray<FActiveMorph> *>(
                            reinterpret_cast<uint8_t *>(skel_mesh_comp) + off);
                        apply_facial_morphs(active_morphs);
                    }
                }
            }

            void __fastcall hook_update_facefx(void *skel_mesh_comp, TArray<FBoneAtom> *atoms, int32_t b_force_update)
            {
                if (g_eval.stop_vanilla_blink && skel_mesh_comp && skel_mesh_comp == g_rig.mesh_comp)
                {
                    return;
                }
                g_orig_update_facefx(skel_mesh_comp, atoms, b_force_update);
            }

            template <int Slot>
            void __fastcall hook_morph_node_get_active_morphs(void *morph_node, TArray<FActiveMorph> *out_morphs)
            {
                g_morph_hooks.origs[Slot](morph_node, out_morphs);
                if (g_eval.morphs_active && morph_node && morph_node == g_rig.root_morph_node)
                {
                    apply_facial_morphs(out_morphs);
                }
            }

            void *get_morph_hook_fn(int slot)
            {
                switch (slot)
                {
                case 0:
                    return reinterpret_cast<void *>(&hook_morph_node_get_active_morphs<0>);
                case 1:
                    return reinterpret_cast<void *>(&hook_morph_node_get_active_morphs<1>);
                case 2:
                    return reinterpret_cast<void *>(&hook_morph_node_get_active_morphs<2>);
                case 3:
                    return reinterpret_cast<void *>(&hook_morph_node_get_active_morphs<3>);
                default:
                    return nullptr;
                }
            }

            // ============================================================================
            // Look-at-camera calculations (Eyes & Head)
            // ============================================================================

            bool world_point_to_head_local(void *mesh_comp, const float world_pt[3], Vec3 &out_local)
            {
                if (!world_pt || g_rig.head_bone_idx < 0)
                    return false;

                FMatrix head_m{};
                if (!safe_get_bone_matrix(mesh_comp, g_rig.head_bone_idx, head_m))
                    return false;

                auto vlen = [](float x, float y, float z)
                { return sqrtf(x * x + y * y + z * z); };
                const float sx = vlen(head_m.M[0][0], head_m.M[0][1], head_m.M[0][2]);
                const float sy = vlen(head_m.M[1][0], head_m.M[1][1], head_m.M[1][2]);
                const float sz = vlen(head_m.M[2][0], head_m.M[2][1], head_m.M[2][2]);
                if (sx < 1e-4f || sy < 1e-4f || sz < 1e-4f)
                    return false;

                const float hx[3] = {head_m.M[0][0] / sx, head_m.M[0][1] / sx, head_m.M[0][2] / sx};
                const float hy[3] = {head_m.M[1][0] / sy, head_m.M[1][1] / sy, head_m.M[1][2] / sy};
                const float hz[3] = {head_m.M[2][0] / sz, head_m.M[2][1] / sz, head_m.M[2][2] / sz};

                const float dx = world_pt[0] - head_m.M[3][0];
                const float dy = world_pt[1] - head_m.M[3][1];
                const float dz = world_pt[2] - head_m.M[3][2];

                out_local = {
                    (dx * hx[0] + dy * hx[1] + dz * hx[2]) / sx,
                    (dx * hy[0] + dy * hy[1] + dz * hy[2]) / sy,
                    (dx * hz[0] + dy * hz[1] + dz * hz[2]) / sz,
                };
                return true;
            }

            bool compute_eyes_look_at_camera(void *mesh_comp, const float cam_loc[3], float &out_yaw_deg, float &out_pitch_deg)
            {
                if (g_rig.bone_idx[facefx::FB_L_EYE] < 0 && g_rig.bone_idx[facefx::FB_R_EYE] < 0)
                    return false;

                Vec3 cam_head{};
                if (!world_point_to_head_local(mesh_comp, cam_loc, cam_head))
                    return false;

                // Average eye center (for flower-eye Zero, use L_EYE directly)
                Vec3 eye_c{};
                if (g_rig.two_eyes && g_rig.bone_idx[facefx::FB_L_EYE] >= 0 && g_rig.bone_idx[facefx::FB_R_EYE] >= 0)
                {
                    eye_c.x = 0.5f * (g_rig.ref_pos_ue[facefx::FB_L_EYE][0] + g_rig.ref_pos_ue[facefx::FB_R_EYE][0]);
                    eye_c.y = 0.5f * (g_rig.ref_pos_ue[facefx::FB_L_EYE][1] + g_rig.ref_pos_ue[facefx::FB_R_EYE][1]);
                    eye_c.z = 0.5f * (g_rig.ref_pos_ue[facefx::FB_L_EYE][2] + g_rig.ref_pos_ue[facefx::FB_R_EYE][2]);
                }
                else if (g_rig.bone_idx[facefx::FB_L_EYE] >= 0)
                {
                    eye_c = {g_rig.ref_pos_ue[facefx::FB_L_EYE][0], g_rig.ref_pos_ue[facefx::FB_L_EYE][1],
                             g_rig.ref_pos_ue[facefx::FB_L_EYE][2]};
                }
                else
                {
                    eye_c = {g_rig.ref_pos_ue[facefx::FB_R_EYE][0], g_rig.ref_pos_ue[facefx::FB_R_EYE][1],
                             g_rig.ref_pos_ue[facefx::FB_R_EYE][2]};
                }

                const float vx = cam_head.x - eye_c.x;
                const float vy = cam_head.y - eye_c.y;
                const float vz = cam_head.z - eye_c.z;
                const float dist = sqrtf(vx * vx + vy * vy + vz * vz);
                if (dist < 1e-3f)
                {
                    out_yaw_deg = 0.0f;
                    out_pitch_deg = 0.0f;
                    return true;
                }

                // UE3 HEAD local axes: +X = char left, -Y = char up, +Z = char forward
                const float nx = vx / dist;
                const float ny = vy / dist;
                const float nz = vz / dist;

                float fade = 1.0f;
                if (nz < 0.05f)
                {
                    fade = clampf((nz + 0.45f) / 0.50f, 0.0f, 1.0f);
                }

                const float fwd = fmaxf(nz, 0.05f);
                const float horiz = sqrtf(nx * nx + fwd * fwd);
                out_yaw_deg = clampf(atan2f(nx, fwd) * kRadToDeg, -26.0f, 26.0f) * fade;
                out_pitch_deg = clampf(atan2f(-ny, fmaxf(horiz, 0.05f)) * kRadToDeg, -22.0f, 15.0f) * fade;
                return true;
            }

            bool compute_head_look_at_camera(void *mesh_comp, const float cam_loc[3], float &out_yaw_deg, float &out_pitch_deg)
            {
                // Camera vector in the CURRENT (possibly overridden) HEAD frame
                Vec3 cam_head_cur{};
                if (!world_point_to_head_local(mesh_comp, cam_loc, cam_head_cur))
                    return false;

                // Undo the last applied head delta (M_cur = M(q_applied) * M_base -> v_base = v_cur * M(q_applied))
                // so head tracking computes against the unrotated animated HEAD frame without feedback oscillation.
                const Vec3 cam_head_base = qrot_wxyz(g_head_applied_q, cam_head_cur);

                const float dist = sqrtf(cam_head_base.x * cam_head_base.x +
                                         cam_head_base.y * cam_head_base.y +
                                         cam_head_base.z * cam_head_base.z);
                if (dist < 1e-3f)
                {
                    out_yaw_deg = 0.0f;
                    out_pitch_deg = 0.0f;
                    return true;
                }

                // UE3 HEAD local axes: +X = char left, -Y = char up, +Z = char forward
                const float nx = cam_head_base.x / dist;
                const float ny = cam_head_base.y / dist;
                const float nz = cam_head_base.z / dist;

                float fade = 1.0f;
                if (nz < -0.10f)
                {
                    fade = clampf((nz + 0.60f) / 0.50f, 0.0f, 1.0f);
                }

                const float horiz = sqrtf(nx * nx + nz * nz);
                out_yaw_deg = clampf(atan2f(nx, nz) * kRadToDeg, -65.0f, 65.0f) * fade;
                out_pitch_deg = clampf(atan2f(-ny, fmaxf(horiz, 0.05f)) * kRadToDeg, -38.0f, 38.0f) * fade;
                return true;
            }

            // ============================================================================
            // Build EvalFaceState from FaceParams + subsystems
            // ============================================================================

            struct FaceAccumCtx
            {
                EvalFaceState *eval;
                float weight;
                bool eye_gaze_pass;
            };

            void accum_delta_cb(const facefx::BonePoseDelta &d, void *user)
            {
                const auto *ctx = reinterpret_cast<const FaceAccumCtx *>(user);
                EvalFaceState &e = *ctx->eval;
                const float w = ctx->weight;
                const int b = d.bone_id;
                if (b < 0 || b >= facefx::FB_Count)
                    return;
                if (!e.two_eyes && facefx::is_right_eye_socket_bone(b))
                    return;
                if (g_rig.bone_idx[b] < 0)
                    return;

                auto accum_one = [&](float dp[3], float dq[4])
                {
                    dp[0] += w * d.dp_fx[0];
                    dp[1] += w * d.dp_fx[1];
                    dp[2] += w * d.dp_fx[2];

                    float q_scaled[4] = {};
                    qpow_wxyz(d.dq_parent_fx, w, q_scaled);
                    float q_next[4] = {};
                    qmul_wxyz(dq, q_scaled, q_next);
                    qnormalize_wxyz(q_next);
                    memcpy(dq, q_next, sizeof(q_next));
                };

                if (ctx->eye_gaze_pass)
                {
                    // Eye bones go into eye_dp_fx/eye_dq_fx; non-eye follow-through (e.g. eyelids) layers into face_dp_fx
                    for (int k = 0; k < 4; k++)
                    {
                        if (b == kEyeBoneIds[k])
                        {
                            accum_one(e.eye_dp_fx[k], e.eye_dq_fx[k]);
                            return;
                        }
                    }
                    accum_one(e.face_dp_fx[b], e.face_dq_fx[b]);
                }
                else
                {
                    accum_one(e.face_dp_fx[b], e.face_dq_fx[b]);
                }
            }

            void build_eval_state(EvalFaceState &e, const FaceParams &p, bool look_active, float look_yaw, float look_pitch,
                                  bool head_look_active, float head_look_yaw, float head_look_pitch)
            {
                e.active = false;
                e.body_pose_active = false;
                e.char_yaw_active = false;
                e.face_active = false;
                e.morphs_active = false;
                e.suppress_eyelid_bones = false;
                e.stop_vanilla_blink = false;
                e.eye_gaze_active = false;
                e.head_active = false;
                e.suppress_cloth_physics = false;
                e.two_eyes = g_rig.two_eyes;
                e.eyes_close = clampf(p.eyes_close, 0.0f, 1.0f);
                e.char_yaw_deg = 0.0f;
                e.head_yaw_deg = 0.0f;
                e.head_pitch_deg = 0.0f;
                e.head_roll_deg = 0.0f;
                e.body_bone_count = 0;

                memset(e.face_dp_fx, 0, sizeof(e.face_dp_fx));
                for (int b = 0; b < facefx::FB_Count; b++)
                {
                    e.face_dq_fx[b][0] = 1.0f;
                    e.face_dq_fx[b][1] = e.face_dq_fx[b][2] = e.face_dq_fx[b][3] = 0.0f;
                }
                memset(e.eye_dp_fx, 0, sizeof(e.eye_dp_fx));
                for (int k = 0; k < 4; k++)
                {
                    e.eye_dq_fx[k][0] = 1.0f;
                    e.eye_dq_fx[k][1] = e.eye_dq_fx[k][2] = e.eye_dq_fx[k][3] = 0.0f;
                }

                std::lock_guard<std::mutex> lk(g_mu);

                int pose_count = 0;
                auto add_pose_name = [&](const char *name, float weight, bool native_first = false)
                {
                    if (!name || weight <= 1e-4f)
                        return;
                    FaceAccumCtx ctx{&e, weight, false};
                    if (visit_pose_deltas_locked(name, native_first, &accum_delta_cb, &ctx))
                    {
                        pose_count++;
                    }
                };

                // When the Expression Editor is open with Solo Preview enabled, preview ONLY the pose being edited.
                if (const char *solo_pose = face_editor_is_solo_active_locked())
                {
                    e.eyes_close = 0.0f;
                    add_pose_name(solo_pose, 1.0f, is_native_preferred_pose(solo_pose));
                    e.face_active = true;
                    e.morphs_active = true;
                    e.head_active = false;
                    e.active = true;
                    return;
                }

                const float expr_w = clampf(p.expression_intensity, 0.0f, 1.5f);
                switch (p.expression)
                {
                case FaceExpression::None:
                    break;
                case FaceExpression::NeutralOpen:
                    break;
                case FaceExpression::Idle:
                    add_pose_name("Idle_1", expr_w);
                    break;
                case FaceExpression::Smile1:
                    add_pose_name("Smile_All1", expr_w);
                    break;
                case FaceExpression::Smile2:
                    add_pose_name("Smile_All2", expr_w);
                    break;
                case FaceExpression::Laugh:
                    add_pose_name("Laugh_All1", expr_w);
                    break;
                case FaceExpression::Sad:
                    add_pose_name("Sad_All1", expr_w);
                    break;
                case FaceExpression::Shout:
                    add_pose_name("Shout_All1", expr_w);
                    break;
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
                default:
                    break;
                }

                // Mix & Match Eye override
                const float eye_w = clampf(p.eye_intensity, 0.0f, 1.5f);
                switch (p.eye_preset)
                {
                case FaceEyePreset::Happy:
                    add_pose_name("Eye_Happy", eye_w);
                    break;
                case FaceEyePreset::Angry:
                    add_pose_name("Eye_Angry", eye_w);
                    break;
                case FaceEyePreset::Sad:
                    add_pose_name("Eye_Sad", eye_w);
                    break;
                case FaceEyePreset::Surprise:
                    add_pose_name("Eye_Surprise", eye_w);
                    break;
                case FaceEyePreset::Disgust:
                    add_pose_name("Eye_Disgust", eye_w);
                    break;
                default:
                    break;
                }

                // Mix & Match Mouth override
                const float mouth_w = clampf(p.mouth_intensity, 0.0f, 1.5f);
                switch (p.mouth_preset)
                {
                case FaceMouthPreset::Smile1:
                    add_pose_name("Mouth_Smile1", mouth_w);
                    break;
                case FaceMouthPreset::Smile2:
                    add_pose_name("Mouth_Smile2", mouth_w);
                    break;
                case FaceMouthPreset::Smile3:
                    add_pose_name("Mouth_Smile3", mouth_w);
                    break;
                case FaceMouthPreset::Laugh1:
                    add_pose_name("Mouth_Laugh1", mouth_w);
                    break;
                case FaceMouthPreset::Laugh2:
                    add_pose_name("Mouth_Laugh2", mouth_w);
                    break;
                case FaceMouthPreset::Shout:
                    add_pose_name("Mouth_Shout", mouth_w);
                    break;
                case FaceMouthPreset::Clench:
                    add_pose_name("Mouth_Clench", mouth_w);
                    break;
                case FaceMouthPreset::Disgust:
                    add_pose_name("Mouth_Disgust", mouth_w);
                    break;
                default:
                    break;
                }

                // Native per-character Blink_Left / Blink_Right
                const float bl = clampf(p.blink_left, 0.0f, 1.0f);
                if (bl > 1e-4f)
                {
                    add_pose_name("Blink_Left", bl, true);
                }
                if (g_rig.two_eyes)
                {
                    const float br = clampf(p.blink_right, 0.0f, 1.0f);
                    if (br > 1e-4f)
                    {
                        add_pose_name("Blink_Right", br, true);
                    }
                }

                auto add_eye_pose_name = [&](const char *name, float weight)
                {
                    if (!name || weight <= 1e-4f)
                        return;
                    FaceAccumCtx ctx{&e, weight, true};
                    visit_pose_deltas_locked(name, false, &accum_delta_cb, &ctx);
                };

                // Eye Gaze (Look at Camera + manual offset) via artist-authored FaceFX gaze poses.
                // Stored separately so Face tab eye position overrides whatever the current pose has
                // (cutscene player, saved pose, gameplay, or expression) without clobbering other facial bones.
                const bool has_eye_bones = (g_rig.bone_idx[facefx::FB_L_EYE] >= 0) ||
                                           (g_rig.two_eyes && g_rig.bone_idx[facefx::FB_R_EYE] >= 0);
                const bool eye_gaze_requested = look_active || fabsf(p.gaze_x) > 1e-4f || fabsf(p.gaze_y) > 1e-4f;
                e.eye_gaze_active = has_eye_bones && eye_gaze_requested;
                if (e.eye_gaze_active)
                {
                    const float total_yaw = (look_active ? look_yaw : 0.0f) + clampf(p.gaze_x, -1.0f, 1.0f) * 24.0f;
                    const float total_pitch = (look_active ? look_pitch : 0.0f) + clampf(p.gaze_y, -1.0f, 1.0f) * 20.0f;
                    if (total_yaw > 0.1f)
                    {
                        add_eye_pose_name("Eye_Right_Left_Left", clampf(total_yaw / 24.0f, 0.0f, 1.25f));
                    }
                    else if (total_yaw < -0.1f)
                    {
                        add_eye_pose_name("Eye_Right_Left_Right", clampf(-total_yaw / 24.0f, 0.0f, 1.25f));
                    }
                    if (total_pitch > 0.1f)
                    {
                        add_eye_pose_name("Eye_Up_Down_Up", clampf(total_pitch / 12.9f, 0.0f, 1.25f));
                    }
                    else if (total_pitch < -0.1f)
                    {
                        add_eye_pose_name("Eye_Up_Down_Down", clampf(-total_pitch / 25.0f, 0.0f, 1.25f));
                    }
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
                e.body_pose_active = pose_player_resolve_body_bones_locked(
                    p.body_pose_idx, e.body_bones, kMaxEvalBodyBones, e.body_bone_count);

                e.char_yaw_deg = clampf(p.char_yaw_deg, -180.0f, 180.0f);
                e.char_yaw_active = (g_rig.root_bone_idx >= 0) && (fabsf(e.char_yaw_deg) > 1e-3f);

                e.head_active = (g_rig.head_bone_idx >= 0) &&
                                (head_look_active || fabsf(total_head_yaw) > 1e-3f ||
                                 fabsf(total_head_pitch) > 1e-3f || fabsf(total_head_roll) > 1e-3f);
                // When cutscene playback is driving the face (Full Body + Face or Face Only),
                // don't let Face tab expression overrides clobber the cutscene's 38 facial bones
                // (eye gaze still overrides FBR_Eyes bones via e.eye_gaze_active).
                const bool cs_owns_face = pose_player_owns_face_locked(e.body_pose_active);
                e.face_active = !cs_owns_face &&
                                ((p.expression != FaceExpression::None) || (pose_count > 0) ||
                                 (e.eyes_close > 1e-4f));
                e.morphs_active = e.face_active || p.stop_vanilla_blink;
                if (!e.face_active)
                {
                    e.eyes_close = 0.0f;
                }
                e.suppress_eyelid_bones = !cs_owns_face && !e.face_active && p.stop_vanilla_blink;
                e.stop_vanilla_blink = p.stop_vanilla_blink;
                // Suppress frozen SkelControl cloth controllers & PhysX cloth blend whenever body, yaw, or head moves
                // (leave untouched when only facial expressions / Face-Only cutscene mode are active).
                const bool body_moved = e.body_pose_active && !pose_player_is_face_only_locked();
                e.suppress_cloth_physics = body_moved || e.char_yaw_active || e.head_active;
                e.active = e.body_pose_active || e.char_yaw_active || e.face_active ||
                           e.morphs_active || e.suppress_eyelid_bones || e.eye_gaze_active || e.head_active;
            }

            void publish_status(bool look_active, bool head_look_active)
            {
                std::lock_guard<std::mutex> lk(g_mu);
                const auto &cdesc = kCharTable[static_cast<int>(g_rig.char_id)];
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
                const facefx::PoseLibrary *native_lib = g_rig.native_library();
                g_status.demo_poses_loaded = g_rig.demo_lib ? static_cast<int>(g_rig.demo_lib->poses.size()) : 0;
                g_status.native_poses_loaded = native_lib ? static_cast<int>(native_lib->poses.size()) : 0;

                snprintf(g_status.char_name, sizeof(g_status.char_name), "%s", cdesc.display_name);
                snprintf(g_status.skel_name, sizeof(g_status.skel_name), "%s", g_rig.skel_name);
                if (g_rig.demo_lib && native_lib)
                {
                    snprintf(g_status.source_label, sizeof(g_status.source_label), "%s + %s",
                             native_lib->actor_name.c_str(), g_rig.demo_lib->actor_name.c_str());
                }
                else if (g_rig.demo_lib)
                {
                    snprintf(g_status.source_label, sizeof(g_status.source_label), "%s", g_rig.demo_lib->actor_name.c_str());
                }
                else if (native_lib)
                {
                    snprintf(g_status.source_label, sizeof(g_status.source_label), "%s", native_lib->actor_name.c_str());
                }
                else
                {
                    g_status.source_label[0] = '\0';
                }
            }

        } // namespace

        namespace face_detail
        {

            void ensure_bone_atoms_hooked(void *anim_tree)
            {
                g_bone_hooks.ensure_hooked(anim_tree, globals().anim_node_get_bone_atoms_vtoff,
                                           &get_bone_hook_fn, "AnimTree::GetBoneAtoms");
            }

            void ensure_morph_node_hooked(void *root_morph_node)
            {
                if (g_update_active_morphs_hooked || g_animtree_morph_hooked)
                    return;
                g_morph_hooks.ensure_hooked(root_morph_node, globals().morph_node_get_active_morphs_vtoff,
                                            &get_morph_hook_fn, "MorphNode::GetActiveMorphs");
            }

        } // namespace face_detail

        void face_install_hooks()
        {
            if (void *uam = globals().skel_comp_update_active_morphs_addr; uam && !g_update_active_morphs_hooked)
            {
                if (MH_CreateHook(uam, reinterpret_cast<void *>(&hook_update_active_morphs),
                                  reinterpret_cast<void **>(&g_orig_update_active_morphs)) == MH_OK &&
                    MH_EnableHook(uam) == MH_OK)
                {
                    g_update_active_morphs_hooked = true;
                    log_printf("[ue3/face] Hooked USkeletalMeshComponent::UpdateActiveMorphs at %p (ActiveMorphs=+0x%X)",
                               uam, globals().skel_comp_active_morphs_off);
                }
                else
                {
                    log_printf("[ue3/face] Warning: Failed to hook USkeletalMeshComponent::UpdateActiveMorphs");
                }
            }

            if (void *ufx = globals().skel_comp_update_facefx_addr; ufx && !g_update_facefx_hooked)
            {
                if (MH_CreateHook(ufx, reinterpret_cast<void *>(&hook_update_facefx),
                                  reinterpret_cast<void **>(&g_orig_update_facefx)) == MH_OK &&
                    MH_EnableHook(ufx) == MH_OK)
                {
                    g_update_facefx_hooked = true;
                    log_printf("[ue3/face] Hooked USkeletalMeshComponent::UpdateFaceFX at %p", ufx);
                }
                else
                {
                    log_printf("[ue3/face] Warning: Failed to hook USkeletalMeshComponent::UpdateFaceFX");
                }
            }

            void *addr = globals().anim_tree_get_active_morphs_addr;
            if (addr && !g_update_active_morphs_hooked && !g_animtree_morph_hooked)
            {
                if (MH_CreateHook(addr, reinterpret_cast<void *>(&hook_animtree_get_active_morphs),
                                  reinterpret_cast<void **>(&g_orig_animtree_get_active_morphs)) == MH_OK &&
                    MH_EnableHook(addr) == MH_OK)
                {
                    g_animtree_morph_hooked = true;
                    log_printf("[ue3/face] Hooked UAnimTree::GetActiveMorphs at %p", addr);
                }
                else
                {
                    log_printf("[ue3/face] Warning: Failed to hook UAnimTree::GetActiveMorphs (will fallback to MorphNode)");
                }
            }
        }

        void face_remove_hooks()
        {
            g_eval.active = false;
            g_eval.face_active = false;
            g_eval.morphs_active = false;
            g_eval.suppress_eyelid_bones = false;
            g_eval.stop_vanilla_blink = false;
            g_eval.eye_gaze_active = false;
            g_eval.head_active = false;
            g_eval.suppress_cloth_physics = false;
            restore_cloth_override();
            reset_head_applied_quat();
            if (g_update_facefx_hooked && globals().skel_comp_update_facefx_addr)
            {
                MH_DisableHook(globals().skel_comp_update_facefx_addr);
                g_update_facefx_hooked = false;
            }
            if (g_update_active_morphs_hooked && globals().skel_comp_update_active_morphs_addr)
            {
                MH_DisableHook(globals().skel_comp_update_active_morphs_addr);
                g_update_active_morphs_hooked = false;
            }
            if (g_animtree_morph_hooked && globals().anim_tree_get_active_morphs_addr)
            {
                MH_DisableHook(globals().anim_tree_get_active_morphs_addr);
                g_animtree_morph_hooked = false;
            }
            g_bone_hooks.disable_all();
            g_morph_hooks.disable_all();
            clear_rig_and_snapshot();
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
            if (!out_pos)
                return false;
            if (g_rig.unsupported_pawn || g_rig.head_bone_idx < 0 || !is_valid_rig_mesh(g_rig.mesh_comp))
                return false;
            FMatrix head_m{};
            if (!safe_get_bone_matrix(g_rig.mesh_comp, g_rig.head_bone_idx, head_m))
                return false;
            out_pos[0] = head_m.M[3][0];
            out_pos[1] = head_m.M[3][1];
            out_pos[2] = head_m.M[3][2];
            return true;
        }

        void face_tick(void *pawn, const float cam_loc[3], bool photomode_active, bool world_frozen)
        {
            const bool exit_flush = g_req_exit_flush.exchange(false, std::memory_order_acq_rel);
            if (!photomode_active && !exit_flush && !g_was_active)
                return;

            if (!is_reflection_ready())
                return;

            const auto &off = offsets();
            if (off.pawn_mesh_off < 0 || off.skel_comp_mesh_off < 0 || off.skel_comp_anims_off < 0)
                return;

            void *cur_pawn = is_valid_uobject(pawn) ? pawn : find_player_pawn();
            void *mesh_comp = nullptr;
            void *skel_mesh = nullptr;
            void *anim_tree = nullptr;

            if (is_valid_uobject(cur_pawn))
            {
                memcpy(&mesh_comp, reinterpret_cast<const uint8_t *>(cur_pawn) + off.pawn_mesh_off, sizeof(mesh_comp));
                if (is_valid_uobject(mesh_comp))
                {
                    memcpy(&skel_mesh, reinterpret_cast<const uint8_t *>(mesh_comp) + off.skel_comp_mesh_off, sizeof(skel_mesh));
                    memcpy(&anim_tree, reinterpret_cast<const uint8_t *>(mesh_comp) + off.skel_comp_anims_off, sizeof(anim_tree));
                    if (!is_valid_uobject(skel_mesh))
                        skel_mesh = nullptr;
                    if (!is_valid_uobject(anim_tree))
                        anim_tree = nullptr;
                }
                else
                {
                    mesh_comp = nullptr;
                }
            }

            bool rig_changed = false;
            if (mesh_comp != g_rig.mesh_comp || skel_mesh != g_rig.skel_mesh || anim_tree != g_rig.anim_tree)
            {
                restore_cloth_override();
                reset_head_applied_quat();
                g_head_look_valid = false;
                if (mesh_comp && skel_mesh && anim_tree)
                {
                    safe_scan_rig(cur_pawn, mesh_comp, skel_mesh, anim_tree);
                    // Publish snapshot under g_mu so UI-thread readers never race with g_rig mutations;
                    // clear right-eye blink on 1-eyed characters and reload editor/cutscene state for new char.
                    {
                        std::lock_guard<std::mutex> lk(g_mu);
                        publish_rig_snapshot_locked();
                        if (!g_rig.two_eyes && g_params.blink_right != 0.0f)
                        {
                            g_params.blink_right = 0.0f;
                            g_params_gen.fetch_add(1, std::memory_order_release);
                        }
                        face_editor_on_rig_changed_locked();
                        const char *new_ckey = kCharTable[static_cast<int>(g_rig.char_id)].key;
                        pose_player_on_rig_changed_locked(new_ckey);
                    }
                }
                else
                {
                    clear_rig_and_snapshot();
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
            if (pose_player_tick_playback(rig_ok, photomode_active))
            {
                dirty = true;
            }

            bool head_look_active = false;
            if (rig_ok && params.head_look_at_camera && cam_loc)
            {
                float hyaw = 0.0f, hpitch = 0.0f;
                if (compute_head_look_at_camera(mesh_comp, cam_loc, hyaw, hpitch))
                {
                    head_look_active = true;
                    if (!g_head_look_valid || fabsf(hyaw - g_head_look_yaw) > 0.08f ||
                        fabsf(hpitch - g_head_look_pitch) > 0.08f)
                    {
                        g_head_look_yaw = hyaw;
                        g_head_look_pitch = hpitch;
                        g_head_look_valid = true;
                        dirty = true;
                    }
                }
            }
            else if (g_head_look_valid)
            {
                g_head_look_valid = false;
                dirty = true;
            }

            bool look_active = false;
            if (rig_ok && params.look_at_camera && cam_loc)
            {
                float yaw = 0.0f, pitch = 0.0f;
                if (compute_eyes_look_at_camera(mesh_comp, cam_loc, yaw, pitch))
                {
                    look_active = true;
                    if (!g_look_valid || fabsf(yaw - g_look_yaw) > 0.08f || fabsf(pitch - g_look_pitch) > 0.08f)
                    {
                        g_look_yaw = yaw;
                        g_look_pitch = pitch;
                        g_look_valid = true;
                        dirty = true;
                    }
                }
            }
            else if (g_look_valid)
            {
                g_look_valid = false;
                dirty = true;
            }

            if (rig_ok)
            {
                build_eval_state(g_eval, params, look_active, g_look_yaw, g_look_pitch,
                                 head_look_active, g_head_look_yaw, g_head_look_pitch);
            }
            else
            {
                g_eval.active = false;
                g_eval.body_pose_active = false;
                g_eval.char_yaw_active = false;
                g_eval.body_bone_count = 0;
                g_eval.face_active = false;
                g_eval.morphs_active = false;
                g_eval.suppress_eyelid_bones = false;
                g_eval.stop_vanilla_blink = false;
                g_eval.eye_gaze_active = false;
                g_eval.head_active = false;
                g_eval.suppress_cloth_physics = false;
            }

            const bool was_cloth_suppressed = g_cloth_override.active;
            if (rig_ok && g_eval.suppress_cloth_physics)
            {
                apply_cloth_override(mesh_comp);
            }
            else if (g_cloth_override.active)
            {
                restore_cloth_override();
            }
            if (was_cloth_suppressed != g_cloth_override.active)
            {
                dirty = true;
            }

            if (photomode_active || exit_flush)
            {
                publish_status(look_active, head_look_active);
            }

            const bool need_flush = rig_ok && dirty && (g_eval.active || g_was_active || was_cloth_suppressed || exit_flush);
            if (need_flush && (world_frozen || exit_flush))
            {
                safe_force_skel_update(mesh_comp);
            }

            g_applied_gen = gen;
            g_was_active = g_eval.active;

            if (!photomode_active && !g_eval.active)
            {
                reset_head_applied_quat();
                g_head_look_valid = false;
                clear_rig_and_snapshot();
            }
        }

    } // namespace ue3

    FaceParams face_get_params()
    {
        std::lock_guard<std::mutex> lk(ue3::face_detail::g_mu);
        return ue3::face_detail::g_params;
    }

    void face_set_params(const FaceParams &params)
    {
        std::lock_guard<std::mutex> lk(ue3::face_detail::g_mu);
        ue3::face_detail::g_params = params;
        ue3::face_detail::g_params_gen.fetch_add(1, std::memory_order_release);
    }

    void face_reset_overrides()
    {
        std::lock_guard<std::mutex> lk(ue3::face_detail::g_mu);
        const FaceExpression keep_expr = ue3::face_detail::g_params.expression;
        const float keep_int = ue3::face_detail::g_params.expression_intensity;
        const int32_t keep_body = ue3::face_detail::g_params.body_pose_idx;
        const float keep_yaw = ue3::face_detail::g_params.char_yaw_deg;
        ue3::face_detail::g_params = FaceParams{};
        ue3::face_detail::g_params.expression = keep_expr;
        ue3::face_detail::g_params.expression_intensity = keep_int;
        ue3::face_detail::g_params.body_pose_idx = keep_body;
        ue3::face_detail::g_params.char_yaw_deg = keep_yaw;
        ue3::face_detail::g_params_gen.fetch_add(1, std::memory_order_release);
    }

    void face_reset_all()
    {
        std::lock_guard<std::mutex> lk(ue3::face_detail::g_mu);
        ue3::face_detail::g_params = FaceParams{};
        ue3::face_detail::g_params_gen.fetch_add(1, std::memory_order_release);
    }

    FaceUiStatus face_get_status()
    {
        std::lock_guard<std::mutex> lk(ue3::face_detail::g_mu);
        return ue3::g_status;
    }

    void face_init(const wchar_t *exe_dir, bool editor_enabled)
    {
        std::lock_guard<std::mutex> lk(ue3::face_detail::g_mu);
        const std::wstring base_dir = (exe_dir && exe_dir[0]) ? exe_dir : L".";
        ue3::face_detail::face_editor_init_locked(base_dir, editor_enabled);
        ue3::face_detail::pose_player_init_locked(base_dir);
    }

} // namespace dod3
