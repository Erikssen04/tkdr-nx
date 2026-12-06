#!/usr/bin/env python3
"""claude-s2 E13a: T5 stage object animation (pack item 19) -> stage_SS.anm for the tkdr-nx runtime (t5stage.c).

Item 19 = container of 5 (one per model layer 0..4); each = container of tracks (empty: u32 0, -1, 0xAB padding).
Track: u32 group (NDP3/MIF group index of that layer, NOT the bone: Cathedral groups 22/23 = bones 0/1), f32 scale[3],
  ...; +0x178 u32 n_frames; from +0x184 one 36-byte record per frame: f32 pos[3], f32 rot[3] (65536 = 360 deg),
  f32 1000 (= 1.0, constant so far), f32 0, f32 0. Frame 0 == the MIF rest matrix of that group (checked on Final
  Frontier: translation exact, rz 6371 -> cos 0.819 / sin 0.574). Rotation, row-vector convention: R = Rx Ry Rz (the
  orders xyz/xzy/yxz all fit the cases seen, all with ry = 0; xyz = the mob skeleton's ZYX). Frame rate: assumed 60 Hz.

stage_SS.anm (little-endian):
  'T5AN', u32 version 1, u32 stage, u32 n_tracks, u32 n_mats
  track[n]: u8 layer, u8 pad, i16 bone (singleBind of the group's submeshes), u32 n_frames, u32 first_mat
  mats[n_mats]: f32[12] = rows 0..2 of the column-vector matrix D(t) = (inv(MIF rest) * M(t))^T, applied to the
                 rest-baked vertex position (lp = D * [p, 1]) before the wrap/scale/origin of k_t5_vs.
"""
import math
import struct

import numpy as np

T5AN_VERSION = 1
ANG = 2 * math.pi / 65536
REC = 0x184  # first frame record
NF = 0x178   # u32 frame count


def _cont(b):
    n, = struct.unpack_from("<I", b, 0)
    return [struct.unpack_from("<2I", b, 4 + 8 * k) for k in range(n)]


def _item(pack, i):
    o, s = struct.unpack_from("<2I", pack, 4 + 8 * i)
    return pack[o:o + s]


def _rx(t):
    c, s = math.cos(t), math.sin(t)
    return np.array([[1, 0, 0], [0, c, s], [0, -s, c]])


def _ry(t):
    c, s = math.cos(t), math.sin(t)
    return np.array([[c, 0, -s], [0, 1, 0], [s, 0, c]])


def _rz(t):
    c, s = math.cos(t), math.sin(t)
    return np.array([[c, s, 0], [-s, c, 0], [0, 0, 1]])


def rec_matrix(r):
    """4x4 row-vector matrix (like the MIF) of one frame record."""
    M = np.eye(4)
    M[:3, :3] = _rx(r[3] * ANG) @ _ry(r[4] * ANG) @ _rz(r[5] * ANG)
    M[3, :3] = r[0:3]
    return M


def tracks(pack):
    """[(layer, group, [records])] of every non-empty track."""
    a19 = _item(pack, 19)
    out = []
    if len(a19) < 8:
        return out
    for lay, (so, ss) in enumerate(_cont(a19)):
        sb = a19[so:so + ss]
        if ss <= 16 or struct.unpack_from("<I", sb, 0)[0] == 0:
            continue
        for qo, qs in _cont(sb):
            t = sb[qo:qo + qs]
            grp, = struct.unpack_from("<I", t, 0)
            nf, = struct.unpack_from("<I", t, NF)
            if nf == 0 or REC + 36 * nf > len(t):
                raise RuntimeError(f"capa {lay} grupo {grp}: {nf} fotogramas no caben en {qs} B")
            out.append((lay, grp, [struct.unpack_from("<9f", t, REC + 36 * k) for k in range(nf)]))
    return out


def _mif_groups(mif):
    """{group: (parent group, 4x4 row-vector absolute rest matrix)} of one MIF layer (record +0x04 parent, +0x10 matrix)."""
    if len(mif) < 0x40 or mif[:3] != b"MIF":
        return {}
    ng, gofs = struct.unpack_from("<II", mif, 0x10)
    return {g: (struct.unpack_from("<i", mif, gofs + g * 0xC0 + 4)[0],
                np.array(struct.unpack_from("<16f", mif, gofs + g * 0xC0 + 0x10), dtype=float).reshape(4, 4))
            for g in range(ng)}


SPIN_MAX = 32768  # claude-s2 E15a: longest full-turn table (frames)


def spin_extend(recs):
    """claude-s2 E15a: a track that only turns one axis at a constant step (Final Frontier wheels weelz*: 5 frames of
    0.5 deg; the colony grandWallGrp/arcGrp/mirrorGrp: 76/151 frames of 0.013 deg) is a continuous spin: looping its
    few frames made the wheels jitter and the colony jump back. Extended to one full turn (65536 units) at the same
    step. Anything else (oscillations, moves, several axes) is returned as is."""
    n = len(recs)
    if n < 2 or max(abs(r[i] - recs[0][i]) for r in recs for i in range(3)) > 1.0:
        return recs
    axes = [a for a in range(3) if abs(recs[-1][3 + a] - recs[0][3 + a]) >= 1.0]
    if len(axes) != 1 or any(abs(r[3 + b] - recs[0][3 + b]) > 1.0 for r in recs for b in range(3) if b != axes[0]):
        return recs
    a = 3 + axes[0]
    step = (recs[-1][a] - recs[0][a]) / (n - 1)
    if max(abs(r[a] - (recs[0][a] + step * k)) for k, r in enumerate(recs)) > 2.0:
        return recs
    nf = int(round(65536.0 / abs(step)))
    if nf <= n or nf > SPIN_MAX:
        return recs
    out = []
    for k in range(nf):
        r = list(recs[0])
        r[a] = recs[0][a] + step * k
        out.append(tuple(r))
    return out


def build_anim(pack):
    """Returns (track list, matrices, stats). The records are LOCAL to the MIF parent group (Final Frontier: error <= 1
    after composing, 12,382 without): world(g, t) = rec(g, t) * world(parent, t), parent animated or at its MIF rest.
    Tracks whose group has no bone (not baked with its MIF matrix) are skipped. Every track loops on its own length."""
    models, mifs = _item(pack, 2), _item(pack, 3)
    lays, mifl = _cont(models), (_cont(mifs) if len(mifs) >= 4 else [])
    trk, mats = [], []
    st = {"tracks": 0, "skipped": 0, "frames": 0, "max_err": 0.0, "odd": 0}
    by_layer = {}
    for lay, grp, recs in tracks(pack):
        ext = spin_extend(recs)
        st["spins"] = st.get("spins", 0) + (len(ext) != len(recs))
        by_layer.setdefault(lay, {})[grp] = ext
    for lay, T in sorted(by_layer.items()):
        lo, ls = lays[lay]
        ndp = models[lo:lo + ls]
        ng = struct.unpack_from(">H", ndp, 10)[0] if ls >= 0x30 else 0
        pb = [struct.unpack_from(">h", ndp, 0x30 + g * 0x30 + 0x28)[0] for g in range(ng)]
        G = {}
        if lay < len(mifl):
            mo, ms = mifl[lay]
            G = _mif_groups(mifs[mo:mo + ms])

        def world(g, f, depth=0):
            par, rest = G[g]
            if g not in T or depth > 32:
                return rest
            recs = T[g]
            L = rec_matrix(recs[f % len(recs)])
            return L if par < 0 or par not in G else L @ world(par, f, depth + 1)

        done = {}
        for grp, recs in sorted(T.items()):
            if grp >= len(pb) or pb[grp] < 0 or grp not in G:
                st["skipped"] += 1
                continue
            rest = G[grp][1]
            inv = np.linalg.inv(rest)
            # chained tracks share the same frame index; the length of the longest in the chain sets the loop
            nf = len(recs)
            g, d = G[grp][0], 0
            while g in T and d < 32:
                nf = max(nf, len(T[g]))
                g, d = G[g][0], d + 1
            st["max_err"] = max(st["max_err"], min(float(np.abs(world(grp, f) - rest).max()) for f in range(nf)))
            st["odd"] += sum(1 for r in recs if r[6] != 1000.0 or r[7] != 0.0 or r[8] != 0.0)
            done[grp] = (nf, len(mats))
            trk.append((lay, pb[grp], nf, len(mats)))
            for f in range(nf):
                D = (inv @ world(grp, f)).T  # column-vector: [p,1] -> D [p,1]
                mats.append(tuple(float(x) for x in D[:3, :].reshape(-1)))
            st["tracks"] += 1
            st["frames"] += nf
        # claude-s2 E15a: groups without a track move with their nearest animated ancestor (Final Frontier: the tyres
        # tire1/2 under weelz18/19, the colony under grandWallGrp/arcGrp/mirrorGrp). D = inv(rest) * world(t) is the
        # same matrix as the ancestor's (rest = L * rest(anc), world = L * world(anc)), so they share its table.
        used = {b for (l, b, _n, _f) in trk if l == lay}
        for g in sorted(G):
            if g in T or g >= len(pb) or pb[g] < 0 or pb[g] in used:
                continue
            p, d = G[g][0], 0
            while p >= 0 and p in G and p not in done and d < 32:
                p, d = G[p][0], d + 1
            if p in done:
                trk.append((lay, pb[g], done[p][0], done[p][1]))
                used.add(pb[g])
                st["inherited"] = st.get("inherited", 0) + 1
    return trk, mats, st


def write_anm(path, stage_id, trk, mats):
    out = bytearray(b"T5AN" + struct.pack("<4I", T5AN_VERSION, stage_id, len(trk), len(mats)))
    for lay, bone, nf, first in trk:
        out += struct.pack("<BxhII", lay, bone, nf, first)
    for m in mats:
        out += struct.pack("<12f", *m)
    with open(path, "wb") as f:
        f.write(out)
    return len(out)
