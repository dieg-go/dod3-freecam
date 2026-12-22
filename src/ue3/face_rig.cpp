#include "ue3/face_internal.h"
#include "ue3/reflect.h"
#include "log.h"
#include <windows.h>
#include <math.h>
#include <string.h>

namespace dod3::ue3::face_detail
{

    const CharDescriptor kCharTable[static_cast<int>(CharId::Count)] = {
        {CharId::Unknown, "Unknown", "Unknown", true, false, nullptr, nullptr},
        {CharId::Zero, "Zero", "Zero", false, false, L"Sqex03Game\\CookedPCConsole\\Sqex03GameData.upk", "FaceFX_PL_00"},
        {CharId::ZeroPrologue, "ZeroPrologue", "Zero (Prologue)", true, false, L"Sqex03Game\\CookedPCConsole\\PL_01_SF.upk", "FaceFX_PL_01"},
        {CharId::One, "One", "One", true, false, L"DLC\\ADDSCENARIO00001\\SS_000_DLC_SF.upk", "FaceFX_SS_00"},
        {CharId::Two, "Two", "Two", true, false, L"DLC\\ADDSCENARIO00002\\SS_002_DLC_SF.upk", "FaceFX_SS_02"},
        {CharId::Three, "Three", "Three", true, false, L"DLC\\ADDSCENARIO00003\\SS_003_DLC_SF.upk", "FaceFX_SS_03"},
        {CharId::Four, "Four", "Four", true, false, L"DLC\\ADDSCENARIO00004\\SS_004_DLC_SF.upk", "FaceFX_SS_04"},
        {CharId::Five, "Five", "Five", true, false, L"DLC\\ADDSCENARIO00005\\SS_005_DLC_SF.upk", "FaceFX_SS_05"},
        {CharId::BrotherOne, "BrotherOne", "Brother One", true, false, L"DLC\\ADDSCENARIO00001\\SS_001_DLC_SF.upk", "FaceFX_SS_01"},
        {CharId::Dragon, "Dragon", "Dragon", true, true, nullptr, nullptr},
    };

    namespace
    {

        // Verified UE3 runtime struct layouts in Sqex03Game.exe (Win64)
        constexpr size_t kMeshBoneSize = 0x50;
        constexpr size_t kMeshBoneOrientOff = 0x10;
        constexpr size_t kMeshBonePosOff = 0x20;

        std::wstring g_game_root;
        std::once_flag g_game_root_once;
        uint64_t g_rig_gen_counter = 0;

        bool g_demo_1eye_tried = false;
        bool g_demo_2eye_tried = false;
        facefx::PoseLibrary g_demo_1eye;
        facefx::PoseLibrary g_demo_2eye;

        bool g_native_tried[static_cast<int>(CharId::Count)] = {};
        facefx::PoseLibrary g_native_libs[static_cast<int>(CharId::Count)];

        const facefx::PoseLibrary *get_demo_library(bool two_eyes)
        {
            ensure_game_root();
            if (g_game_root.empty())
                return nullptr;

            if (!two_eyes)
            {
                if (!g_demo_1eye_tried)
                {
                    g_demo_1eye_tried = true;
                    const std::wstring path = g_game_root + L"Sqex03Game\\CookedPCConsole\\PL_ALL_SF.upk";
                    std::string err;
                    const ULONGLONG t0 = GetTickCount64();
                    if (facefx::load_facefx_from_upk(path.c_str(), "PL_00_demo_FaceFX_Asset", g_demo_1eye, &err))
                    {
                        log_printf("[ue3/face] Loaded PL_00_demo_FaceFX_Asset (%zu poses, %llums)",
                                   g_demo_1eye.poses.size(), (unsigned long long)(GetTickCount64() - t0));
                    }
                    else
                    {
                        log_printf("[ue3/face] Warning: Failed to load PL_00_demo_FaceFX_Asset: %s", err.c_str());
                    }
                }
                return g_demo_1eye.poses.empty() ? nullptr : &g_demo_1eye;
            }

            if (!g_demo_2eye_tried)
            {
                g_demo_2eye_tried = true;
                const std::wstring path = g_game_root + L"Sqex03Game\\CookedPCConsole\\BG00_20_M0020_E0900_SP.umap";
                std::string err;
                const ULONGLONG t0 = GetTickCount64();
                if (facefx::load_facefx_from_upk(path.c_str(), "PL_01_NO_L_ARM_FaceFX_Asset", g_demo_2eye, &err))
                {
                    log_printf("[ue3/face] Loaded PL_01_NO_L_ARM_FaceFX_Asset (%zu poses, %llums)",
                               g_demo_2eye.poses.size(), (unsigned long long)(GetTickCount64() - t0));
                }
                else
                {
                    log_printf("[ue3/face] Warning: Failed to load PL_01_NO_L_ARM_FaceFX_Asset: %s (falling back to PL_00_demo)",
                               err.c_str());
                }
            }
            if (!g_demo_2eye.poses.empty())
                return &g_demo_2eye;
            return get_demo_library(false);
        }

        // SEH helper: try reading live UFaceFXAsset::RawFaceFXActorBytes directly from RAM
        bool read_live_facefx_bytes(void *skel_mesh, const uint8_t **out_data, size_t *out_size)
        {
            *out_data = nullptr;
            *out_size = 0;
            const auto &off = offsets();
            if (!is_valid_uobject(skel_mesh) || off.skel_mesh_facefx_asset_off < 0 || off.facefx_raw_actor_bytes_off < 0)
                return false;

            __try
            {
                void *ffx_asset = nullptr;
                memcpy(&ffx_asset, reinterpret_cast<const uint8_t *>(skel_mesh) + off.skel_mesh_facefx_asset_off,
                       sizeof(ffx_asset));
                if (!is_valid_uobject(ffx_asset))
                    return false;

                TArray<uint8_t> raw{};
                memcpy(&raw, reinterpret_cast<const uint8_t *>(ffx_asset) + off.facefx_raw_actor_bytes_off, sizeof(raw));
                if (!ptr_plausible_unaligned(raw.Data) || raw.Count < 64 || raw.Count > 4 * 1024 * 1024)
                    return false;
                *out_data = raw.Data;
                *out_size = static_cast<size_t>(raw.Count);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        const facefx::PoseLibrary *get_native_library(CharId cid, void *skel_mesh, facefx::PoseLibrary &live_buf, bool &out_is_live)
        {
            out_is_live = false;
            // Prefer the equipped SkeletalMesh's own live UFaceFXAsset in RAM if RawFaceFXActorBytes is populated
            const uint8_t *raw_data = nullptr;
            size_t raw_size = 0;
            if (read_live_facefx_bytes(skel_mesh, &raw_data, &raw_size))
            {
                std::string err;
                if (facefx::parse_facb(raw_data, raw_size, live_buf, &err))
                {
                    log_printf("[ue3/face] Parsed live UFaceFXAsset '%s' from RAM (%zu poses, 2eye_blink=%d)",
                               live_buf.actor_name.c_str(), live_buf.poses.size(), live_buf.has_right_eye_blink ? 1 : 0);
                    out_is_live = true;
                    return &live_buf;
                }
            }

            const int idx = static_cast<int>(cid);
            if (idx <= 0 || idx >= static_cast<int>(CharId::Count))
                return nullptr;
            const auto &desc = kCharTable[idx];
            if (!desc.native_rel_path || !desc.native_export)
                return nullptr;

            if (!g_native_tried[idx])
            {
                g_native_tried[idx] = true;
                ensure_game_root();
                if (!g_game_root.empty())
                {
                    const std::wstring path = g_game_root + desc.native_rel_path;
                    std::string err;
                    if (facefx::load_facefx_from_upk(path.c_str(), desc.native_export, g_native_libs[idx], &err))
                    {
                        log_printf("[ue3/face] Loaded native %s from disk (%zu poses, 2eye_blink=%d)",
                                   desc.native_export, g_native_libs[idx].poses.size(),
                                   g_native_libs[idx].has_right_eye_blink ? 1 : 0);
                    }
                    else
                    {
                        log_printf("[ue3/face] Warning: Failed loading native %s: %s", desc.native_export, err.c_str());
                    }
                }
            }
            return g_native_libs[idx].poses.empty() ? nullptr : &g_native_libs[idx];
        }

        CharId detect_character(void *pawn, const char *skel_name)
        {
            char pawn_cls[96] = {};
            if (is_valid_uobject(pawn))
            {
                if (void *cls = get_obj_class(pawn))
                {
                    get_obj_name(cls, pawn_cls, sizeof(pawn_cls));
                }
            }

            if (str_icontains(pawn_cls, "Dragon") || str_icontains(skel_name, "dr_0") || str_icontains(skel_name, "dr0"))
                return CharId::Dragon;
            if (str_icontains(pawn_cls, "SS00") || str_icontains(skel_name, "ss_000"))
                return CharId::One;
            if (str_icontains(pawn_cls, "SS01") || str_icontains(skel_name, "ss_001"))
                return CharId::BrotherOne;
            if (str_icontains(pawn_cls, "SS02") || str_icontains(skel_name, "ss_002"))
                return CharId::Two;
            if (str_icontains(pawn_cls, "SS03") || str_icontains(skel_name, "ss_003"))
                return CharId::Three;
            if (str_icontains(pawn_cls, "SS04") || str_icontains(skel_name, "ss_004"))
                return CharId::Four;
            if (str_icontains(pawn_cls, "SS05") || str_icontains(skel_name, "ss_005"))
                return CharId::Five;
            if (str_icontains(skel_name, "pl_01"))
                return CharId::ZeroPrologue;
            if (str_icontains(skel_name, "pl_00") || str_icontains(pawn_cls, "PawnPlayer"))
                return CharId::Zero;
            return CharId::Unknown;
        }

        void collect_wink_targets_from_set(void *morph_set, ScannedRig &rig)
        {
            const auto &off = offsets();
            if (!is_valid_uobject(morph_set) || off.morph_set_targets_off < 0)
                return;

            TArray<void *> targets{};
            memcpy(&targets, reinterpret_cast<const uint8_t *>(morph_set) + off.morph_set_targets_off, sizeof(targets));
            if (!ptr_plausible(targets.Data) || targets.Count <= 0 || targets.Count > 512)
                return;

            char set_name[128] = "?";
            get_obj_name(morph_set, set_name, sizeof(set_name));

            char name_buf[128];
            char existing_buf[128];
            for (int32_t i = 0; i < targets.Count && rig.wink_target_count < kMaxWinkTargets; i++)
            {
                void *mt = targets.Data[i];
                if (!is_valid_uobject(mt))
                    continue;
                if (!get_obj_name(mt, name_buf, sizeof(name_buf)))
                    continue;
                if (str_icontains(name_buf, "Wink"))
                {
                    bool dup = false;
                    for (int k = 0; k < rig.wink_target_count; k++)
                    {
                        if (rig.wink_targets[k] == mt ||
                            (get_obj_name(rig.wink_targets[k], existing_buf, sizeof(existing_buf)) &&
                             _stricmp(existing_buf, name_buf) == 0))
                        {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup)
                    {
                        rig.wink_targets[rig.wink_target_count++] = mt;
                        log_printf("[ue3/face]   morph: %s.%s", set_name, name_buf);
                    }
                }
            }
        }

        void *get_morph_set_base_mesh(void *morph_set)
        {
            const auto &off = offsets();
            if (!is_valid_uobject(morph_set) || off.morph_set_base_mesh_off < 0)
                return nullptr;
            void *base_mesh = nullptr;
            memcpy(&base_mesh, reinterpret_cast<const uint8_t *>(morph_set) + off.morph_set_base_mesh_off, sizeof(base_mesh));
            return base_mesh;
        }

        void scan_rig_impl(void *pawn, void *mesh_comp, void *skel_mesh, void *anim_tree)
        {
            const auto &off = offsets();
            const int ref_skel_off = globals().skel_mesh_ref_skeleton_off;

            g_rig.clear();
            g_rig.mesh_comp = mesh_comp;
            g_rig.skel_mesh = skel_mesh;
            g_rig.anim_tree = anim_tree;

            get_obj_name(skel_mesh, g_rig.skel_name, sizeof(g_rig.skel_name));

            g_rig.char_id = detect_character(pawn, g_rig.skel_name);
            const auto &cdesc = kCharTable[static_cast<int>(g_rig.char_id)];
            g_rig.two_eyes = cdesc.two_eyes;
            g_rig.unsupported_pawn = cdesc.unsupported;

            if (g_rig.unsupported_pawn)
            {
                log_printf("[ue3/face] Unsupported playable pawn (%s, skel=%s)", cdesc.display_name, g_rig.skel_name);
                return;
            }

            // 1. Scan USkeletalMesh::RefSkeleton (TArray<FMeshBone>, stride 0x50)
            if (ref_skel_off >= 0)
            {
                TArray<uint8_t> ref_skel{};
                memcpy(&ref_skel, reinterpret_cast<const uint8_t *>(skel_mesh) + ref_skel_off, sizeof(ref_skel));
                if (ptr_plausible(ref_skel.Data) && ref_skel.Count > 0 && ref_skel.Count < 1024)
                {
                    char bname[128];
                    for (int32_t i = 0; i < ref_skel.Count; i++)
                    {
                        const uint8_t *bone_ptr = ref_skel.Data + static_cast<size_t>(i) * kMeshBoneSize;
                        FName fn{};
                        memcpy(&fn, bone_ptr, sizeof(fn));
                        if (!read_fname(fn, bname, sizeof(bname)))
                            continue;

                        RigBoneRef rref{};
                        rref.name = bname;
                        rref.idx = i;
                        memcpy(rref.ref_pos_ue, bone_ptr + kMeshBonePosOff, 12);
                        if (_stricmp(bname, "M_ROOT") == 0)
                        {
                            g_rig.root_bone_idx = i;
                        }
                        else if (_stricmp(bname, "M_CENTER") == 0)
                        {
                            g_rig.mcenter_len = sqrtf(rref.ref_pos_ue[0] * rref.ref_pos_ue[0] +
                                                      rref.ref_pos_ue[1] * rref.ref_pos_ue[1] +
                                                      rref.ref_pos_ue[2] * rref.ref_pos_ue[2]);
                        }
                        g_rig.all_bones.push_back(std::move(rref));

                        if (_stricmp(bname, "HEAD") == 0)
                        {
                            g_rig.head_bone_idx = i;
                            continue;
                        }

                        const int fb_id = facefx::find_facial_bone_id(bname);
                        if (fb_id >= 0 && g_rig.bone_idx[fb_id] < 0)
                        {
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
            if (off.skel_comp_morph_sets_off >= 0)
            {
                TArray<void *> morph_sets{};
                memcpy(&morph_sets, reinterpret_cast<const uint8_t *>(mesh_comp) + off.skel_comp_morph_sets_off,
                       sizeof(morph_sets));
                if (ptr_plausible(morph_sets.Data) && morph_sets.Count > 0 && morph_sets.Count < 64)
                {
                    for (int32_t i = 0; i < morph_sets.Count; i++)
                    {
                        collect_wink_targets_from_set(morph_sets.Data[i], g_rig);
                    }
                }
            }
            if (g_rig.wink_target_count == 0 && globals().objects && ptr_plausible(globals().objects->Data))
            {
                char cls_buf[64];
                for (int32_t i = 0; i < globals().objects->Count; i++)
                {
                    void *obj = globals().objects->Data[i];
                    if (!ptr_plausible(obj) || (get_obj_flags(obj) & kRF_ClassDefaultObject))
                        continue;
                    void *cls = get_obj_class(obj);
                    if (!cls || !get_obj_name(cls, cls_buf, sizeof(cls_buf)) || strcmp(cls_buf, "MorphTargetSet") != 0)
                        continue;
                    if (get_morph_set_base_mesh(obj) == skel_mesh)
                    {
                        collect_wink_targets_from_set(obj, g_rig);
                    }
                }
            }

            // 3. Hook AnimTree::GetBoneAtoms and optional MorphNode::GetActiveMorphs fallback
            ensure_bone_atoms_hooked(anim_tree);
            if (off.anim_tree_root_morph_nodes_off >= 0 && is_valid_uobject(anim_tree))
            {
                TArray<void *> roots{};
                memcpy(&roots, reinterpret_cast<const uint8_t *>(anim_tree) + off.anim_tree_root_morph_nodes_off, sizeof(roots));
                if (ptr_plausible(roots.Data) && roots.Count > 0 && is_valid_uobject(roots.Data[0]))
                {
                    g_rig.root_morph_node = roots.Data[0];
                    ensure_morph_node_hooked(g_rig.root_morph_node);
                }
            }

            // 4. Load native per-character gameplay FaceFXAsset + hybrid cutscene FaceFXAsset
            bool is_live = false;
            const facefx::PoseLibrary *native_lib = get_native_library(g_rig.char_id, skel_mesh, g_rig.live_native_buf, is_live);
            g_rig.native_is_live = is_live;
            g_rig.native_disk_lib = is_live ? nullptr : native_lib;
            if (native_lib && g_rig.char_id == CharId::Zero && native_lib->has_right_eye_blink)
            {
                // Respect modded/two-eyed Zero meshes if their live FaceFXAsset authors Blink_Right
                g_rig.two_eyes = true;
            }
            g_rig.demo_lib = get_demo_library(g_rig.two_eyes);

            log_printf("[ue3/face] Rig scanned: char=%s skel=%s eyes=%s bones=%d/%d wink_morphs=%d demo_poses=%zu native_poses=%zu",
                       cdesc.display_name, g_rig.skel_name, g_rig.two_eyes ? "2-eye" : "1-eye",
                       g_rig.facial_bones_found, facefx::FB_Count, g_rig.wink_target_count,
                       g_rig.demo_lib ? g_rig.demo_lib->poses.size() : 0,
                       native_lib ? native_lib->poses.size() : 0);
        }

    } // namespace

    void ensure_game_root()
    {
        std::call_once(g_game_root_once, []()
                       {
            wchar_t exe_path[MAX_PATH] = {};
            if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) == 0)
                return;

            // Strip "\Binaries\Win64\Sqex03Game.exe" -> "<game_root>\"
            std::wstring p(exe_path);
            for (int strip = 0; strip < 3; strip++)
            {
                const size_t slash = p.find_last_of(L"\\/");
                if (slash == std::wstring::npos)
                    return;
                p.resize(slash);
            }
            p.push_back(L'\\');
            g_game_root = p; });
    }

    const std::wstring &get_game_root()
    {
        ensure_game_root();
        return g_game_root;
    }

    void safe_scan_rig(void *pawn, void *mesh_comp, void *skel_mesh, void *anim_tree)
    {
        __try
        {
            scan_rig_impl(pawn, mesh_comp, skel_mesh, anim_tree);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            log_printf("[ue3/face] Exception 0x%08X during rig scan", GetExceptionCode());
            g_rig.clear();
        }
        g_rig.rig_gen = ++g_rig_gen_counter;
    }

    void safe_force_skel_update(void *mesh_comp)
    {
        auto fn = globals().force_skel_update;
        if (!fn || !is_valid_uobject(mesh_comp))
            return;
        __try
        {
            fn(mesh_comp);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            log_printf("[ue3/face] Exception 0x%08X in ForceSkelUpdate", GetExceptionCode());
        }
    }

    bool is_valid_rig_mesh(void *mesh_comp)
    {
        if (!is_valid_uobject(mesh_comp))
            return false;
        void *cls = get_obj_class(mesh_comp);
        char cls_name[64] = {};
        if (!cls || !get_obj_name(cls, cls_name, sizeof(cls_name)))
            return false;
        if (!str_icontains(cls_name, "SkeletalMeshComponent"))
            return false;

        const auto &off = offsets();
        if (off.skel_comp_mesh_off < 0)
            return false;
        void *cur_skel = nullptr;
        memcpy(&cur_skel, reinterpret_cast<const uint8_t *>(mesh_comp) + off.skel_comp_mesh_off, sizeof(cur_skel));
        return cur_skel != nullptr && cur_skel == g_rig.skel_mesh && is_valid_uobject(cur_skel);
    }

    bool safe_get_bone_matrix(void *mesh_comp, int32_t bone_idx, FMatrix &out_m)
    {
        auto fn = globals().get_bone_matrix;
        if (!fn || bone_idx < 0 || !is_valid_rig_mesh(mesh_comp))
            return false;
        __try
        {
            fn(mesh_comp, &out_m, bone_idx);
            return isfinite(out_m.M[3][0]) && isfinite(out_m.M[3][1]) && isfinite(out_m.M[3][2]);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    void publish_rig_snapshot_locked()
    {
        g_rig_snap.copy_from(g_rig);
    }

    void clear_rig_and_snapshot()
    {
        g_rig.clear();
        g_rig.rig_gen = ++g_rig_gen_counter;
        std::lock_guard<std::mutex> lk(g_mu);
        g_rig_snap.clear();
    }

    const facefx::PoseData *find_stock_pose_locked(const char *name, bool native_first)
    {
        const facefx::PoseLibrary *native_lib = g_rig_snap.native_library();
        if (native_first)
        {
            if (native_lib)
            {
                if (const auto *p = native_lib->find_pose(name))
                    return p;
            }
            if (g_rig_snap.demo_lib)
            {
                if (const auto *p = g_rig_snap.demo_lib->find_pose(name))
                    return p;
            }
            return nullptr;
        }
        if (g_rig_snap.demo_lib)
        {
            if (const auto *p = g_rig_snap.demo_lib->find_pose(name))
                return p;
        }
        if (native_lib)
        {
            if (const auto *p = native_lib->find_pose(name))
                return p;
        }
        return nullptr;
    }

} // namespace dod3::ue3::face_detail
