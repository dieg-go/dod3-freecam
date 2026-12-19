#include "ue3/cutscene_anim.h"
#include "ue3/facefx_loader.h"
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <array>
#include <unordered_map>

namespace dod3::cutscene {

namespace {

bool iequals(const char* a, const char* b)
{
    if (!a || !b) return false;
    return _stricmp(a, b) == 0;
}

bool icontains(const char* hay, const char* needle)
{
    if (!hay || !needle || !needle[0]) return false;
    const size_t nlen = strlen(needle);
    for (const char* p = hay; *p; p++) {
        if (_strnicmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

std::string to_lower_ascii(const std::string& s)
{
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

void set_err(std::string* out_err, const char* msg)
{
    if (out_err) *out_err = msg ? msg : "";
}

// ============================================================================
// Minimal selective-decompression UE3 v860 UPK/UMAP reader (reuses facefx::inflate_zlib)
// ============================================================================

struct LeBuf {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;

    bool read_u32(uint32_t& v)
    {
        if (pos + 4 > size) return false;
        memcpy(&v, data + pos, 4);
        pos += 4;
        return true;
    }
    bool read_i32(int32_t& v)
    {
        if (pos + 4 > size) return false;
        memcpy(&v, data + pos, 4);
        pos += 4;
        return true;
    }
    bool skip(size_t n)
    {
        if (n > size - pos) return false;
        pos += n;
        return true;
    }
};

struct ChunkDesc {
    uint32_t uncomp_off = 0;
    uint32_t uncomp_sz = 0;
    uint32_t comp_off = 0;
    uint32_t comp_sz = 0;
};

struct LoadedChunk {
    uint32_t uncomp_off = 0;
    std::vector<uint8_t> data;
};

struct UpkExport {
    int32_t cls_idx = 0;
    int32_t outer = 0;
    std::string name;
    uint32_t ser_sz = 0;
    uint32_t ser_off = 0;
};

struct UpkReader {
    FILE* fp = nullptr;
    bool compressed = false;
    std::vector<ChunkDesc> chunks;
    std::vector<LoadedChunk> loaded;
    std::vector<std::string> names;
    std::vector<std::string> import_names;
    std::vector<UpkExport> exports;

    ~UpkReader() { close(); }

    void close()
    {
        if (fp) {
            fclose(fp);
            fp = nullptr;
        }
    }

    std::string format_fname(uint32_t idx, uint32_t num) const
    {
        if (idx >= names.size()) return "";
        if (num > 0) return names[idx] + "_" + std::to_string(num - 1);
        return names[idx];
    }

    const char* resolve_obj(int32_t ref) const
    {
        if (ref < 0) {
            const size_t idx = static_cast<size_t>(-ref - 1);
            return (idx < import_names.size()) ? import_names[idx].c_str() : "";
        }
        if (ref > 0) {
            const size_t idx = static_cast<size_t>(ref - 1);
            return (idx < exports.size()) ? exports[idx].name.c_str() : "";
        }
        return "";
    }

    bool ensure_range(uint32_t off, uint32_t len)
    {
        if (!compressed) return true;
        const uint64_t req_end = static_cast<uint64_t>(off) + len;
        for (const auto& c : chunks) {
            const uint64_t c_start = c.uncomp_off;
            const uint64_t c_end = c_start + c.uncomp_sz;
            if (c_end <= off || c_start >= req_end) continue;

            bool already = false;
            for (const auto& lc : loaded) {
                if (lc.uncomp_off == c.uncomp_off) {
                    already = true;
                    break;
                }
            }
            if (already) continue;

            if (_fseeki64(fp, static_cast<int64_t>(c.comp_off), SEEK_SET) != 0) return false;
            std::vector<uint8_t> raw(c.comp_sz);
            if (c.comp_sz < 16 || fread(raw.data(), 1, c.comp_sz, fp) != c.comp_sz) return false;

            uint32_t csig = 0, blk_sz = 0, tot_comp = 0, tot_uncomp = 0;
            memcpy(&csig, raw.data() + 0, 4);
            memcpy(&blk_sz, raw.data() + 4, 4);
            memcpy(&tot_comp, raw.data() + 8, 4);
            memcpy(&tot_uncomp, raw.data() + 12, 4);
            if (csig != 0x9E2A83C1u || blk_sz == 0 || tot_uncomp == 0) return false;

            const uint32_t nblk = (tot_uncomp + blk_sz - 1u) / blk_sz;
            size_t pos = 16;
            if (pos + static_cast<size_t>(nblk) * 8 > raw.size()) return false;
            std::vector<std::pair<uint32_t, uint32_t>> blks(nblk);
            for (uint32_t i = 0; i < nblk; i++) {
                memcpy(&blks[i].first, raw.data() + pos, 4);
                memcpy(&blks[i].second, raw.data() + pos + 4, 4);
                pos += 8;
            }

            LoadedChunk lc{};
            lc.uncomp_off = c.uncomp_off;
            lc.data.resize(tot_uncomp);
            size_t out_p = 0;
            std::vector<uint8_t> tmp;
            for (const auto& [bc, bu] : blks) {
                if (pos + bc > raw.size() || out_p + bu > lc.data.size()) return false;
                if (!facefx::inflate_zlib(raw.data() + pos, bc, tmp, bu) || tmp.size() != bu) return false;
                memcpy(lc.data.data() + out_p, tmp.data(), bu);
                out_p += bu;
                pos += bc;
            }
            loaded.push_back(std::move(lc));
        }
        return true;
    }

    bool read_at(uint32_t off, void* dst, uint32_t len)
    {
        if (len == 0) return true;
        if (!compressed) {
            if (_fseeki64(fp, static_cast<int64_t>(off), SEEK_SET) != 0) return false;
            return fread(dst, 1, len, fp) == len;
        }
        if (!ensure_range(off, len)) return false;

        auto* out = reinterpret_cast<uint8_t*>(dst);
        uint32_t cur = off;
        uint32_t rem = len;
        while (rem > 0) {
            bool found = false;
            for (const auto& lc : loaded) {
                if (cur >= lc.uncomp_off && cur < lc.uncomp_off + lc.data.size()) {
                    const uint32_t rel = cur - lc.uncomp_off;
                    const uint32_t avail = static_cast<uint32_t>(lc.data.size()) - rel;
                    const uint32_t take = (rem < avail) ? rem : avail;
                    memcpy(out, lc.data.data() + rel, take);
                    out += take;
                    cur += take;
                    rem -= take;
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }
        return true;
    }

    bool open(const wchar_t* path)
    {
        close();
        fp = _wfopen(path, L"rb");
        if (!fp) return false;

        std::vector<uint8_t> head(4096);
        const size_t nread = fread(head.data(), 1, head.size(), fp);
        if (nread < 128) return false;
        head.resize(nread);

        LeBuf hb{ head.data(), head.size(), 0 };
        uint32_t sig = 0, ver_lic = 0, hdr_sz = 0;
        int32_t fslen = 0;
        if (!hb.read_u32(sig) || sig != 0x9E2A83C1u || !hb.read_u32(ver_lic) ||
            !hb.read_u32(hdr_sz) || !hb.read_i32(fslen)) {
            return false;
        }
        const size_t folder_bytes = (fslen > 0) ? static_cast<size_t>(fslen)
                                                : (fslen < 0 ? static_cast<size_t>(-fslen) * 2 : 0);
        if (!hb.skip(folder_bytes)) return false;

        uint32_t pkg_flags = 0, name_cnt = 0, name_off = 0, exp_cnt = 0, exp_off = 0, imp_cnt = 0, imp_off = 0;
        if (!hb.read_u32(pkg_flags) || !hb.read_u32(name_cnt) || !hb.read_u32(name_off) ||
            !hb.read_u32(exp_cnt) || !hb.read_u32(exp_off) || !hb.read_u32(imp_cnt) || !hb.read_u32(imp_off)) {
            return false;
        }
        if (!hb.skip(36)) return false;
        uint32_t gen_cnt = 0;
        if (!hb.read_u32(gen_cnt) || gen_cnt > 64 || !hb.skip(static_cast<size_t>(gen_cnt) * 12)) return false;

        uint32_t eng_ver = 0, cooker_ver = 0, comp_flags = 0, chunk_cnt = 0;
        if (!hb.read_u32(eng_ver) || !hb.read_u32(cooker_ver) || !hb.read_u32(comp_flags) || !hb.read_u32(chunk_cnt)) {
            return false;
        }

        compressed = (comp_flags != 0 && chunk_cnt > 0);
        if (compressed) {
            if (chunk_cnt > 4096) return false;
            const size_t chunk_tbl_off = hb.pos;
            const size_t need = chunk_tbl_off + static_cast<size_t>(chunk_cnt) * 16;
            if (need > head.size()) {
                head.resize(need);
                if (_fseeki64(fp, 0, SEEK_SET) != 0 || fread(head.data(), 1, need, fp) != need) return false;
            }
            chunks.resize(chunk_cnt);
            for (uint32_t i = 0; i < chunk_cnt; i++) {
                const uint8_t* cp = head.data() + chunk_tbl_off + static_cast<size_t>(i) * 16;
                memcpy(&chunks[i].uncomp_off, cp + 0, 4);
                memcpy(&chunks[i].uncomp_sz, cp + 4, 4);
                memcpy(&chunks[i].comp_off, cp + 8, 4);
                memcpy(&chunks[i].comp_sz, cp + 12, 4);
            }
        }

        if (hdr_sz <= name_off || hdr_sz > 64u * 1024u * 1024u) return false;
        std::vector<uint8_t> tbl(hdr_sz - name_off);
        if (!read_at(name_off, tbl.data(), static_cast<uint32_t>(tbl.size()))) return false;

        // Name table
        names.clear();
        names.reserve(name_cnt);
        LeBuf nb{ tbl.data(), tbl.size(), 0 };
        for (uint32_t i = 0; i < name_cnt; i++) {
            int32_t slen = 0;
            if (!nb.read_i32(slen)) return false;
            std::string s;
            if (slen > 0) {
                if (static_cast<size_t>(slen) > nb.size - nb.pos) return false;
                s.assign(reinterpret_cast<const char*>(nb.data + nb.pos), static_cast<size_t>(slen));
                nb.pos += static_cast<size_t>(slen);
                while (!s.empty() && s.back() == '\0') s.pop_back();
            } else if (slen < 0) {
                const size_t wcnt = static_cast<size_t>(-slen);
                if (wcnt * 2 > nb.size - nb.pos) return false;
                s.reserve(wcnt);
                for (size_t k = 0; k < wcnt; k++) {
                    uint16_t ch = 0;
                    memcpy(&ch, nb.data + nb.pos + k * 2, 2);
                    if (ch == 0) break;
                    s.push_back((ch >= 0x20 && ch < 0x7F) ? static_cast<char>(ch) : '?');
                }
                nb.pos += wcnt * 2;
            }
            if (!nb.skip(8)) return false;
            names.push_back(std::move(s));
        }

        // Import table
        if (imp_off < name_off || imp_off >= hdr_sz) return false;
        import_names.clear();
        import_names.reserve(imp_cnt);
        LeBuf ib{ tbl.data(), tbl.size(), imp_off - name_off };
        for (uint32_t i = 0; i < imp_cnt; i++) {
            uint32_t cp_i = 0, cp_n = 0, cn_i = 0, cn_n = 0, on_i = 0, on_n = 0;
            int32_t outer = 0;
            if (!ib.read_u32(cp_i) || !ib.read_u32(cp_n) || !ib.read_u32(cn_i) || !ib.read_u32(cn_n) ||
                !ib.read_i32(outer) || !ib.read_u32(on_i) || !ib.read_u32(on_n)) {
                return false;
            }
            import_names.push_back(format_fname(on_i, on_n));
        }

        // Export table
        if (exp_off < name_off || exp_off >= hdr_sz) return false;
        exports.clear();
        exports.reserve(exp_cnt);
        LeBuf eb{ tbl.data(), tbl.size(), exp_off - name_off };
        for (uint32_t i = 0; i < exp_cnt; i++) {
            int32_t cls_idx = 0, sup_idx = 0, outer = 0, arch = 0;
            uint32_t on_i = 0, on_n = 0, fl_lo = 0, fl_hi = 0, ser_sz = 0, ser_off = 0, exp_fl = 0, gcnt = 0;
            if (!eb.read_i32(cls_idx) || !eb.read_i32(sup_idx) || !eb.read_i32(outer) ||
                !eb.read_u32(on_i) || !eb.read_u32(on_n) || !eb.read_i32(arch) ||
                !eb.read_u32(fl_lo) || !eb.read_u32(fl_hi) || !eb.read_u32(ser_sz) ||
                !eb.read_u32(ser_off) || !eb.read_u32(exp_fl) || !eb.read_u32(gcnt)) {
                return false;
            }
            if (!eb.skip(static_cast<size_t>(gcnt) * 4 + 20)) return false;
            exports.push_back({ cls_idx, outer, format_fname(on_i, on_n), ser_sz, ser_off });
        }

        return true;
    }
};

// ============================================================================
// UE3 Tagged Property Parser (for AnimSet & AnimSequence)
// ============================================================================

struct ParsedProps {
    std::string seq_name;
    int32_t num_frames = 1;
    float seq_length = 0.0f;
    std::string rot_fmt = "ACF_None";
    std::string trans_fmt = "ACF_None";
    std::string key_fmt = "AKF_ConstantKeyLerp";
    std::vector<std::string> track_bone_names;
    std::vector<int32_t> compressed_track_offsets;
    size_t end_pos = 0;
};

bool parse_ue3_props(const UpkReader& u, const uint8_t* data, size_t size, size_t start_pos, ParsedProps& out)
{
    size_t pos = start_pos;
    while (pos + 8 <= size) {
        uint32_t ni = 0, nn = 0;
        memcpy(&ni, data + pos, 4);
        memcpy(&nn, data + pos + 4, 4);
        pos += 8;
        const std::string name = u.format_fname(ni, nn);
        if (name.empty() || name == "None") {
            out.end_pos = pos;
            return true;
        }
        if (pos + 16 > size) return false;
        uint32_t ti = 0, tn = 0, psz = 0, arr_idx = 0;
        memcpy(&ti, data + pos, 4);
        memcpy(&tn, data + pos + 4, 4);
        memcpy(&psz, data + pos + 8, 4);
        memcpy(&arr_idx, data + pos + 12, 4);
        pos += 16;
        const std::string ptype = u.format_fname(ti, tn);

        if (ptype == "StructProperty" || ptype == "ByteProperty") {
            if (pos + 8 > size) return false;
            pos += 8;
        } else if (ptype == "BoolProperty") {
            if (pos + 1 > size) return false;
            pos += 1;
            continue;
        }

        if (pos + psz > size) return false;
        const uint8_t* val = data + pos;
        pos += psz;

        if (name == "SequenceName" && ptype == "NameProperty" && psz >= 8) {
            uint32_t vi = 0, vn = 0;
            memcpy(&vi, val, 4);
            memcpy(&vn, val + 4, 4);
            out.seq_name = u.format_fname(vi, vn);
        } else if (name == "NumFrames" && ptype == "IntProperty" && psz >= 4) {
            memcpy(&out.num_frames, val, 4);
        } else if (name == "SequenceLength" && ptype == "FloatProperty" && psz >= 4) {
            memcpy(&out.seq_length, val, 4);
        } else if (name == "RotationCompressionFormat" && ptype == "ByteProperty" && psz >= 8) {
            uint32_t vi = 0, vn = 0;
            memcpy(&vi, val, 4);
            memcpy(&vn, val + 4, 4);
            out.rot_fmt = u.format_fname(vi, vn);
        } else if (name == "TranslationCompressionFormat" && ptype == "ByteProperty" && psz >= 8) {
            uint32_t vi = 0, vn = 0;
            memcpy(&vi, val, 4);
            memcpy(&vn, val + 4, 4);
            out.trans_fmt = u.format_fname(vi, vn);
        } else if (name == "KeyEncodingFormat" && ptype == "ByteProperty" && psz >= 8) {
            uint32_t vi = 0, vn = 0;
            memcpy(&vi, val, 4);
            memcpy(&vn, val + 4, 4);
            out.key_fmt = u.format_fname(vi, vn);
        } else if (name == "TrackBoneNames" && ptype == "ArrayProperty" && psz >= 4) {
            uint32_t cnt = 0;
            memcpy(&cnt, val, 4);
            out.track_bone_names.clear();
            if (4 + static_cast<size_t>(cnt) * 8 <= psz) {
                out.track_bone_names.reserve(cnt);
                for (uint32_t k = 0; k < cnt; k++) {
                    uint32_t bi = 0, bn = 0;
                    memcpy(&bi, val + 4 + k * 8, 4);
                    memcpy(&bn, val + 8 + k * 8, 4);
                    out.track_bone_names.push_back(u.format_fname(bi, bn));
                }
            }
        } else if (name == "CompressedTrackOffsets" && ptype == "ArrayProperty" && psz >= 4) {
            uint32_t cnt = 0;
            memcpy(&cnt, val, 4);
            out.compressed_track_offsets.clear();
            if (4 + static_cast<size_t>(cnt) * 4 <= psz) {
                out.compressed_track_offsets.resize(cnt);
                memcpy(out.compressed_track_offsets.data(), val + 4, static_cast<size_t>(cnt) * 4);
            }
        }
    }
    return false;
}

bool matches_char_animset(const char* char_key, const char* animset_name, std::string& out_mesh_hint)
{
    if (!char_key || !animset_name) return false;
    if (iequals(char_key, "Zero")) {
        if (icontains(animset_name, "PL_00")) { out_mesh_hint = "PL_00"; return true; }
    } else if (iequals(char_key, "ZeroPrologue")) {
        if (icontains(animset_name, "PL_01") && !icontains(animset_name, "PL_01_L_ARM")) {
            out_mesh_hint = "PL_01";
            return true;
        }
    } else if (iequals(char_key, "One")) {
        if (icontains(animset_name, "SS_000")) { out_mesh_hint = "SS_000"; return true; }
    } else if (iequals(char_key, "Two")) {
        if (icontains(animset_name, "SS_002")) { out_mesh_hint = "SS_002"; return true; }
    } else if (iequals(char_key, "Three")) {
        if (icontains(animset_name, "SS_003")) { out_mesh_hint = "SS_003"; return true; }
    } else if (iequals(char_key, "Four")) {
        if (icontains(animset_name, "SS_004")) { out_mesh_hint = "SS_004"; return true; }
    } else if (iequals(char_key, "Five")) {
        if (icontains(animset_name, "SS_005") && !icontains(animset_name, "L_Body") &&
            !icontains(animset_name, "R_Body")) {
            out_mesh_hint = "SS_005";
            return true;
        }
    } else if (iequals(char_key, "BrotherOne")) {
        if (icontains(animset_name, "SS_007")) { out_mesh_hint = "SS_007"; return true; }
        if (icontains(animset_name, "SS_006")) { out_mesh_hint = "SS_006"; return true; }
    }
    return false;
}

bool extract_demo_refskeleton(UpkReader& u, const std::string& mesh_hint,
                              std::unordered_map<std::string, std::array<float, 3>>& out_pos,
                              float& out_mcenter_len)
{
    out_pos.clear();
    out_mcenter_len = 0.0f;

    uint32_t mroot_i = UINT32_MAX, mcenter_i = UINT32_MAX;
    for (uint32_t i = 0; i < u.names.size(); i++) {
        if (u.names[i] == "M_ROOT") mroot_i = i;
        else if (u.names[i] == "M_CENTER") mcenter_i = i;
    }
    if (mroot_i == UINT32_MAX || mcenter_i == UINT32_MAX) return false;

    for (const auto& e : u.exports) {
        if (!iequals(u.resolve_obj(e.cls_idx), "SkeletalMesh")) continue;
        if (!mesh_hint.empty() && !icontains(e.name.c_str(), mesh_hint.c_str())) continue;
        if (e.ser_sz < 256 || e.ser_sz > 32u * 1024u * 1024u) continue;

        // RefSkeleton is always near the start of SkeletalMesh (within first 32 KB)
        const uint32_t probe_sz = (e.ser_sz < 65536u) ? e.ser_sz : 65536u;
        std::vector<uint8_t> raw(probe_sz);
        if (!u.read_at(e.ser_off, raw.data(), probe_sz)) continue;

        for (size_t off = 4; off + 80 <= raw.size(); off += 1) {
            uint32_t ni = 0, nn = 0;
            memcpy(&ni, raw.data() + off, 4);
            memcpy(&nn, raw.data() + off + 4, 4);
            if (ni != mroot_i || nn != 0) continue;

            for (size_t stride : { 52u, 48u, 56u, 60u, 64u, 68u, 72u, 76u, 80u }) {
                if (off + stride + 8 > raw.size()) continue;
                uint32_t ni2 = 0, nn2 = 0;
                memcpy(&ni2, raw.data() + off + stride, 4);
                memcpy(&nn2, raw.data() + off + stride + 4, 4);
                if (ni2 != mcenter_i || nn2 != 0) continue;

                uint32_t cnt = 0;
                memcpy(&cnt, raw.data() + off - 4, 4);
                if (cnt < 10 || cnt > 512) continue;
                if (off + static_cast<size_t>(cnt) * stride > raw.size()) continue;

                for (uint32_t b = 0; b < cnt; b++) {
                    const size_t bo = off + static_cast<size_t>(b) * stride;
                    uint32_t bni = 0, bnn = 0;
                    memcpy(&bni, raw.data() + bo, 4);
                    memcpy(&bnn, raw.data() + bo + 4, 4);
                    float px = 0.0f, py = 0.0f, pz = 0.0f;
                    memcpy(&px, raw.data() + bo + 28, 4);
                    memcpy(&py, raw.data() + bo + 32, 4);
                    memcpy(&pz, raw.data() + bo + 36, 4);
                    const std::string bn = to_lower_ascii(u.format_fname(bni, bnn));
                    out_pos[bn] = { px, py, pz };
                    if (bn == "m_center") {
                        out_mcenter_len = sqrtf(px * px + py * py + pz * pz);
                    }
                }
                return !out_pos.empty();
            }
        }
    }
    return false;
}

void read_quat_float96now(const uint8_t* p, float q[4])
{
    memcpy(q, p, 12);
    const float w2 = 1.0f - (q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
    q[3] = (w2 > 0.0f) ? sqrtf(w2) : 0.0f;
}

void slerp_xyzw(const float q0[4], const float q1[4], float t, float out[4])
{
    float b[4] = { q1[0], q1[1], q1[2], q1[3] };
    float dot = q0[0] * b[0] + q0[1] * b[1] + q0[2] * b[2] + q0[3] * b[3];
    if (dot < 0.0f) {
        b[0] = -b[0]; b[1] = -b[1]; b[2] = -b[2]; b[3] = -b[3];
        dot = -dot;
    }
    if (dot > 0.9995f) {
        for (int i = 0; i < 4; i++) out[i] = q0[i] + t * (b[i] - q0[i]);
    } else {
        const float theta = acosf(dot > 1.0f ? 1.0f : dot);
        const float s = sinf(theta);
        const float w0 = sinf((1.0f - t) * theta) / s;
        const float w1 = sinf(t * theta) / s;
        for (int i = 0; i < 4; i++) out[i] = w0 * q0[i] + w1 * b[i];
    }
    const float n = sqrtf(out[0] * out[0] + out[1] * out[1] + out[2] * out[2] + out[3] * out[3]);
    if (n > 1e-8f) {
        for (int i = 0; i < 4; i++) out[i] /= n;
    } else {
        out[0] = out[1] = out[2] = 0.0f;
        out[3] = 1.0f;
    }
}

void resolve_key_indices(const LoadedSeq& seq, int32_t data_off, int32_t key_cnt, int32_t elem_sz,
                         float frame, int32_t& out_k0, int32_t& out_k1, float& out_alpha)
{
    if (key_cnt <= 1) {
        out_k0 = out_k1 = 0;
        out_alpha = 0.0f;
        return;
    }

    if (!seq.variable_key_lerp) {
        const float pos = (seq.num_frames > 1)
                              ? (frame * static_cast<float>(key_cnt - 1) / static_cast<float>(seq.num_frames - 1))
                              : 0.0f;
        const int32_t i0 = std::max(0, std::min(key_cnt - 1, static_cast<int32_t>(floorf(pos))));
        const int32_t i1 = std::min(key_cnt - 1, i0 + 1);
        out_k0 = i0;
        out_k1 = i1;
        out_alpha = pos - static_cast<float>(i0);
        return;
    }

    // AKF_VariableKeyLerp: time table immediately follows key data, 4-byte aligned
    size_t tbl_off = static_cast<size_t>(data_off) + static_cast<size_t>(key_cnt) * static_cast<size_t>(elem_sz);
    tbl_off = (tbl_off + 3u) & ~3u;
    const bool wide = (seq.num_frames > 255);
    const size_t entry_sz = wide ? 2u : 1u;
    if (tbl_off + static_cast<size_t>(key_cnt) * entry_sz > seq.byte_stream.size()) {
        out_k0 = out_k1 = 0;
        out_alpha = 0.0f;
        return;
    }

    auto read_time = [&](int32_t k) -> float {
        const uint8_t* tp = seq.byte_stream.data() + tbl_off + static_cast<size_t>(k) * entry_sz;
        if (wide) {
            uint16_t v = 0;
            memcpy(&v, tp, 2);
            return static_cast<float>(v);
        }
        return static_cast<float>(*tp);
    };

    if (frame <= read_time(0)) {
        out_k0 = out_k1 = 0;
        out_alpha = 0.0f;
        return;
    }
    if (frame >= read_time(key_cnt - 1)) {
        out_k0 = out_k1 = key_cnt - 1;
        out_alpha = 0.0f;
        return;
    }
    int32_t lo = 0, hi = key_cnt - 1;
    while (lo + 1 < hi) {
        const int32_t mid = (lo + hi) / 2;
        if (read_time(mid) <= frame) lo = mid;
        else hi = mid;
    }
    const float t0 = read_time(lo);
    const float t1 = read_time(hi);
    out_k0 = lo;
    out_k1 = hi;
    out_alpha = (t1 > t0) ? ((frame - t0) / (t1 - t0)) : 0.0f;
}

}  // namespace

bool scan_character_animsets(const wchar_t* game_root, const char* char_key,
                             std::vector<AnimSetRef>& out_sets)
{
    out_sets.clear();
    if (!game_root || !game_root[0] || !char_key || !char_key[0]) return false;

    std::wstring dir = std::wstring(game_root) + L"Sqex03Game\\CookedPCConsole\\";
    std::wstring pattern = dir + L"*_SP.umap";

    WIN32_FIND_DATAW ffd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &ffd);
    if (h == INVALID_HANDLE_VALUE) return false;

    do {
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring full_path = dir + ffd.cFileName;

        UpkReader u;
        if (!u.open(full_path.c_str())) continue;

        // Convert filename to UTF-8/ASCII
        char map_buf[260] = {};
        WideCharToMultiByte(CP_UTF8, 0, ffd.cFileName, -1, map_buf, sizeof(map_buf), nullptr, nullptr);

        for (size_t i = 0; i < u.exports.size(); i++) {
            const auto& e = u.exports[i];
            if (!iequals(u.resolve_obj(e.cls_idx), "AnimSet")) continue;
            std::string mesh_hint;
            if (matches_char_animset(char_key, e.name.c_str(), mesh_hint)) {
                AnimSetRef ref{};
                ref.map_name = map_buf;
                ref.map_path = full_path;
                ref.animset_name = e.name;
                ref.animset_export_idx = static_cast<int32_t>(i);
                ref.mesh_hint = mesh_hint;
                out_sets.push_back(std::move(ref));
            }
        }
    } while (FindNextFileW(h, &ffd));

    FindClose(h);
    std::sort(out_sets.begin(), out_sets.end(), [](const AnimSetRef& a, const AnimSetRef& b) {
        if (a.map_name != b.map_name) return a.map_name < b.map_name;
        return a.animset_name < b.animset_name;
    });
    return true;
}

bool load_animset_data(const AnimSetRef& ref, AnimSetData& out_data, std::string* out_err)
{
    out_data = AnimSetData{};
    out_data.ref = ref;

    UpkReader u;
    if (!u.open(ref.map_path.c_str())) {
        set_err(out_err, "Failed to open cutscene .umap");
        return false;
    }
    if (ref.animset_export_idx < 0 || static_cast<size_t>(ref.animset_export_idx) >= u.exports.size()) {
        set_err(out_err, "Invalid AnimSet export index");
        return false;
    }

    const auto& as_exp = u.exports[static_cast<size_t>(ref.animset_export_idx)];
    if (as_exp.ser_sz < 16 || as_exp.ser_sz > 4u * 1024u * 1024u) {
        set_err(out_err, "Invalid AnimSet size");
        return false;
    }

    std::vector<uint8_t> raw_as(as_exp.ser_sz);
    if (!u.read_at(as_exp.ser_off, raw_as.data(), as_exp.ser_sz)) {
        set_err(out_err, "Failed reading AnimSet");
        return false;
    }

    ParsedProps as_props{};
    if (!parse_ue3_props(u, raw_as.data(), raw_as.size(), 4, as_props) || as_props.track_bone_names.empty()) {
        set_err(out_err, "Failed parsing AnimSet TrackBoneNames");
        return false;
    }

    out_data.track_bones = std::move(as_props.track_bone_names);

    // Extract cutscene SkeletalMesh RefSkeleton positions for facial bone delta & scale ratio
    std::unordered_map<std::string, std::array<float, 3>> demo_pos;
    extract_demo_refskeleton(u, ref.mesh_hint, demo_pos, out_data.demo_mcenter_len);

    const size_t nb = out_data.track_bones.size();
    out_data.ref_demo_pos.assign(nb * 3, 0.0f);
    out_data.has_ref_demo.assign(nb, 0);
    for (size_t i = 0; i < nb; i++) {
        auto it = demo_pos.find(to_lower_ascii(out_data.track_bones[i]));
        if (it != demo_pos.end()) {
            out_data.ref_demo_pos[i * 3 + 0] = it->second[0];
            out_data.ref_demo_pos[i * 3 + 1] = it->second[1];
            out_data.ref_demo_pos[i * 3 + 2] = it->second[2];
            out_data.has_ref_demo[i] = 1;
        }
    }

    // Precompute which track indices are facial bones
    std::vector<uint8_t> is_facial(nb, 0);
    for (size_t i = 0; i < nb; i++) {
        is_facial[i] = (facefx::find_facial_bone_id(out_data.track_bones[i].c_str()) >= 0) ? 1 : 0;
    }

    // List all child AnimSequence exports (outer == animset_export_idx + 1)
    const int32_t want_outer = ref.animset_export_idx + 1;
    for (size_t i = 0; i < u.exports.size(); i++) {
        const auto& e = u.exports[i];
        if (e.outer != want_outer || !iequals(u.resolve_obj(e.cls_idx), "AnimSequence")) continue;
        // Read enough to cover properties + CompressedTrackOffsets (~3.5 KB typical)
        const uint32_t head_sz = (e.ser_sz < 8192u) ? e.ser_sz : 8192u;
        std::vector<uint8_t> head(head_sz);
        if (!u.read_at(e.ser_off, head.data(), head_sz)) continue;

        ParsedProps sp{};
        parse_ue3_props(u, head.data(), head.size(), 4, sp);

        bool has_face_anim = false;
        if (sp.compressed_track_offsets.size() >= nb * 4) {
            for (size_t bi = 0; bi < nb; bi++) {
                if (!is_facial[bi]) continue;
                const int32_t t_cnt = sp.compressed_track_offsets[bi * 4 + 1];
                const int32_t r_cnt = sp.compressed_track_offsets[bi * 4 + 3];
                if (t_cnt > 1 || r_cnt > 1) {
                    has_face_anim = true;
                    break;
                }
            }
        }

        SeqSummary sum{};
        sum.export_idx = static_cast<int32_t>(i);
        sum.name = sp.seq_name.empty() ? e.name : sp.seq_name;
        sum.num_frames = (sp.num_frames > 0) ? sp.num_frames : 1;
        sum.length = sp.seq_length;
        sum.has_facial_anim = has_face_anim;
        out_data.sequences.push_back(std::move(sum));
    }

    std::sort(out_data.sequences.begin(), out_data.sequences.end(), [](const SeqSummary& a, const SeqSummary& b) {
        return a.name < b.name;
    });
    return !out_data.sequences.empty();
}

bool load_anim_sequence(const AnimSetData& as_data, int32_t seq_index,
                        LoadedSeq& out_seq, std::string* out_err)
{
    out_seq = LoadedSeq{};
    if (seq_index < 0 || static_cast<size_t>(seq_index) >= as_data.sequences.size()) {
        set_err(out_err, "Invalid sequence index");
        return false;
    }

    const auto& sum = as_data.sequences[static_cast<size_t>(seq_index)];
    UpkReader u;
    if (!u.open(as_data.ref.map_path.c_str())) {
        set_err(out_err, "Failed to open cutscene .umap");
        return false;
    }
    if (sum.export_idx < 0 || static_cast<size_t>(sum.export_idx) >= u.exports.size()) {
        set_err(out_err, "Invalid AnimSequence export index");
        return false;
    }

    const auto& e = u.exports[static_cast<size_t>(sum.export_idx)];
    if (e.ser_sz < 32 || e.ser_sz > 32u * 1024u * 1024u) {
        set_err(out_err, "Invalid AnimSequence size");
        return false;
    }

    std::vector<uint8_t> raw(e.ser_sz);
    if (!u.read_at(e.ser_off, raw.data(), e.ser_sz)) {
        set_err(out_err, "Failed reading AnimSequence export");
        return false;
    }

    ParsedProps sp{};
    if (!parse_ue3_props(u, raw.data(), raw.size(), 4, sp)) {
        set_err(out_err, "Failed parsing AnimSequence properties");
        return false;
    }
    if (sp.compressed_track_offsets.size() < as_data.track_bones.size() * 4) {
        set_err(out_err, "Missing CompressedTrackOffsets");
        return false;
    }
    if (sp.end_pos + 8 > raw.size()) {
        set_err(out_err, "Truncated AnimSequence byte stream header");
        return false;
    }

    uint32_t n_raw = 0, n_comp = 0;
    memcpy(&n_raw, raw.data() + sp.end_pos, 4);
    memcpy(&n_comp, raw.data() + sp.end_pos + 4, 4);
    if (n_raw != 0 || sp.end_pos + 8 + n_comp > raw.size()) {
        set_err(out_err, "Unexpected RawAnimData or truncated CompressedByteStream");
        return false;
    }

    out_seq.map_name = as_data.ref.map_name;
    out_seq.animset_name = as_data.ref.animset_name;
    out_seq.seq_name = sp.seq_name.empty() ? sum.name : sp.seq_name;
    out_seq.num_frames = (sp.num_frames > 0) ? sp.num_frames : 1;
    out_seq.length = (sp.seq_length > 0.0f) ? sp.seq_length : (static_cast<float>(out_seq.num_frames) / 30.0f);
    out_seq.rot_is_float96 = iequals(sp.rot_fmt.c_str(), "ACF_Float96NoW");
    out_seq.variable_key_lerp = iequals(sp.key_fmt.c_str(), "AKF_VariableKeyLerp");
    out_seq.demo_mcenter_len = as_data.demo_mcenter_len;

    out_seq.track_bones = as_data.track_bones;
    out_seq.ref_demo_pos = as_data.ref_demo_pos;
    out_seq.has_ref_demo = as_data.has_ref_demo;
    out_seq.is_facial.resize(out_seq.track_bones.size(), 0);
    out_seq.animated_facial_bones = 0;
    for (size_t i = 0; i < out_seq.track_bones.size(); i++) {
        out_seq.is_facial[i] = (facefx::find_facial_bone_id(out_seq.track_bones[i].c_str()) >= 0) ? 1 : 0;
        if (out_seq.is_facial[i] && i * 4 + 3 < sp.compressed_track_offsets.size()) {
            if (sp.compressed_track_offsets[i * 4 + 1] > 1 || sp.compressed_track_offsets[i * 4 + 3] > 1) {
                out_seq.animated_facial_bones++;
            }
        }
    }
    out_seq.track_offsets = std::move(sp.compressed_track_offsets);
    out_seq.byte_stream.assign(raw.data() + sp.end_pos + 8, raw.data() + sp.end_pos + 8 + n_comp);
    return true;
}

void sample_sequence_frame(const LoadedSeq& seq, float frame, float scale_ratio,
                           SampleMode mode, std::vector<SampledBone>& out_bones)
{
    out_bones.clear();
    if (seq.track_bones.empty() || seq.byte_stream.empty()) return;

    const float max_f = static_cast<float>(seq.num_frames > 1 ? seq.num_frames - 1 : 0);
    const float f_clamped = (frame < 0.0f) ? 0.0f : (frame > max_f ? max_f : frame);
    const float inv_scale = (scale_ratio > 0.1f) ? (1.0f / scale_ratio) : 1.0f;
    const int32_t rot_sz = seq.rot_is_float96 ? 12 : 16;

    out_bones.reserve(seq.track_bones.size());

    for (size_t bi = 0; bi < seq.track_bones.size(); bi++) {
        const std::string& bn = seq.track_bones[bi];
        if (iequals(bn.c_str(), "M_ROOT")) continue;

        const bool facial = (seq.is_facial[bi] != 0);
        if (mode == SampleMode::BodyOnly && facial) continue;
        if (mode == SampleMode::FaceOnly && !facial) continue;

        if (bi * 4 + 3 >= seq.track_offsets.size()) continue;
        const int32_t t_off = seq.track_offsets[bi * 4 + 0];
        const int32_t t_cnt = seq.track_offsets[bi * 4 + 1];
        const int32_t r_off = seq.track_offsets[bi * 4 + 2];
        const int32_t r_cnt = seq.track_offsets[bi * 4 + 3];
        if (r_off < 0 || r_cnt <= 0) continue;

        int32_t rk0 = 0, rk1 = 0;
        float r_alpha = 0.0f;
        resolve_key_indices(seq, r_off, r_cnt, rot_sz, f_clamped, rk0, rk1, r_alpha);

        const size_t ro0 = static_cast<size_t>(r_off) + static_cast<size_t>(rk0) * static_cast<size_t>(rot_sz);
        const size_t ro1 = static_cast<size_t>(r_off) + static_cast<size_t>(rk1) * static_cast<size_t>(rot_sz);
        if (ro0 + static_cast<size_t>(rot_sz) > seq.byte_stream.size() ||
            ro1 + static_cast<size_t>(rot_sz) > seq.byte_stream.size()) {
            continue;
        }

        float q0[4] = {}, q1[4] = {}, q_anim[4] = {};
        if (seq.rot_is_float96) {
            read_quat_float96now(seq.byte_stream.data() + ro0, q0);
            if (rk1 == rk0) {
                memcpy(q_anim, q0, sizeof(q0));
            } else {
                read_quat_float96now(seq.byte_stream.data() + ro1, q1);
                slerp_xyzw(q0, q1, r_alpha, q_anim);
            }
        } else {
            memcpy(q0, seq.byte_stream.data() + ro0, 16);
            if (rk1 == rk0) {
                memcpy(q_anim, q0, sizeof(q0));
            } else {
                memcpy(q1, seq.byte_stream.data() + ro1, 16);
                slerp_xyzw(q0, q1, r_alpha, q_anim);
            }
        }

        SampledBone sb{};
        sb.track_idx = static_cast<int32_t>(bi);
        sb.bone_name = bn.c_str();
        sb.is_facial = facial;

        // UE3 child bone (bi > 0) convention: FBoneAtom::rot = conjugate(AnimQuat) = (-x, -y, -z, +w)
        if (bi > 0) {
            sb.rot_ue[0] = -q_anim[0];
            sb.rot_ue[1] = -q_anim[1];
            sb.rot_ue[2] = -q_anim[2];
            sb.rot_ue[3] = q_anim[3];
        } else {
            memcpy(sb.rot_ue, q_anim, sizeof(q_anim));
        }

        // Facial bone translation delta relative to cutscene RefSkeleton, scaled to playable rig
        if (facial && seq.has_ref_demo[bi] && t_off >= 0 && t_cnt > 0) {
            int32_t tk0 = 0, tk1 = 0;
            float t_alpha = 0.0f;
            resolve_key_indices(seq, t_off, t_cnt, 12, f_clamped, tk0, tk1, t_alpha);
            const size_t to0 = static_cast<size_t>(t_off) + static_cast<size_t>(tk0) * 12u;
            const size_t to1 = static_cast<size_t>(t_off) + static_cast<size_t>(tk1) * 12u;
            if (to0 + 12u <= seq.byte_stream.size() && to1 + 12u <= seq.byte_stream.size()) {
                float p0[3] = {}, p1[3] = {}, pa[3] = {};
                memcpy(p0, seq.byte_stream.data() + to0, 12);
                if (tk1 == tk0) {
                    memcpy(pa, p0, 12);
                } else {
                    memcpy(p1, seq.byte_stream.data() + to1, 12);
                    for (int k = 0; k < 3; k++) pa[k] = p0[k] + t_alpha * (p1[k] - p0[k]);
                }
                const float* rp = &seq.ref_demo_pos[bi * 3];
                sb.dp_ue[0] = (pa[0] - rp[0]) * inv_scale;
                sb.dp_ue[1] = (pa[1] - rp[1]) * inv_scale;
                sb.dp_ue[2] = (pa[2] - rp[2]) * inv_scale;
                sb.has_dp = true;
            }
        }

        out_bones.push_back(sb);
    }
}

}  // namespace dod3::cutscene
