#include "ue3/face_internal.h"
#include "ue3/cutscene_anim.h"
#include "log.h"
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace dod3
{

    namespace ue3::face_detail
    {

        namespace
        {

            struct BodyPoseBone
            {
                std::string bone_name;
                float rot[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // UE3 FBoneAtom FQuat (x, y, z, w)
                float dp_ue[3] = {};                     // Optional UE3 local translation delta (facial bones)
                bool has_dp = false;
            };

            struct BodyPoseDef
            {
                std::string char_key;
                std::string name;
                std::vector<BodyPoseBone> bones;
            };

            struct CutscenePlayerState
            {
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

            std::wstring g_poses_path;
            std::vector<BodyPoseDef> g_body_poses; // guarded by g_mu
            uint64_t g_body_poses_gen = 0;         // guarded by g_mu
            CutscenePlayerState g_cs;              // guarded by g_mu
            uint64_t g_cs_seq_gen = 0;             // guarded by g_mu

            // Game-thread reusable scratch & cached bone-index maps (eliminates per-frame allocs & O(N*M) _stricmp)
            std::vector<cutscene::SampledBone> g_sampled_scratch;
            std::vector<int32_t> g_cs_track_to_rig;
            uint64_t g_cs_map_seq_gen = 0;
            uint64_t g_cs_map_rig_gen = 0;

            std::vector<int32_t> g_saved_pose_to_rig;
            int32_t g_saved_map_pose_idx = -1;
            int32_t g_saved_map_def_idx = -1;
            uint64_t g_saved_map_poses_gen = 0;
            uint64_t g_saved_map_rig_gen = 0;

            int32_t find_rig_bone_array_idx(const char *bone_name)
            {
                if (!bone_name || !bone_name[0])
                    return -1;
                for (size_t i = 0; i < g_rig.all_bones.size(); i++)
                {
                    if (_stricmp(g_rig.all_bones[i].name.c_str(), bone_name) == 0)
                        return static_cast<int32_t>(i);
                }
                return -1;
            }

            void ensure_cs_bone_map_locked()
            {
                if (g_cs_map_seq_gen == g_cs_seq_gen && g_cs_map_rig_gen == g_rig.rig_gen &&
                    g_cs_track_to_rig.size() == g_cs.loaded_seq.track_bones.size())
                    return;

                g_cs_track_to_rig.resize(g_cs.loaded_seq.track_bones.size());
                for (size_t i = 0; i < g_cs.loaded_seq.track_bones.size(); i++)
                {
                    g_cs_track_to_rig[i] = find_rig_bone_array_idx(g_cs.loaded_seq.track_bones[i].c_str());
                }
                g_cs_map_seq_gen = g_cs_seq_gen;
                g_cs_map_rig_gen = g_rig.rig_gen;
            }

            void ensure_saved_pose_map_locked(int32_t body_pose_idx)
            {
                if (g_saved_map_pose_idx == body_pose_idx &&
                    g_saved_map_poses_gen == g_body_poses_gen &&
                    g_saved_map_rig_gen == g_rig.rig_gen)
                    return;

                g_saved_pose_to_rig.clear();
                g_saved_map_pose_idx = body_pose_idx;
                g_saved_map_def_idx = -1;
                g_saved_map_poses_gen = g_body_poses_gen;
                g_saved_map_rig_gen = g_rig.rig_gen;

                if (body_pose_idx < 0)
                    return;

                const char *ckey = kCharTable[static_cast<int>(g_rig.char_id)].key;
                int match_i = 0;
                for (size_t di = 0; di < g_body_poses.size(); di++)
                {
                    const auto &def = g_body_poses[di];
                    if (_stricmp(def.char_key.c_str(), ckey) != 0 && _stricmp(def.char_key.c_str(), "All") != 0)
                        continue;
                    if (match_i == body_pose_idx)
                    {
                        g_saved_map_def_idx = static_cast<int32_t>(di);
                        g_saved_pose_to_rig.resize(def.bones.size());
                        for (size_t bi = 0; bi < def.bones.size(); bi++)
                        {
                            g_saved_pose_to_rig[bi] = find_rig_bone_array_idx(def.bones[bi].bone_name.c_str());
                        }
                        break;
                    }
                    match_i++;
                }
            }

            LARGE_INTEGER g_cs_qpc_freq{};
            LARGE_INTEGER g_cs_last_qpc{};
            bool g_cs_qpc_init = false;

            bool save_body_poses_ini_locked()
            {
                if (g_poses_path.empty())
                    return false;
                FILE *fp = _wfopen(g_poses_path.c_str(), L"w");
                if (!fp)
                    return false;

                fprintf(fp, "# Drakengard 3 Photo Mode - Full-Body Cutscene Poses\n");
                fprintf(fp, "# Format: [CharacterKey:PoseName]\n");
                fprintf(fp, "# BoneName = qx qy qz qw [dp_x dp_y dp_z]  (UE3 FBoneAtom local space)\n\n");

                for (const auto &def : g_body_poses)
                {
                    fprintf(fp, "[%s:%s]\n", def.char_key.c_str(), def.name.c_str());
                    for (const auto &b : def.bones)
                    {
                        if (b.has_dp)
                        {
                            fprintf(fp, "%s = %.6f %.6f %.6f %.6f %.4f %.4f %.4f\n",
                                    b.bone_name.c_str(),
                                    (double)b.rot[0], (double)b.rot[1], (double)b.rot[2], (double)b.rot[3],
                                    (double)b.dp_ue[0], (double)b.dp_ue[1], (double)b.dp_ue[2]);
                        }
                        else
                        {
                            fprintf(fp, "%s = %.6f %.6f %.6f %.6f\n",
                                    b.bone_name.c_str(),
                                    (double)b.rot[0], (double)b.rot[1], (double)b.rot[2], (double)b.rot[3]);
                        }
                    }
                    fprintf(fp, "\n");
                }
                fclose(fp);
                g_body_poses_gen++;
                return true;
            }

            bool load_body_poses_ini_locked()
            {
                g_body_poses.clear();
                if (g_poses_path.empty())
                    return false;
                FILE *fp = _wfopen(g_poses_path.c_str(), L"r");
                if (!fp)
                    return false;

                auto trim = [](std::string s)
                {
                    size_t a = 0;
                    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
                        a++;
                    size_t b = s.size();
                    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n'))
                        b--;
                    return s.substr(a, b - a);
                };

                BodyPoseDef *cur = nullptr;
                char line[512];
                while (fgets(line, sizeof(line), fp))
                {
                    std::string s(line);
                    const size_t cmt = s.find_first_of("#;");
                    if (cmt != std::string::npos)
                        s.resize(cmt);
                    s = trim(std::move(s));
                    if (s.empty())
                        continue;

                    if (s.front() == '[' && s.back() == ']')
                    {
                        const std::string sec = trim(s.substr(1, s.size() - 2));
                        const size_t colon = sec.find(':');
                        if (colon != std::string::npos && colon > 0 && colon + 1 < sec.size())
                        {
                            BodyPoseDef def{};
                            def.char_key = trim(sec.substr(0, colon));
                            def.name = trim(sec.substr(colon + 1));
                            g_body_poses.push_back(std::move(def));
                            cur = &g_body_poses.back();
                        }
                        else
                        {
                            cur = nullptr;
                        }
                        continue;
                    }

                    if (!cur)
                        continue;
                    const size_t eq = s.find('=');
                    if (eq == std::string::npos)
                        continue;
                    const std::string bname = trim(s.substr(0, eq));
                    const std::string vals = trim(s.substr(eq + 1));
                    if (bname.empty())
                        continue;

                    BodyPoseBone b{};
                    b.bone_name = bname;
                    const int n = sscanf(vals.c_str(), "%f %f %f %f %f %f %f",
                                         &b.rot[0], &b.rot[1], &b.rot[2], &b.rot[3],
                                         &b.dp_ue[0], &b.dp_ue[1], &b.dp_ue[2]);
                    if (n == 4 || n == 7)
                    {
                        b.has_dp = (n == 7);
                        cur->bones.push_back(std::move(b));
                    }
                }
                fclose(fp);
                g_body_poses_gen++;
                return true;
            }

        } // namespace

        void pose_player_init_locked(const std::wstring &base_dir)
        {
            g_poses_path = base_dir + L"\\dod3_poses.ini";
            if (load_body_poses_ini_locked())
            {
                log_printf("[ue3/face] Loaded %zu full-body pose(s) from dod3_poses.ini", g_body_poses.size());
            }
        }

        void pose_player_on_rig_changed_locked(const char *new_char_key)
        {
            if (g_cs.scanned && _stricmp(g_cs.scanned_char_key.c_str(), new_char_key) != 0)
            {
                g_cs.clear_all();
                g_params.body_pose_idx = -1;
                g_params_gen.fetch_add(1, std::memory_order_release);
            }
        }

        bool pose_player_tick_playback(bool rig_ok, bool photomode_active)
        {
            if (!rig_ok || !photomode_active)
            {
                g_cs_qpc_init = false;
                return false;
            }

            if (!g_cs_qpc_init)
            {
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
            if (dt < 0.0f)
                dt = 0.0f;
            if (dt > 0.1f)
                dt = 0.1f;

            std::lock_guard<std::mutex> lk(g_mu);
            if (g_cs.active && g_cs.playing && g_cs.loaded_seq.num_frames > 1)
            {
                const float max_f = static_cast<float>(g_cs.loaded_seq.num_frames - 1);
                float fps = (g_cs.loaded_seq.length > 1e-3f) ? (max_f / g_cs.loaded_seq.length) : 30.0f;
                fps = clampf(fps, 1.0f, 120.0f);
                g_cs.frame += dt * fps * g_cs.speed;
                if (g_cs.frame >= max_f)
                {
                    if (g_cs.loop)
                    {
                        g_cs.frame = fmodf(g_cs.frame, max_f);
                    }
                    else
                    {
                        g_cs.frame = max_f;
                        g_cs.playing = false;
                    }
                }
                else if (g_cs.frame < 0.0f)
                {
                    g_cs.frame = 0.0f;
                }
                return true;
            }
            return false;
        }

        bool pose_player_resolve_body_bones_locked(int32_t body_pose_idx,
                                                   ResolvedBodyBone *out_bones, int max_bones, int &out_count)
        {
            out_count = 0;
            if (!out_bones || max_bones <= 0 || g_rig.all_bones.empty())
                return false;

            if (g_cs.active && !g_cs.loaded_seq.track_bones.empty())
            {
                ensure_cs_bone_map_locked();

                const float scale_ratio =
                    (g_rig.mcenter_len > 1.0f && g_cs.loaded_seq.demo_mcenter_len > 1.0f)
                        ? (g_cs.loaded_seq.demo_mcenter_len / g_rig.mcenter_len)
                        : 1.0f;
                cutscene::sample_sequence_frame(g_cs.loaded_seq, g_cs.frame, scale_ratio,
                                                static_cast<cutscene::SampleMode>(g_cs.mode), g_sampled_scratch);

                for (const auto &sb : g_sampled_scratch)
                {
                    if (out_count >= max_bones)
                        break;
                    if (sb.track_idx < 0 || static_cast<size_t>(sb.track_idx) >= g_cs_track_to_rig.size())
                        continue;
                    const int32_t rig_arr_idx = g_cs_track_to_rig[static_cast<size_t>(sb.track_idx)];
                    if (rig_arr_idx < 0 || static_cast<size_t>(rig_arr_idx) >= g_rig.all_bones.size())
                        continue;

                    const RigBoneRef &rb = g_rig.all_bones[static_cast<size_t>(rig_arr_idx)];
                    ResolvedBodyBone &r = out_bones[out_count++];
                    r.bone_idx = rb.idx;
                    memcpy(r.rot, sb.rot_ue, sizeof(r.rot));
                    r.has_pos = sb.has_dp;
                    if (sb.has_dp)
                    {
                        r.pos_ue[0] = rb.ref_pos_ue[0] + sb.dp_ue[0];
                        r.pos_ue[1] = rb.ref_pos_ue[1] + sb.dp_ue[1];
                        r.pos_ue[2] = rb.ref_pos_ue[2] + sb.dp_ue[2];
                    }
                }
                return out_count > 0;
            }

            if (body_pose_idx >= 0)
            {
                ensure_saved_pose_map_locked(body_pose_idx);
                if (g_saved_map_def_idx < 0 || static_cast<size_t>(g_saved_map_def_idx) >= g_body_poses.size())
                    return false;

                const BodyPoseDef &def = g_body_poses[static_cast<size_t>(g_saved_map_def_idx)];
                const size_t n = def.bones.size();
                for (size_t bi = 0; bi < n && out_count < max_bones; bi++)
                {
                    const int32_t rig_arr_idx = g_saved_pose_to_rig[bi];
                    if (rig_arr_idx < 0 || static_cast<size_t>(rig_arr_idx) >= g_rig.all_bones.size())
                        continue;

                    const BodyPoseBone &bb = def.bones[bi];
                    const RigBoneRef &rb = g_rig.all_bones[static_cast<size_t>(rig_arr_idx)];
                    ResolvedBodyBone &r = out_bones[out_count++];
                    r.bone_idx = rb.idx;
                    memcpy(r.rot, bb.rot, sizeof(r.rot));
                    r.has_pos = bb.has_dp;
                    if (bb.has_dp)
                    {
                        r.pos_ue[0] = rb.ref_pos_ue[0] + bb.dp_ue[0];
                        r.pos_ue[1] = rb.ref_pos_ue[1] + bb.dp_ue[1];
                        r.pos_ue[2] = rb.ref_pos_ue[2] + bb.dp_ue[2];
                    }
                }
                return out_count > 0;
            }

            return false;
        }

        bool pose_player_owns_face_locked(bool body_pose_active)
        {
            return g_cs.active && body_pose_active && (g_cs.mode != CutscenePoseMode::BodyOnly);
        }

        bool pose_player_is_face_only_locked()
        {
            return g_cs.active && (g_cs.mode == CutscenePoseMode::FaceOnly);
        }

    } // namespace ue3::face_detail

    int face_body_pose_count()
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        const char *ckey = kCharTable[static_cast<int>(g_rig_snap.char_id)].key;
        int cnt = 0;
        for (const auto &def : g_body_poses)
        {
            if (_stricmp(def.char_key.c_str(), ckey) == 0 || _stricmp(def.char_key.c_str(), "All") == 0)
                cnt++;
        }
        return cnt;
    }

    bool face_body_pose_name(int index, char *out, size_t out_sz)
    {
        using namespace ue3::face_detail;
        if (!out || out_sz == 0)
            return false;
        out[0] = '\0';
        if (index < 0)
            return false;
        std::lock_guard<std::mutex> lk(g_mu);
        const char *ckey = kCharTable[static_cast<int>(g_rig_snap.char_id)].key;
        int match_i = 0;
        for (const auto &def : g_body_poses)
        {
            if (_stricmp(def.char_key.c_str(), ckey) != 0 && _stricmp(def.char_key.c_str(), "All") != 0)
                continue;
            if (match_i == index)
            {
                snprintf(out, out_sz, "%s", def.name.c_str());
                return true;
            }
            match_i++;
        }
        return false;
    }

    int face_reload_body_poses()
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        load_body_poses_ini_locked();
        g_params_gen.fetch_add(1, std::memory_order_release);
        log_printf("[ue3/face] Reloaded %zu full-body pose(s) from dod3_poses.ini", g_body_poses.size());
        return static_cast<int>(g_body_poses.size());
    }

    void face_cutscene_rescan()
    {
        using namespace ue3::face_detail;
        const std::wstring root = get_game_root();
        std::string ckey;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            ckey = kCharTable[static_cast<int>(g_rig_snap.char_id)].key;
        }

        std::vector<cutscene::AnimSetRef> found;
        if (!root.empty() && !ckey.empty() && _stricmp(ckey.c_str(), "Unknown") != 0)
        {
            cutscene::scan_character_animsets(root.c_str(), ckey.c_str(), found);
        }

        std::lock_guard<std::mutex> lk(g_mu);
        g_cs.clear_loaded();
        g_cs_seq_gen++;
        g_cs.scanned = true;
        g_cs.scanned_char_key = ckey;
        g_cs.animsets = std::move(found);
        char buf[128];
        snprintf(buf, sizeof(buf), "Found %zu cutscene AnimSet(s) for %s", g_cs.animsets.size(), ckey.c_str());
        g_cs.status_msg = buf;
        g_params_gen.fetch_add(1, std::memory_order_release);
        log_printf("[ue3/face] %s", buf);
    }

    void face_cutscene_ensure_scanned()
    {
        using namespace ue3::face_detail;
        bool need = false;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            const char *ckey = kCharTable[static_cast<int>(g_rig_snap.char_id)].key;
            if (!g_cs.scanned || _stricmp(g_cs.scanned_char_key.c_str(), ckey) != 0)
            {
                need = true;
            }
        }
        if (need)
            face_cutscene_rescan();
    }

    CutscenePlayerStatus face_cutscene_get_status()
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        CutscenePlayerStatus s{};
        s.scanned = g_cs.scanned;
        s.active = g_cs.active;
        s.playing = g_cs.playing;
        s.loop = g_cs.loop;
        s.mode = g_cs.mode;
        s.animset_count = static_cast<int>(g_cs.animsets.size());
        s.selected_animset = g_cs.selected_animset;
        s.seq_count = static_cast<int>(g_cs.cur_animset.sequences.size());
        s.selected_seq = g_cs.selected_seq;
        s.num_frames = g_cs.loaded_seq.num_frames;
        s.frame = g_cs.frame;
        s.length = g_cs.loaded_seq.length;
        s.speed = g_cs.speed;
        snprintf(s.char_key, sizeof(s.char_key), "%s", g_cs.scanned_char_key.c_str());
        if (g_cs.selected_animset >= 0 &&
            static_cast<size_t>(g_cs.selected_animset) < g_cs.animsets.size())
        {
            const auto &a = g_cs.animsets[static_cast<size_t>(g_cs.selected_animset)];
            snprintf(s.animset_label, sizeof(s.animset_label), "%s  (%s)", a.map_name.c_str(), a.animset_name.c_str());
        }
        snprintf(s.seq_name, sizeof(s.seq_name), "%s", g_cs.loaded_seq.seq_name.c_str());
        snprintf(s.status_msg, sizeof(s.status_msg), "%s", g_cs.status_msg.c_str());
        return s;
    }

    bool face_cutscene_animset_label(int index, char *out, size_t out_sz)
    {
        using namespace ue3::face_detail;
        if (!out || out_sz == 0)
            return false;
        out[0] = '\0';
        std::lock_guard<std::mutex> lk(g_mu);
        if (index < 0 || static_cast<size_t>(index) >= g_cs.animsets.size())
            return false;
        const auto &a = g_cs.animsets[static_cast<size_t>(index)];
        snprintf(out, out_sz, "%s  (%s)", a.map_name.c_str(), a.animset_name.c_str());
        return true;
    }

    bool face_cutscene_seq_label(int index, char *out, size_t out_sz)
    {
        using namespace ue3::face_detail;
        if (!out || out_sz == 0)
            return false;
        out[0] = '\0';
        std::lock_guard<std::mutex> lk(g_mu);
        if (index < 0 || static_cast<size_t>(index) >= g_cs.cur_animset.sequences.size())
            return false;
        const auto &seq = g_cs.cur_animset.sequences[static_cast<size_t>(index)];
        snprintf(out, out_sz, "%s  (%df, %.1fs)%s", seq.name.c_str(), seq.num_frames, (double)seq.length,
                 seq.has_facial_anim ? " [Face]" : "");
        return true;
    }

    bool face_cutscene_select_animset(int index)
    {
        using namespace ue3::face_detail;
        cutscene::AnimSetRef ref{};
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (index < 0 || static_cast<size_t>(index) >= g_cs.animsets.size())
                return false;
            ref = g_cs.animsets[static_cast<size_t>(index)];
        }

        cutscene::AnimSetData data{};
        std::string err;
        if (!cutscene::load_animset_data(ref, data, &err))
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_cs.status_msg = "Load AnimSet failed: " + err;
            return false;
        }

        // Automatically load the first sequence with facial animation (or 0 if none)
        int pick_idx = 0;
        for (size_t i = 0; i < data.sequences.size(); i++)
        {
            if (data.sequences[i].has_facial_anim)
            {
                pick_idx = static_cast<int>(i);
                break;
            }
        }
        cutscene::LoadedSeq first_seq{};
        bool has_first = false;
        if (!data.sequences.empty())
        {
            has_first = cutscene::load_anim_sequence(data, pick_idx, first_seq, &err);
        }

        std::lock_guard<std::mutex> lk(g_mu);
        g_cs.selected_animset = index;
        g_cs.cur_animset = std::move(data);
        g_cs_seq_gen++;
        if (has_first)
        {
            g_cs.selected_seq = pick_idx;
            g_cs.loaded_seq = std::move(first_seq);
            g_cs.frame = 0.0f;
            g_cs.active = true;
            g_cs.playing = false;
            g_cs.status_msg = "Loaded " + g_cs.loaded_seq.seq_name + " (" +
                              std::to_string(g_cs.loaded_seq.animated_facial_bones) + " facial tracks)";
            log_printf("[ue3/face] Cutscene seq '%s': frames=%d anim_facial=%d demo_mcenter=%.2f rig_mcenter=%.2f rot96=%d",
                       g_cs.loaded_seq.seq_name.c_str(), g_cs.loaded_seq.num_frames,
                       g_cs.loaded_seq.animated_facial_bones, (double)g_cs.loaded_seq.demo_mcenter_len,
                       (double)g_rig_snap.mcenter_len, g_cs.loaded_seq.rot_is_float96 ? 1 : 0);
        }
        else
        {
            g_cs.selected_seq = -1;
            g_cs.loaded_seq = cutscene::LoadedSeq{};
            g_cs.active = false;
            g_cs.playing = false;
            g_cs.status_msg = "Loaded AnimSet (" + std::to_string(g_cs.cur_animset.sequences.size()) + " cuts)";
        }
        g_params_gen.fetch_add(1, std::memory_order_release);
        return true;
    }

    bool face_cutscene_select_seq(int index)
    {
        using namespace ue3::face_detail;
        cutscene::AnimSetData copy_as{};
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (index < 0 || static_cast<size_t>(index) >= g_cs.cur_animset.sequences.size())
                return false;
            copy_as = g_cs.cur_animset;
        }

        cutscene::LoadedSeq seq{};
        std::string err;
        if (!cutscene::load_anim_sequence(copy_as, index, seq, &err))
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_cs.status_msg = "Load sequence failed: " + err;
            return false;
        }

        std::lock_guard<std::mutex> lk(g_mu);
        g_cs.selected_seq = index;
        g_cs.loaded_seq = std::move(seq);
        g_cs_seq_gen++;
        g_cs.frame = 0.0f;
        g_cs.active = true;
        g_cs.status_msg = "Loaded " + g_cs.loaded_seq.seq_name + " (" +
                          std::to_string(g_cs.loaded_seq.animated_facial_bones) + " facial tracks)";
        log_printf("[ue3/face] Cutscene seq '%s': frames=%d anim_facial=%d demo_mcenter=%.2f rig_mcenter=%.2f rot96=%d",
                   g_cs.loaded_seq.seq_name.c_str(), g_cs.loaded_seq.num_frames,
                   g_cs.loaded_seq.animated_facial_bones, (double)g_cs.loaded_seq.demo_mcenter_len,
                   (double)g_rig_snap.mcenter_len, g_cs.loaded_seq.rot_is_float96 ? 1 : 0);
        g_params_gen.fetch_add(1, std::memory_order_release);
        return true;
    }

    void face_cutscene_set_active(bool active)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cs.loaded_seq.track_bones.empty())
            active = false;
        g_cs.active = active;
        if (!active)
            g_cs.playing = false;
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    void face_cutscene_set_playing(bool playing)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cs.loaded_seq.track_bones.empty())
            return;
        if (playing)
        {
            g_cs.active = true;
            const float max_f = static_cast<float>(g_cs.loaded_seq.num_frames > 1 ? g_cs.loaded_seq.num_frames - 1 : 0);
            if (g_cs.frame >= max_f - 0.01f)
                g_cs.frame = 0.0f;
        }
        g_cs.playing = playing;
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    void face_cutscene_set_loop(bool loop)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        g_cs.loop = loop;
    }

    void face_cutscene_set_speed(float speed)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        g_cs.speed = clampf(speed, 0.05f, 3.0f);
    }

    void face_cutscene_set_frame(float frame)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cs.loaded_seq.track_bones.empty())
            return;
        const float max_f = static_cast<float>(g_cs.loaded_seq.num_frames > 1 ? g_cs.loaded_seq.num_frames - 1 : 0);
        g_cs.frame = clampf(frame, 0.0f, max_f);
        g_cs.active = true;
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    void face_cutscene_step_frame(float delta)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cs.loaded_seq.track_bones.empty())
            return;
        const float max_f = static_cast<float>(g_cs.loaded_seq.num_frames > 1 ? g_cs.loaded_seq.num_frames - 1 : 0);
        g_cs.playing = false;
        g_cs.active = true;
        g_cs.frame = clampf(g_cs.frame + delta, 0.0f, max_f);
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    void face_cutscene_set_mode(CutscenePoseMode mode)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        g_cs.mode = mode;
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    void face_cutscene_stop()
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        g_cs.active = false;
        g_cs.playing = false;
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    bool face_cutscene_capture_body_pose(const char *pose_name, char *out_msg, size_t out_msg_sz)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cs.loaded_seq.track_bones.empty())
        {
            if (out_msg && out_msg_sz)
                snprintf(out_msg, out_msg_sz, "No cutscene animation loaded");
            return false;
        }

        const char *ckey = kCharTable[static_cast<int>(g_rig_snap.char_id)].key;
        char auto_name[96];
        if (!pose_name || !pose_name[0])
        {
            snprintf(auto_name, sizeof(auto_name), "%s_F%d", g_cs.loaded_seq.seq_name.c_str(),
                     static_cast<int>(roundf(g_cs.frame)));
            pose_name = auto_name;
        }

        const float scale_ratio =
            (g_rig_snap.mcenter_len > 1.0f && g_cs.loaded_seq.demo_mcenter_len > 1.0f)
                ? (g_cs.loaded_seq.demo_mcenter_len / g_rig_snap.mcenter_len)
                : 1.0f;

        std::vector<cutscene::SampledBone> sampled;
        cutscene::sample_sequence_frame(g_cs.loaded_seq, g_cs.frame, scale_ratio,
                                        static_cast<cutscene::SampleMode>(g_cs.mode), sampled);

        BodyPoseDef def{};
        def.char_key = ckey;
        def.name = pose_name;
        for (const auto &sb : sampled)
        {
            if (!sb.bone_name)
                continue;
            // Keep only bones present on the current playable rig
            bool on_rig = false;
            for (const auto &bname : g_rig_snap.bone_names)
            {
                if (_stricmp(bname.c_str(), sb.bone_name) == 0)
                {
                    on_rig = true;
                    break;
                }
            }
            if (!on_rig)
                continue;

            BodyPoseBone b{};
            b.bone_name = sb.bone_name;
            memcpy(b.rot, sb.rot_ue, sizeof(b.rot));
            if (sb.has_dp)
            {
                b.has_dp = true;
                memcpy(b.dp_ue, sb.dp_ue, sizeof(b.dp_ue));
            }
            def.bones.push_back(std::move(b));
        }

        bool replaced = false;
        for (auto &existing : g_body_poses)
        {
            if (_stricmp(existing.char_key.c_str(), def.char_key.c_str()) == 0 &&
                _stricmp(existing.name.c_str(), def.name.c_str()) == 0)
            {
                existing = std::move(def);
                replaced = true;
                break;
            }
        }
        if (!replaced)
        {
            g_body_poses.push_back(std::move(def));
        }
        g_body_poses_gen++;

        const bool ok = save_body_poses_ini_locked();
        if (out_msg && out_msg_sz)
        {
            if (ok)
                snprintf(out_msg, out_msg_sz, "Saved [%s:%s] to dod3_poses.ini", ckey, pose_name);
            else
                snprintf(out_msg, out_msg_sz, "Failed writing dod3_poses.ini");
        }
        return ok;
    }

    bool face_cutscene_capture_face_override(const char *expr_pose_name, char *out_msg, size_t out_msg_sz)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cs.loaded_seq.track_bones.empty() || !expr_pose_name || !expr_pose_name[0])
        {
            if (out_msg && out_msg_sz)
                snprintf(out_msg, out_msg_sz, "No cutscene animation loaded");
            return false;
        }

        const char *ckey = kCharTable[static_cast<int>(g_rig_snap.char_id)].key;
        const float scale_ratio =
            (g_rig_snap.mcenter_len > 1.0f && g_cs.loaded_seq.demo_mcenter_len > 1.0f)
                ? (g_cs.loaded_seq.demo_mcenter_len / g_rig_snap.mcenter_len)
                : 1.0f;

        std::vector<cutscene::SampledBone> sampled;
        cutscene::sample_sequence_frame(g_cs.loaded_seq, g_cs.frame, scale_ratio,
                                        cutscene::SampleMode::FaceOnly, sampled);

        facefx::PoseData pd{};
        pd.name = expr_pose_name;
        for (const auto &sb : sampled)
        {
            if (!sb.bone_name)
                continue;
            const int bid = facefx::find_facial_bone_id(sb.bone_name);
            if (bid < 0 || bid >= facefx::FB_Count)
                continue;
            if (!g_rig_snap.two_eyes && facefx::is_right_eye_socket_bone(bid))
                continue;
            if (g_rig_snap.bone_idx[bid] < 0)
                continue;

            // Convert UE3 rot (x, y, z, w) -> FaceFX quat (w, x, -y, z)
            float pose_fx[4] = {sb.rot_ue[3], sb.rot_ue[0], -sb.rot_ue[1], sb.rot_ue[2]};
            qnormalize_wxyz(pose_fx);

            // dq_parent_fx = conj(ref_rot_fx) * pose_fx
            const float *ref_fx = g_rig_snap.ref_rot_fx[bid];
            const float ref_conj[4] = {ref_fx[0], -ref_fx[1], -ref_fx[2], -ref_fx[3]};
            float dq[4] = {};
            qmul_wxyz(ref_conj, pose_fx, dq);
            qnormalize_wxyz(dq);
            if (dq[0] < 0.0f)
            {
                dq[0] = -dq[0];
                dq[1] = -dq[1];
                dq[2] = -dq[2];
                dq[3] = -dq[3];
            }

            // Convert UE3 dp (dx, dy, dz) -> FaceFX dp (dx, -dy, dz)
            facefx::BonePoseDelta d{};
            d.bone_id = static_cast<uint8_t>(bid);
            if (sb.has_dp)
            {
                d.dp_fx[0] = sb.dp_ue[0];
                d.dp_fx[1] = -sb.dp_ue[1];
                d.dp_fx[2] = sb.dp_ue[2];
            }
            memcpy(d.dq_parent_fx, dq, sizeof(dq));

            const float dp2 = d.dp_fx[0] * d.dp_fx[0] + d.dp_fx[1] * d.dp_fx[1] + d.dp_fx[2] * d.dp_fx[2];
            const float sin2 = dq[1] * dq[1] + dq[2] * dq[2] + dq[3] * dq[3];
            if (dp2 > 1e-8f || sin2 > 1e-8f)
            {
                pd.deltas.push_back(d);
            }
        }

        std::string err;
        const bool ok = face_editor_save_captured_override_locked(ckey, expr_pose_name, std::move(pd), &err);
        if (out_msg && out_msg_sz)
        {
            if (ok)
                snprintf(out_msg, out_msg_sz, "Captured [%s:%s] to dod3_face_overrides.ini", ckey, expr_pose_name);
            else
                snprintf(out_msg, out_msg_sz, "Save failed: %s", err.c_str());
        }
        return ok;
    }

} // namespace dod3
