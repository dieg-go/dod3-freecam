#include "ue3/facefx_loader.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <algorithm>
#include <array>

namespace dod3::facefx {

namespace {

constexpr const char* kFacialBoneNames[FB_Count] = {
    "C_LLIP1",  "L_LLIP1",  "R_LLIP1",  "TANGUE",  "L_TEETH",  "JAW",
    "C_ULIP1",  "L_ULIP1",  "R_ULIP1",  "L_ULIP2", "R_ULIP2",
    "L_LLIP2",  "R_LLIP2",  "L_MOUTH1", "R_MOUTH1","U_TEETH",
    "L_CHEEK1", "R_CHEEK1", "L_CHEEK2", "R_CHEEK2",
    "L_NOSE",   "R_NOSE",
    "L_BROW1",  "L_BROW2",  "L_BROW3",  "R_BROW1", "R_BROW2",  "R_BROW3",
    "L_ELID",   "L_LLID",   "L_LASH",   "R_ELID",  "R_LLID",   "R_LASH",
    "L_EYE",    "R_EYE",    "L_LIGHT",  "R_LIGHT",
};

void set_err(std::string* out_err, const char* msg)
{
    if (out_err) *out_err = msg ? msg : "";
}

bool iequals(const char* a, const char* b)
{
    if (!a || !b) return false;
    while (*a && *b) {
        unsigned char ca = static_cast<unsigned char>(*a++);
        unsigned char cb = static_cast<unsigned char>(*b++);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

// ============================================================================
// Minimal self-contained RFC 1950 (zlib) + RFC 1951 (DEFLATE) inflater
// ============================================================================

struct BitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t byte_pos = 0;
    uint32_t bit_buf = 0;
    int bit_cnt = 0;

    bool read_bits(int n, uint32_t& out)
    {
        while (bit_cnt < n) {
            if (byte_pos >= size) return false;
            bit_buf |= static_cast<uint32_t>(data[byte_pos++]) << bit_cnt;
            bit_cnt += 8;
        }
        out = bit_buf & ((1u << n) - 1u);
        bit_buf >>= n;
        bit_cnt -= n;
        return true;
    }

    void align_byte()
    {
        const int drop = bit_cnt & 7;
        bit_buf >>= drop;
        bit_cnt -= drop;
    }

    bool read_aligned_u16(uint16_t& out)
    {
        align_byte();
        uint32_t lo = 0, hi = 0;
        if (!read_bits(8, lo) || !read_bits(8, hi)) return false;
        out = static_cast<uint16_t>(lo | (hi << 8));
        return true;
    }
};

struct HuffTable {
    static constexpr int kMaxBits = 15;
    int count[kMaxBits + 1] = {};
    int symbols[288] = {};
    int max_len = 0;

    bool build(const uint8_t* lengths, int num_syms)
    {
        memset(count, 0, sizeof(count));
        max_len = 0;
        for (int i = 0; i < num_syms; i++) {
            const int len = lengths[i];
            if (len > kMaxBits) return false;
            if (len > 0) {
                count[len]++;
                if (len > max_len) max_len = len;
            }
        }
        if (max_len == 0) return true;

        int left = 1;
        for (int len = 1; len <= kMaxBits; len++) {
            left <<= 1;
            left -= count[len];
            if (left < 0) return false;
        }

        int offs[kMaxBits + 1] = {};
        for (int len = 1; len < kMaxBits; len++) {
            offs[len + 1] = offs[len] + count[len];
        }
        for (int sym = 0; sym < num_syms; sym++) {
            const int len = lengths[sym];
            if (len > 0) {
                symbols[offs[len]++] = sym;
            }
        }
        return true;
    }

    bool decode(BitReader& br, int& out_sym) const
    {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= max_len; len++) {
            uint32_t bit = 0;
            if (!br.read_bits(1, bit)) return false;
            code = (code << 1) | static_cast<int>(bit);
            const int c = count[len];
            if (code - c < first) {
                out_sym = symbols[index + (code - first)];
                return true;
            }
            index += c;
            first = (first + c) << 1;
        }
        return false;
    }
};

bool inflate_deflate(const uint8_t* src, size_t src_len, std::vector<uint8_t>& dst, size_t expected_len)
{
    static constexpr uint16_t kLenBase[29] = {
        3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
        31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static constexpr uint8_t kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
        2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static constexpr uint16_t kDistBase[30] = {
        1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
        33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
        1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static constexpr uint8_t kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
        6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    static constexpr uint8_t kCodeLenOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };

    BitReader br{ src, src_len, 0, 0, 0 };
    dst.clear();
    if (expected_len > 0) dst.reserve(expected_len);

    HuffTable litlen_tbl{};
    HuffTable dist_tbl{};

    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!br.read_bits(1, bfinal) || !br.read_bits(2, btype)) return false;

        if (btype == 0) {
            uint16_t len = 0, nlen = 0;
            if (!br.read_aligned_u16(len) || !br.read_aligned_u16(nlen)) return false;
            if ((len ^ 0xFFFFu) != nlen) return false;
            // Drain any remaining full bytes from bit_buf (should be 0 after 2 u16 reads)
            if (br.bit_cnt != 0) return false;
            if (br.byte_pos + len > br.size) return false;
            dst.insert(dst.end(), br.data + br.byte_pos, br.data + br.byte_pos + len);
            br.byte_pos += len;
        } else if (btype == 1 || btype == 2) {
            if (btype == 1) {
                uint8_t ll[288];
                for (int i = 0; i <= 143; i++) ll[i] = 8;
                for (int i = 144; i <= 255; i++) ll[i] = 9;
                for (int i = 256; i <= 279; i++) ll[i] = 7;
                for (int i = 280; i <= 287; i++) ll[i] = 8;
                uint8_t dl[32];
                for (int i = 0; i < 32; i++) dl[i] = 5;
                if (!litlen_tbl.build(ll, 288) || !dist_tbl.build(dl, 32)) return false;
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br.read_bits(5, hlit) || !br.read_bits(5, hdist) || !br.read_bits(4, hclen)) return false;
                hlit += 257;
                hdist += 1;
                hclen += 4;
                if (hlit > 286 || hdist > 30) return false;

                uint8_t cl_lens[19] = {};
                for (uint32_t i = 0; i < hclen; i++) {
                    uint32_t v = 0;
                    if (!br.read_bits(3, v)) return false;
                    cl_lens[kCodeLenOrder[i]] = static_cast<uint8_t>(v);
                }
                HuffTable cl_tbl{};
                if (!cl_tbl.build(cl_lens, 19)) return false;

                uint8_t all_lens[286 + 30] = {};
                const uint32_t total = hlit + hdist;
                uint32_t idx = 0;
                while (idx < total) {
                    int sym = 0;
                    if (!cl_tbl.decode(br, sym)) return false;
                    if (sym < 16) {
                        all_lens[idx++] = static_cast<uint8_t>(sym);
                    } else if (sym == 16) {
                        if (idx == 0) return false;
                        uint32_t rep = 0;
                        if (!br.read_bits(2, rep)) return false;
                        rep += 3;
                        if (idx + rep > total) return false;
                        const uint8_t prev = all_lens[idx - 1];
                        for (uint32_t r = 0; r < rep; r++) all_lens[idx++] = prev;
                    } else if (sym == 17) {
                        uint32_t rep = 0;
                        if (!br.read_bits(3, rep)) return false;
                        rep += 3;
                        if (idx + rep > total) return false;
                        for (uint32_t r = 0; r < rep; r++) all_lens[idx++] = 0;
                    } else if (sym == 18) {
                        uint32_t rep = 0;
                        if (!br.read_bits(7, rep)) return false;
                        rep += 11;
                        if (idx + rep > total) return false;
                        for (uint32_t r = 0; r < rep; r++) all_lens[idx++] = 0;
                    } else {
                        return false;
                    }
                }
                if (!litlen_tbl.build(all_lens, static_cast<int>(hlit)) ||
                    !dist_tbl.build(all_lens + hlit, static_cast<int>(hdist))) {
                    return false;
                }
            }

            for (;;) {
                int sym = 0;
                if (!litlen_tbl.decode(br, sym)) return false;
                if (sym < 256) {
                    dst.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    const int lidx = sym - 257;
                    if (lidx < 0 || lidx >= 29) return false;
                    uint32_t extra = 0;
                    if (kLenExtra[lidx] > 0 && !br.read_bits(kLenExtra[lidx], extra)) return false;
                    const size_t match_len = static_cast<size_t>(kLenBase[lidx]) + extra;

                    int dsym = 0;
                    if (!dist_tbl.decode(br, dsym) || dsym < 0 || dsym >= 30) return false;
                    uint32_t dextra = 0;
                    if (kDistExtra[dsym] > 0 && !br.read_bits(kDistExtra[dsym], dextra)) return false;
                    const size_t dist = static_cast<size_t>(kDistBase[dsym]) + dextra;
                    if (dist == 0 || dist > dst.size()) return false;

                    const size_t start = dst.size() - dist;
                    dst.reserve(dst.size() + match_len);
                    for (size_t k = 0; k < match_len; k++) {
                        dst.push_back(dst[start + k]);
                    }
                }
            }
        } else {
            return false;
        }
    } while (!bfinal);

    return true;
}

bool inflate_zlib_impl(const uint8_t* src, size_t src_len, std::vector<uint8_t>& dst, size_t expected_len)
{
    if (!src || src_len < 6) return false;
    const uint8_t cmf = src[0];
    const uint8_t flg = src[1];
    if ((cmf & 0x0Fu) != 8u) return false;
    if (((static_cast<uint32_t>(cmf) << 8) | flg) % 31u != 0u) return false;
    size_t hdr = 2;
    if (flg & 0x20u) {
        if (src_len < 10) return false;
        hdr += 4;
    }
    return inflate_deflate(src + hdr, src_len - hdr, dst, expected_len);
}

// ============================================================================
// Big-endian binary reader for FaceFX FACB v1740
// ============================================================================

struct BeReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;

    bool skip(size_t n)
    {
        if (n > size - pos) return false;
        pos += n;
        return true;
    }

    bool read_u16(uint16_t& out)
    {
        if (pos + 2 > size) return false;
        out = static_cast<uint16_t>((static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1]);
        pos += 2;
        return true;
    }

    bool read_u32(uint32_t& out)
    {
        if (pos + 4 > size) return false;
        out = (static_cast<uint32_t>(data[pos]) << 24) | (static_cast<uint32_t>(data[pos + 1]) << 16) |
              (static_cast<uint32_t>(data[pos + 2]) << 8) | static_cast<uint32_t>(data[pos + 3]);
        pos += 4;
        return true;
    }

    bool read_f32(float& out)
    {
        uint32_t u = 0;
        if (!read_u32(u)) return false;
        memcpy(&out, &u, sizeof(out));
        return true;
    }

    bool read_str(std::string& out)
    {
        uint32_t len = 0;
        if (!read_u32(len) || len > 4096 || len > size - pos) return false;
        out.assign(reinterpret_cast<const char*>(data + pos), len);
        pos += len;
        while (!out.empty() && out.back() == '\0') out.pop_back();
        return true;
    }
};

// Standard Hamilton quaternion product in (w, x, y, z)
void qmul_wxyz(const float a[4], const float b[4], float out[4])
{
    const float aw = a[0], ax = a[1], ay = a[2], az = a[3];
    const float bw = b[0], bx = b[1], by = b[2], bz = b[3];
    out[0] = aw * bw - ax * bx - ay * by - az * bz;
    out[1] = aw * bx + ax * bw + ay * bz - az * by;
    out[2] = aw * by - ax * bz + ay * bw + az * bx;
    out[3] = aw * bz + ax * by - ay * bx + az * bw;
}

void qnormalize_pos_w(float q[4])
{
    const float n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (n2 < 1e-12f) {
        q[0] = 1.0f;
        q[1] = q[2] = q[3] = 0.0f;
        return;
    }
    const float inv = 1.0f / sqrtf(n2);
    const float sgn = (q[0] < 0.0f) ? -inv : inv;
    q[0] *= sgn;
    q[1] *= sgn;
    q[2] *= sgn;
    q[3] *= sgn;
}

// ============================================================================
// Selective UE3 v860 chunked UPK / UMAP reader
// ============================================================================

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

struct VirtualPkg {
    FILE* fp = nullptr;
    bool compressed = false;
    std::vector<ChunkDesc> chunks;
    std::vector<LoadedChunk> loaded;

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
                if (!inflate_zlib_impl(raw.data() + pos, bc, tmp, bu) || tmp.size() != bu) return false;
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
};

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

}  // namespace

bool inflate_zlib(const uint8_t* src, size_t src_len, std::vector<uint8_t>& dst, size_t expected_len)
{
    return inflate_zlib_impl(src, src_len, dst, expected_len);
}

const char* facial_bone_name(int bone_id)
{
    if (bone_id < 0 || bone_id >= FB_Count) return "";
    return kFacialBoneNames[bone_id];
}

const char* facial_region_name(int region)
{
    switch (region) {
        case FBR_Brows:      return "Brows";
        case FBR_Eyelids:    return "Eyelids";
        case FBR_MouthLips:  return "Mouth & Lips";
        case FBR_JawTeeth:   return "Jaw & Teeth";
        case FBR_CheeksNose: return "Cheeks & Nose";
        case FBR_Eyes:       return "Eyes";
        default:             return "Unknown";
    }
}

int facial_bone_region(int bone_id)
{
    switch (bone_id) {
        case FB_L_BROW1: case FB_L_BROW2: case FB_L_BROW3:
        case FB_R_BROW1: case FB_R_BROW2: case FB_R_BROW3:
            return FBR_Brows;
        case FB_L_ELID: case FB_L_LLID: case FB_L_LASH:
        case FB_R_ELID: case FB_R_LLID: case FB_R_LASH:
            return FBR_Eyelids;
        case FB_C_LLIP1: case FB_L_LLIP1: case FB_R_LLIP1:
        case FB_C_ULIP1: case FB_L_ULIP1: case FB_R_ULIP1:
        case FB_L_ULIP2: case FB_R_ULIP2: case FB_L_LLIP2: case FB_R_LLIP2:
        case FB_L_MOUTH1: case FB_R_MOUTH1:
            return FBR_MouthLips;
        case FB_JAW: case FB_L_TEETH: case FB_U_TEETH: case FB_TANGUE:
            return FBR_JawTeeth;
        case FB_L_CHEEK1: case FB_R_CHEEK1: case FB_L_CHEEK2: case FB_R_CHEEK2:
        case FB_L_NOSE: case FB_R_NOSE:
            return FBR_CheeksNose;
        case FB_L_EYE: case FB_R_EYE: case FB_L_LIGHT: case FB_R_LIGHT:
            return FBR_Eyes;
        default:
            return FBR_MouthLips;
    }
}

int facial_bone_mirror(int bone_id)
{
    switch (bone_id) {
        case FB_L_LLIP1:  return FB_R_LLIP1;
        case FB_R_LLIP1:  return FB_L_LLIP1;
        case FB_L_ULIP1:  return FB_R_ULIP1;
        case FB_R_ULIP1:  return FB_L_ULIP1;
        case FB_L_ULIP2:  return FB_R_ULIP2;
        case FB_R_ULIP2:  return FB_L_ULIP2;
        case FB_L_LLIP2:  return FB_R_LLIP2;
        case FB_R_LLIP2:  return FB_L_LLIP2;
        case FB_L_MOUTH1: return FB_R_MOUTH1;
        case FB_R_MOUTH1: return FB_L_MOUTH1;
        case FB_L_CHEEK1: return FB_R_CHEEK1;
        case FB_R_CHEEK1: return FB_L_CHEEK1;
        case FB_L_CHEEK2: return FB_R_CHEEK2;
        case FB_R_CHEEK2: return FB_L_CHEEK2;
        case FB_L_NOSE:   return FB_R_NOSE;
        case FB_R_NOSE:   return FB_L_NOSE;
        case FB_L_BROW1:  return FB_R_BROW1;
        case FB_R_BROW1:  return FB_L_BROW1;
        case FB_L_BROW2:  return FB_R_BROW2;
        case FB_R_BROW2:  return FB_L_BROW2;
        case FB_L_BROW3:  return FB_R_BROW3;
        case FB_R_BROW3:  return FB_L_BROW3;
        case FB_L_ELID:   return FB_R_ELID;
        case FB_R_ELID:   return FB_L_ELID;
        case FB_L_LLID:   return FB_R_LLID;
        case FB_R_LLID:   return FB_L_LLID;
        case FB_L_LASH:   return FB_R_LASH;
        case FB_R_LASH:   return FB_L_LASH;
        case FB_L_EYE:    return FB_R_EYE;
        case FB_R_EYE:    return FB_L_EYE;
        case FB_L_LIGHT:  return FB_R_LIGHT;
        case FB_R_LIGHT:  return FB_L_LIGHT;
        default:          return -1;
    }
}

void euler_deg_to_quat_wxyz(const float euler_deg[3], float out_q[4])
{
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    const float hx = euler_deg[0] * kDegToRad * 0.5f;
    const float hy = euler_deg[1] * kDegToRad * 0.5f;
    const float hz = euler_deg[2] * kDegToRad * 0.5f;
    const float cx = cosf(hx), sx = sinf(hx);
    const float cy = cosf(hy), sy = sinf(hy);
    const float cz = cosf(hz), sz = sinf(hz);

    // Rz(rz) * Ry(ry) * Rx(rx) — mirrors cleanly under (rx, -ry, -rz) -> (w, x, -y, -z)
    out_q[0] = cz * cy * cx + sz * sy * sx;
    out_q[1] = cz * cy * sx - sz * sy * cx;
    out_q[2] = cz * sy * cx + sz * cy * sx;
    out_q[3] = sz * cy * cx - cz * sy * sx;
    qnormalize_pos_w(out_q);
}

void quat_wxyz_to_euler_deg(const float q_in[4], float out_euler_deg[3])
{
    constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
    float q[4] = { q_in[0], q_in[1], q_in[2], q_in[3] };
    qnormalize_pos_w(q);
    const float w = q[0], x = q[1], y = q[2], z = q[3];

    const float sinr_cosp = 2.0f * (w * x + y * z);
    const float cosr_cosp = 1.0f - 2.0f * (x * x + y * y);
    const float rx = atan2f(sinr_cosp, cosr_cosp);

    const float sinp = 2.0f * (w * y - z * x);
    const float ry = (fabsf(sinp) >= 1.0f) ? copysignf(3.14159265358979323846f * 0.5f, sinp) : asinf(sinp);

    const float siny_cosp = 2.0f * (w * z + x * y);
    const float cosy_cosp = 1.0f - 2.0f * (y * y + z * z);
    const float rz = atan2f(siny_cosp, cosy_cosp);

    out_euler_deg[0] = rx * kRadToDeg;
    out_euler_deg[1] = ry * kRadToDeg;
    out_euler_deg[2] = rz * kRadToDeg;
}

bool load_overrides_ini(const wchar_t* path, OverrideMap& out_overrides, std::string* out_err)
{
    out_overrides.clear();
    if (!path || !path[0]) {
        set_err(out_err, "Invalid overrides path");
        return false;
    }

    FILE* fp = _wfopen(path, L"r");
    if (!fp) {
        set_err(out_err, "Overrides file not found");
        return false;
    }

    auto trim = [](std::string s) {
        size_t a = 0;
        while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
        size_t b = s.size();
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
        return s.substr(a, b - a);
    };

    OverrideKey cur_key{};
    bool in_section = false;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        std::string s(line);
        const size_t cmt = s.find_first_of("#;");
        if (cmt != std::string::npos) s.resize(cmt);
        s = trim(std::move(s));
        if (s.empty()) continue;

        if (s.front() == '[' && s.back() == ']') {
            const std::string sec = trim(s.substr(1, s.size() - 2));
            const size_t colon = sec.find(':');
            if (colon != std::string::npos && colon > 0 && colon + 1 < sec.size()) {
                cur_key = { trim(sec.substr(0, colon)), trim(sec.substr(colon + 1)) };
                auto& pd = out_overrides[cur_key];
                pd.name = cur_key.second;
                pd.deltas.clear();
                in_section = true;
            } else {
                in_section = false;
            }
            continue;
        }

        if (!in_section) continue;
        const size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        const std::string bname = trim(s.substr(0, eq));
        const std::string vals = trim(s.substr(eq + 1));
        const int bid = find_facial_bone_id(bname.c_str());
        if (bid < 0) continue;

        float px = 0.0f, py = 0.0f, pz = 0.0f, rx = 0.0f, ry = 0.0f, rz = 0.0f;
        if (sscanf(vals.c_str(), "%f %f %f %f %f %f", &px, &py, &pz, &rx, &ry, &rz) == 6) {
            BonePoseDelta d{};
            d.bone_id = static_cast<uint8_t>(bid);
            d.dp_fx[0] = px;
            d.dp_fx[1] = py;
            d.dp_fx[2] = pz;
            const float euler[3] = { rx, ry, rz };
            euler_deg_to_quat_wxyz(euler, d.dq_parent_fx);
            out_overrides[cur_key].deltas.push_back(d);
        }
    }

    fclose(fp);
    return true;
}

bool save_overrides_ini(const wchar_t* path, const OverrideMap& overrides, std::string* out_err)
{
    if (!path || !path[0]) {
        set_err(out_err, "Invalid overrides path");
        return false;
    }

    FILE* fp = _wfopen(path, L"w");
    if (!fp) {
        set_err(out_err, "Failed to open overrides file for writing");
        return false;
    }

    fprintf(fp, "# Drakengard 3 Photo Mode - Per-Character FaceFX Pose Overrides\n");
    fprintf(fp, "# Format: [CharacterKey:PoseName]\n");
    fprintf(fp, "# BoneName = dp_x dp_y dp_z rot_x_deg rot_y_deg rot_z_deg\n\n");

    for (const auto& [key, pose] : overrides) {
        fprintf(fp, "[%s:%s]\n", key.first.c_str(), key.second.c_str());
        for (const auto& d : pose.deltas) {
            if (d.bone_id >= FB_Count) continue;
            float euler[3] = {};
            quat_wxyz_to_euler_deg(d.dq_parent_fx, euler);
            fprintf(fp, "%s = %.4f %.4f %.4f %.2f %.2f %.2f\n",
                    facial_bone_name(d.bone_id),
                    (double)d.dp_fx[0], (double)d.dp_fx[1], (double)d.dp_fx[2],
                    (double)euler[0], (double)euler[1], (double)euler[2]);
        }
        fprintf(fp, "\n");
    }

    fclose(fp);
    return true;
}

int find_facial_bone_id(const char* name)
{
    if (!name || !name[0]) return -1;
    for (int i = 0; i < FB_Count; i++) {
        if (iequals(name, kFacialBoneNames[i])) return i;
    }
    return -1;
}

bool is_right_eye_socket_bone(int bone_id)
{
    return bone_id == FB_R_ELID || bone_id == FB_R_LLID || bone_id == FB_R_LASH ||
           bone_id == FB_R_EYE || bone_id == FB_R_LIGHT;
}

const PoseData* PoseLibrary::find_pose(const char* name) const
{
    if (!name || !name[0]) return nullptr;
    for (const auto& p : poses) {
        if (iequals(p.name.c_str(), name)) return &p;
    }
    return nullptr;
}

bool parse_facb(const uint8_t* data, size_t size, PoseLibrary& out_lib, std::string* out_err)
{
    out_lib = PoseLibrary{};
    if (!data || size < 64) {
        set_err(out_err, "FACB buffer too small");
        return false;
    }

    // Locate "FACB" magic inside the serialized UFaceFXAsset payload
    size_t magic_off = size;
    for (size_t i = 0; i + 4 <= size; i++) {
        if (data[i] == 'F' && data[i + 1] == 'A' && data[i + 2] == 'C' && data[i + 3] == 'B') {
            magic_off = i;
            break;
        }
    }
    if (magic_off >= size) {
        set_err(out_err, "FACB magic not found");
        return false;
    }

    BeReader r{ data + magic_off, size - magic_off, 4 };

    uint32_t ver = 0, flags = 0;
    std::string licensee, project;
    if (!r.read_u32(ver) || !r.read_u32(flags) || !r.read_str(licensee) || !r.read_str(project)) {
        set_err(out_err, "Failed reading FACB header");
        return false;
    }
    if (ver < 1700 || ver > 2000) {
        set_err(out_err, "Unsupported FACB archive version");
        return false;
    }
    // licensee_version (4) + sdk_flags (1) + byte_order (1)
    if (!r.skip(6)) {
        set_err(out_err, "Truncated FACB header");
        return false;
    }

    // Class hash-bucket table (supports buckets with >1 class entry, e.g. FaceFX_PL_00)
    uint32_t nbuckets = 0;
    if (!r.read_u32(nbuckets) || nbuckets > 512) {
        set_err(out_err, "Invalid FACB class bucket count");
        return false;
    }
    for (uint32_t b = 0; b < nbuckets; b++) {
        uint32_t bid = 0, bcnt = 0;
        if (!r.read_u32(bid) || !r.read_u32(bcnt) || bcnt > 64) {
            set_err(out_err, "Invalid FACB class bucket");
            return false;
        }
        for (uint32_t j = 0; j < bcnt; j++) {
            std::string cname;
            uint16_t cver = 0;
            if (!r.read_str(cname) || !r.read_u16(cver)) {
                set_err(out_err, "Failed reading FACB class entry");
                return false;
            }
        }
    }

    // FxName table
    uint32_t nnames = 0;
    if (!r.read_u32(nnames) || nnames == 0 || nnames > 16384) {
        set_err(out_err, "Invalid FACB name count");
        return false;
    }
    std::vector<std::string> fnames(nnames);
    for (uint32_t i = 0; i < nnames; i++) {
        if (!r.read_str(fnames[i])) {
            set_err(out_err, "Failed reading FACB name entry");
            return false;
        }
    }

    // FxNamedObject (actor name) + relink flag
    uint32_t actor_name_idx = 0, pad0 = 0;
    if (!r.read_u32(actor_name_idx) || !r.read_u32(pad0) || actor_name_idx >= nnames) {
        set_err(out_err, "Invalid FACB actor name");
        return false;
    }
    out_lib.actor_name = fnames[actor_name_idx];

    // FxMasterBoneList v2
    uint32_t nbones = 0;
    if (!r.read_u32(nbones) || nbones > 1024) {
        set_err(out_err, "Invalid FACB bone count");
        return false;
    }

    struct RawLink {
        uint32_t node_idx;
        BonePoseDelta delta;
    };
    std::vector<RawLink> all_links;
    all_links.reserve(1024);

    for (uint32_t bi = 0; bi < nbones; bi++) {
        uint32_t bname_idx = 0;
        if (!r.read_u32(bname_idx) || bname_idx >= nnames) {
            set_err(out_err, "Invalid FACB bone name index");
            return false;
        }
        const int fb_id = find_facial_bone_id(fnames[bname_idx].c_str());

        float ref_pos[3] = {}, ref_rot[4] = {}, ref_scl[3] = {}, ref_rot_inv[4] = {};
        for (int k = 0; k < 3; k++) if (!r.read_f32(ref_pos[k])) return false;
        for (int k = 0; k < 4; k++) if (!r.read_f32(ref_rot[k])) return false;
        for (int k = 0; k < 3; k++) if (!r.read_f32(ref_scl[k])) return false;
        for (int k = 0; k < 4; k++) if (!r.read_f32(ref_rot_inv[k])) return false;

        uint32_t weight_node_idx = 0, nlinks = 0;
        float default_weight = 1.0f;
        if (!r.read_u32(weight_node_idx) || !r.read_f32(default_weight) || !r.read_u32(nlinks) || nlinks > 4096) {
            set_err(out_err, "Invalid FACB bone link header");
            return false;
        }

        const float ref_conj[4] = { ref_rot[0], -ref_rot[1], -ref_rot[2], -ref_rot[3] };

        for (uint32_t li = 0; li < nlinks; li++) {
            uint32_t node_idx = 0, opt_flag = 0;
            float dp[3] = {}, pose_rot[4] = {}, ds[3] = {};
            if (!r.read_u32(node_idx) || !r.read_u32(opt_flag)) return false;
            for (int k = 0; k < 3; k++) if (!r.read_f32(dp[k])) return false;
            for (int k = 0; k < 4; k++) if (!r.read_f32(pose_rot[k])) return false;
            for (int k = 0; k < 3; k++) if (!r.read_f32(ds[k])) return false;

            if (fb_id < 0) continue;  // Strictly ignore non-facial bones (body, hair, SS_03 R_FINGER*, etc.)

            float dq[4] = {};
            qmul_wxyz(ref_conj, pose_rot, dq);
            qnormalize_pos_w(dq);

            const float dp_mag2 = dp[0] * dp[0] + dp[1] * dp[1] + dp[2] * dp[2];
            const float sin_half2 = dq[1] * dq[1] + dq[2] * dq[2] + dq[3] * dq[3];
            if (dp_mag2 < 1e-10f && sin_half2 < 1e-9f) continue;

            RawLink rl{};
            rl.node_idx = node_idx;
            rl.delta.bone_id = static_cast<uint8_t>(fb_id);
            memcpy(rl.delta.dp_fx, dp, sizeof(dp));
            memcpy(rl.delta.dq_parent_fx, dq, sizeof(dq));
            all_links.push_back(rl);
        }
    }

    // FxCompiledFaceGraph v0
    uint32_t ncnt = 0;
    if (!r.read_u32(ncnt) || ncnt > 4096) {
        set_err(out_err, "Invalid FACB compiled graph node count");
        return false;
    }

    std::vector<std::string> node_names(ncnt);
    for (uint32_t i = 0; i < ncnt; i++) {
        uint32_t ntype = 0, nname_idx = 0;
        if (!r.read_u32(ntype) || !r.read_u32(nname_idx) || nname_idx >= nnames) {
            set_err(out_err, "Invalid FACB graph node header");
            return false;
        }
        node_names[i] = fnames[nname_idx];

        // nodeMin, nodeMax, oneOverMin, oneOverMax (16B) + inputOp (4B) + numInputs (4B)
        if (!r.skip(16)) return false;
        uint32_t in_op = 0, n_in = 0;
        if (!r.read_u32(in_op) || !r.read_u32(n_in) || n_in > 256) return false;
        for (uint32_t k = 0; k < n_in; k++) {
            uint32_t src_idx = 0, fn_type = 0, nparams = 0;
            if (!r.read_u32(src_idx) || !r.read_u32(fn_type) || !r.read_u32(nparams) || nparams > 32) return false;
            if (!r.skip(static_cast<size_t>(nparams) * 4)) return false;
        }
        uint32_t n_user = 0;
        if (!r.read_u32(n_user) || n_user > 64) return false;
        if (n_user > 0) {
            // User properties are not used in Dod3 compiled assets
            set_err(out_err, "Unexpected FACB user properties");
            return false;
        }
    }

    // Group bone links into PoseData per compiled node
    std::vector<PoseData> grouped(ncnt);
    for (uint32_t i = 0; i < ncnt; i++) {
        grouped[i].name = node_names[i];
    }
    for (const auto& rl : all_links) {
        if (rl.node_idx < ncnt) {
            grouped[rl.node_idx].deltas.push_back(rl.delta);
        }
    }

    out_lib.poses.clear();
    out_lib.poses.reserve(ncnt);
    for (auto& pd : grouped) {
        if (!pd.deltas.empty()) {
            out_lib.poses.push_back(std::move(pd));
        }
    }

    // Detect whether this asset authors right-eye blinking (2-eyed character vs flower-eye Zero)
    if (const PoseData* br = out_lib.find_pose("Blink_Right")) {
        for (const auto& d : br->deltas) {
            if (d.bone_id == FB_R_ELID) {
                const float dp_mag = sqrtf(d.dp_fx[0] * d.dp_fx[0] + d.dp_fx[1] * d.dp_fx[1] + d.dp_fx[2] * d.dp_fx[2]);
                const float w_clamped = (d.dq_parent_fx[0] > 1.0f) ? 1.0f : d.dq_parent_fx[0];
                const float deg = 2.0f * acosf(w_clamped) * (180.0f / 3.14159265358979323846f);
                if (deg > 10.0f || dp_mag > 0.2f) {
                    out_lib.has_right_eye_blink = true;
                }
                break;
            }
        }
    }

    return !out_lib.poses.empty();
}

bool load_facefx_from_upk(const wchar_t* pkg_path, const char* export_name,
                          PoseLibrary& out_lib, std::string* out_err)
{
    out_lib = PoseLibrary{};
    if (!pkg_path || !pkg_path[0] || !export_name || !export_name[0]) {
        set_err(out_err, "Invalid path or export name");
        return false;
    }

    FILE* fp = _wfopen(pkg_path, L"rb");
    if (!fp) {
        set_err(out_err, "Failed to open package file");
        return false;
    }

    auto close_fp = [&]() {
        if (fp) {
            fclose(fp);
            fp = nullptr;
        }
    };

    // Read initial header (4 KB covers typical packages; grow if chunk table is large)
    std::vector<uint8_t> head(4096);
    const size_t nread = fread(head.data(), 1, head.size(), fp);
    if (nread < 128) {
        close_fp();
        set_err(out_err, "Package file too small");
        return false;
    }
    head.resize(nread);

    LeBuf hb{ head.data(), head.size(), 0 };
    uint32_t sig = 0, ver_lic = 0, hdr_sz = 0;
    int32_t fslen = 0;
    if (!hb.read_u32(sig) || sig != 0x9E2A83C1u || !hb.read_u32(ver_lic) || !hb.read_u32(hdr_sz) ||
        !hb.read_i32(fslen)) {
        close_fp();
        set_err(out_err, "Invalid UE3 package header");
        return false;
    }
    const size_t folder_bytes = (fslen > 0) ? static_cast<size_t>(fslen) : (fslen < 0 ? static_cast<size_t>(-fslen) * 2 : 0);
    if (!hb.skip(folder_bytes)) {
        close_fp();
        set_err(out_err, "Truncated folder string");
        return false;
    }

    uint32_t pkg_flags = 0, name_cnt = 0, name_off = 0, exp_cnt = 0, exp_off = 0, imp_cnt = 0, imp_off = 0;
    if (!hb.read_u32(pkg_flags) || !hb.read_u32(name_cnt) || !hb.read_u32(name_off) ||
        !hb.read_u32(exp_cnt) || !hb.read_u32(exp_off) || !hb.read_u32(imp_cnt) || !hb.read_u32(imp_off)) {
        close_fp();
        set_err(out_err, "Truncated package summary");
        return false;
    }

    // depends_off(4) + imp_exp_guids_off(4) + imp_guids(4) + exp_guids(4) + thumb_off(4) + guid(16)
    if (!hb.skip(36)) {
        close_fp();
        return false;
    }
    uint32_t gen_cnt = 0;
    if (!hb.read_u32(gen_cnt) || gen_cnt > 64 || !hb.skip(static_cast<size_t>(gen_cnt) * 12)) {
        close_fp();
        set_err(out_err, "Invalid generation table");
        return false;
    }

    uint32_t eng_ver = 0, cooker_ver = 0, comp_flags = 0, chunk_cnt = 0;
    if (!hb.read_u32(eng_ver) || !hb.read_u32(cooker_ver) || !hb.read_u32(comp_flags) || !hb.read_u32(chunk_cnt)) {
        close_fp();
        set_err(out_err, "Truncated compression header");
        return false;
    }

    VirtualPkg vpkg{};
    vpkg.fp = fp;
    vpkg.compressed = (comp_flags != 0 && chunk_cnt > 0);
    if (vpkg.compressed) {
        if (chunk_cnt > 4096) {
            close_fp();
            set_err(out_err, "Too many compressed chunks");
            return false;
        }
        const size_t chunk_tbl_off = hb.pos;
        const size_t need = chunk_tbl_off + static_cast<size_t>(chunk_cnt) * 16;
        if (need > head.size()) {
            head.resize(need);
            if (_fseeki64(fp, 0, SEEK_SET) != 0 || fread(head.data(), 1, need, fp) != need) {
                close_fp();
                set_err(out_err, "Failed reading chunk table");
                return false;
            }
        }
        vpkg.chunks.resize(chunk_cnt);
        for (uint32_t i = 0; i < chunk_cnt; i++) {
            const uint8_t* cp = head.data() + chunk_tbl_off + static_cast<size_t>(i) * 16;
            memcpy(&vpkg.chunks[i].uncomp_off, cp + 0, 4);
            memcpy(&vpkg.chunks[i].uncomp_sz, cp + 4, 4);
            memcpy(&vpkg.chunks[i].comp_off, cp + 8, 4);
            memcpy(&vpkg.chunks[i].comp_sz, cp + 12, 4);
        }
    }

    // Read header region [name_off .. hdr_sz) once via selective decompression
    if (hdr_sz <= name_off || hdr_sz > 64u * 1024u * 1024u) {
        close_fp();
        set_err(out_err, "Invalid header size");
        return false;
    }
    const uint32_t tbl_len = hdr_sz - name_off;
    std::vector<uint8_t> tbl(tbl_len);
    if (!vpkg.read_at(name_off, tbl.data(), tbl_len)) {
        close_fp();
        set_err(out_err, "Failed decompressing package tables");
        return false;
    }

    // 1. Parse Name table
    std::vector<std::string> names;
    names.reserve(name_cnt);
    LeBuf nb{ tbl.data(), tbl.size(), 0 };
    for (uint32_t i = 0; i < name_cnt; i++) {
        int32_t slen = 0;
        if (!nb.read_i32(slen)) {
            close_fp();
            set_err(out_err, "Truncated name table");
            return false;
        }
        std::string s;
        if (slen > 0) {
            if (static_cast<size_t>(slen) > nb.size - nb.pos) {
                close_fp();
                return false;
            }
            s.assign(reinterpret_cast<const char*>(nb.data + nb.pos), static_cast<size_t>(slen));
            nb.pos += static_cast<size_t>(slen);
            while (!s.empty() && s.back() == '\0') s.pop_back();
        } else if (slen < 0) {
            const size_t wcnt = static_cast<size_t>(-slen);
            if (wcnt * 2 > nb.size - nb.pos) {
                close_fp();
                return false;
            }
            s.reserve(wcnt);
            for (size_t k = 0; k < wcnt; k++) {
                uint16_t ch = 0;
                memcpy(&ch, nb.data + nb.pos + k * 2, 2);
                if (ch == 0) break;
                s.push_back((ch >= 0x20 && ch < 0x7F) ? static_cast<char>(ch) : '?');
            }
            nb.pos += wcnt * 2;
        }
        if (!nb.skip(8)) {  // FName flags
            close_fp();
            return false;
        }
        names.push_back(std::move(s));
    }

    auto format_fname = [&](uint32_t idx, uint32_t num) -> std::string {
        if (idx >= names.size()) return "";
        if (num > 0) return names[idx] + "_" + std::to_string(num - 1);
        return names[idx];
    };

    // 2. Parse Import table
    if (imp_off < name_off || imp_off >= hdr_sz) {
        close_fp();
        return false;
    }
    std::vector<std::string> import_names;
    import_names.reserve(imp_cnt);
    LeBuf ib{ tbl.data(), tbl.size(), imp_off - name_off };
    for (uint32_t i = 0; i < imp_cnt; i++) {
        uint32_t cp_i = 0, cp_n = 0, cn_i = 0, cn_n = 0, on_i = 0, on_n = 0;
        int32_t outer = 0;
        if (!ib.read_u32(cp_i) || !ib.read_u32(cp_n) || !ib.read_u32(cn_i) || !ib.read_u32(cn_n) ||
            !ib.read_i32(outer) || !ib.read_u32(on_i) || !ib.read_u32(on_n)) {
            close_fp();
            return false;
        }
        import_names.push_back(format_fname(on_i, on_n));
    }

    // 3. Parse Export table and find matching FaceFXAsset
    if (exp_off < name_off || exp_off >= hdr_sz) {
        close_fp();
        return false;
    }
    struct ExpRow {
        int32_t cls_idx;
        std::string name;
        uint32_t ser_sz;
        uint32_t ser_off;
    };
    std::vector<ExpRow> exports;
    exports.reserve(exp_cnt);
    LeBuf eb{ tbl.data(), tbl.size(), exp_off - name_off };
    for (uint32_t i = 0; i < exp_cnt; i++) {
        int32_t cls_idx = 0, sup_idx = 0, outer = 0, arch = 0;
        uint32_t on_i = 0, on_n = 0, fl_lo = 0, fl_hi = 0, ser_sz = 0, ser_off = 0, exp_fl = 0, gcnt = 0;
        if (!eb.read_i32(cls_idx) || !eb.read_i32(sup_idx) || !eb.read_i32(outer) ||
            !eb.read_u32(on_i) || !eb.read_u32(on_n) || !eb.read_i32(arch) ||
            !eb.read_u32(fl_lo) || !eb.read_u32(fl_hi) || !eb.read_u32(ser_sz) ||
            !eb.read_u32(ser_off) || !eb.read_u32(exp_fl) || !eb.read_u32(gcnt)) {
            close_fp();
            return false;
        }
        if (!eb.skip(static_cast<size_t>(gcnt) * 4 + 20)) {
            close_fp();
            return false;
        }
        exports.push_back({ cls_idx, format_fname(on_i, on_n), ser_sz, ser_off });
    }

    auto resolve_obj = [&](int32_t ref) -> const char* {
        if (ref < 0) {
            const size_t idx = static_cast<size_t>(-ref - 1);
            return (idx < import_names.size()) ? import_names[idx].c_str() : "";
        }
        if (ref > 0) {
            const size_t idx = static_cast<size_t>(ref - 1);
            return (idx < exports.size()) ? exports[idx].name.c_str() : "";
        }
        return "";
    };

    uint32_t target_off = 0, target_sz = 0;
    bool found = false;
    for (const auto& e : exports) {
        if (iequals(resolve_obj(e.cls_idx), "FaceFXAsset") && iequals(e.name.c_str(), export_name)) {
            target_off = e.ser_off;
            target_sz = e.ser_sz;
            found = true;
            break;
        }
    }
    if (!found || target_sz < 64 || target_sz > 16u * 1024u * 1024u) {
        close_fp();
        set_err(out_err, "FaceFXAsset export not found in package");
        return false;
    }

    std::vector<uint8_t> payload(target_sz);
    if (!vpkg.read_at(target_off, payload.data(), target_sz)) {
        close_fp();
        set_err(out_err, "Failed reading FaceFXAsset export chunk");
        return false;
    }

    close_fp();
    return parse_facb(payload.data(), payload.size(), out_lib, out_err);
}

}  // namespace dod3::facefx
