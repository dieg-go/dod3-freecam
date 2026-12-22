#include "ue3/face_internal.h"
#include "log.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace dod3
{

    namespace ue3::face_detail
    {

        namespace
        {

            constexpr const char *kEditablePoses[] = {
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

            struct EditorState
            {
                bool open = false;
                bool solo_preview = true;
                bool is_modified = false;
                std::string char_key;
                std::string pose_name;
                FaceBoneEdit bones[facefx::FB_Count] = {};
                FaceBoneEdit stock_bones[facefx::FB_Count] = {};
            };
            static_assert(kFaceBoneCount == facefx::FB_Count, "kFaceBoneCount must match facefx::FB_Count");

            std::wstring g_overrides_path;
            std::atomic<bool> g_editor_enabled{false};
            facefx::OverrideMap g_overrides; // guarded by g_mu
            EditorState g_editor;            // guarded by g_mu

            bool is_bone_nonzero(const FaceBoneEdit &b)
            {
                return fabsf(b.pos[0]) > 1e-5f || fabsf(b.pos[1]) > 1e-5f || fabsf(b.pos[2]) > 1e-5f ||
                       fabsf(b.rot_deg[0]) > 1e-3f || fabsf(b.rot_deg[1]) > 1e-3f || fabsf(b.rot_deg[2]) > 1e-3f;
            }

            void pose_data_to_edits(const facefx::PoseData *pd, FaceBoneEdit out_bones[facefx::FB_Count])
            {
                for (int i = 0; i < facefx::FB_Count; i++)
                    out_bones[i] = FaceBoneEdit{};
                if (!pd)
                    return;
                for (const auto &d : pd->deltas)
                {
                    if (d.bone_id >= facefx::FB_Count)
                        continue;
                    auto &b = out_bones[d.bone_id];
                    memcpy(b.pos, d.dp_fx, sizeof(b.pos));
                    facefx::quat_wxyz_to_euler_deg(d.dq_parent_fx, b.rot_deg);
                    b.has_delta = is_bone_nonzero(b);
                }
            }

            facefx::PoseData edits_to_pose_data(const char *name, const FaceBoneEdit bones[facefx::FB_Count])
            {
                facefx::PoseData pd{};
                pd.name = name ? name : "";
                for (int i = 0; i < facefx::FB_Count; i++)
                {
                    if (!is_bone_nonzero(bones[i]))
                        continue;
                    facefx::BonePoseDelta d{};
                    d.bone_id = static_cast<uint8_t>(i);
                    memcpy(d.dp_fx, bones[i].pos, sizeof(d.dp_fx));
                    facefx::euler_deg_to_quat_wxyz(bones[i].rot_deg, d.dq_parent_fx);
                    pd.deltas.push_back(d);
                }
                return pd;
            }

            // Allocation-free lookup into g_overrides (avoids std::string heap alloc for >15-char pose names)
            const facefx::PoseData *find_override_locked(const char *ckey, const char *name)
            {
                if (g_overrides.empty() || !ckey || !name)
                    return nullptr;
                for (const auto &kv : g_overrides)
                {
                    if (kv.first.first == ckey && kv.first.second == name)
                        return &kv.second;
                }
                return nullptr;
            }

            // Caller must hold g_mu
            void load_editor_pose_locked(const char *pose_name)
            {
                const char *ckey = kCharTable[static_cast<int>(g_rig_snap.char_id)].key;
                g_editor.char_key = ckey;
                g_editor.pose_name = pose_name ? pose_name : "";
                g_editor.is_modified = false;

                const facefx::PoseData *stock = find_stock_pose_locked(g_editor.pose_name.c_str(), is_native_preferred_pose(pose_name));
                pose_data_to_edits(stock, g_editor.stock_bones);

                if (const facefx::PoseData *ov = find_override_locked(g_editor.char_key.c_str(), g_editor.pose_name.c_str()))
                {
                    pose_data_to_edits(ov, g_editor.bones);
                }
                else
                {
                    memcpy(g_editor.bones, g_editor.stock_bones, sizeof(g_editor.bones));
                }
            }

        } // namespace

        bool is_native_preferred_pose(const char *name)
        {
            return name && (_stricmp(name, "Blink_Left") == 0 || _stricmp(name, "Blink_Right") == 0);
        }

        void face_editor_init_locked(const std::wstring &base_dir, bool editor_enabled)
        {
            g_editor_enabled.store(editor_enabled, std::memory_order_release);
            g_overrides_path = base_dir + L"\\dod3_face_overrides.ini";
            std::string err;
            if (facefx::load_overrides_ini(g_overrides_path.c_str(), g_overrides, &err))
            {
                log_printf("[ue3/face] Loaded %zu pose override(s) from dod3_face_overrides.ini (editor=%d)",
                           g_overrides.size(), editor_enabled ? 1 : 0);
            }
            else if (editor_enabled)
            {
                log_printf("[ue3/face] Face Expression Editor enabled (no dod3_face_overrides.ini yet)");
            }
        }

        void face_editor_on_rig_changed_locked()
        {
            if (g_editor.open && !g_editor.pose_name.empty())
            {
                const std::string cur_pose = g_editor.pose_name;
                load_editor_pose_locked(cur_pose.c_str());
                g_params_gen.fetch_add(1, std::memory_order_release);
            }
        }

        const char *face_editor_is_solo_active_locked()
        {
            if (g_editor.open && g_editor.solo_preview && !g_editor.pose_name.empty())
            {
                return g_editor.pose_name.c_str();
            }
            return nullptr;
        }

        // Resolve pose with priority: 1) live editor draft, 2) saved per-character override, 3) stock FaceFX.
        // Zero heap allocations; invokes `fn` for each bone delta. Caller must hold g_mu.
        bool visit_pose_deltas_locked(const char *name, bool native_first, PoseDeltaVisitor fn, void *user)
        {
            if (!name || !name[0] || !fn)
                return false;
            const char *ckey = kCharTable[static_cast<int>(g_rig_snap.char_id)].key;

            if (g_editor.open && g_editor.char_key == ckey && _stricmp(g_editor.pose_name.c_str(), name) == 0)
            {
                for (int i = 0; i < facefx::FB_Count; i++)
                {
                    if (!is_bone_nonzero(g_editor.bones[i]))
                        continue;
                    facefx::BonePoseDelta d{};
                    d.bone_id = static_cast<uint8_t>(i);
                    memcpy(d.dp_fx, g_editor.bones[i].pos, sizeof(d.dp_fx));
                    facefx::euler_deg_to_quat_wxyz(g_editor.bones[i].rot_deg, d.dq_parent_fx);
                    fn(d, user);
                }
                return true;
            }

            if (const facefx::PoseData *ov = find_override_locked(ckey, name))
            {
                for (const auto &d : ov->deltas)
                    fn(d, user);
                return true;
            }

            if (const facefx::PoseData *stock = find_stock_pose_locked(name, native_first))
            {
                for (const auto &d : stock->deltas)
                    fn(d, user);
                return true;
            }
            return false;
        }

        bool face_editor_save_captured_override_locked(const char *char_key, const char *expr_pose_name,
                                                       facefx::PoseData &&pd, std::string *out_err)
        {
            g_overrides[{char_key, expr_pose_name}] = std::move(pd);
            const bool ok = facefx::save_overrides_ini(g_overrides_path.c_str(), g_overrides, out_err);
            g_params_gen.fetch_add(1, std::memory_order_release);
            return ok;
        }

    } // namespace ue3::face_detail

    bool face_is_editor_enabled()
    {
        return ue3::face_detail::g_editor_enabled.load(std::memory_order_acquire);
    }

    int face_editor_pose_count() { return ue3::face_detail::kEditablePoseCount; }

    const char *face_editor_pose_name(int index)
    {
        using namespace ue3::face_detail;
        if (index < 0 || index >= kEditablePoseCount)
            return "";
        return kEditablePoses[index];
    }

    void face_editor_open_pose(const char *pose_name, bool solo_preview)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        g_editor.open = true;
        g_editor.solo_preview = solo_preview;
        load_editor_pose_locked(pose_name && pose_name[0] ? pose_name : kEditablePoses[0]);
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    void face_editor_close()
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_editor.open)
            return;
        g_editor.open = false;
        g_editor.is_modified = false;
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    void face_editor_set_solo(bool solo_preview)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_editor.solo_preview == solo_preview)
            return;
        g_editor.solo_preview = solo_preview;
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    bool face_editor_get_snapshot(FaceEditorSnapshot &out)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        out = FaceEditorSnapshot{};
        if (!g_editor.open || !g_rig_snap.ready)
            return false;

        const auto &cdesc = kCharTable[static_cast<int>(g_rig_snap.char_id)];
        out.active = true;
        out.solo_preview = g_editor.solo_preview;
        out.is_modified = g_editor.is_modified;
        out.two_eyes = g_rig_snap.two_eyes;
        out.has_saved_override = g_overrides.count({g_editor.char_key, g_editor.pose_name}) > 0;
        snprintf(out.char_key, sizeof(out.char_key), "%s", g_editor.char_key.c_str());
        snprintf(out.char_name, sizeof(out.char_name), "%s", cdesc.display_name);
        snprintf(out.pose_name, sizeof(out.pose_name), "%s", g_editor.pose_name.c_str());
        memcpy(out.bones, g_editor.bones, sizeof(out.bones));
        memcpy(out.stock_bones, g_editor.stock_bones, sizeof(out.stock_bones));
        return true;
    }

    void face_editor_set_bone(int bone_id, const float pos[3], const float rot_deg[3], bool mirror_lr)
    {
        using namespace ue3::face_detail;
        if (bone_id < 0 || bone_id >= facefx::FB_Count || !pos || !rot_deg)
            return;
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_editor.open)
            return;

        auto &b = g_editor.bones[bone_id];
        memcpy(b.pos, pos, sizeof(b.pos));
        memcpy(b.rot_deg, rot_deg, sizeof(b.rot_deg));
        b.has_delta = is_bone_nonzero(b);

        if (mirror_lr)
        {
            const int mir = facefx::facial_bone_mirror(bone_id);
            if (mir >= 0 && (g_rig_snap.two_eyes || !facefx::is_right_eye_socket_bone(mir)))
            {
                auto &mb = g_editor.bones[mir];
                mb.pos[0] = -pos[0];
                mb.pos[1] = pos[1];
                mb.pos[2] = pos[2];
                mb.rot_deg[0] = rot_deg[0];
                mb.rot_deg[1] = -rot_deg[1];
                mb.rot_deg[2] = -rot_deg[2];
                mb.has_delta = is_bone_nonzero(mb);
            }
        }

        g_editor.is_modified = true;
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    void face_editor_reset_bone(int bone_id, bool to_stock, bool mirror_lr)
    {
        using namespace ue3::face_detail;
        if (bone_id < 0 || bone_id >= facefx::FB_Count)
            return;
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_editor.open)
            return;

        auto apply_one = [&](int id)
        {
            if (to_stock)
            {
                g_editor.bones[id] = g_editor.stock_bones[id];
            }
            else
            {
                g_editor.bones[id] = FaceBoneEdit{};
            }
        };
        apply_one(bone_id);
        if (mirror_lr)
        {
            const int mir = facefx::facial_bone_mirror(bone_id);
            if (mir >= 0 && (g_rig_snap.two_eyes || !facefx::is_right_eye_socket_bone(mir)))
            {
                apply_one(mir);
            }
        }

        g_editor.is_modified = true;
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    void face_editor_apply_region(int region_or_all, float pos_scale, float rot_scale, const float nudge[3])
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_editor.open)
            return;

        const float nx = nudge ? nudge[0] : 0.0f;
        const float ny = nudge ? nudge[1] : 0.0f;
        const float nz = nudge ? nudge[2] : 0.0f;

        for (int i = 0; i < facefx::FB_Count; i++)
        {
            if (!g_rig_snap.two_eyes && facefx::is_right_eye_socket_bone(i))
                continue;
            if (region_or_all >= 0 && facefx::facial_bone_region(i) != region_or_all)
                continue;

            auto &b = g_editor.bones[i];
            if (!b.has_delta && fabsf(nx) < 1e-5f && fabsf(ny) < 1e-5f && fabsf(nz) < 1e-5f)
                continue;

            // Symmetric X nudge: positive nx pushes outer sides outward (L:+nx, R:-nx)
            float sx = nx;
            const char *bn = facefx::facial_bone_name(i);
            if (bn[0] == 'R' && bn[1] == '_')
                sx = -nx;
            else if (bn[0] != 'L' || bn[1] != '_')
                sx = 0.0f;

            b.pos[0] = b.pos[0] * pos_scale + sx;
            b.pos[1] = b.pos[1] * pos_scale + ny;
            b.pos[2] = b.pos[2] * pos_scale + nz;
            b.rot_deg[0] *= rot_scale;
            b.rot_deg[1] *= rot_scale;
            b.rot_deg[2] *= rot_scale;
            b.has_delta = is_bone_nonzero(b);
        }

        g_editor.is_modified = true;
        g_params_gen.fetch_add(1, std::memory_order_release);
    }

    bool face_editor_save_overrides(char *out_msg, size_t out_msg_sz)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_editor.open || g_editor.char_key.empty() || g_editor.pose_name.empty())
        {
            if (out_msg && out_msg_sz)
                snprintf(out_msg, out_msg_sz, "No active pose to save");
            return false;
        }

        g_overrides[{g_editor.char_key, g_editor.pose_name}] =
            edits_to_pose_data(g_editor.pose_name.c_str(), g_editor.bones);

        std::string err;
        if (!facefx::save_overrides_ini(g_overrides_path.c_str(), g_overrides, &err))
        {
            if (out_msg && out_msg_sz)
                snprintf(out_msg, out_msg_sz, "Save failed: %s", err.c_str());
            return false;
        }

        g_editor.is_modified = false;
        g_params_gen.fetch_add(1, std::memory_order_release);
        log_printf("[ue3/face] Saved override [%s:%s] (%zu total overrides)", g_editor.char_key.c_str(),
                   g_editor.pose_name.c_str(), g_overrides.size());
        if (out_msg && out_msg_sz)
        {
            snprintf(out_msg, out_msg_sz, "Saved [%s:%s] (%zu total)", g_editor.char_key.c_str(),
                     g_editor.pose_name.c_str(), g_overrides.size());
        }
        return true;
    }

    bool face_editor_reload_overrides(char *out_msg, size_t out_msg_sz)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        std::string err;
        const bool ok = facefx::load_overrides_ini(g_overrides_path.c_str(), g_overrides, &err);
        if (g_editor.open && !g_editor.pose_name.empty())
        {
            const std::string cur = g_editor.pose_name;
            load_editor_pose_locked(cur.c_str());
        }
        g_params_gen.fetch_add(1, std::memory_order_release);
        if (out_msg && out_msg_sz)
        {
            if (ok)
                snprintf(out_msg, out_msg_sz, "Reloaded %zu override(s)", g_overrides.size());
            else
                snprintf(out_msg, out_msg_sz, "Reload: %s", err.c_str());
        }
        return ok;
    }

    bool face_editor_revert_pose(char *out_msg, size_t out_msg_sz)
    {
        using namespace ue3::face_detail;
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_editor.open || g_editor.char_key.empty() || g_editor.pose_name.empty())
            return false;

        const bool had = g_overrides.erase({g_editor.char_key, g_editor.pose_name}) > 0;
        memcpy(g_editor.bones, g_editor.stock_bones, sizeof(g_editor.bones));
        g_editor.is_modified = false;
        g_params_gen.fetch_add(1, std::memory_order_release);

        if (had)
        {
            std::string err;
            facefx::save_overrides_ini(g_overrides_path.c_str(), g_overrides, &err);
        }
        if (out_msg && out_msg_sz)
        {
            snprintf(out_msg, out_msg_sz, "Reverted [%s:%s] to stock", g_editor.char_key.c_str(),
                     g_editor.pose_name.c_str());
        }
        return true;
    }

} // namespace dod3
