#pragma once
#include <stddef.h>
#include <stdint.h>

namespace dod3::ue3 {

template <typename T>
struct TArray {
    T* Data;
    int32_t Count;
    int32_t Max;
};

struct FName {
    int32_t Index;
    int32_t Number;
};

constexpr uint64_t kRF_ClassDefaultObject = 0x0000000200000000ULL;
constexpr size_t kUObjFlags = 0x10;
constexpr size_t kUObjInternalIndex = 0x38;
constexpr size_t kUObjOuter = 0x40;
constexpr size_t kUObjName = 0x48;
constexpr size_t kUObjClass = 0x50;
constexpr size_t kUFieldNext = 0x60;

struct FMatrix {
    float M[4][4];
};

using FnSetForcePauseAudio = void(__fastcall*)(void* unused_this, int32_t b_pause);
using FnForceSkelUpdate = void(__fastcall*)(void* skel_mesh_comp);
using FnGetBoneMatrix = FMatrix*(__fastcall*)(void* skel_mesh_comp, FMatrix* out_matrix, int32_t bone_index);

struct EngineGlobals {
    TArray<void*>* names = nullptr;
    TArray<void*>* objects = nullptr;
    void** world_ptr = nullptr;
    void* process_event_addr = nullptr;
    void* is_draw_hud_addr = nullptr;
    void* world_tick_addr = nullptr;
    void* calc_scene_view_addr = nullptr;
    void* exec_set_force_pause_audio_addr = nullptr;
    FnSetForcePauseAudio set_force_pause_audio = nullptr;
    int32_t* script_runaway_ptr = nullptr;

    // Face / skeletal mesh & morph hooks
    FnForceSkelUpdate force_skel_update = nullptr;
    FnGetBoneMatrix get_bone_matrix = nullptr;
    void* anim_tree_get_active_morphs_addr = nullptr;
    void* skel_comp_update_active_morphs_addr = nullptr;
    void* skel_comp_update_facefx_addr = nullptr;
    void** gmalloc_ptr = nullptr;
    int skel_mesh_ref_skeleton_off = -1;
    int skel_comp_active_morphs_off = -1;
    int anim_node_get_bone_atoms_vtoff = -1;
    int morph_node_get_active_morphs_vtoff = -1;

    // Post-process / DOF overrides on ULocalPlayer
    int lp_override_pp_vtoff = -1;
    int lp_clear_pp_vtoff = -1;
    int pp_settings_size = 0;

    // UUberPostProcessEffect::CreateSceneProxy (returns a fresh FUberPostProcessSceneProxy every frame)
    // and FLUTBlender::PushLUT (blends neutral identity LUT over the stage's color grading LUT).
    void* uber_create_scene_proxy_addr = nullptr;
    void* lut_blender_push_lut_addr = nullptr;
};

struct ReflectedOffsets {
    // WorldInfo
    int wi_players_only_off = -1;
    uint32_t wi_players_only_mask = 0;
    int wi_players_only_pending_off = -1;
    uint32_t wi_players_only_pending_mask = 0;
    int wi_pauser_off = -1;

    // Actor
    int actor_location_off = -1;
    int actor_custom_time_dilation_off = -1;
    int actor_world_info_off = -1;

    // Camera / PlayerController / Player / HUD
    int vt_target_off = 0x00;
    int vt_pov_off = 0x10;
    int cam_cache_off = -1;        // ACamera::CameraCache (FCameraCacheEntry)
    int cam_cache_pov_off = 0x04;  // FCameraCacheEntry::POV
    int cam_vt_off = -1;           // ACamera::ViewTarget (FTViewTarget)
    int pc_camera_off = -1;        // APlayerController::PlayerCamera
    int pc_pri_off = -1;           // AController::PlayerReplicationInfo
    int pc_my_hud_off = -1;        // APlayerController::myHUD
    int pc_pawn_off = -1;          // AController::Pawn
    int pc_ack_pawn_off = -1;      // APlayerController::AcknowledgedPawn
    int hud_show_hud_off = -1;     // AHUD::bShowHUD
    uint32_t hud_show_hud_mask = 0;
    int player_actor_off = 0x68;   // UPlayer::Actor (verified via reflection)

    // Pawn / SkeletalMesh / Morphs / FaceFX (for Photo Mode Face)
    int pawn_mesh_off = -1;                  // APawn::Mesh
    int skel_comp_mesh_off = -1;                  // USkeletalMeshComponent::SkeletalMesh
    int skel_comp_anims_off = -1;                 // USkeletalMeshComponent::Animations
    int skel_comp_morph_sets_off = -1;            // USkeletalMeshComponent::MorphSets
    int skel_comp_ignore_controllers_off = -1;    // USkeletalMeshComponent::bIgnoreControllers (int32, auto-cleared by UpdateSkelPose)
    int skel_comp_cloth_blend_weight_off = -1;    // USkeletalMeshComponent::ClothBlendWeight (float)
    int skel_comp_cloth_dyn_blend_weight_off = -1;// USkeletalMeshComponent::ClothDynamicBlendWeight (float)
    int skel_mesh_facefx_asset_off = -1;     // USkeletalMesh::FaceFXAsset
    int facefx_raw_actor_bytes_off = -1;     // UFaceFXAsset::RawFaceFXActorBytes
    int anim_tree_root_morph_nodes_off = -1; // UAnimTree::RootMorphNodes
    int morph_set_targets_off = -1;          // UMorphTargetSet::Targets
    int morph_set_base_mesh_off = -1;        // UMorphTargetSet::BaseSkelMesh

    // LocalPlayer / PostProcessSettings / PostProcessChain / DOFEffect (for Photo Mode DOF)
    int lp_current_pp_info_off = -1;         // ULocalPlayer::CurrentPPInfo
    int lp_player_pp_off = -1;               // ULocalPlayer::PlayerPostProcess
    int lp_player_pp_chains_off = -1;        // ULocalPlayer::PlayerPostProcessChains
    int wi_world_pp_chain_off = -1;          // AWorldInfo::WorldPostProcessChain
    int pp_chain_effects_off = -1;           // UPostProcessChain::Effects
    int pp_info_last_settings_off = -1;      // FCurrentPostProcessVolumeInfo::LastSettings

    // UPostProcessEffect / UDOFEffect direct properties (used when bUseWorldSettings == false)
    int ppe_show_in_game_off = -1;
    uint32_t ppe_show_in_game_mask = 0;
    int ppe_use_world_settings_off = -1;
    uint32_t ppe_use_world_settings_mask = 0;
    int ppe_effect_name_off = -1;
    int dof_eff_falloff_off = -1;
    int dof_eff_blur_kernel_off = -1;
    int dof_eff_max_near_off = -1;
    int dof_eff_min_blur_off = -1;
    int dof_eff_max_far_off = -1;
    int dof_eff_focus_type_off = -1;
    int dof_eff_focus_inner_radius_off = -1;
    int dof_eff_focus_distance_off = -1;
    int dof_eff_focus_position_off = -1;

    // UDOFAndBloomEffect direct properties (used when bUseWorldSettings == false)
    int bloom_eff_scale_off = -1;
    int bloom_eff_threshold_off = -1;
    int bloom_eff_tint_off = -1;
    int bloom_eff_screen_blend_off = -1;
    int bloom_eff_blur_kernel_off = -1;

    int pp_enable_dof_off = -1;
    uint32_t pp_enable_dof_mask = 0;
    int pp_ovr_enable_dof_off = -1;
    uint32_t pp_ovr_enable_dof_mask = 0;

    int pp_dof_falloff_off = -1;
    int pp_ovr_dof_falloff_off = -1;
    uint32_t pp_ovr_dof_falloff_mask = 0;

    int pp_dof_blur_kernel_off = -1;
    int pp_ovr_dof_blur_kernel_off = -1;
    uint32_t pp_ovr_dof_blur_kernel_mask = 0;

    int pp_dof_max_near_off = -1;
    int pp_ovr_dof_max_near_off = -1;
    uint32_t pp_ovr_dof_max_near_mask = 0;

    int pp_dof_min_blur_off = -1;
    int pp_ovr_dof_min_blur_off = -1;
    uint32_t pp_ovr_dof_min_blur_mask = 0;

    int pp_dof_max_far_off = -1;
    int pp_ovr_dof_max_far_off = -1;
    uint32_t pp_ovr_dof_max_far_mask = 0;

    int pp_dof_focus_type_off = -1;
    int pp_ovr_dof_focus_type_off = -1;
    uint32_t pp_ovr_dof_focus_type_mask = 0;

    int pp_dof_focus_inner_radius_off = -1;
    int pp_ovr_dof_focus_inner_radius_off = -1;
    uint32_t pp_ovr_dof_focus_inner_radius_mask = 0;

    int pp_dof_focus_distance_off = -1;
    int pp_ovr_dof_focus_distance_off = -1;
    uint32_t pp_ovr_dof_focus_distance_mask = 0;

    int pp_dof_focus_position_off = -1;
    int pp_ovr_dof_focus_position_off = -1;
    uint32_t pp_ovr_dof_focus_position_mask = 0;

    int pp_dof_interp_dur_off = -1;
    int pp_ovr_dof_interp_dur_off = -1;
    uint32_t pp_ovr_dof_interp_dur_mask = 0;

    // PostProcessSettings Bloom fields & override bitmasks
    int pp_enable_bloom_off = -1;
    uint32_t pp_enable_bloom_mask = 0;
    int pp_ovr_enable_bloom_off = -1;
    uint32_t pp_ovr_enable_bloom_mask = 0;

    int pp_bloom_scale_off = -1;
    int pp_ovr_bloom_scale_off = -1;
    uint32_t pp_ovr_bloom_scale_mask = 0;

    int pp_bloom_threshold_off = -1;
    int pp_ovr_bloom_threshold_off = -1;
    uint32_t pp_ovr_bloom_threshold_mask = 0;

    int pp_bloom_tint_off = -1;
    int pp_ovr_bloom_tint_off = -1;
    uint32_t pp_ovr_bloom_tint_mask = 0;

    int pp_bloom_screen_blend_off = -1;
    int pp_ovr_bloom_screen_blend_off = -1;
    uint32_t pp_ovr_bloom_screen_blend_mask = 0;

    int pp_bloom_interp_dur_off = -1;
    int pp_ovr_bloom_interp_dur_off = -1;
    uint32_t pp_ovr_bloom_interp_dur_mask = 0;

    int pp_bloom_blur_kernel_off = -1;
    int pp_ovr_bloom_blur_kernel_off = -1;
    uint32_t pp_ovr_bloom_blur_kernel_mask = 0;

    // UUberPostProcessEffect direct Color & Tone properties (used when bUseWorldSettings == false)
    int color_eff_desaturation_off = -1;
    int color_eff_colorize_off = -1;
    int color_eff_highlights_off = -1;
    int color_eff_midtones_off = -1;
    int color_eff_shadows_off = -1;
    int color_eff_tonemapper_scale_off = -1;
    int color_eff_tonemapper_type_off = -1;
    int color_eff_image_grain_off = -1;
    int color_eff_enable_grain_off = -1;
    uint32_t color_eff_enable_grain_mask = 0;

    // UMaterialEffect::Material (for diagnostic logging of MODIFIEDPOST)
    int mat_eff_material_off = -1;

    // FLUTBlender field offsets
    int lut_blender_textures_off = -1;
    int lut_blender_weights_off = -1;

    // PostProcessSettings Color, Tone & LUT fields & override bitmasks
    int pp_enable_scene_effect_off = -1;
    uint32_t pp_enable_scene_effect_mask = 0;
    int pp_ovr_enable_scene_effect_off = -1;
    uint32_t pp_ovr_enable_scene_effect_mask = 0;

    int pp_scene_desaturation_off = -1;
    int pp_ovr_scene_desaturation_off = -1;
    uint32_t pp_ovr_scene_desaturation_mask = 0;

    int pp_scene_colorize_off = -1;
    int pp_ovr_scene_colorize_off = -1;
    uint32_t pp_ovr_scene_colorize_mask = 0;

    int pp_scene_highlights_off = -1;
    int pp_ovr_scene_highlights_off = -1;
    uint32_t pp_ovr_scene_highlights_mask = 0;

    int pp_scene_midtones_off = -1;
    int pp_ovr_scene_midtones_off = -1;
    uint32_t pp_ovr_scene_midtones_mask = 0;

    int pp_scene_shadows_off = -1;
    int pp_ovr_scene_shadows_off = -1;
    uint32_t pp_ovr_scene_shadows_mask = 0;

    int pp_scene_tonemapper_scale_off = -1;
    int pp_ovr_scene_tonemapper_scale_off = -1;
    uint32_t pp_ovr_scene_tonemapper_scale_mask = 0;

    int pp_scene_image_grain_off = -1;
    int pp_ovr_scene_image_grain_off = -1;
    uint32_t pp_ovr_scene_image_grain_mask = 0;

    int pp_scene_interp_dur_off = -1;
    int pp_ovr_scene_interp_dur_off = -1;
    uint32_t pp_ovr_scene_interp_dur_mask = 0;

    int pp_color_grading_lut_tex_off = -1;
    int pp_ovr_color_grading_lut_tex_off = -1;
    uint32_t pp_ovr_color_grading_lut_tex_mask = 0;

    // Optional reflected FLUTBlender offsets (on PostProcessSettings or CurrentPostProcessVolumeInfo)
    int pp_color_grading_lut_blender_off = -1;
    int pp_info_lut_blender_off = -1;

    // Cached FName indices
    int32_t fname_update_camera = -1;
    int32_t fname_player_tick = -1;
    int32_t fname_get_fov_angle = -1;
    int32_t fname_get_player_view_point = -1;
    int32_t fname_post_render = -1;
};

bool locate_engine_globals();
EngineGlobals& globals();
const ReflectedOffsets& offsets();

bool is_reflection_ready();
bool is_reflection_failed();
void ensure_reflection_ready();
void reset_runtime_caches();

// FName & UObject reflection primitives
bool read_fname(const FName& fn, char* out, size_t out_sz);
int32_t find_fname_index(const char* target);

bool get_obj_name(const void* obj, char* out, size_t out_sz);
void* get_obj_class(const void* obj);
void* get_obj_outer(const void* obj);
uint64_t get_obj_flags(const void* obj);
bool is_valid_uobject(const void* obj);

void* find_class_by_name(const char* name);
void* find_struct_by_name(const char* name);
void* find_property_in_struct(void* ustruct, const char* prop_name);
int get_prop_offset(void* prop);
uint32_t get_bool_bitmask(void* prop);

// Live gameplay object tracking & lookup
void set_last_pc(void* pc);
void* get_last_pc();
void set_last_hud(void* hud);
void* get_last_hud();

void* find_live_world_info();
void* find_player_replication_info();
void* find_live_hud();
void* find_player_pawn();

bool get_actor_location(void* actor, float out_loc[3]);

}  // namespace dod3::ue3
