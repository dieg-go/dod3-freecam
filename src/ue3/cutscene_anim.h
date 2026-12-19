#pragma once
#include <stdint.h>
#include <string>
#include <vector>

namespace dod3::cutscene {

enum class SampleMode : int32_t {
    FullBodyAndFace = 0,
    BodyOnly = 1,
    FaceOnly = 2,
};

struct AnimSetRef {
    std::string map_name;        // e.g. "BG10_40_M1040_E0010_SP.umap"
    std::wstring map_path;       // full disk path
    std::string animset_name;    // e.g. "AS_M1040_E0010_SP_SS_005"
    int32_t animset_export_idx = -1;
    std::string mesh_hint;       // e.g. "SS_005"
};

struct SeqSummary {
    int32_t export_idx = -1;
    std::string name;            // SequenceName (e.g. "M1040E0010_SS_005_cut06")
    int32_t num_frames = 1;
    float length = 0.0f;
    bool has_facial_anim = false;
};

struct AnimSetData {
    AnimSetRef ref;
    std::vector<std::string> track_bones;
    std::vector<float> ref_demo_pos;   // 3 floats per track_bone
    std::vector<uint8_t> has_ref_demo; // 1 byte per track_bone
    float demo_mcenter_len = 0.0f;
    std::vector<SeqSummary> sequences;
};

struct LoadedSeq {
    std::string map_name;
    std::string animset_name;
    std::string seq_name;
    int32_t num_frames = 1;
    float length = 0.0f;
    bool rot_is_float96 = true;
    bool variable_key_lerp = false;
    float demo_mcenter_len = 0.0f;
    int32_t animated_facial_bones = 0;

    std::vector<std::string> track_bones;
    std::vector<float> ref_demo_pos;    // 3 floats per track_bone
    std::vector<uint8_t> has_ref_demo;  // 1 byte per track_bone
    std::vector<uint8_t> is_facial;     // 1 byte per track_bone
    std::vector<int32_t> track_offsets; // 4 ints per track_bone
    std::vector<uint8_t> byte_stream;
};

struct SampledBone {
    int32_t track_idx = -1;
    const char* bone_name = nullptr;
    bool is_facial = false;
    float rot_ue[4] = { 0.0f, 0.0f, 0.0f, 1.0f };  // UE3 FBoneAtom FQuat (x, y, z, w)
    float dp_ue[3] = {};                            // Optional UE3 local translation delta
    bool has_dp = false;
};

// Scan Sqex03Game\CookedPCConsole\*_SP.umap headers for AnimSets belonging to char_key
// ("Zero", "ZeroPrologue", "One", "Two", "Three", "Four", "Five", "BrotherOne").
bool scan_character_animsets(const wchar_t* game_root, const char* char_key,
                             std::vector<AnimSetRef>& out_sets);

// Load TrackBoneNames, cutscene RefSkeleton, and child AnimSequence summaries from one *_SP.umap.
bool load_animset_data(const AnimSetRef& ref, AnimSetData& out_data, std::string* out_err = nullptr);

// Load one AnimSequence's compressed track offsets and byte stream into RAM.
bool load_anim_sequence(const AnimSetData& as_data, int32_t seq_index,
                        LoadedSeq& out_seq, std::string* out_err = nullptr);

// Sample interpolated local bone transforms at fractional frame in [0, num_frames - 1].
// scale_ratio = demo_mcenter_len / playable_mcenter_len (pass 1.0f if unknown).
void sample_sequence_frame(const LoadedSeq& seq, float frame, float scale_ratio,
                           SampleMode mode, std::vector<SampledBone>& out_bones);

}  // namespace dod3::cutscene
