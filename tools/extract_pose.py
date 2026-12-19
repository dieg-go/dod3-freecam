#!/usr/bin/env python3
"""
Extract a full-body + facial pose from a Drakengard 3 UE3 v860 cutscene map (*_SP.umap)
at an arbitrary (possibly fractional) frame and write/update dod3_poses.ini.

Usage:
  python tools/extract_pose.py \
      --char Five \
      --name "Cut06_F69" \
      --map "Sqex03Game/CookedPCConsole/BG10_40_M1040_E0010_SP.umap" \
      --animset AS_M1040_E0010_SP_SS_005 \
      --seq M1040E0010_SS_005_cut06 \
      --frame 68.9 \
      --ref-dlc "DLC/ADDSCENARIO00005/SS_005_DLC_SF.upk" \
      --out "Binaries/Win64/dod3_poses.ini"
"""
import argparse
import math
import os
import struct
import zlib

FACIAL_BONES = {
    "C_LLIP1", "L_LLIP1", "R_LLIP1", "TANGUE", "L_TEETH", "JAW",
    "C_ULIP1", "L_ULIP1", "R_ULIP1", "L_ULIP2", "R_ULIP2",
    "L_LLIP2", "R_LLIP2", "L_MOUTH1", "R_MOUTH1", "U_TEETH",
    "L_CHEEK1", "R_CHEEK1", "L_CHEEK2", "R_CHEEK2",
    "L_NOSE", "R_NOSE",
    "L_BROW1", "L_BROW2", "L_BROW3", "R_BROW1", "R_BROW2", "R_BROW3",
    "L_ELID", "L_LLID", "L_LASH", "R_ELID", "R_LLID", "R_LASH",
    "L_EYE", "R_EYE", "L_LIGHT", "R_LIGHT",
}


class UPKFile:
    def __init__(self, path):
        self.path = path
        self.fp = open(path, 'rb')
        head = self.fp.read(4096)
        pos = 0
        sig, ver_lic, hdr_sz, fslen = struct.unpack_from('<IIIi', head, pos)
        pos += 16
        if sig != 0x9E2A83C1:
            raise ValueError(f"Invalid UE3 signature {hex(sig)} in {path}")
        folder_bytes = fslen if fslen > 0 else (-fslen * 2 if fslen < 0 else 0)
        pos += folder_bytes
        pkg_flags, name_cnt, name_off, exp_cnt, exp_off, imp_cnt, imp_off = struct.unpack_from('<7I', head, pos)
        pos += 28 + 36
        gen_cnt, = struct.unpack_from('<I', head, pos)
        pos += 4 + gen_cnt * 12
        eng_ver, cooker_ver, comp_flags, chunk_cnt = struct.unpack_from('<4I', head, pos)
        pos += 16

        self.compressed = (comp_flags != 0 and chunk_cnt > 0)
        self.chunks = []
        self.loaded = {}
        if self.compressed:
            need = pos + chunk_cnt * 16
            if need > len(head):
                self.fp.seek(0)
                head = self.fp.read(need)
            for i in range(chunk_cnt):
                self.chunks.append(struct.unpack_from('<4I', head, pos + i * 16))

        tbl = self.read_at(name_off, hdr_sz - name_off)

        self.names = []
        npos = 0
        for _ in range(name_cnt):
            slen, = struct.unpack_from('<i', tbl, npos)
            npos += 4
            if slen > 0:
                s = tbl[npos:npos + slen].rstrip(b'\x00').decode('latin1', errors='replace')
                npos += slen
            elif slen < 0:
                s = tbl[npos:npos + (-slen) * 2].decode('utf-16-le', errors='replace').rstrip('\x00')
                npos += (-slen) * 2
            else:
                s = ''
            npos += 8
            self.names.append(s)

        self.imports = []
        ipos = imp_off - name_off
        for _ in range(imp_cnt):
            cp_i, cp_n, cn_i, cn_n, outer, on_i, on_n = struct.unpack_from('<4Ii2I', tbl, ipos)
            ipos += 28
            self.imports.append((self.fmt_name(cn_i, cn_n), outer, self.fmt_name(on_i, on_n)))

        self.exports = []
        epos = exp_off - name_off
        for _ in range(exp_cnt):
            cls_idx, sup_idx, outer, on_i, on_n, arch, fl_lo, fl_hi, ser_sz, ser_off, exp_fl, gcnt = struct.unpack_from(
                '<3i2Ii6I', tbl, epos
            )
            epos += 48 + gcnt * 4 + 20
            self.exports.append({
                'cls_idx': cls_idx,
                'outer': outer,
                'name': self.fmt_name(on_i, on_n),
                'ser_sz': ser_sz,
                'ser_off': ser_off,
            })

    def fmt_name(self, idx, num):
        if idx >= len(self.names):
            return ''
        return f"{self.names[idx]}_{num - 1}" if num > 0 else self.names[idx]

    def resolve(self, ref):
        if ref < 0:
            idx = -ref - 1
            return self.imports[idx][2] if idx < len(self.imports) else ''
        if ref > 0:
            idx = ref - 1
            return self.exports[idx]['name'] if idx < len(self.exports) else ''
        return ''

    def _load_chunk(self, c):
        uoff, usz, coff, csz = c
        if uoff in self.loaded:
            return self.loaded[uoff]
        self.fp.seek(coff)
        raw = self.fp.read(csz)
        csig, blk_sz, tot_comp, tot_uncomp = struct.unpack_from('<4I', raw, 0)
        assert csig == 0x9E2A83C1
        nblk = (tot_uncomp + blk_sz - 1) // blk_sz
        pos = 16
        blks = []
        for _ in range(nblk):
            blks.append(struct.unpack_from('<2I', raw, pos))
            pos += 8
        out = bytearray()
        for bc, bu in blks:
            out.extend(zlib.decompress(raw[pos:pos + bc]))
            pos += bc
        data = bytes(out)
        self.loaded[uoff] = data
        return data

    def read_at(self, off, length):
        if length == 0:
            return b''
        if not self.compressed:
            self.fp.seek(off)
            return self.fp.read(length)
        out = bytearray()
        cur = off
        rem = length
        while rem > 0:
            for c in self.chunks:
                uoff, usz, _, _ = c
                if uoff <= cur < uoff + usz:
                    data = self._load_chunk(c)
                    rel = cur - uoff
                    take = min(rem, len(data) - rel)
                    out.extend(data[rel:rel + take])
                    cur += take
                    rem -= take
                    break
            else:
                raise RuntimeError(f"Offset {cur} not in any chunk")
        return bytes(out)

    def close(self):
        self.fp.close()


def read_ue3_props(u, data, pos=4):
    props = {}
    while pos + 8 <= len(data):
        ni, nn = struct.unpack_from('<2I', data, pos)
        pos += 8
        name = u.fmt_name(ni, nn)
        if name == 'None' or not name:
            break
        ti, tn = struct.unpack_from('<2I', data, pos)
        pos += 8
        ptype = u.fmt_name(ti, tn)
        size, arr_idx = struct.unpack_from('<2I', data, pos)
        pos += 8
        if ptype == 'StructProperty':
            pos += 8
        elif ptype == 'ByteProperty':
            pos += 8
        elif ptype == 'BoolProperty':
            props[name] = data[pos] != 0
            pos += 1
            continue
        val_bytes = data[pos:pos + size]
        pos += size
        if ptype == 'NameProperty' and len(val_bytes) >= 8:
            vi, vn = struct.unpack_from('<2I', val_bytes, 0)
            props[name] = u.fmt_name(vi, vn)
        elif ptype == 'FloatProperty' and len(val_bytes) >= 4:
            props[name] = struct.unpack_from('<f', val_bytes, 0)[0]
        elif ptype == 'IntProperty' and len(val_bytes) >= 4:
            props[name] = struct.unpack_from('<i', val_bytes, 0)[0]
        elif ptype == 'ByteProperty' and len(val_bytes) >= 8:
            vi, vn = struct.unpack_from('<2I', val_bytes, 0)
            props[name] = u.fmt_name(vi, vn)
        elif ptype == 'ArrayProperty':
            props[name] = val_bytes
        else:
            props[name] = (ptype, val_bytes)
    return props, pos


def parse_name_array(u, raw):
    if not raw or len(raw) < 4:
        return []
    cnt, = struct.unpack_from('<I', raw, 0)
    return [u.fmt_name(*struct.unpack_from('<2I', raw, 4 + i * 8)) for i in range(cnt)]


def load_refskeleton(upk_path, mesh_hint=''):
    u = UPKFile(upk_path)
    out = {}
    try:
        mroot = u.names.index('M_ROOT')
        mcenter = u.names.index('M_CENTER')
    except ValueError:
        u.close()
        return out
    pat = struct.pack('<II', mroot, 0)
    for e in u.exports:
        if u.resolve(e['cls_idx']) != 'SkeletalMesh':
            continue
        if mesh_hint and mesh_hint.lower() not in e['name'].lower():
            continue
        raw = u.read_at(e['ser_off'], e['ser_sz'])
        off = raw.find(pat)
        while off != -1:
            for stride in (48, 52, 56, 60, 64, 68, 72, 76, 80):
                if off + stride + 8 <= len(raw) and struct.unpack_from('<II', raw, off + stride) == (mcenter, 0):
                    cnt, = struct.unpack_from('<I', raw, off - 4)
                    for b in range(cnt):
                        bo = off + b * stride
                        ni, nn, fl = struct.unpack_from('<III', raw, bo)
                        qx, qy, qz, qw, px, py, pz = struct.unpack_from('<7f', raw, bo + 12)
                        out[u.fmt_name(ni, nn)] = ((qx, qy, qz, qw), (px, py, pz))
                    u.close()
                    return out
            off = raw.find(pat, off + 4)
    u.close()
    return out


def read_quat_float96now(stream, off):
    x, y, z = struct.unpack_from('<3f', stream, off)
    w2 = 1.0 - (x * x + y * y + z * z)
    w = math.sqrt(w2) if w2 > 0.0 else 0.0
    return (x, y, z, w)


def slerp_xyzw(q0, q1, t):
    dot = q0[0] * q1[0] + q0[1] * q1[1] + q0[2] * q1[2] + q0[3] * q1[3]
    if dot < 0.0:
        q1 = (-q1[0], -q1[1], -q1[2], -q1[3])
        dot = -dot
    if dot > 0.9995:
        q = tuple(q0[i] + t * (q1[i] - q0[i]) for i in range(4))
    else:
        theta = math.acos(min(1.0, dot))
        s = math.sin(theta)
        w0 = math.sin((1.0 - t) * theta) / s
        w1 = math.sin(t * theta) / s
        q = tuple(w0 * q0[i] + w1 * q1[i] for i in range(4))
    n = math.sqrt(sum(c * c for c in q))
    return tuple(c / n for c in q) if n > 1e-8 else (0.0, 0.0, 0.0, 1.0)


def lerp3(p0, p1, t):
    return tuple(p0[i] + t * (p1[i] - p0[i]) for i in range(3))


def extract_pose(map_path, animset_name, seq_name, frame, ref_dlc_path=None, mesh_hint=''):
    ref_demo = load_refskeleton(map_path, mesh_hint)
    ref_dlc = load_refskeleton(ref_dlc_path, '') if ref_dlc_path else {}

    # Compute uniform scale ratio between cutscene skeleton and playable DLC skeleton (e.g. 1.05 for SS_005)
    scale = 1.0
    if 'M_CENTER' in ref_demo and 'M_CENTER' in ref_dlc:
        ld = math.sqrt(sum(c * c for c in ref_demo['M_CENTER'][1]))
        lp = math.sqrt(sum(c * c for c in ref_dlc['M_CENTER'][1]))
        if lp > 1.0 and ld > 1.0:
            scale = ld / lp
    print(f"RefDemo bones={len(ref_demo)}, RefDLC bones={len(ref_dlc)}, scale_ratio={scale:.5f}")

    u = UPKFile(map_path)
    as_idx = None
    for i, e in enumerate(u.exports):
        if u.resolve(e['cls_idx']) == 'AnimSet' and e['name'].lower() == animset_name.lower():
            as_idx = i
            break
    if as_idx is None:
        raise RuntimeError(f"AnimSet {animset_name} not found in {map_path}")

    raw_as = u.read_at(u.exports[as_idx]['ser_off'], u.exports[as_idx]['ser_sz'])
    props_as, _ = read_ue3_props(u, raw_as, 4)
    track_bones = parse_name_array(u, props_as.get('TrackBoneNames', b''))

    seq_data = None
    for j, e in enumerate(u.exports):
        if u.resolve(e['cls_idx']) == 'AnimSequence' and e['outer'] == as_idx + 1:
            raw = u.read_at(e['ser_off'], e['ser_sz'])
            props, ep = read_ue3_props(u, raw, 4)
            if str(props.get('SequenceName', '')).lower() == seq_name.lower():
                seq_data = (props, raw, ep)
                break
    u.close()

    if seq_data is None:
        raise RuntimeError(f"AnimSequence {seq_name} not found in {animset_name}")

    props, raw, ep = seq_data
    nframes = int(props.get('NumFrames', 1))
    rot_fmt = props.get('RotationCompressionFormat', 'ACF_None')
    trans_fmt = props.get('TranslationCompressionFormat', 'ACF_None')
    if rot_fmt != 'ACF_Float96NoW' or trans_fmt != 'ACF_None':
        raise RuntimeError(f"Unsupported compression formats: rot={rot_fmt}, trans={trans_fmt}")

    cto = props['CompressedTrackOffsets']
    cnt, = struct.unpack_from('<I', cto, 0)
    offs = struct.unpack_from(f'<{cnt}i', cto, 4)
    n_raw, n_comp = struct.unpack_from('<2I', raw, ep)
    assert n_raw == 0
    stream = raw[ep + 8:ep + 8 + n_comp]

    f_clamped = max(0.0, min(float(nframes - 1), frame))
    f0 = int(math.floor(f_clamped))
    f1 = min(nframes - 1, f0 + 1)
    alpha = f_clamped - f0

    entries = []
    for bi, bname in enumerate(track_bones):
        # Skip M_ROOT so the character stays anchored at their in-game ground position
        if bname.upper() == 'M_ROOT':
            continue
        # If we have a playable DLC skeleton, only keep bones that exist on it
        if ref_dlc and bname not in ref_dlc:
            continue

        t_off, t_cnt, r_off, r_cnt = offs[bi * 4:bi * 4 + 4]

        # Sample rotation (ACF_Float96NoW)
        if r_cnt <= 1:
            q_anim = read_quat_float96now(stream, r_off)
        else:
            q0 = read_quat_float96now(stream, r_off + min(f0, r_cnt - 1) * 12)
            q1 = read_quat_float96now(stream, r_off + min(f1, r_cnt - 1) * 12)
            q_anim = slerp_xyzw(q0, q1, alpha)

        # UE3 child bone (bi > 0) convention: FBoneAtom::rot = conjugate(AnimQuat) = (-x, -y, -z, +w)
        if bi > 0:
            q_ue = (-q_anim[0], -q_anim[1], -q_anim[2], q_anim[3])
        else:
            q_ue = q_anim

        # Facial bones also get translation delta relative to demo RefSkeleton, scaled to playable rig
        is_facial = bname.upper() in FACIAL_BONES
        dp_ue = None
        if is_facial and bname in ref_demo:
            if t_cnt <= 1:
                p_anim = struct.unpack_from('<3f', stream, t_off)
            else:
                p0 = struct.unpack_from('<3f', stream, t_off + min(f0, t_cnt - 1) * 12)
                p1 = struct.unpack_from('<3f', stream, t_off + min(f1, t_cnt - 1) * 12)
                p_anim = lerp3(p0, p1, alpha)
            rp = ref_demo[bname][1]
            dp = ((p_anim[0] - rp[0]) / scale, (p_anim[1] - rp[1]) / scale, (p_anim[2] - rp[2]) / scale)
            if math.sqrt(dp[0] ** 2 + dp[1] ** 2 + dp[2] ** 2) > 1e-4:
                dp_ue = dp

        entries.append((bname, q_ue, dp_ue))

    return entries


def upsert_pose_ini(out_path, char_key, pose_name, entries):
    header = f"[{char_key}:{pose_name}]"
    lines = []
    if os.path.exists(out_path):
        with open(out_path, 'r', encoding='utf-8') as f:
            skip = False
            for line in f:
                s = line.strip()
                if s.startswith('[') and s.endswith(']'):
                    skip = (s.lower() == header.lower())
                if not skip:
                    lines.append(line)
        while lines and lines[-1].strip() == '':
            lines.pop()
        if lines:
            lines.append('\n')
    else:
        lines.append("# Drakengard 3 Photo Mode - Full-Body Cutscene Poses\n")
        lines.append("# Format: [CharacterKey:PoseName]\n")
        lines.append("# BoneName = qx qy qz qw [dp_x dp_y dp_z]  (UE3 FBoneAtom local space)\n\n")

    lines.append(f"{header}\n")
    for bname, q, dp in entries:
        if dp is not None:
            lines.append(
                f"{bname} = {q[0]:.6f} {q[1]:.6f} {q[2]:.6f} {q[3]:.6f} {dp[0]:.4f} {dp[1]:.4f} {dp[2]:.4f}\n"
            )
        else:
            lines.append(f"{bname} = {q[0]:.6f} {q[1]:.6f} {q[2]:.6f} {q[3]:.6f}\n")
    lines.append("\n")

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, 'w', encoding='utf-8') as f:
        f.writelines(lines)
    print(f"Wrote {len(entries)} bones for {header} -> {out_path}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--char', required=True)
    ap.add_argument('--name', required=True)
    ap.add_argument('--map', required=True)
    ap.add_argument('--animset', required=True)
    ap.add_argument('--seq', required=True)
    ap.add_argument('--frame', type=float, required=True)
    ap.add_argument('--ref-dlc', default='')
    ap.add_argument('--mesh-hint', default='')
    ap.add_argument('--out', required=True)
    args = ap.parse_args()

    entries = extract_pose(args.map, args.animset, args.seq, args.frame, args.ref_dlc or None, args.mesh_hint)
    upsert_pose_ini(args.out, args.char, args.name, entries)


if __name__ == '__main__':
    main()
