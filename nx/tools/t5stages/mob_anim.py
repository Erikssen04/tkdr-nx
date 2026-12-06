#!/usr/bin/env python3
"""claude-s2 E11b: decode the Tekken 0x64 motion format used by the T5 stage crowd ("mob") and pose/skin a mob model.
Read-only on the game files; `view` writes a PNG (keep it out of git: scratchpad or local/).

Format (decoder transcribed from TDR PSP f_089B5D8C + bit reader f_089B667C, build/gen/funcs_023.c; TDR's own motions
use the same format, so the PSP code is the reference):
  set (bank sub 0): u16 0x64, u16 n_motions, u16 n_ch, u16 desc[n_ch], u32 offsets[n_motions] (4-aligned)
      desc 0xb = translation channel (raw floats), 4..7 = rotation channel (int16, 2*pi/65536 rad)
  motion: u16 frames, s8 sh_rot, s8 sh_raw, u16 n_raw, f32 scale[n_raw],
      per channel the frame-0 vec3: raw = 3 f32, rotation = 3 s16 (q = v >> sh_rot);
      u32 block_off[ceil((frames-1)/16)] (relative to this table): frames 1.. in blocks of 16;
      per block, per channel, per axis: a byte-aligned MSB-first bit stream: u6 byte length, then values with a 4-bit
      prefix (0: 0; 1..12: n bits + bias; 13: s16; 14: u4 = repeat previous prefix; 15: end). First value = offset from
      frame 0, the next ones are second-order deltas (vel += d; q += vel).
      out: rotation = (q << sh_rot) * 2pi/65536, translation = base + (q << sh_raw) * scale[k].
  Rotation channel (x, y, z) is AXIS-ANGLE: axis = Ry(y) Rx(x) (0,0,1), angle z (TDR f_089B6974, VFPU, checked by running
      it with the runtime's VFPU interpreter). Hinge channels (desc 6) carry only z.
  Mob skeleton (pack item 12, 18 bones; local frames ZYX euler: R = Rz Ry Rx) <- motion channels with the u16 table at
      T5 EBOOT VA 0x100208F0: [3,4,5,7,9..22]; root position = channel 1 (channel 0 = root motion on the floor).
      Applied as W_bone = W_parent * Rot(axis, -angle) (row-vector convention of the PSP/PS3 code: angle negated),
      replacing the rest rotation. Checked visually (feet on the floor, coherent cheering poses) on Urban Jungle.

Usage:
  python -B mob_anim.py --eboot EBOOT.elf --data T55DATA1.BIN --stage 3 frames  --bank 0 --motion 0
  python -B mob_anim.py --eboot EBOOT.elf --data T55DATA1.BIN --stage 3 view --model 0 --bank 0 --motion 0 \
      --frames 0,30 --out <scratchpad>/mob.png
"""
import argparse
import math
import os
import struct
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import extract as X  # noqa: E402
import mob_probe as P  # noqa: E402

ANG = 2 * math.pi / 65536  # TDR EBOOT 0x08B3679C
MOB_MAP = [3, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22]
# T5 EBOOT VA 0x100208F0 (u16[18]) reads [3,4,5,7,9..22], but channel 7 is the Tekken NECK: on the mob head (bone 3) it
# bends the face ~120 deg away from its rest pose (distorted faces seen on console, E11c). Channel 8 (head) stays within
# 20 deg (median) / 47 deg (max) of the rest pose over the Urban Jungle motions. claude-s2 E11c-b.
ROOT_POS_CH = 1


# ---------------------------------------------------------------- motion decoding

class Bits:
    CODES = {0: (0, 0), 1: (2, 1), 2: (2, -4), 3: (4, 5), 4: (4, -20), 5: (6, 21), 6: (6, -84), 7: (8, 85),
             8: (8, -340), 9: (10, 341), 10: (10, -1364), 11: (12, 1365), 12: (12, -5460), 13: (16, 0), 15: (99, 0)}

    def __init__(self, b):
        self.b, self.p, self.acc, self.cnt = b, 0, 0, 0
        self.rep, self.nb, self.bias = 0, 0, 0  # (nb, bias) persist across streams, like the PSP globals

    def seek(self, p):
        self.p, self.acc, self.cnt = p, 0, 0

    def take(self, n):
        while self.cnt < n:
            self.acc = ((self.acc << 8) | self.b[self.p]) & 0xFFFFFFFF
            self.p += 1
            self.cnt += 8
        self.cnt -= n
        v = (self.acc >> self.cnt) & 0xFFFF
        self.acc &= ~(0xFFFFFFFF << self.cnt) & 0xFFFFFFFF
        return v

    def value(self, reset):
        if reset:
            self.rep = 0
        if self.rep:
            self.rep -= 1
        else:
            code = self.take(4)
            if code == 14:
                self.rep = self.take(4) - 1
            else:
                self.nb, self.bias = self.CODES[code]
        if self.nb == 0:
            return 0
        if self.nb == 99:
            return None
        v = self.take(self.nb)
        if self.nb == 16 and v >= 0x8000:
            v -= 0x10000
        return v + self.bias


def s16(v):
    v &= 0xFFFF
    return v - 0x10000 if v >= 0x8000 else v


def is_rot(d):
    return 4 <= d <= 7


def motion_set(m):
    typ, n, nb = struct.unpack_from("<3H", m, 0)
    if typ != 0x64:
        raise RuntimeError(f"not a 0x64 motion set (0x{typ:x})")
    desc = list(struct.unpack_from(f"<{nb}H", m, 6))
    offs = list(struct.unpack_from(f"<{n}I", m, (6 + 2 * nb + 3) & ~3))
    return desc, offs


def mot_index(offs, mot):
    """Motion index inside its bank. Poolside id 73 asks for 15 in a bank of 5 motions: fall back to motion 0 (claude-s2 E11e)."""
    i = mot % 10
    return i if i < len(offs) else 0


def motion_frames(m, off):
    return struct.unpack_from("<H", m, off)[0]


def decode(m, off, desc, frame):
    """Channel values at `frame`: rotation channels (x, y, angle) in radians, translation channels raw."""
    N = len(desc)
    frames, = struct.unpack_from("<H", m, off)
    sh_rot, sh_raw = struct.unpack_from("<bb", m, off + 2)
    nraw, = struct.unpack_from("<H", m, off + 4)
    frame = max(0, min(frame, frames - 1))
    scales = struct.unpack_from(f"<{nraw}f", m, off + 6)
    p = off + 6 + 4 * nraw
    out, q = [None] * N, [[0, 0, 0] for _ in range(N)]
    for k in range(N):
        if is_rot(desc[k]):
            a = struct.unpack_from("<3h", m, p); p += 6
            out[k] = [v * ANG for v in a]
            q[k] = [s16(v >> sh_rot) for v in a]
        else:
            out[k] = list(struct.unpack_from("<3f", m, p)); p += 12
    if frame == 0:
        return out
    tab = p
    blk, n = (frame - 1) >> 4, (frame - 1) & 15
    p = tab + struct.unpack_from("<I", m, tab + 4 * blk)[0]
    br, ri = Bits(m), 0
    for k in range(N):
        for ax in range(3):
            br.seek(p)
            nbytes = br.take(6)
            q[k][ax] = s16(q[k][ax] + br.value(True))
            vel = 0
            for _ in range(n):
                d = br.value(False)
                if d is None:
                    break
                vel += d
                q[k][ax] = s16(q[k][ax] + vel)
            if is_rot(desc[k]):
                out[k][ax] = (q[k][ax] << sh_rot) * ANG
            else:
                out[k][ax] = out[k][ax] + (q[k][ax] << sh_raw) * scales[ri]
            p += nbytes
        if not is_rot(desc[k]):
            ri += 1
    return out


def bank_set(meta, bank):
    o, s = P.container(meta)[bank]
    b = meta[o:o + s]
    so, ss = P.container(b)[0]
    return b[so:so + ss]


# ---------------------------------------------------------------- skeleton and pose

def _rx(t):
    c, s = math.cos(t), math.sin(t)
    return np.array([[1, 0, 0], [0, c, -s], [0, s, c]])


def _ry(t):
    c, s = math.cos(t), math.sin(t)
    return np.array([[c, 0, s], [0, 1, 0], [-s, 0, c]])


def _rz(t):
    c, s = math.cos(t), math.sin(t)
    return np.array([[c, -s, 0], [s, c, 0], [0, 0, 1]])


def rest_rot(e):
    return _rz(e[2]) @ _ry(e[1]) @ _rx(e[0])


def chan_rot(e):
    ax = _ry(e[1]) @ _rx(e[0]) @ np.array([0, 0, 1.0])
    a = -e[2]
    K = np.array([[0, -ax[2], ax[1]], [ax[2], 0, -ax[0]], [-ax[1], ax[0], 0]])
    return np.eye(3) + math.sin(a) * K + (1 - math.cos(a)) * K @ K


def skeleton(pack, k):
    cont = P.item(pack, 12)
    so, ss = P.container(cont)[k]
    b = cont[so:so + ss]
    ao, asz = P.container(b)[0]
    a = b[ao:ao + asz]
    _w0, nb = struct.unpack_from("<HH", a, 0)
    sc, = struct.unpack_from("<f", a, 4)
    po, to, ro = struct.unpack_from("<3I", a, 8)
    par = struct.unpack_from(f"<{nb}i", a, po)
    T = [struct.unpack_from("<3f", a, to + 12 * i) for i in range(nb)]
    R = [struct.unpack_from("<3f", a, ro + 12 * i) for i in range(nb)]
    return sc, list(par), T, R


def world(par, T, rots, root):
    W, Pp = [None] * len(par), [None] * len(par)
    for i in range(len(par)):
        W[i] = rots[i] if par[i] < 0 else W[par[i]] @ rots[i]
        Pp[i] = np.array(root) if par[i] < 0 else Pp[par[i]] + W[par[i]] @ np.array(T[i])
    return W, Pp


def bind_pose(skel):
    _sc, par, T, R = skel
    return world(par, T, [rest_rot(r) for r in R], T[0])


MOB_MAP_LO = MOB_MAP[:12] + [17, 18, 20, 21]  # E11c: 16-bone low-detail skeleton (legs without foot): deduced
# visually (same pose as the 18-bone model); MOB_MAP[:16] bends one leg wrong. No such table found in the EBOOT.


def motion_pose(skel, chans):
    _sc, par, T, _R = skel
    mp = {18: MOB_MAP, 16: MOB_MAP_LO}.get(len(par))
    if mp is None:
        raise RuntimeError(f"skeleton of {len(par)} bones: only the 18/16-bone human mappings are known")
    return world(par, T, [chan_rot(chans[mp[i]]) for i in range(len(par))], chans[ROOT_POS_CH])


# ---------------------------------------------------------------- skinned model

def load_model(pack, k):
    cont = P.item(pack, 10)
    so, ss = P.container(cont)[k]
    ndp = cont[so:so + ss]
    _m, _f, _v, ng, _bs, _be, ps0, psz, vsz, _vasz = struct.unpack_from(">4sIHHHHIIII", ndp, 0)
    pb = ps0 + 0x30
    vab = pb + psz + vsz
    V, B, Wt, tris = [], [], [], []
    for g in range(ng):
        _pbone, pcnt, poff = struct.unpack_from(">hHI", ndp, 0x30 + g * 0x30 + 0x28)
        for pi in range(pcnt):
            q = poff + pi * 0x30
            ps, _vs, vas, vcnt, vtype, _uvsz = struct.unpack_from(">IIIHBB", ndp, q)
            icnt, iflag = struct.unpack_from(">HB", ndp, q + 0x20)
            if vtype != 0x11:
                raise RuntimeError(f"vtype 0x{vtype:x}: expected skinned 0x11")
            base = len(V)
            for vi in range(vcnt):  # vadd: f32 pos[4], normal[4], u32 bone[4], f32 weight[4] (bind pose, world space)
                f = struct.unpack_from(">4f4f4I4f", ndp, vab + vas + vi * 64)
                V.append(f[0:3]); B.append(f[8:12]); Wt.append(f[12:16])
            idx = struct.unpack_from(f">{icnt}H", ndp, pb + ps)
            if iflag & 0x40:
                tris += [(base + idx[i], base + idx[i + 1], base + idx[i + 2]) for i in range(0, icnt - 2, 3)]
            else:
                st = []
                for x in idx:
                    if x == 0xFFFF:
                        st = []
                        continue
                    st.append(x)
                    if len(st) >= 3 and len(set(st[-3:])) == 3:
                        a, b, c = st[-3:]
                        tris.append((base + a, base + b, base + c) if len(st) & 1 else (base + b, base + a, base + c))
    return np.array(V), np.array(B), np.array(Wt), tris


def skin(V, B, Wt, bind, pose, N=None):
    """Linear blend skinning from the bind (T) pose; with N also returns the skinned unit normals."""
    (Wb, Pb), (W, Pp) = bind, pose
    out = np.zeros_like(V)
    nout = None if N is None else np.zeros_like(N)
    for j in range(len(W)):
        Mj = W[j] @ Wb[j].T
        vj = (V - Pb[j]) @ Mj.T + Pp[j]
        nj = None if N is None else N @ Mj.T
        for s in range(4):
            sel = B[:, s] == j
            out[sel] += Wt[sel, s:s + 1] * vj[sel]
            if nj is not None:
                nout[sel] += Wt[sel, s:s + 1] * nj[sel]
    if N is None:
        return out
    ln = np.linalg.norm(nout, axis=1, keepdims=True)
    return out, nout / np.where(ln > 0, ln, 1)


# ---------------------------------------------------------------- E11c: bake the crowd into the T5ST geometry

MOB_STAGES = {3, 13}  # Urban Jungle, Poolside (E11e; same 18/16-bone skeletons and 23 channels); Polar, Hell's Gate untested
MOB_LIGHT = np.array([0.3, 0.8, 0.5]) / np.linalg.norm([0.3, 0.8, 0.5])


def pos_records(pack):
    b = P.item(pack, 13)
    if b[:3] != b"POS":
        return []
    n, off = struct.unpack_from("<II", b, 0x48)
    out = []
    for r in range(n):
        o = off + r * 0x70
        out.append({"M": struct.unpack_from("<16f", b, o), "scale": struct.unpack_from("<3f", b, o + 0x50),
                    "id": struct.unpack_from("<i", b, o + 0x60)[0], "mot": struct.unpack_from("<i", b, o + 0x64)[0],
                    "type": struct.unpack_from("<i", b, o + 0x68)[0], "model": struct.unpack_from("<i", b, o + 0x6C)[0]})
    return out


def bake_mob(pack, meta, gidx_to_idx, verts, indices, submeshes, layer=1, parse_material=None, unpack_half=None):
    """Append every POS crowd member, posed in one frame of its motion and placed in world space, as static geometry
    (bone -1). Frame = (id * 17) % frames so neighbours sharing a motion are out of step. Vertex colour = simple
    lambert from the skinned normal (the stage lighting is baked in the other meshes; 128 = 1.0)."""
    cont = P.item(pack, 10)
    slots = P.container(cont)
    stats = {"n": 0, "v": 0, "t": 0}
    cache = {}
    for rec in pos_records(pack):
        k, mot = rec["model"], rec["mot"]
        if rec["type"] != 0 or not (0 <= k < len(slots)) or not slots[k][1]:
            continue
        if k not in cache:
            so, ss = slots[k]
            ndp = cont[so:so + ss]
            skel = skeleton(pack, k)
            cache[k] = (ndp, skel, bind_pose(skel), load_model_full(ndp, unpack_half))
        ndp, skel, bind, (V, N, B, Wt, UV, groups) = cache[k]
        m = bank_set(meta, mot // 10)
        desc, offs = motion_set(m)
        off = offs[mot_index(offs, mot)]
        frame = (rec["id"] * 17) % motion_frames(m, off)
        Vs, Ns = skin(V, B, Wt, bind, motion_pose(skel, decode(m, off, desc, frame)), N)
        Vs = Vs * skel[0]  # skeleton scale (0.95..0.96), feet stay on the floor
        M = rec["M"]
        R = np.array([[M[0], M[1], M[2]], [M[4], M[5], M[6]], [M[8], M[9], M[10]]])
        Vw = Vs @ R + np.array(M[12:15])  # row vector * matrix (like the MIF)
        Nw = Ns @ R
        Nw /= np.maximum(np.linalg.norm(Nw, axis=1, keepdims=True), 1e-6)
        shade = 128 * (0.55 + 0.45 * np.clip(Nw @ MOB_LIGHT, 0, 1))
        base = len(verts)
        lb = (layer & 0xFF) | (0xFF << 8)  # bone -1
        for i in range(len(Vw)):
            c = int(shade[i])
            verts.append((float(Vw[i, 0]), float(Vw[i, 1]), float(Vw[i, 2]), UV[i][0], UV[i][1], UV[i][0], UV[i][1],
                          c, c, c, 255, lb))
        names_base = groups["names_base"]
        for g in groups["polys"]:
            first = len(indices)
            indices.extend(base + t for tri in g["tris"] for t in tri)
            submeshes.append({"layer": layer, "bone": -1, "baked": False, "uvsz": g["uvsz"],
                              "mat": parse_material(ndp, g["mat0"], names_base, gidx_to_idx),
                              "first_index": first, "index_count": len(indices) - first})
        stats["n"] += 1
        stats["v"] += len(Vw)
        stats["t"] += sum(len(g["tris"]) for g in groups["polys"])
    return stats


def load_model_full(ndp, unpack_half):
    """load_model + normals, UV0 (main buffer: 4 B per vertex = half u, half v for vtype 0x11 / uvsz 0x10) and the
    per-polygon triangle lists and materials."""
    _m, _f, _v, ng, _bs, _be, ps0, psz, vsz, vasz = struct.unpack_from(">4sIHHHHIIII", ndp, 0)
    pb = ps0 + 0x30
    vb = pb + psz
    vab = vb + vsz
    V, N, B, Wt, UV, polys = [], [], [], [], [], []
    for g in range(ng):
        _pbone, pcnt, poff = struct.unpack_from(">hHI", ndp, 0x30 + g * 0x30 + 0x28)
        for pi in range(pcnt):
            q = poff + pi * 0x30
            ps, vs, vas, vcnt, vtype, uvsz = struct.unpack_from(">IIIHBB", ndp, q)
            mat0, = struct.unpack_from(">I", ndp, q + 0x10)
            icnt, iflag = struct.unpack_from(">HB", ndp, q + 0x20)
            if vtype != 0x11 or uvsz != 0x10:
                raise RuntimeError(f"mob vertex format vtype 0x{vtype:x} uvsz 0x{uvsz:x}: expected 0x11/0x10")
            base = len(V)
            for vi in range(vcnt):
                f = struct.unpack_from(">4f4f4I4f", ndp, vab + vas + vi * 64)
                V.append(f[0:3]); N.append(f[4:7]); B.append(f[8:12]); Wt.append(f[12:16])
                hu, hv = struct.unpack_from(">HH", ndp, vb + vs + vi * 4)
                UV.append((unpack_half(hu), unpack_half(hv)))
            idx = struct.unpack_from(f">{icnt}H", ndp, pb + ps)
            tris = []
            if iflag & 0x40:
                tris = [(base + idx[i], base + idx[i + 1], base + idx[i + 2]) for i in range(0, icnt - 2, 3)]
            else:
                st = []
                for x in idx:
                    if x == 0xFFFF:
                        st = []
                        continue
                    st.append(x)
                    if len(st) >= 3 and len(set(st[-3:])) == 3:
                        a, b, c = st[-3:]
                        tris.append((base + a, base + b, base + c) if len(st) & 1 else (base + b, base + a, base + c))
            polys.append({"tris": tris, "mat0": mat0, "uvsz": uvsz})
    if len(V) * 4 > vsz or vsz - len(V) * 4 >= 16:  # 4 B per vertex, padded to 16
        raise RuntimeError(f"mob main vertex buffer {vsz} B vs 4 B x {len(V)} vertices")
    return (np.array(V), np.array(N), np.array(B), np.array(Wt), UV,
            {"polys": polys, "names_base": vab + vasz})


def render(Vs, tris, side, size=360, span=2600):
    from PIL import Image, ImageDraw
    img = Image.new("RGB", (size, size), (235, 235, 240))
    d = ImageDraw.Draw(img)
    P3 = np.stack([Vs[:, 2], Vs[:, 1], -Vs[:, 0]], 1) if side else Vs.copy()
    L = np.array([0.3, 0.5, 0.8]) / np.linalg.norm([0.3, 0.5, 0.8])
    sx = lambda x: size / 2 + x * size / span  # noqa: E731
    sy = lambda y: size - 10 - y * size / span  # noqa: E731
    for t in sorted(tris, key=lambda t: P3[list(t), 2].mean()):
        a, b, c = P3[list(t)]
        n = np.cross(b - a, c - a)
        nn = np.linalg.norm(n)
        if nn:
            g = int(60 + 170 * abs(n @ L) / nn)
            d.polygon([(sx(p[0]), sy(p[1])) for p in (a, b, c)], fill=(g, int(g * 0.85), int(g * 0.7)))
    d.line([(0, sy(0)), (size, sy(0))], fill=(0, 120, 0))
    return img


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--eboot", required=True)
    ap.add_argument("--data", required=True)
    ap.add_argument("--stage", type=int, required=True)
    ap.add_argument("what", choices=["frames", "view"])
    ap.add_argument("--bank", type=int, default=0)
    ap.add_argument("--motion", type=int, default=0)
    ap.add_argument("--model", type=int, default=0)
    ap.add_argument("--frames", default="0")
    ap.add_argument("--out")
    a = ap.parse_args()
    toc = X.T5_STAGES[a.stage][0]
    m = bank_set(X.read_toc_entry(a.eboot, a.data, toc - 2), a.bank)
    desc, offs = motion_set(m)
    off = offs[a.motion]
    if a.what == "frames":
        for f in [int(x) for x in a.frames.split(",")]:
            ch = decode(m, off, desc, f)
            print(f"f{f}: " + " ".join(
                f"{k}:({ch[k][0]:.0f},{ch[k][1]:.0f},{ch[k][2]:.0f})" if not is_rot(desc[k]) else
                f"{k}:({math.degrees(ch[k][0]):.0f},{math.degrees(ch[k][1]):.0f},{math.degrees(ch[k][2]):.0f})"
                for k in range(len(desc))))
        return
    from PIL import Image
    pack = X.read_toc_entry(a.eboot, a.data, toc)
    skel = skeleton(pack, a.model)
    V, B, Wt, tris = load_model(pack, a.model)
    bind = bind_pose(skel)
    tiles = []
    for f in [None] + [int(x) for x in a.frames.split(",")]:
        Vs = V if f is None else skin(V, B, Wt, bind, motion_pose(skel, decode(m, off, desc, f)))
        tiles += [render(Vs, tris, False), render(Vs, tris, True)]
    sheet = Image.new("RGB", (360 * len(tiles), 360), (255, 255, 255))
    for i, t in enumerate(tiles):
        sheet.paste(t, (360 * i, 0))
    sheet.save(a.out)
    print(f"{a.out}: modelo {a.model} ({len(V)} vertices, {len(tris)} tris), banco {a.bank} mov {a.motion} "
          f"({motion_frames(m, off)} fotogramas)")


if __name__ == "__main__":
    main()


# ---------------------------------------------------------------- E11d: animated crowd file (stage_SS.mob, T5MB v1)
# Read by runtime/gpu/t5mob.c. Little endian. GPU skinning: the runtime rebuilds every instance's bone matrices per
# frame from the precomputed per-frame local poses (root position + one quaternion per motion slot) and uploads them
# to a float texture; vertices carry global matrix indices (instance base + bone).
#   hdr      : "T5MB", u32 version=1, stage, n_models, n_motions, n_insts, n_verts, n_idx, n_draws, n_pose_floats
#   model    : u32 n_bones, i32 parent[18], u8 slot[18], u8 pad[2], f32 T[18][3], f32 invbind[18][12]   (1176 B)
#   motion   : u32 n_frames, u32 pose_off (float index; per frame 3 + 4*18 floats)
#   inst     : u32 model, motion, frame_ofs, mat_base, f32 M[12] (3x4, rows = world x/y/z: rot*scale | T)
#   draw     : u32 first_index, index_count, i16 tex, u8 wrap_s, wrap_t, u8 cull, u8 aref, u16 pad
#   vert     : f32 pos[3] (bind pose), f32 uv[2], i16 nrm[4] (snorm, bind pose), u16 mat[4], u8 w[4]   (40 B)
#   idx      : u32[n_idx];  pose: f32[n_pose_floats]
T5MB_VERSION = 1
MOB_SLOTS = 18
POSE_FLOATS = 3 + 4 * MOB_SLOTS


def chan_quat(e):
    """Same rotation as chan_rot(e), as a quaternion (x, y, z, w)."""
    ax = _ry(e[1]) @ _rx(e[0]) @ np.array([0, 0, 1.0])
    h = -e[2] * 0.5
    s = math.sin(h)
    return (ax[0] * s, ax[1] * s, ax[2] * s, math.cos(h))


def quat_mat(q):
    x, y, z, w = q
    return np.array([[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                     [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                     [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]])


def _compose(a, b):
    """3x4 affine a * b."""
    return np.hstack([a[:, :3] @ b[:, :3], (a[:, :3] @ b[:, 3] + a[:, 3]).reshape(3, 1)])


def build_mob(pack, meta, gidx_to_idx, parse_material, unpack_half):
    """Returns the T5MB pieces for every POS crowd member of type 0."""
    cont = P.item(pack, 10)
    slots = P.container(cont)
    models, model_of, motions, motion_of, insts = [], {}, [], {}, []
    verts, idx, groups, pose = [], [], {}, []
    mat_base = 0
    for rec in pos_records(pack):
        k, mot = rec["model"], rec["mot"]
        if rec["type"] != 0 or not (0 <= k < len(slots)) or not slots[k][1]:
            continue
        so, ss = slots[k]
        ndp = cont[so:so + ss]
        if k not in model_of:
            skel = skeleton(pack, k)
            nb = len(skel[1])
            mp = {18: list(range(18)), 16: list(range(12)) + [12, 13, 15, 16]}[nb]  # slot = index into MOB_MAP
            Wb, Pb = bind_pose(skel)
            inv = [np.hstack([Wb[j].T, (-Wb[j].T @ Pb[j]).reshape(3, 1)]) for j in range(nb)]
            model_of[k] = len(models)
            models.append({"k": k, "skel": skel, "slot": mp, "inv": inv, "geo": load_model_full(ndp, unpack_half),
                           "ndp": ndp})
        mdl = models[model_of[k]]
        if mot not in motion_of:
            m = bank_set(meta, mot // 10)
            desc, offs = motion_set(m)
            off = offs[mot_index(offs, mot)]
            nf = motion_frames(m, off)
            motion_of[mot] = len(motions)
            motions.append((nf, len(pose)))
            for f in range(nf):
                ch = decode(m, off, desc, f)
                pose.extend(ch[ROOT_POS_CH])
                for s_ in range(MOB_SLOTS):
                    pose.extend(chan_quat(ch[MOB_MAP[s_]]))
        nf = motions[motion_of[mot]][0]
        sc = mdl["skel"][0]
        M = rec["M"]
        R = np.array([[M[0], M[1], M[2]], [M[4], M[5], M[6]], [M[8], M[9], M[10]]])
        inst_m = np.hstack([sc * R.T, np.array(M[12:15]).reshape(3, 1)])  # row vector v*s*R + T == (s R^T) v + T
        insts.append({"model": model_of[k], "motion": motion_of[mot], "frame_ofs": (rec["id"] * 17) % nf,
                      "mat_base": mat_base, "M": inst_m, "id": rec["id"]})
        V, N, B, Wt, UV, gr = mdl["geo"]
        base = len(verts)
        for i in range(len(V)):
            w = [max(0, min(255, int(round(x * 255)))) for x in Wt[i]]
            w[int(np.argmax(Wt[i]))] += 255 - sum(w)  # weights sum exactly to 255
            n = N[i] / max(np.linalg.norm(N[i]), 1e-6)
            verts.append((V[i], UV[i], [int(round(c * 32767)) for c in n] + [0],
                          [mat_base + int(b) for b in B[i]], w))
        for g in gr["polys"]:
            mat = parse_material(mdl["ndp"], g["mat0"], gr["names_base"], gidx_to_idx)
            t0 = mat["texs"][0] if mat["texs"] else {"idx": -1, "ws": 1, "wt": 1}
            key = (t0["idx"], t0["ws"], t0["wt"], 1 if mat["cull"] else 0, mat["aref"] if mat["atest"] else 0)
            groups.setdefault(key, []).extend(base + t for tri in g["tris"] for t in tri)
        mat_base += len(mdl["skel"][1])
    draws = []
    for key, ix in sorted(groups.items()):
        draws.append((len(idx), len(ix)) + key)
        idx.extend(ix)
    return {"models": models, "motions": motions, "insts": insts, "verts": verts, "idx": idx, "draws": draws,
            "pose": pose, "n_mats": mat_base}


def write_mob(path, stage_id, mb):
    out = bytearray()
    out += b"T5MB" + struct.pack("<9I", T5MB_VERSION, stage_id, len(mb["models"]), len(mb["motions"]),
                                 len(mb["insts"]), len(mb["verts"]), len(mb["idx"]), len(mb["draws"]), len(mb["pose"]))
    for mdl in mb["models"]:
        par = mdl["skel"][1]
        T = mdl["skel"][2]
        nb = len(par)
        par18 = list(par) + [-1] * (18 - nb)
        slot18 = list(mdl["slot"]) + [0] * (18 - nb)
        T18 = [list(t) for t in T] + [[0.0, 0.0, 0.0]] * (18 - nb)
        inv18 = [list(m.reshape(-1)) for m in mdl["inv"]] + [[0.0] * 12] * (18 - nb)
        out += struct.pack("<I18i18B2x", nb, *par18, *slot18)
        out += struct.pack("<54f", *[c for t in T18 for c in t])
        out += struct.pack("<216f", *[c for m in inv18 for c in m])
    for nf, po in mb["motions"]:
        out += struct.pack("<2I", nf, po)
    for it in mb["insts"]:
        out += struct.pack("<4I12f", it["model"], it["motion"], it["frame_ofs"], it["mat_base"],
                           *it["M"].reshape(-1))
    for d in mb["draws"]:
        out += struct.pack("<2Ih4BH", d[0], d[1], d[2], d[3], d[4], d[5], d[6], 0)
    for p, uv, n, b, w in mb["verts"]:
        out += struct.pack("<5f4h4H4B", float(p[0]), float(p[1]), float(p[2]), uv[0], uv[1], *n, *b, *w)
    out += struct.pack(f"<{len(mb['idx'])}I", *mb["idx"])
    out += struct.pack(f"<{len(mb['pose'])}f", *mb["pose"])
    with open(path, "wb") as f:
        f.write(out)
    return len(out)


def mob_reference(mb, inst_i, tick):
    """Python twin of the runtime (t5mob.c): skinned world positions of one instance at a global tick."""
    it = mb["insts"][inst_i]
    mdl = mb["models"][it["model"]]
    nf, po = mb["motions"][it["motion"]]
    f = (it["frame_ofs"] + tick) % nf
    p = mb["pose"][po + f * POSE_FLOATS: po + (f + 1) * POSE_FLOATS]
    par, T = mdl["skel"][1], mdl["skel"][2]
    Wd = []
    for b in range(len(par)):
        s_ = mdl["slot"][b]
        q = p[3 + 4 * s_: 7 + 4 * s_]
        loc = np.hstack([quat_mat(q), np.array(p[0:3] if par[b] < 0 else T[b]).reshape(3, 1)])
        Wd.append(loc if par[b] < 0 else _compose(Wd[par[b]], loc))
    S = [_compose(it["M"], _compose(Wd[b], mdl["inv"][b])) for b in range(len(par))]
    V, N, B, Wt, UV, gr = mdl["geo"]
    out = np.zeros_like(V)
    for b in range(len(par)):
        for s_ in range(4):
            sel = B[:, s_] == b
            out[sel] += Wt[sel, s_:s_ + 1] * (V[sel] @ S[b][:, :3].T + S[b][:, 3])
    return out, f
