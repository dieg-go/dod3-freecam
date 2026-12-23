#include "ue3/reflect.h"
#include "ue3/scanner.h"
#include "log.h"
#include <windows.h>
#include <math.h>
#include <string.h>
#include <atomic>

namespace dod3::ue3 {

namespace {

EngineGlobals g_globals{};
ReflectedOffsets g_offsets{};

int g_fname_str_offset = -1;
int g_struct_super_offset = -1;
int g_struct_children_offset = -1;
int g_prop_offset_offset = -1;
int g_bool_bitmask_offset = -1;

void* g_cls_world_info = nullptr;
void* g_cached_world_info = nullptr;
void* g_cached_world_info_cls = nullptr;
void* g_last_pc = nullptr;
void* g_last_hud = nullptr;

ULONGLONG g_next_reflect_try_ms = 0;
int g_reflect_attempts = 0;
std::atomic<bool> g_reflection_ready{ false };
std::atomic<bool> g_reflection_failed{ false };

bool code_contains(const uint8_t* code, size_t len, const uint8_t* pat, size_t pat_len)
{
    if (!code || len < pat_len) return false;
    for (size_t i = 0; i + pat_len <= len; i++) {
        if (memcmp(code + i, pat, pat_len) == 0) return true;
    }
    return false;
}

// Visits every occurrence of `needle` in .rdata and every RIP-relative LEA in .text that references it,
// returning the start of the first containing function accepted by `pred(fn_start, fn_len)`.
template <typename Pred>
void* find_function_by_string_xrefs(const void* needle, size_t len, Pred pred)
{
    const SectionView& rd = sec_rdata();
    const SectionView& tx = sec_text();
    if (!rd.start || !tx.start || len == 0 || rd.size < len || tx.size < 7) return nullptr;
    const uint8_t first = *reinterpret_cast<const uint8_t*>(needle);
    for (size_t si = 0; si + len <= rd.size; si++) {
        if (rd.start[si] != first || memcmp(rd.start + si, needle, len) != 0) continue;
        const uint8_t* target = rd.start + si;
        for (size_t i = 0; i + 7 <= tx.size; i++) {
            const uint8_t* p = tx.start + i;
            if ((p[0] != 0x48 && p[0] != 0x4C) || p[1] != 0x8D || (p[2] & 0xC7) != 0x05) continue;
            int32_t disp = 0;
            memcpy(&disp, p + 3, 4);
            if (p + 7 + disp != target) continue;
            DWORD64 ib = 0;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(p), &ib, nullptr);
            if (!rf || rf->EndAddress <= rf->BeginAddress) continue;
            const auto* fn = reinterpret_cast<const uint8_t*>(ib + rf->BeginAddress);
            const size_t fn_len = static_cast<size_t>(rf->EndAddress - rf->BeginAddress);
            if (pred(fn, fn_len)) return const_cast<uint8_t*>(fn);
        }
    }
    return nullptr;
}

bool detect_fname_offset()
{
    if (g_fname_str_offset >= 0) return true;
    if (!g_globals.names || !ptr_plausible(g_globals.names->Data) || g_globals.names->Count <= 0) return false;
    void* entry0 = g_globals.names->Data[0];
    if (!ptr_plausible_unaligned(entry0)) return false;
    const auto* b = reinterpret_cast<const uint8_t*>(entry0);
    const int candidates[] = { 0x14, 0x18, 0x10, 0x1C, 0x20 };
    for (int off : candidates) {
        if (memcmp(b + off, "None", 5) == 0) {
            g_fname_str_offset = off;
            log_printf("[ue3] FNameEntry string offset = +0x%X (ANSI)", off);
            return true;
        }
        if (memcmp(b + off, L"None", 10) == 0) {
            g_fname_str_offset = off;
            log_printf("[ue3] FNameEntry string offset = +0x%X (UTF16)", off);
            return true;
        }
    }
    return false;
}

void run_reflection_discovery_impl()
{
    if (!g_globals.objects || !g_globals.names || g_globals.objects->Count < 2000 || g_globals.names->Count < 2000)
        return;
    if (g_globals.world_ptr && !ptr_plausible(*g_globals.world_ptr)) return;
    if (!detect_fname_offset()) return;

    void* cls_object = find_class_by_name("Object");
    void* cls_actor = find_class_by_name("Actor");
    void* cls_world_info = find_class_by_name("WorldInfo");
    if (!cls_object || !cls_actor || !cls_world_info) {
        log_printf("[ue3] Waiting for core classes (objects=%d names=%d obj=%p actor=%p wi=%p)",
                   g_globals.objects->Count, g_globals.names->Count, cls_object, cls_actor, cls_world_info);
        return;
    }
    g_cls_world_info = cls_world_info;

    // 1. Discover UStruct::SuperField by locating cls_object inside cls_actor
    for (int off = 0x60; off <= 0xC0; off += 4) {
        void* p = nullptr;
        memcpy(&p, reinterpret_cast<const uint8_t*>(cls_actor) + off, sizeof(p));
        if (p == cls_object) {
            g_struct_super_offset = off;
            break;
        }
    }
    if (g_struct_super_offset < 0) {
        log_printf("[ue3] Failed to discover UStruct::SuperField");
        g_reflection_failed.store(true);
        return;
    }

    // 2. Discover UStruct::Children (immediately after SuperField, pointing to a UField whose Outer == cls_actor)
    for (int off = g_struct_super_offset + 8; off <= g_struct_super_offset + 0x28; off += 4) {
        void* p = nullptr;
        memcpy(&p, reinterpret_cast<const uint8_t*>(cls_actor) + off, sizeof(p));
        if (ptr_plausible(p) && get_obj_outer(p) == cls_actor) {
            g_struct_children_offset = off;
            break;
        }
    }
    if (g_struct_children_offset < 0) {
        log_printf("[ue3] Failed to discover UStruct::Children");
        g_reflection_failed.store(true);
        return;
    }

    // 3. Discover UProperty::Offset using Object's known properties: Outer=0x40, Name=0x48, Class=0x50
    void* prop_outer = find_property_in_struct(cls_object, "Outer");
    void* prop_name = find_property_in_struct(cls_object, "Name");
    void* prop_class = find_property_in_struct(cls_object, "Class");
    if (prop_outer && prop_name && prop_class) {
        for (int off = 0x60; off <= 0xC0; off += 4) {
            int32_t o1 = 0, o2 = 0, o3 = 0;
            memcpy(&o1, reinterpret_cast<const uint8_t*>(prop_outer) + off, 4);
            memcpy(&o2, reinterpret_cast<const uint8_t*>(prop_name) + off, 4);
            memcpy(&o3, reinterpret_cast<const uint8_t*>(prop_class) + off, 4);
            if (o1 == (int32_t)kUObjOuter && o2 == (int32_t)kUObjName && o3 == (int32_t)kUObjClass) {
                g_prop_offset_offset = off;
                break;
            }
        }
    }
    if (g_prop_offset_offset < 0) {
        log_printf("[ue3] Failed to discover UProperty::Offset");
        g_reflection_failed.store(true);
        return;
    }

    // 4. Discover UBoolProperty::BitMask using WorldInfo::bPlayersOnly & bPlayersOnlyPending
    void* prop_po = find_property_in_struct(cls_world_info, "bPlayersOnly");
    void* prop_pop = find_property_in_struct(cls_world_info, "bPlayersOnlyPending");
    if (prop_po && prop_pop) {
        for (int off = g_prop_offset_offset + 4; off <= 0xE0; off += 4) {
            uint32_t m1 = 0, m2 = 0;
            memcpy(&m1, reinterpret_cast<const uint8_t*>(prop_po) + off, 4);
            memcpy(&m2, reinterpret_cast<const uint8_t*>(prop_pop) + off, 4);
            const bool p1 = m1 != 0 && (m1 & (m1 - 1)) == 0;
            const bool p2 = m2 != 0 && (m2 & (m2 - 1)) == 0;
            if (p1 && p2 && m1 != m2) {
                g_bool_bitmask_offset = off;
                break;
            }
        }
    }

    // 5. Cache key gameplay / camera / world properties
    if (prop_po) {
        g_offsets.wi_players_only_off = get_prop_offset(prop_po);
        g_offsets.wi_players_only_mask = get_bool_bitmask(prop_po);
    }
    if (prop_pop) {
        g_offsets.wi_players_only_pending_off = get_prop_offset(prop_pop);
        g_offsets.wi_players_only_pending_mask = get_bool_bitmask(prop_pop);
    }
    if (void* p = find_property_in_struct(cls_world_info, "Pauser")) {
        g_offsets.wi_pauser_off = get_prop_offset(p);
    }
    if (void* p = find_property_in_struct(cls_actor, "Location")) {
        g_offsets.actor_location_off = get_prop_offset(p);
    }
    if (void* p = find_property_in_struct(cls_actor, "CustomTimeDilation")) {
        g_offsets.actor_custom_time_dilation_off = get_prop_offset(p);
    }
    if (void* p = find_property_in_struct(cls_actor, "WorldInfo")) {
        g_offsets.actor_world_info_off = get_prop_offset(p);
    }

    // Verify FTViewTarget, FCameraCacheEntry, Camera, and PlayerController layouts via reflection
    if (void* st_vt = find_struct_by_name("TViewTarget")) {
        if (void* p_t = find_property_in_struct(st_vt, "Target")) g_offsets.vt_target_off = get_prop_offset(p_t);
        if (void* p_p = find_property_in_struct(st_vt, "POV")) g_offsets.vt_pov_off = get_prop_offset(p_p);
    }
    if (void* st_cc = find_struct_by_name("TCameraCacheEntry")) {
        if (void* p_p = find_property_in_struct(st_cc, "POV")) g_offsets.cam_cache_pov_off = get_prop_offset(p_p);
    }
    if (void* cls_cam = find_class_by_name("Camera")) {
        if (void* p = find_property_in_struct(cls_cam, "CameraCache")) g_offsets.cam_cache_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_cam, "ViewTarget")) g_offsets.cam_vt_off = get_prop_offset(p);
    }
    if (void* cls_pc = find_class_by_name("PlayerController")) {
        if (void* p = find_property_in_struct(cls_pc, "PlayerCamera")) g_offsets.pc_camera_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_pc, "PlayerReplicationInfo"))
            g_offsets.pc_pri_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_pc, "myHUD")) g_offsets.pc_my_hud_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_pc, "Pawn")) g_offsets.pc_pawn_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_pc, "AcknowledgedPawn"))
            g_offsets.pc_ack_pawn_off = get_prop_offset(p);
    }
    if (void* cls_pawn = find_class_by_name("Pawn")) {
        if (void* p = find_property_in_struct(cls_pawn, "Mesh")) g_offsets.pawn_mesh_off = get_prop_offset(p);
    }
    if (void* cls_smc = find_class_by_name("SkeletalMeshComponent")) {
        if (void* p = find_property_in_struct(cls_smc, "SkeletalMesh"))
            g_offsets.skel_comp_mesh_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_smc, "Animations"))
            g_offsets.skel_comp_anims_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_smc, "MorphSets"))
            g_offsets.skel_comp_morph_sets_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_smc, "bIgnoreControllers"))
            g_offsets.skel_comp_ignore_controllers_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_smc, "ClothBlendWeight"))
            g_offsets.skel_comp_cloth_blend_weight_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_smc, "ClothDynamicBlendWeight"))
            g_offsets.skel_comp_cloth_dyn_blend_weight_off = get_prop_offset(p);
    }
    if (void* cls_sm = find_class_by_name("SkeletalMesh")) {
        if (void* p = find_property_in_struct(cls_sm, "FaceFXAsset"))
            g_offsets.skel_mesh_facefx_asset_off = get_prop_offset(p);
    }
    if (void* cls_ffx = find_class_by_name("FaceFXAsset")) {
        if (void* p = find_property_in_struct(cls_ffx, "RawFaceFXActorBytes"))
            g_offsets.facefx_raw_actor_bytes_off = get_prop_offset(p);
    }
    if (void* cls_at = find_class_by_name("AnimTree")) {
        if (void* p = find_property_in_struct(cls_at, "RootMorphNodes"))
            g_offsets.anim_tree_root_morph_nodes_off = get_prop_offset(p);
    }
    if (void* cls_mts = find_class_by_name("MorphTargetSet")) {
        if (void* p = find_property_in_struct(cls_mts, "Targets"))
            g_offsets.morph_set_targets_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_mts, "BaseSkelMesh"))
            g_offsets.morph_set_base_mesh_off = get_prop_offset(p);
    }
    if (void* cls_hud = find_class_by_name("HUD")) {
        if (void* p = find_property_in_struct(cls_hud, "bShowHUD")) {
            g_offsets.hud_show_hud_off = get_prop_offset(p);
            g_offsets.hud_show_hud_mask = get_bool_bitmask(p);
        }
    }
    if (void* cls_player = find_class_by_name("Player")) {
        if (void* p = find_property_in_struct(cls_player, "Actor")) {
            const int off = get_prop_offset(p);
            if (off > 0) g_offsets.player_actor_off = off;
        }
    }

    // LocalPlayer / CurrentPostProcessVolumeInfo / PostProcessSettings / DOFEffect (for Photo Mode DOF)
    if (void* p = find_property_in_struct(cls_world_info, "WorldPostProcessChain")) {
        g_offsets.wi_world_pp_chain_off = get_prop_offset(p);
    }
    if (void* cls_lp = find_class_by_name("LocalPlayer")) {
        if (void* p = find_property_in_struct(cls_lp, "CurrentPPInfo")) {
            g_offsets.lp_current_pp_info_off = get_prop_offset(p);
        }
        if (void* p = find_property_in_struct(cls_lp, "PlayerPostProcess")) {
            g_offsets.lp_player_pp_off = get_prop_offset(p);
        }
        if (void* p = find_property_in_struct(cls_lp, "PlayerPostProcessChains")) {
            g_offsets.lp_player_pp_chains_off = get_prop_offset(p);
        }
    }
    if (void* cls_ppc = find_class_by_name("PostProcessChain")) {
        if (void* p = find_property_in_struct(cls_ppc, "Effects")) {
            g_offsets.pp_chain_effects_off = get_prop_offset(p);
        }
    }
    if (void* cls_ppe = find_class_by_name("PostProcessEffect")) {
        if (void* p = find_property_in_struct(cls_ppe, "bShowInGame")) {
            g_offsets.ppe_show_in_game_off = get_prop_offset(p);
            g_offsets.ppe_show_in_game_mask = get_bool_bitmask(p);
        }
        if (void* p = find_property_in_struct(cls_ppe, "bUseWorldSettings")) {
            g_offsets.ppe_use_world_settings_off = get_prop_offset(p);
            g_offsets.ppe_use_world_settings_mask = get_bool_bitmask(p);
        }
        if (void* p = find_property_in_struct(cls_ppe, "EffectName")) {
            g_offsets.ppe_effect_name_off = get_prop_offset(p);
        }
    }
    if (void* cls_dof = find_class_by_name("DOFEffect")) {
        if (void* p = find_property_in_struct(cls_dof, "FalloffExponent"))
            g_offsets.dof_eff_falloff_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_dof, "BlurKernelSize"))
            g_offsets.dof_eff_blur_kernel_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_dof, "MaxNearBlurAmount"))
            g_offsets.dof_eff_max_near_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_dof, "MinBlurAmount"))
            g_offsets.dof_eff_min_blur_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_dof, "MaxFarBlurAmount"))
            g_offsets.dof_eff_max_far_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_dof, "FocusType"))
            g_offsets.dof_eff_focus_type_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_dof, "FocusInnerRadius"))
            g_offsets.dof_eff_focus_inner_radius_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_dof, "FocusDistance"))
            g_offsets.dof_eff_focus_distance_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_dof, "FocusPosition"))
            g_offsets.dof_eff_focus_position_off = get_prop_offset(p);
    }
    if (void* cls_bloom = find_class_by_name("DOFAndBloomEffect")) {
        if (void* p = find_property_in_struct(cls_bloom, "BloomScale"))
            g_offsets.bloom_eff_scale_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_bloom, "BloomThreshold"))
            g_offsets.bloom_eff_threshold_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_bloom, "BloomTint"))
            g_offsets.bloom_eff_tint_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_bloom, "BloomScreenBlendThreshold"))
            g_offsets.bloom_eff_screen_blend_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_bloom, "BlurBloomKernelSize"))
            g_offsets.bloom_eff_blur_kernel_off = get_prop_offset(p);
    } else if (void* cls_uber = find_class_by_name("UberPostProcessEffect")) {
        if (void* p = find_property_in_struct(cls_uber, "BloomScale"))
            g_offsets.bloom_eff_scale_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "BloomThreshold"))
            g_offsets.bloom_eff_threshold_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "BloomTint"))
            g_offsets.bloom_eff_tint_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "BloomScreenBlendThreshold"))
            g_offsets.bloom_eff_screen_blend_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "BlurBloomKernelSize"))
            g_offsets.bloom_eff_blur_kernel_off = get_prop_offset(p);
    }
    if (void* cls_uber = find_class_by_name("UberPostProcessEffect")) {
        if (void* p = find_property_in_struct(cls_uber, "SceneDesaturation"))
            g_offsets.color_eff_desaturation_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "SceneColorize"))
            g_offsets.color_eff_colorize_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "SceneHighLights"))
            g_offsets.color_eff_highlights_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "SceneMidTones"))
            g_offsets.color_eff_midtones_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "SceneShadows"))
            g_offsets.color_eff_shadows_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "TonemapperScale"))
            g_offsets.color_eff_tonemapper_scale_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "TonemapperType"))
            g_offsets.color_eff_tonemapper_type_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "SceneImageGrainScale"))
            g_offsets.color_eff_image_grain_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_uber, "bEnableImageGrain")) {
            g_offsets.color_eff_enable_grain_off = get_prop_offset(p);
            g_offsets.color_eff_enable_grain_mask = get_bool_bitmask(p);
        }
    }
    if (void* cls_me = find_class_by_name("MaterialEffect")) {
        if (void* p = find_property_in_struct(cls_me, "Material"))
            g_offsets.mat_eff_material_off = get_prop_offset(p);
    }
    if (void* st_lb = find_struct_by_name("LUTBlender")) {
        if (void* p = find_property_in_struct(st_lb, "LUTTextures"))
            g_offsets.lut_blender_textures_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(st_lb, "LUTWeights"))
            g_offsets.lut_blender_weights_off = get_prop_offset(p);
    }
    if (void* st_ppi = find_struct_by_name("CurrentPostProcessVolumeInfo")) {
        if (void* p = find_property_in_struct(st_ppi, "LastSettings")) {
            g_offsets.pp_info_last_settings_off = get_prop_offset(p);
        }
        if (void* p = find_property_in_struct(st_ppi, "LUTBlender")) {
            g_offsets.pp_info_lut_blender_off = get_prop_offset(p);
        } else if (void* p2 = find_property_in_struct(st_ppi, "ColorGradingLUT")) {
            g_offsets.pp_info_lut_blender_off = get_prop_offset(p2);
        }
    }
    if (void* st_pp = find_struct_by_name("PostProcessSettings")) {
        auto get_bool = [&](const char* name, int& off, uint32_t& mask) {
            if (void* p = find_property_in_struct(st_pp, name)) {
                off = get_prop_offset(p);
                mask = get_bool_bitmask(p);
            }
        };
        auto get_off = [&](const char* name, int& off) {
            if (void* p = find_property_in_struct(st_pp, name)) {
                off = get_prop_offset(p);
            }
        };

        get_bool("bEnableDOF", g_offsets.pp_enable_dof_off, g_offsets.pp_enable_dof_mask);
        get_bool("bOverride_EnableDOF", g_offsets.pp_ovr_enable_dof_off, g_offsets.pp_ovr_enable_dof_mask);

        get_off("DOF_FalloffExponent", g_offsets.pp_dof_falloff_off);
        get_bool("bOverride_DOF_FalloffExponent", g_offsets.pp_ovr_dof_falloff_off, g_offsets.pp_ovr_dof_falloff_mask);

        get_off("DOF_BlurKernelSize", g_offsets.pp_dof_blur_kernel_off);
        get_bool("bOverride_DOF_BlurKernelSize", g_offsets.pp_ovr_dof_blur_kernel_off,
                 g_offsets.pp_ovr_dof_blur_kernel_mask);

        get_off("DOF_MaxNearBlurAmount", g_offsets.pp_dof_max_near_off);
        get_bool("bOverride_DOF_MaxNearBlurAmount", g_offsets.pp_ovr_dof_max_near_off,
                 g_offsets.pp_ovr_dof_max_near_mask);

        get_off("DOF_MinBlurAmount", g_offsets.pp_dof_min_blur_off);
        get_bool("bOverride_DOF_MinBlurAmount", g_offsets.pp_ovr_dof_min_blur_off,
                 g_offsets.pp_ovr_dof_min_blur_mask);

        get_off("DOF_MaxFarBlurAmount", g_offsets.pp_dof_max_far_off);
        get_bool("bOverride_DOF_MaxFarBlurAmount", g_offsets.pp_ovr_dof_max_far_off,
                 g_offsets.pp_ovr_dof_max_far_mask);

        get_off("DOF_FocusType", g_offsets.pp_dof_focus_type_off);
        get_bool("bOverride_DOF_FocusType", g_offsets.pp_ovr_dof_focus_type_off,
                 g_offsets.pp_ovr_dof_focus_type_mask);

        get_off("DOF_FocusInnerRadius", g_offsets.pp_dof_focus_inner_radius_off);
        get_bool("bOverride_DOF_FocusInnerRadius", g_offsets.pp_ovr_dof_focus_inner_radius_off,
                 g_offsets.pp_ovr_dof_focus_inner_radius_mask);

        get_off("DOF_FocusDistance", g_offsets.pp_dof_focus_distance_off);
        get_bool("bOverride_DOF_FocusDistance", g_offsets.pp_ovr_dof_focus_distance_off,
                 g_offsets.pp_ovr_dof_focus_distance_mask);

        get_off("DOF_FocusPosition", g_offsets.pp_dof_focus_position_off);
        get_bool("bOverride_DOF_FocusPosition", g_offsets.pp_ovr_dof_focus_position_off,
                 g_offsets.pp_ovr_dof_focus_position_mask);

        get_off("DOF_InterpolationDuration", g_offsets.pp_dof_interp_dur_off);
        get_bool("bOverride_DOF_InterpolationDuration", g_offsets.pp_ovr_dof_interp_dur_off,
                 g_offsets.pp_ovr_dof_interp_dur_mask);

        get_bool("bEnableBloom", g_offsets.pp_enable_bloom_off, g_offsets.pp_enable_bloom_mask);
        get_bool("bOverride_EnableBloom", g_offsets.pp_ovr_enable_bloom_off, g_offsets.pp_ovr_enable_bloom_mask);

        get_off("Bloom_Scale", g_offsets.pp_bloom_scale_off);
        get_bool("bOverride_Bloom_Scale", g_offsets.pp_ovr_bloom_scale_off, g_offsets.pp_ovr_bloom_scale_mask);

        get_off("Bloom_Threshold", g_offsets.pp_bloom_threshold_off);
        get_bool("bOverride_Bloom_Threshold", g_offsets.pp_ovr_bloom_threshold_off,
                 g_offsets.pp_ovr_bloom_threshold_mask);

        get_off("Bloom_Tint", g_offsets.pp_bloom_tint_off);
        get_bool("bOverride_Bloom_Tint", g_offsets.pp_ovr_bloom_tint_off, g_offsets.pp_ovr_bloom_tint_mask);

        get_off("Bloom_ScreenBlendThreshold", g_offsets.pp_bloom_screen_blend_off);
        get_bool("bOverride_Bloom_ScreenBlendThreshold", g_offsets.pp_ovr_bloom_screen_blend_off,
                 g_offsets.pp_ovr_bloom_screen_blend_mask);

        get_off("Bloom_InterpolationDuration", g_offsets.pp_bloom_interp_dur_off);
        get_bool("bOverride_Bloom_InterpolationDuration", g_offsets.pp_ovr_bloom_interp_dur_off,
                 g_offsets.pp_ovr_bloom_interp_dur_mask);

        get_off("DOF_BlurBloomKernelSize", g_offsets.pp_bloom_blur_kernel_off);
        get_bool("bOverride_DOF_BlurBloomKernelSize", g_offsets.pp_ovr_bloom_blur_kernel_off,
                 g_offsets.pp_ovr_bloom_blur_kernel_mask);

        get_bool("bEnableSceneEffect", g_offsets.pp_enable_scene_effect_off, g_offsets.pp_enable_scene_effect_mask);
        get_bool("bOverride_EnableSceneEffect", g_offsets.pp_ovr_enable_scene_effect_off,
                 g_offsets.pp_ovr_enable_scene_effect_mask);

        get_off("Scene_Desaturation", g_offsets.pp_scene_desaturation_off);
        get_bool("bOverride_Scene_Desaturation", g_offsets.pp_ovr_scene_desaturation_off,
                 g_offsets.pp_ovr_scene_desaturation_mask);

        get_off("Scene_Colorize", g_offsets.pp_scene_colorize_off);
        get_bool("bOverride_Scene_Colorize", g_offsets.pp_ovr_scene_colorize_off, g_offsets.pp_ovr_scene_colorize_mask);

        get_off("Scene_HighLights", g_offsets.pp_scene_highlights_off);
        get_bool("bOverride_Scene_HighLights", g_offsets.pp_ovr_scene_highlights_off,
                 g_offsets.pp_ovr_scene_highlights_mask);

        get_off("Scene_MidTones", g_offsets.pp_scene_midtones_off);
        get_bool("bOverride_Scene_MidTones", g_offsets.pp_ovr_scene_midtones_off, g_offsets.pp_ovr_scene_midtones_mask);

        get_off("Scene_Shadows", g_offsets.pp_scene_shadows_off);
        get_bool("bOverride_Scene_Shadows", g_offsets.pp_ovr_scene_shadows_off, g_offsets.pp_ovr_scene_shadows_mask);

        get_off("Scene_TonemapperScale", g_offsets.pp_scene_tonemapper_scale_off);
        get_bool("bOverride_Scene_TonemapperScale", g_offsets.pp_ovr_scene_tonemapper_scale_off,
                 g_offsets.pp_ovr_scene_tonemapper_scale_mask);

        get_off("Scene_ImageGrainScale", g_offsets.pp_scene_image_grain_off);
        get_bool("bOverride_Scene_ImageGrainScale", g_offsets.pp_ovr_scene_image_grain_off,
                 g_offsets.pp_ovr_scene_image_grain_mask);

        get_off("Scene_InterpolationDuration", g_offsets.pp_scene_interp_dur_off);
        get_bool("bOverride_Scene_InterpolationDuration", g_offsets.pp_ovr_scene_interp_dur_off,
                 g_offsets.pp_ovr_scene_interp_dur_mask);

        get_off("ColorGrading_LookupTable", g_offsets.pp_color_grading_lut_tex_off);
        get_bool("bOverride_ColorGrading_LookupTable", g_offsets.pp_ovr_color_grading_lut_tex_off,
                 g_offsets.pp_ovr_color_grading_lut_tex_mask);

        get_off("ColorGradingLUT", g_offsets.pp_color_grading_lut_blender_off);
    }

    // Resolve USqex03GameBGMManager::SetForcePauseAudio via exec thunk vtable call (FF 90 <disp32>)
    if (g_globals.exec_set_force_pause_audio_addr && !g_globals.set_force_pause_audio) {
        const auto* code = reinterpret_cast<const uint8_t*>(g_globals.exec_set_force_pause_audio_addr);
        uint32_t vt_off = 0;
        for (size_t i = 0; i + 6 <= 0x100; i++) {
            if (code[i] == 0xFF && code[i + 1] == 0x90) {
                uint32_t disp = 0;
                memcpy(&disp, code + i + 2, 4);
                if (disp >= 0x100 && disp <= 0x1000 && (disp & 7) == 0) {
                    vt_off = disp;
                    break;
                }
            }
        }
        if (vt_off != 0 && g_globals.objects && ptr_plausible(g_globals.objects->Data)) {
            char cls_buf[64];
            for (int32_t i = 0; i < g_globals.objects->Count; i++) {
                void* obj = g_globals.objects->Data[i];
                if (!ptr_plausible(obj)) continue;
                void* cls = get_obj_class(obj);
                if (!cls || !get_obj_name(cls, cls_buf, sizeof(cls_buf))) continue;
                if (strcmp(cls_buf, "Sqex03GameBGMManager") != 0) continue;
                void** vtable = nullptr;
                memcpy(&vtable, obj, sizeof(vtable));
                if (ptr_plausible(vtable)) {
                    void* fn = vtable[vt_off / sizeof(void*)];
                    if (in_text_section(fn)) {
                        g_globals.set_force_pause_audio = reinterpret_cast<FnSetForcePauseAudio>(fn);
                        log_printf("[ue3] BGMManager::SetForcePauseAudio = %p (vtable+0x%X)", fn, vt_off);
                        break;
                    }
                }
            }
        }
    }

    g_offsets.fname_update_camera = find_fname_index("UpdateCamera");
    g_offsets.fname_player_tick = find_fname_index("PlayerTick");
    g_offsets.fname_get_fov_angle = find_fname_index("GetFOVAngle");
    g_offsets.fname_get_player_view_point = find_fname_index("GetPlayerViewPoint");
    g_offsets.fname_post_render = find_fname_index("PostRender");

    log_printf("[ue3] Reflection ready: Super=+0x%X Children=+0x%X PropOff=+0x%X BitMask=+0x%X",
               g_struct_super_offset, g_struct_children_offset, g_prop_offset_offset, g_bool_bitmask_offset);
    log_printf("[ue3] WorldInfo: bPlayersOnly=+0x%X (0x%08X), Pending=+0x%X (0x%08X), Pauser=+0x%X",
               g_offsets.wi_players_only_off, g_offsets.wi_players_only_mask, g_offsets.wi_players_only_pending_off,
               g_offsets.wi_players_only_pending_mask, g_offsets.wi_pauser_off);
    log_printf("[ue3] Actor: Location=+0x%X CustomTimeDilation=+0x%X WorldInfo=+0x%X | PC::PlayerCamera=+0x%X "
               "PC::PRI=+0x%X PC::myHUD=+0x%X Player::Actor=+0x%X",
               g_offsets.actor_location_off, g_offsets.actor_custom_time_dilation_off, g_offsets.actor_world_info_off,
               g_offsets.pc_camera_off, g_offsets.pc_pri_off, g_offsets.pc_my_hud_off, g_offsets.player_actor_off);
    log_printf("[ue3] HUD: bShowHUD=+0x%X (0x%08X)", g_offsets.hud_show_hud_off, g_offsets.hud_show_hud_mask);
    log_printf("[ue3] Camera: CameraCache=+0x%X (POV=+0x%X) ViewTarget=+0x%X (Target=+0x%X POV=+0x%X)",
               g_offsets.cam_cache_off, g_offsets.cam_cache_pov_off, g_offsets.cam_vt_off, g_offsets.vt_target_off,
               g_offsets.vt_pov_off);
    log_printf("[ue3] Face/Skel: Pawn::Mesh=+0x%X SkelMesh=+0x%X Anims=+0x%X MorphSets=+0x%X FaceFX=+0x%X "
               "RawFFX=+0x%X RootMorphNodes=+0x%X Targets=+0x%X BaseSkelMesh=+0x%X RefSkel=+0x%X",
               g_offsets.pawn_mesh_off, g_offsets.skel_comp_mesh_off, g_offsets.skel_comp_anims_off,
               g_offsets.skel_comp_morph_sets_off, g_offsets.skel_mesh_facefx_asset_off,
               g_offsets.facefx_raw_actor_bytes_off, g_offsets.anim_tree_root_morph_nodes_off,
               g_offsets.morph_set_targets_off, g_offsets.morph_set_base_mesh_off,
               g_globals.skel_mesh_ref_skeleton_off);
    log_printf("[ue3] DOF/PP: CurrentPPInfo=+0x%X LastSettings=+0x%X | bEnableDOF=+0x%X(0x%X) "
               "bOvrEnableDOF=+0x%X(0x%X) Dist=+0x%X Rad=+0x%X Kernel=+0x%X Falloff=+0x%X Near=+0x%X Far=+0x%X",
               g_offsets.lp_current_pp_info_off, g_offsets.pp_info_last_settings_off,
               g_offsets.pp_enable_dof_off, g_offsets.pp_enable_dof_mask,
               g_offsets.pp_ovr_enable_dof_off, g_offsets.pp_ovr_enable_dof_mask,
               g_offsets.pp_dof_focus_distance_off, g_offsets.pp_dof_focus_inner_radius_off,
               g_offsets.pp_dof_blur_kernel_off, g_offsets.pp_dof_falloff_off,
               g_offsets.pp_dof_max_near_off, g_offsets.pp_dof_max_far_off);
    log_printf("[ue3] DOFEffect: PlayerPP=+0x%X Chains=+0x%X WorldPP=+0x%X Effects=+0x%X | "
               "ShowInGame=+0x%X(0x%X) UseWorld=+0x%X(0x%X) Dist=+0x%X Rad=+0x%X Kernel=+0x%X Falloff=+0x%X",
               g_offsets.lp_player_pp_off, g_offsets.lp_player_pp_chains_off, g_offsets.wi_world_pp_chain_off,
               g_offsets.pp_chain_effects_off, g_offsets.ppe_show_in_game_off, g_offsets.ppe_show_in_game_mask,
               g_offsets.ppe_use_world_settings_off, g_offsets.ppe_use_world_settings_mask,
               g_offsets.dof_eff_focus_distance_off, g_offsets.dof_eff_focus_inner_radius_off,
               g_offsets.dof_eff_blur_kernel_off, g_offsets.dof_eff_falloff_off);
    log_printf("[ue3] Bloom/PP: bEnableBloom=+0x%X(0x%X) bOvrEnableBloom=+0x%X(0x%X) Scale=+0x%X Thresh=+0x%X "
               "Tint=+0x%X ScreenBlend=+0x%X Kernel=+0x%X Interp=+0x%X",
               g_offsets.pp_enable_bloom_off, g_offsets.pp_enable_bloom_mask,
               g_offsets.pp_ovr_enable_bloom_off, g_offsets.pp_ovr_enable_bloom_mask,
               g_offsets.pp_bloom_scale_off, g_offsets.pp_bloom_threshold_off,
               g_offsets.pp_bloom_tint_off, g_offsets.pp_bloom_screen_blend_off,
               g_offsets.pp_bloom_blur_kernel_off, g_offsets.pp_bloom_interp_dur_off);
    log_printf("[ue3] BloomEffect: Scale=+0x%X Thresh=+0x%X Tint=+0x%X ScreenBlend=+0x%X Kernel=+0x%X",
               g_offsets.bloom_eff_scale_off, g_offsets.bloom_eff_threshold_off, g_offsets.bloom_eff_tint_off,
               g_offsets.bloom_eff_screen_blend_off, g_offsets.bloom_eff_blur_kernel_off);
    log_printf("[ue3] Color/PP: bEnableScene=+0x%X(0x%X) bOvrScene=+0x%X(0x%X) Desat=+0x%X Colorize=+0x%X "
               "Hi=+0x%X Mid=+0x%X Shad=+0x%X Tone=+0x%X Grain=+0x%X Interp=+0x%X LUTTex=+0x%X LUTBlendPP=+0x%X "
               "LUTBlendInfo=+0x%X",
               g_offsets.pp_enable_scene_effect_off, g_offsets.pp_enable_scene_effect_mask,
               g_offsets.pp_ovr_enable_scene_effect_off, g_offsets.pp_ovr_enable_scene_effect_mask,
               g_offsets.pp_scene_desaturation_off, g_offsets.pp_scene_colorize_off,
               g_offsets.pp_scene_highlights_off, g_offsets.pp_scene_midtones_off, g_offsets.pp_scene_shadows_off,
               g_offsets.pp_scene_tonemapper_scale_off, g_offsets.pp_scene_image_grain_off,
               g_offsets.pp_scene_interp_dur_off, g_offsets.pp_color_grading_lut_tex_off,
               g_offsets.pp_color_grading_lut_blender_off, g_offsets.pp_info_lut_blender_off);
    log_printf("[ue3] ColorEffect: Desat=+0x%X Colorize=+0x%X Hi=+0x%X Mid=+0x%X Shad=+0x%X Tone=+0x%X(Type=+0x%X) "
               "Grain=+0x%X bGrain=+0x%X(0x%X) | LUTBlender(Tex=+0x%X W=+0x%X) MatEff=+0x%X",
               g_offsets.color_eff_desaturation_off, g_offsets.color_eff_colorize_off,
               g_offsets.color_eff_highlights_off, g_offsets.color_eff_midtones_off, g_offsets.color_eff_shadows_off,
               g_offsets.color_eff_tonemapper_scale_off, g_offsets.color_eff_tonemapper_type_off,
               g_offsets.color_eff_image_grain_off, g_offsets.color_eff_enable_grain_off,
               g_offsets.color_eff_enable_grain_mask, g_offsets.lut_blender_textures_off,
               g_offsets.lut_blender_weights_off, g_offsets.mat_eff_material_off);
    log_printf("[ue3] FName indices: UpdateCamera=%d PlayerTick=%d GetFOVAngle=%d GetPlayerViewPoint=%d PostRender=%d",
               g_offsets.fname_update_camera, g_offsets.fname_player_tick, g_offsets.fname_get_fov_angle,
               g_offsets.fname_get_player_view_point, g_offsets.fname_post_render);

    g_reflection_ready.store(true, std::memory_order_release);
}

}  // namespace

EngineGlobals& globals() { return g_globals; }
const ReflectedOffsets& offsets() { return g_offsets; }

bool is_reflection_ready() { return g_reflection_ready.load(std::memory_order_acquire); }
bool is_reflection_failed() { return g_reflection_failed.load(std::memory_order_relaxed); }

void reset_runtime_caches()
{
    g_cached_world_info = nullptr;
    g_cached_world_info_cls = nullptr;
}

bool locate_engine_globals()
{
    if (!init_pe_sections()) {
        log_printf("[ue3] Failed to parse PE sections");
        return false;
    }

    const uintptr_t img_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));

    // 1. FName::Names
    {
        const char* s = "Index < Names.Num()";
        const uint8_t* s_addr = find_bytes(sec_rdata(), s, strlen(s) + 1);
        const uint8_t* xref = find_lea_xref(s_addr);
        const uint8_t* num_addr = find_rip_data_before(xref, 0x50, false, 0x8B);
        if (num_addr) {
            g_globals.names = reinterpret_cast<TArray<void*>*>(const_cast<uint8_t*>(num_addr - 8));
            log_printf("[ue3] FName::Names = %p (RVA 0x%llX)", g_globals.names,
                       (unsigned long long)(reinterpret_cast<uintptr_t>(g_globals.names) - img_base));
        } else {
            log_printf("[ue3] Failed to locate FName::Names");
            return false;
        }
    }

    // 2. GObjObjects
    {
        const char* s = "GObjObjects(InIndex)==NULL";
        const uint8_t* s_addr = find_bytes(sec_rdata(), s, strlen(s) + 1);
        const uint8_t* xref = find_lea_xref(s_addr);
        const uint8_t* data_addr = find_rip_data_before(xref, 0x50, true, 0x8B);
        if (data_addr) {
            g_globals.objects = reinterpret_cast<TArray<void*>*>(const_cast<uint8_t*>(data_addr));
            log_printf("[ue3] GObjObjects  = %p (RVA 0x%llX)", g_globals.objects,
                       (unsigned long long)(reinterpret_cast<uintptr_t>(g_globals.objects) - img_base));
        } else {
            log_printf("[ue3] Failed to locate GObjObjects");
            return false;
        }
    }

    // 3. GWorld
    {
        const char* s = "GWorld == this || GIsCooking";
        const uint8_t* s_addr = find_bytes(sec_rdata(), s, strlen(s) + 1);
        const uint8_t* xref = find_lea_xref(s_addr);
        const uint8_t* gw_addr = find_rip_data_before(xref, 0x60, true, 0x39);
        if (!gw_addr) gw_addr = find_rip_data_before(xref, 0x60, true, 0x3B);
        if (gw_addr) {
            g_globals.world_ptr = reinterpret_cast<void**>(const_cast<uint8_t*>(gw_addr));
            log_printf("[ue3] GWorld       = %p (RVA 0x%llX)", g_globals.world_ptr,
                       (unsigned long long)(reinterpret_cast<uintptr_t>(g_globals.world_ptr) - img_base));
        } else {
            log_printf("[ue3] Warning: Failed to locate GWorld (will fallback to GObjObjects)");
        }
    }

    // 4. UObject::ProcessEvent
    g_globals.process_event_addr = find_process_event();
    if (!g_globals.process_event_addr) {
        log_printf("[ue3] Failed to locate UObject::ProcessEvent");
        return false;
    }
    log_printf("[ue3] ProcessEvent = %p (RVA 0x%llX)", g_globals.process_event_addr,
               (unsigned long long)(reinterpret_cast<uintptr_t>(g_globals.process_event_addr) - img_base));

    // 5. ASqex03GameHUDexecIsDrawHUD (for F7 Hide HUD)
    g_globals.is_draw_hud_addr = find_native_exec("ASqex03GameHUDexecIsDrawHUD");
    if (g_globals.is_draw_hud_addr) {
        log_printf("[ue3] IsDrawHUD    = %p (RVA 0x%llX)", g_globals.is_draw_hud_addr,
                   (unsigned long long)(reinterpret_cast<uintptr_t>(g_globals.is_draw_hud_addr) - img_base));
    } else {
        log_printf("[ue3] Warning: Failed to locate ASqex03GameHUDexecIsDrawHUD");
    }

    // 6. UWorld::Tick (for full World Freeze)
    g_globals.world_tick_addr = find_function_by_wide_string(L"Verifying SkeleltalMesh : DONE");
    if (g_globals.world_tick_addr) {
        log_printf("[ue3] UWorld::Tick = %p (RVA 0x%llX)", g_globals.world_tick_addr,
                   (unsigned long long)(reinterpret_cast<uintptr_t>(g_globals.world_tick_addr) - img_base));
    } else {
        log_printf("[ue3] Warning: Failed to locate UWorld::Tick (will fallback to bPlayersOnly)");
    }

    // 7. ULocalPlayer::CalcSceneView (render-path camera override)
    g_globals.calc_scene_view_addr = find_function_by_wide_string(L"RimLightColor");
    if (g_globals.calc_scene_view_addr) {
        log_printf("[ue3] CalcSceneView= %p (RVA 0x%llX)", g_globals.calc_scene_view_addr,
                   (unsigned long long)(reinterpret_cast<uintptr_t>(g_globals.calc_scene_view_addr) - img_base));
    } else {
        log_printf("[ue3] Warning: Failed to locate ULocalPlayer::CalcSceneView (will fallback to ProcessEvent)");
    }

    // 7b. UUberPostProcessEffect::CreateSceneProxy: references L"TonemapperType"
    //     and allocates sizeof(FUberPostProcessSceneProxy) == 0x138 with 8-byte alignment.
    {
        const wchar_t* s = L"TonemapperType";
        g_globals.uber_create_scene_proxy_addr = find_function_by_string_xrefs(
            s, (wcslen(s) + 1) * sizeof(wchar_t), [](const uint8_t* fn, size_t len) {
                if (len > 0x400) return false;
                static const uint8_t kAllocSize[] = { 0xBA, 0x38, 0x01, 0x00, 0x00 };        // mov edx, 138h
                static const uint8_t kAllocAlign[] = { 0x41, 0xB8, 0x08, 0x00, 0x00, 0x00 }; // mov r8d, 8
                return code_contains(fn, len, kAllocSize, sizeof(kAllocSize)) &&
                       code_contains(fn, len, kAllocAlign, sizeof(kAllocAlign));
            });
        if (g_globals.uber_create_scene_proxy_addr) {
            log_printf("[ue3] UberCreateSceneProxy = %p (RVA 0x%llX)", g_globals.uber_create_scene_proxy_addr,
                       (unsigned long long)(reinterpret_cast<uintptr_t>(g_globals.uber_create_scene_proxy_addr) -
                                            img_base));
        } else {
            log_printf("[ue3] Warning: Failed to locate UUberPostProcessEffect::CreateSceneProxy");
        }
    }

    // 7c. FLUTBlender::PushLUT(UTexture* Texture, FLOAT Weight): asserts "Weight >= 0 && Weight <= 1.0f"
    //     and saves the float weight (xmm2) into xmm6 in its prologue.
    {
        const char* s = "Weight >= 0 && Weight <= 1.0f";
        g_globals.lut_blender_push_lut_addr =
            find_function_by_string_xrefs(s, strlen(s) + 1, [](const uint8_t* fn, size_t len) {
                static const uint8_t kSaveWeight[] = { 0x0F, 0x28, 0xF2 };  // movaps xmm6, xmm2
                return code_contains(fn, len < 0x40 ? len : 0x40, kSaveWeight, sizeof(kSaveWeight));
            });
        if (g_globals.lut_blender_push_lut_addr) {
            log_printf("[ue3] LUTBlender::PushLUT  = %p (RVA 0x%llX)", g_globals.lut_blender_push_lut_addr,
                       (unsigned long long)(reinterpret_cast<uintptr_t>(g_globals.lut_blender_push_lut_addr) -
                                            img_base));
        } else {
            log_printf("[ue3] Warning: Failed to locate FLUTBlender::PushLUT");
        }
    }

    // 8. USqex03GameBGMManagerexecSetForcePauseAudio (for pausing audio/rhythm in sync during World Freeze)
    g_globals.exec_set_force_pause_audio_addr = find_native_exec("USqex03GameBGMManagerexecSetForcePauseAudio");
    if (g_globals.exec_set_force_pause_audio_addr) {
        log_printf("[ue3] ForcePauseAud= %p (RVA 0x%llX)", g_globals.exec_set_force_pause_audio_addr,
                   (unsigned long long)(reinterpret_cast<uintptr_t>(g_globals.exec_set_force_pause_audio_addr) -
                                        img_base));
    } else {
        log_printf("[ue3] Warning: Failed to locate USqex03GameBGMManagerexecSetForcePauseAudio");
    }

    // 9. GRunaway (UnrealScript runaway-loop counter normally reset each frame inside UWorld::Tick)
    {
        const wchar_t* s = L"Runaway loop detected (over %i iterations)";
        const uint8_t* s_addr = find_bytes(sec_rdata(), s, wcslen(s) * sizeof(wchar_t));
        const uint8_t* xref = find_lea_xref(s_addr);
        if (xref && xref > sec_text().start + 0xC0) {
            const uint8_t* lo = xref - 0xC0;
            // Match: mov eax, [rip+d1] (8B 05); inc eax (FF C0); mov [rip+d2], eax (89 05)
            for (const uint8_t* cur = xref - 14; cur >= lo; cur--) {
                if (cur[0] == 0x8B && cur[1] == 0x05 && cur[6] == 0xFF && cur[7] == 0xC0 && cur[8] == 0x89 &&
                    cur[9] == 0x05) {
                    int32_t d1 = 0, d2 = 0;
                    memcpy(&d1, cur + 2, 4);
                    memcpy(&d2, cur + 10, 4);
                    const uint8_t* t1 = cur + 6 + d1;
                    const uint8_t* t2 = cur + 14 + d2;
                    if (t1 == t2 && in_data_section(t1)) {
                        g_globals.script_runaway_ptr = reinterpret_cast<int32_t*>(const_cast<uint8_t*>(t1));
                        log_printf("[ue3] GRunaway     = %p (RVA 0x%llX)", g_globals.script_runaway_ptr,
                                   (unsigned long long)(reinterpret_cast<uintptr_t>(g_globals.script_runaway_ptr) -
                                                        img_base));
                        break;
                    }
                }
            }
        }
        if (!g_globals.script_runaway_ptr) {
            log_printf("[ue3] Warning: Failed to locate GRunaway counter");
        }
    }

    // 10. SkeletalMeshComponent::ForceSkelUpdate, GetBoneMatrix, RefSkeleton, GMalloc,
    //     UAnimTree::GetActiveMorphs, and GetBoneAtoms / GetActiveMorphs vtable offsets (for Photo Mode Face)
    {
        // 10a. ForceSkelUpdate via USkeletalMeshComponentexecForceSkelUpdate tail jmp (E9 rel32)
        if (void* ex_fsu = find_native_exec("USkeletalMeshComponentexecForceSkelUpdate")) {
            const auto* code = reinterpret_cast<const uint8_t*>(ex_fsu);
            for (size_t i = 0; i + 5 <= 0x60; i++) {
                if (code[i] == 0xE9) {
                    int32_t rel = 0;
                    memcpy(&rel, code + i + 1, 4);
                    const uint8_t* tgt = code + i + 5 + rel;
                    if (in_text_section(tgt)) {
                        g_globals.force_skel_update = reinterpret_cast<FnForceSkelUpdate>(const_cast<uint8_t*>(tgt));
                        log_printf("[ue3] ForceSkelUpd = %p (RVA 0x%llX)", tgt,
                                   (unsigned long long)(reinterpret_cast<uintptr_t>(tgt) - img_base));
                        break;
                    }
                }
            }
        }

        // 10b. GetBoneMatrix via USkeletalMeshComponentexecGetBoneMatrix call before movaps xmm0, [rax] (0F 28 00)
        if (void* ex_gbm = find_native_exec("USkeletalMeshComponentexecGetBoneMatrix")) {
            const auto* code = reinterpret_cast<const uint8_t*>(ex_gbm);
            for (size_t i = 0x10; i + 3 <= 0x100; i++) {
                if (code[i] == 0x0F && code[i + 1] == 0x28 && code[i + 2] == 0x00) {
                    const size_t lo = i > 0x30 ? i - 0x30 : 0;
                    for (size_t j = i - 5; j >= lo; j--) {
                        if (code[j] == 0xE8) {
                            int32_t rel = 0;
                            memcpy(&rel, code + j + 1, 4);
                            const uint8_t* tgt = code + j + 5 + rel;
                            if (in_text_section(tgt)) {
                                g_globals.get_bone_matrix =
                                    reinterpret_cast<FnGetBoneMatrix>(const_cast<uint8_t*>(tgt));
                                log_printf("[ue3] GetBoneMat   = %p (RVA 0x%llX)", tgt,
                                           (unsigned long long)(reinterpret_cast<uintptr_t>(tgt) - img_base));
                                break;
                            }
                        }
                        if (j == 0) break;
                    }
                    break;
                }
            }
        }

        // 10c. USkeletalMesh::RefSkeleton offset via USkeletalMeshComponentexecGetBoneName (add rcx, [rdi+disp32])
        if (void* ex_gbn = find_native_exec("USkeletalMeshComponentexecGetBoneName")) {
            const auto* code = reinterpret_cast<const uint8_t*>(ex_gbn);
            for (size_t i = 0; i + 7 <= 0x140; i++) {
                if (code[i] == 0x48 && code[i + 1] == 0x03 && code[i + 2] == 0x8F) {
                    int32_t disp = 0;
                    memcpy(&disp, code + i + 3, 4);
                    if (disp > 0x60 && disp < 0x300) {
                        g_globals.skel_mesh_ref_skeleton_off = disp;
                        break;
                    }
                }
            }
        }
        if (g_globals.skel_mesh_ref_skeleton_off < 0) {
            g_globals.skel_mesh_ref_skeleton_off = 0xE4;
        }

        // 10d. From ForceSkelUpdate, follow UpdateActiveMorphs & UpdateSkelPose to find GMalloc,
        //      UAnimTree::GetActiveMorphs, and GetBoneAtoms / GetActiveMorphs vtable offsets.
        if (g_globals.force_skel_update) {
            const auto* fsu = reinterpret_cast<const uint8_t*>(g_globals.force_skel_update);
            const uint8_t pat_uam[] = { 0x0F, 0x57, 0xC9, 0x48, 0x8B, 0xCB, 0xE8 };
            const uint8_t* uam = nullptr;
            int uam_hits = 0;
            for (size_t i = 0; i + sizeof(pat_uam) + 4 <= 0x180; i++) {
                if (memcmp(fsu + i, pat_uam, sizeof(pat_uam)) == 0) {
                    uam_hits++;
                    if (uam_hits == 2) {
                        int32_t rel = 0;
                        memcpy(&rel, fsu + i + sizeof(pat_uam), 4);
                        const uint8_t* tgt = fsu + i + sizeof(pat_uam) + 4 + rel;
                        if (in_text_section(tgt)) uam = tgt;
                        break;
                    }
                }
            }

            const uint8_t pat_usp[] = { 0x41, 0xB8, 0x01, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xCB, 0x0F, 0x57, 0xC9, 0xE8 };
            const uint8_t* usp = nullptr;
            for (size_t i = 0; i + sizeof(pat_usp) + 4 <= 0x180; i++) {
                if (memcmp(fsu + i, pat_usp, sizeof(pat_usp)) == 0) {
                    int32_t rel = 0;
                    memcpy(&rel, fsu + i + sizeof(pat_usp), 4);
                    const uint8_t* tgt = fsu + i + sizeof(pat_usp) + 4 + rel;
                    if (in_text_section(tgt)) usp = tgt;
                    break;
                }
            }

            if (uam) {
                for (size_t i = 0; i + 28 <= 0x220; i++) {
                    if (!g_globals.gmalloc_ptr && uam[i] == 0x48 && uam[i + 1] == 0x8B && uam[i + 2] == 0x0D &&
                        uam[i + 7] == 0x48 && uam[i + 8] == 0x8B && uam[i + 9] == 0x01) {
                        bool has_realloc = false;
                        for (size_t k = i + 10; k + 3 <= i + 28; k++) {
                            if (uam[k] == 0xFF && uam[k + 1] == 0x50 && uam[k + 2] == 0x18) {
                                has_realloc = true;
                                break;
                            }
                        }
                        if (has_realloc) {
                            int32_t disp = 0;
                            memcpy(&disp, uam + i + 3, 4);
                            const uint8_t* gm = uam + i + 7 + disp;
                            if (in_data_section(gm)) {
                                g_globals.gmalloc_ptr = reinterpret_cast<void**>(const_cast<uint8_t*>(gm));
                                log_printf("[ue3] GMalloc      = %p (RVA 0x%llX)", gm,
                                           (unsigned long long)(reinterpret_cast<uintptr_t>(gm) - img_base));
                            }
                        }
                    }
                    if (!g_globals.anim_tree_get_active_morphs_addr && uam[i] == 0x48 && uam[i + 1] == 0x8B &&
                        uam[i + 2] == 0xC8 && uam[i + 3] == 0xE8) {
                        int32_t rel = 0;
                        memcpy(&rel, uam + i + 4, 4);
                        const uint8_t* tgt = uam + i + 8 + rel;
                        if (in_text_section(tgt)) {
                            g_globals.anim_tree_get_active_morphs_addr = const_cast<uint8_t*>(tgt);
                            log_printf("[ue3] GetActMorphs = %p (RVA 0x%llX)", tgt,
                                       (unsigned long long)(reinterpret_cast<uintptr_t>(tgt) - img_base));
                        }
                    }
                }
            }

            if (g_globals.anim_tree_get_active_morphs_addr) {
                const auto* gam = reinterpret_cast<const uint8_t*>(g_globals.anim_tree_get_active_morphs_addr);
                for (size_t i = 0; i + 6 <= 0x160; i++) {
                    if (gam[i] == 0xFF && gam[i + 1] == 0x90) {
                        uint32_t disp = 0;
                        memcpy(&disp, gam + i + 2, 4);
                        if (disp >= 0x100 && disp <= 0x800 && (disp & 7) == 0) {
                            g_globals.morph_node_get_active_morphs_vtoff = (int)disp;
                            break;
                        }
                    }
                }
            }

            if (usp) {
                const uint8_t pat_anims[] = { 0x48, 0x8B, 0x8E, 0x50, 0x02, 0x00, 0x00, 0x48, 0x8B, 0x01 };
                for (size_t i = 0; i + sizeof(pat_anims) + 0x40 <= 0xE00; i++) {
                    if (memcmp(usp + i, pat_anims, sizeof(pat_anims)) == 0) {
                        for (size_t k = i + sizeof(pat_anims); k + 6 <= i + sizeof(pat_anims) + 0x40; k++) {
                            if (usp[k] == 0xFF && usp[k + 1] == 0x90) {
                                uint32_t disp = 0;
                                memcpy(&disp, usp + k + 2, 4);
                                if (disp >= 0x100 && disp <= 0x800 && (disp & 7) == 0) {
                                    g_globals.anim_node_get_bone_atoms_vtoff = (int)disp;
                                    break;
                                }
                            }
                        }
                        break;
                    }
                }

                // Locate USkeletalMeshComponent::UpdateActiveMorphs and UpdateFaceFX inside UpdateSkelPose:
                //   mov rcx, rsi; call UpdateActiveMorphs
                //   test dword ptr [rsi+disp32], 0x8000 (bDisableFaceFX)
                //   ...
                //   mov r8d, r15d; mov rdx, rbx; mov rcx, rsi; call UpdateFaceFX
                const uint8_t pat_fx_call[] = { 0x45, 0x8B, 0xC7, 0x48, 0x8B, 0xD3, 0x48, 0x8B, 0xCE, 0xE8 };
                for (size_t i = 8; i + 0x50 <= 0x1200; i++) {
                    if (usp[i] == 0xF7 && usp[i + 1] == 0x86 && usp[i + 4] == 0x00 && usp[i + 5] == 0x00 &&
                        usp[i + 6] == 0x00 && usp[i + 7] == 0x80 && usp[i + 8] == 0x00 && usp[i + 9] == 0x00) {
                        if (!g_globals.skel_comp_update_active_morphs_addr &&
                            usp[i - 8] == 0x48 && usp[i - 7] == 0x8B && usp[i - 6] == 0xCE && usp[i - 5] == 0xE8) {
                            int32_t rel = 0;
                            memcpy(&rel, usp + i - 4, 4);
                            const uint8_t* tgt = usp + i + rel;
                            if (in_text_section(tgt)) {
                                g_globals.skel_comp_update_active_morphs_addr = const_cast<uint8_t*>(tgt);
                                log_printf("[ue3] UpdActMorphs = %p (RVA 0x%llX)", tgt,
                                           (unsigned long long)(reinterpret_cast<uintptr_t>(tgt) - img_base));
                                // Extract ActiveMorphs offset from `lea rdx, [r12+disp32]` (49 8D 94 24 disp32)
                                for (size_t j = 0; j + 8 <= 0x100; j++) {
                                    if (tgt[j] == 0x49 && tgt[j + 1] == 0x8D && tgt[j + 2] == 0x94 && tgt[j + 3] == 0x24) {
                                        int32_t disp = 0;
                                        memcpy(&disp, tgt + j + 4, 4);
                                        if (disp > 0x100 && disp < 0x800) {
                                            g_globals.skel_comp_active_morphs_off = disp;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        if (!g_globals.skel_comp_update_facefx_addr) {
                            for (size_t k = i + 10; k + sizeof(pat_fx_call) + 4 <= i + 0x50; k++) {
                                if (memcmp(usp + k, pat_fx_call, sizeof(pat_fx_call)) == 0) {
                                    int32_t rel = 0;
                                    memcpy(&rel, usp + k + sizeof(pat_fx_call), 4);
                                    const uint8_t* tgt = usp + k + sizeof(pat_fx_call) + 4 + rel;
                                    if (in_text_section(tgt)) {
                                        g_globals.skel_comp_update_facefx_addr = const_cast<uint8_t*>(tgt);
                                        log_printf("[ue3] UpdateFaceFX = %p (RVA 0x%llX)", tgt,
                                                   (unsigned long long)(reinterpret_cast<uintptr_t>(tgt) - img_base));
                                    }
                                    break;
                                }
                            }
                        }
                        break;
                    }
                }
            }
        }
        if (g_globals.skel_comp_active_morphs_off < 0) g_globals.skel_comp_active_morphs_off = 0x384;
        if (g_globals.anim_node_get_bone_atoms_vtoff < 0) g_globals.anim_node_get_bone_atoms_vtoff = 0x300;
        if (g_globals.morph_node_get_active_morphs_vtoff < 0) g_globals.morph_node_get_active_morphs_vtoff = 0x290;

        log_printf("[ue3] RefSkeleton  = +0x%X (vtable: GetBoneAtoms=+0x%X GetActiveMorphs=+0x%X)",
                   g_globals.skel_mesh_ref_skeleton_off, g_globals.anim_node_get_bone_atoms_vtoff,
                   g_globals.morph_node_get_active_morphs_vtoff);
    }

    // 11. ULocalPlayer::OverridePostProcessSettings & ClearPostProcessSettingsOverride vtable offsets
    //     and sizeof(FPostProcessSettings) (for Photo Mode DOF)
    {
        if (void* ex_opp = find_native_exec("ULocalPlayerexecOverridePostProcessSettings")) {
            const auto* code = reinterpret_cast<const uint8_t*>(ex_opp);
            for (size_t i = 0; i + 7 <= 0x110; i++) {
                // mov r8d, sizeof(FPostProcessSettings) -> 41 B8 <imm32> (for appMemzero)
                if (g_globals.pp_settings_size == 0 && code[i] == 0x41 && code[i + 1] == 0xB8) {
                    uint32_t sz = 0;
                    memcpy(&sz, code + i + 2, 4);
                    if (sz >= 0x80 && sz <= 0x400) {
                        g_globals.pp_settings_size = (int)sz;
                    }
                }
                // call qword ptr [r8 + disp32] -> 41 FF 90 <disp32>
                if (g_globals.lp_override_pp_vtoff < 0 && code[i] == 0x41 && code[i + 1] == 0xFF &&
                    code[i + 2] == 0x90) {
                    uint32_t disp = 0;
                    memcpy(&disp, code + i + 3, 4);
                    if (disp >= 0x100 && disp <= 0x800 && (disp & 7) == 0) {
                        g_globals.lp_override_pp_vtoff = (int)disp;
                    }
                } else if (g_globals.lp_override_pp_vtoff < 0 && code[i] == 0xFF && code[i + 1] == 0x90) {
                    uint32_t disp = 0;
                    memcpy(&disp, code + i + 2, 4);
                    if (disp >= 0x100 && disp <= 0x800 && (disp & 7) == 0) {
                        g_globals.lp_override_pp_vtoff = (int)disp;
                    }
                }
            }
        }
        if (void* ex_cpp = find_native_exec("ULocalPlayerexecClearPostProcessSettingsOverride")) {
            const auto* code = reinterpret_cast<const uint8_t*>(ex_cpp);
            for (size_t i = 0; i + 6 <= 0xA0; i++) {
                if (code[i] == 0xFF && code[i + 1] == 0x90) {
                    uint32_t disp = 0;
                    memcpy(&disp, code + i + 2, 4);
                    if (disp >= 0x100 && disp <= 0x800 && (disp & 7) == 0) {
                        g_globals.lp_clear_pp_vtoff = (int)disp;
                        break;
                    }
                }
            }
        }
        if (g_globals.pp_settings_size <= 0) g_globals.pp_settings_size = 0x164;
        if (g_globals.lp_override_pp_vtoff < 0) g_globals.lp_override_pp_vtoff = 0x270;
        if (g_globals.lp_clear_pp_vtoff < 0) g_globals.lp_clear_pp_vtoff = 0x278;

        log_printf("[ue3] PostProcess  = size=0x%X (vtable: OverridePP=+0x%X ClearPP=+0x%X)",
                   g_globals.pp_settings_size, g_globals.lp_override_pp_vtoff, g_globals.lp_clear_pp_vtoff);
    }

    return true;
}

void ensure_reflection_ready()
{
    if (is_reflection_ready() || is_reflection_failed()) return;

    const ULONGLONG now = GetTickCount64();
    if (now < g_next_reflect_try_ms) return;
    g_next_reflect_try_ms = now + 500;
    if (++g_reflect_attempts > 60) {
        log_printf("[ue3] Giving up on reflection discovery after 60 attempts");
        g_reflection_failed.store(true);
        return;
    }

    __try {
        run_reflection_discovery_impl();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log_printf("[ue3] Exception 0x%08X during reflection discovery (attempt %d)", GetExceptionCode(),
                   g_reflect_attempts);
    }
}

bool read_fname(const FName& fn, char* out, size_t out_sz)
{
    if (!out || out_sz < 2) return false;
    out[0] = '\0';
    if (!detect_fname_offset()) return false;
    if (fn.Index < 0 || fn.Index >= g_globals.names->Count) return false;
    void* entry = g_globals.names->Data[fn.Index];
    if (!ptr_plausible_unaligned(entry)) return false;

    const auto* b = reinterpret_cast<const uint8_t*>(entry);
    int32_t idx_flags = 0;
    memcpy(&idx_flags, b + 8, 4);
    const bool is_wide = (idx_flags & 1) != 0;
    size_t len = 0;
    if (is_wide) {
        const auto* ws = reinterpret_cast<const wchar_t*>(b + g_fname_str_offset);
        while (len + 1 < out_sz && ws[len] != 0) {
            out[len] = (ws[len] >= 0x20 && ws[len] < 0x7F) ? (char)ws[len] : '?';
            len++;
        }
    } else {
        const auto* as = reinterpret_cast<const char*>(b + g_fname_str_offset);
        while (len + 1 < out_sz && as[len] != 0) {
            out[len] = as[len];
            len++;
        }
    }
    out[len] = '\0';
    return len > 0;
}

int32_t find_fname_index(const char* target)
{
    if (!g_globals.names || !ptr_plausible(g_globals.names->Data) || !detect_fname_offset()) return -1;
    char buf[128];
    for (int32_t i = 0; i < g_globals.names->Count; i++) {
        FName fn{ i, 0 };
        if (read_fname(fn, buf, sizeof(buf)) && strcmp(buf, target) == 0) {
            return i;
        }
    }
    return -1;
}

bool get_obj_name(const void* obj, char* out, size_t out_sz)
{
    if (!ptr_plausible(obj)) {
        if (out && out_sz) out[0] = '\0';
        return false;
    }
    FName fn{};
    memcpy(&fn, reinterpret_cast<const uint8_t*>(obj) + kUObjName, sizeof(fn));
    return read_fname(fn, out, out_sz);
}

void* get_obj_class(const void* obj)
{
    if (!ptr_plausible(obj)) return nullptr;
    void* cls = nullptr;
    memcpy(&cls, reinterpret_cast<const uint8_t*>(obj) + kUObjClass, sizeof(cls));
    return cls;
}

void* get_obj_outer(const void* obj)
{
    if (!ptr_plausible(obj)) return nullptr;
    void* outer = nullptr;
    memcpy(&outer, reinterpret_cast<const uint8_t*>(obj) + kUObjOuter, sizeof(outer));
    return outer;
}

uint64_t get_obj_flags(const void* obj)
{
    if (!ptr_plausible(obj)) return 0;
    uint64_t f = 0;
    memcpy(&f, reinterpret_cast<const uint8_t*>(obj) + kUObjFlags, sizeof(f));
    return f;
}

bool is_valid_uobject(const void* obj)
{
    if (!ptr_plausible(obj) || !g_globals.objects || !ptr_plausible(g_globals.objects->Data)) return false;
    int32_t idx = -1;
    memcpy(&idx, reinterpret_cast<const uint8_t*>(obj) + kUObjInternalIndex, 4);
    return idx >= 0 && idx < g_globals.objects->Count && g_globals.objects->Data[idx] == obj;
}

void* find_class_by_name(const char* name)
{
    if (!g_globals.objects || !ptr_plausible(g_globals.objects->Data)) return nullptr;
    char buf[128];
    char cls_buf[64];
    for (int32_t i = 0; i < g_globals.objects->Count; i++) {
        void* obj = g_globals.objects->Data[i];
        if (!ptr_plausible(obj)) continue;
        if (!get_obj_name(obj, buf, sizeof(buf))) continue;
        if (strcmp(buf, name) != 0) continue;
        void* cls = get_obj_class(obj);
        if (cls && get_obj_name(cls, cls_buf, sizeof(cls_buf)) && strcmp(cls_buf, "Class") == 0) {
            return obj;
        }
    }
    return nullptr;
}

void* find_struct_by_name(const char* name)
{
    if (!g_globals.objects || !ptr_plausible(g_globals.objects->Data)) return nullptr;
    char buf[128];
    char cls_buf[64];
    for (int32_t i = 0; i < g_globals.objects->Count; i++) {
        void* obj = g_globals.objects->Data[i];
        if (!ptr_plausible(obj)) continue;
        if (!get_obj_name(obj, buf, sizeof(buf))) continue;
        if (strcmp(buf, name) != 0) continue;
        void* cls = get_obj_class(obj);
        if (cls && get_obj_name(cls, cls_buf, sizeof(cls_buf)) &&
            (strcmp(cls_buf, "ScriptStruct") == 0 || strcmp(cls_buf, "Class") == 0)) {
            return obj;
        }
    }
    return nullptr;
}

void* find_property_in_struct(void* ustruct, const char* prop_name)
{
    if (!ptr_plausible(ustruct) || g_struct_children_offset < 0) return nullptr;
    char buf[128];
    void* cur_struct = ustruct;
    int depth = 0;
    while (ptr_plausible(cur_struct) && depth++ < 32) {
        void* child = nullptr;
        memcpy(&child, reinterpret_cast<const uint8_t*>(cur_struct) + g_struct_children_offset, sizeof(child));
        int guard = 0;
        while (ptr_plausible(child) && guard++ < 4096) {
            if (get_obj_name(child, buf, sizeof(buf)) && strcmp(buf, prop_name) == 0) {
                return child;
            }
            void* next = nullptr;
            memcpy(&next, reinterpret_cast<const uint8_t*>(child) + kUFieldNext, sizeof(next));
            child = next;
        }
        if (g_struct_super_offset < 0) break;
        void* super = nullptr;
        memcpy(&super, reinterpret_cast<const uint8_t*>(cur_struct) + g_struct_super_offset, sizeof(super));
        cur_struct = super;
    }
    return nullptr;
}

int get_prop_offset(void* prop)
{
    if (!ptr_plausible(prop) || g_prop_offset_offset < 0) return -1;
    int32_t off = -1;
    memcpy(&off, reinterpret_cast<const uint8_t*>(prop) + g_prop_offset_offset, sizeof(off));
    return off;
}

uint32_t get_bool_bitmask(void* prop)
{
    if (!ptr_plausible(prop) || g_bool_bitmask_offset < 0) return 0;
    uint32_t m = 0;
    memcpy(&m, reinterpret_cast<const uint8_t*>(prop) + g_bool_bitmask_offset, sizeof(m));
    return m;
}

void set_last_pc(void* pc) { g_last_pc = pc; }
void* get_last_pc() { return g_last_pc; }
void set_last_hud(void* hud) { g_last_hud = hud; }
void* get_last_hud() { return g_last_hud; }

void* find_live_world_info()
{
    if (!g_globals.objects || !ptr_plausible(g_globals.objects->Data)) return nullptr;
    void* active_world = (g_globals.world_ptr && ptr_plausible(*g_globals.world_ptr)) ? *g_globals.world_ptr : nullptr;

    auto matches_active_world = [active_world](const void* wi) -> bool {
        if (!active_world) return true;
        void* outer = get_obj_outer(wi);  // PersistentLevel
        return outer && get_obj_outer(outer) == active_world;
    };

    // Fast path 1: cached WorldInfo still live, same class, and belongs to active GWorld
    if (g_cached_world_info && is_valid_uobject(g_cached_world_info) &&
        !(get_obj_flags(g_cached_world_info) & kRF_ClassDefaultObject) &&
        get_obj_class(g_cached_world_info) == g_cached_world_info_cls &&
        matches_active_world(g_cached_world_info)) {
        return g_cached_world_info;
    }

    // Fast path 2: read AActor::WorldInfo directly from the active PlayerController
    if (g_offsets.actor_world_info_off >= 0 && is_valid_uobject(g_last_pc)) {
        void* wi = nullptr;
        memcpy(&wi, reinterpret_cast<const uint8_t*>(g_last_pc) + g_offsets.actor_world_info_off, sizeof(wi));
        if (is_valid_uobject(wi) && !(get_obj_flags(wi) & kRF_ClassDefaultObject) && matches_active_world(wi)) {
            g_cached_world_info = wi;
            g_cached_world_info_cls = get_obj_class(wi);
            return wi;
        }
    }

    // Fallback: scan GObjObjects once per level transition and cache the result
    char cls_buf[64];
    void* fallback = nullptr;
    for (int32_t i = g_globals.objects->Count - 1; i >= 0; i--) {
        void* obj = g_globals.objects->Data[i];
        if (!ptr_plausible(obj)) continue;
        if (get_obj_flags(obj) & kRF_ClassDefaultObject) continue;
        void* cls = get_obj_class(obj);
        if (!cls) continue;
        if (g_cls_world_info) {
            if (cls != g_cls_world_info) continue;
        } else {
            if (!get_obj_name(cls, cls_buf, sizeof(cls_buf)) || strcmp(cls_buf, "WorldInfo") != 0) continue;
        }
        if (active_world && matches_active_world(obj)) {
            g_cached_world_info = obj;
            g_cached_world_info_cls = cls;
            return obj;
        }
        if (!fallback) fallback = obj;
    }
    if (fallback) {
        g_cached_world_info = fallback;
        g_cached_world_info_cls = get_obj_class(fallback);
    }
    return fallback;
}

void* find_player_replication_info()
{
    if (g_offsets.pc_pri_off >= 0 && is_valid_uobject(g_last_pc)) {
        void* pri = nullptr;
        memcpy(&pri, reinterpret_cast<const uint8_t*>(g_last_pc) + g_offsets.pc_pri_off, sizeof(pri));
        if (is_valid_uobject(pri)) return pri;
    }
    if (!g_globals.objects || !ptr_plausible(g_globals.objects->Data)) return nullptr;
    char cls_buf[64];
    for (int32_t i = g_globals.objects->Count - 1; i >= 0; i--) {
        void* obj = g_globals.objects->Data[i];
        if (!ptr_plausible(obj)) continue;
        if (get_obj_flags(obj) & kRF_ClassDefaultObject) continue;
        void* cls = get_obj_class(obj);
        if (!cls || !get_obj_name(cls, cls_buf, sizeof(cls_buf))) continue;
        if (str_icontains(cls_buf, "PlayerReplicationInfo")) return obj;
    }
    return nullptr;
}

void* find_live_hud()
{
    if (g_offsets.pc_my_hud_off >= 0 && is_valid_uobject(g_last_pc)) {
        void* hud = nullptr;
        memcpy(&hud, reinterpret_cast<const uint8_t*>(g_last_pc) + g_offsets.pc_my_hud_off, sizeof(hud));
        if (is_valid_uobject(hud)) return hud;
    }
    if (!g_globals.objects || !ptr_plausible(g_globals.objects->Data)) return nullptr;
    char cls_buf[64];
    for (int32_t i = g_globals.objects->Count - 1; i >= 0; i--) {
        void* obj = g_globals.objects->Data[i];
        if (!ptr_plausible(obj)) continue;
        if (get_obj_flags(obj) & kRF_ClassDefaultObject) continue;
        void* cls = get_obj_class(obj);
        if (!cls || !get_obj_name(cls, cls_buf, sizeof(cls_buf))) continue;
        if (strcmp(cls_buf, "Sqex03GameHUD") == 0 || strcmp(cls_buf, "HUD") == 0) return obj;
    }
    return nullptr;
}

bool get_actor_location(void* actor, float out_loc[3])
{
    if (!ptr_plausible(actor) || g_offsets.actor_location_off < 0 || !out_loc) return false;
    memcpy(out_loc, reinterpret_cast<const uint8_t*>(actor) + g_offsets.actor_location_off, 12);
    return isfinite(out_loc[0]) && isfinite(out_loc[1]) && isfinite(out_loc[2]);
}

void* find_player_pawn()
{
    if (!is_valid_uobject(g_last_pc)) return nullptr;
    auto read_pawn = [](void* pc, int off) -> void* {
        if (off < 0) return nullptr;
        void* p = nullptr;
        memcpy(&p, reinterpret_cast<const uint8_t*>(pc) + off, sizeof(p));
        return (is_valid_uobject(p) && !(get_obj_flags(p) & kRF_ClassDefaultObject)) ? p : nullptr;
    };
    if (void* p = read_pawn(g_last_pc, g_offsets.pc_pawn_off)) return p;
    if (void* p = read_pawn(g_last_pc, g_offsets.pc_ack_pawn_off)) return p;
    return nullptr;
}

}  // namespace dod3::ue3
