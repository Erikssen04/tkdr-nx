#!/usr/bin/env python3
"""Extract Tekken 5 purple Jinpachi (T55DATA1.BIN TOC 2109: stomach mouth + purple aura)
into a compact little-endian GLES3-ready binary (T5CH v1) for tkdr-nx.

Nothing derived from the game is stored in git; run this script against your own
NPUB30009 EBOOT.elf and T55DATA1.BIN to generate chars/jinpachi_t5.bin for the SD card.
"""
import argparse
import math
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "nx", "tools", "t5stages"))
import extract as X
import mho_compare as M

TOC_JINPACHI_T5 = 2109
T5CH_VERSION = 1


def clamp_u8(v: float) -> int:
    if math.isnan(v) or v <= 0.0:
        return 0
    if v >= 255.0:
        return 255
    return int(round(v))


def clamp_s16(v: float) -> int:
    if math.isnan(v):
        return 0
    return max(-32767, min(32767, int(round(v * 32767.0))))


def parse_ndp3_char(ndp: bytes, gid2tex: dict, is_body: bool):
    _m, _f, _v, ng, bs, be, ps0, psz, vsz, vasz = struct.unpack_from(">4sIHHHHIIII", ndp, 0)
    pb = ps0 + 0x30
    vb = pb + psz
    vab = vb + vsz
    names_base = 0x30 + ng * 0x30

    verts = []   # (px,py,pz, u,v, nx,ny,nz,nw, cr,cg,cb,ca, b0,b1,b2,b3, w0,w1,w2,w3)
    indices = []
    draws = []

    for g in range(ng):
        pbone, pcnt, poff = struct.unpack_from(">hHI", ndp, 0x30 + g * 0x30 + 0x28)
        for pi in range(pcnt):
            q = poff + pi * 0x30
            ps, vs, vas, vcnt, vtype, uvsz = struct.unpack_from(">IIIHBB", ndp, q)
            mat0, = struct.unpack_from(">I", ndp, q + 0x10)
            icnt, iflag = struct.unpack_from(">HB", ndp, q + 0x20)
            if vtype != 0x11:
                raise RuntimeError(f"Unsupported vtype 0x{vtype:x} in group {g} poly {pi}")

            mat = X.parse_material(ndp, mat0, names_base, gid2tex)
            tex_idx = mat["texs"][0]["idx"] if mat["texs"] else -1
            ws = mat["texs"][0]["ws"] if mat["texs"] else 0
            wt = mat["texs"][0]["wt"] if mat["texs"] else 0
            src, dst = mat["src"], mat["dst"]
            cull = 1 if mat["cull"] else 0
            aref = mat["aref"] if mat["atest"] else 0

            # Classify blend & flags:
            # - body groups 4..21 (effb*, tex 16, src=257, dst=2) = purple aura (additive, animated UV scroll, unlit, no zwrite)
            # - body groups 22..31 (vvvv*, tex 17, src=513, dst=1) = glowing veins/energy (additive/alpha, unlit, no zwrite)
            # - body groups 1,3 (src=1, dst=1) = translucent detail (alpha blend, no zwrite)
            # - everything else = opaque (with optional alpha cutout)
            is_aura = is_body and (4 <= g <= 21)
            is_vein = is_body and (22 <= g <= 31)
            if is_aura or (src == 257 and dst == 2):
                blend_mode = 2  # additive (SRC_ALPHA, ONE)
                flags = 1 | 2 | 4  # is_aura | no_zwrite | unlit
                aref = 0
                cull = 0
            elif is_vein:
                blend_mode = 1  # alpha blend (SRC_ALPHA, ONE_MINUS_SRC_ALPHA)
                flags = 2 | 4   # no_zwrite | unlit
                aref = 0
                cull = 0
            elif src != 0 or dst != 0:
                blend_mode = 1
                flags = 2       # no_zwrite
            else:
                blend_mode = 0
                flags = 0

            diff = mat["props"][0][1] if mat["props"] else [1.0, 1.0, 1.0, 1.0]

            base_v = len(verts)
            # In vb: uvsz==0x10 -> 4B (half u, half v); uvsz==0x14 -> 8B (two half-float UV pairs: uv0, uv1; no RGBA8)
            stride_vb = 8 if uvsz == 0x14 else 4
            for vi in range(vcnt):
                px, py, pz, _pw, nx, ny, nz, _nw, b0, b1, b2, b3, w0, w1, w2, w3 = struct.unpack_from(
                    ">4f4f4I4f", ndp, vab + vas + vi * 64)
                cr, cg, cb, ca = 255, 255, 255, 255
                if uvsz == 0x14:
                    hu, hv, _hu2, _hv2 = struct.unpack_from(">HHHH", ndp, vb + vs + vi * stride_vb)
                else:
                    hu, hv = struct.unpack_from(">HH", ndp, vb + vs + vi * stride_vb)
                u, v = X.unpack_half(hu), X.unpack_half(hv)
                # Normalize weights to sum to 255
                wsum = w0 + w1 + w2 + w3
                if wsum > 1e-6:
                    iw0 = clamp_u8(w0 / wsum * 255.0)
                    iw1 = clamp_u8(w1 / wsum * 255.0)
                    iw2 = clamp_u8(w2 / wsum * 255.0)
                    iw3 = max(0, 255 - iw0 - iw1 - iw2)
                else:
                    iw0, iw1, iw2, iw3 = 255, 0, 0, 0
                verts.append((
                    px, py, pz, u, v,
                    clamp_s16(nx), clamp_s16(ny), clamp_s16(nz), 0,
                    cr, cg, cb, ca,
                    b0 & 0xFFFF, b1 & 0xFFFF, b2 & 0xFFFF, b3 & 0xFFFF,
                    iw0, iw1, iw2, iw3,
                ))

            raw_idx = struct.unpack_from(f">{icnt}H", ndp, pb + ps)
            tris = []
            if iflag & 0x40:
                for i in range(0, icnt - 2, 3):
                    tris.append((base_v + raw_idx[i], base_v + raw_idx[i + 1], base_v + raw_idx[i + 2]))
            else:
                st = []
                for x in raw_idx:
                    if x == 0xFFFF:
                        st = []
                        continue
                    st.append(x)
                    if len(st) >= 3 and len(set(st[-3:])) == 3:
                        a, b, c = st[-3:]
                        tris.append((base_v + a, base_v + b, base_v + c) if (len(st) & 1) else (base_v + b, base_v + a, base_v + c))

            if tris:
                first_i = len(indices)
                for a, b, c in tris:
                    indices.extend((a, b, c))
                draws.append({
                    "first": first_i,
                    "count": len(indices) - first_i,
                    "tex": tex_idx,
                    "ws": ws, "wt": wt,
                    "cull": cull, "aref": aref,
                    "blend": blend_mode, "flags": flags,
                    "diff": diff,
                })

    # Sort draws: opaque first (blend==0), then alpha (blend==1), then additive aura (blend==2)
    draws.sort(key=lambda d: (d["blend"], d["tex"]))
    return verts, indices, draws, bs, be


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--eboot", default=os.path.join(M.PS3_DIR, "EBOOT.elf"))
    ap.add_argument("--data", default=os.path.join(M.PS3_DIR, "T55DATA1.BIN"))
    ap.add_argument("--out", default=os.path.join(REPO, "local", "chars", "jinpachi_t5.bin"))
    args = ap.parse_args()

    X.MIPS = True
    pack = M.pack_items(X.read_toc_entry(args.eboot, args.data, TOC_JINPACHI_T5))
    texs, gid2tex = X.parse_ntp3(pack[1])
    b_verts, b_idx, b_draws, b_bs, b_be = parse_ndp3_char(pack[2], gid2tex, True)
    h_verts, h_idx, h_draws, h_bs, h_be = parse_ndp3_char(pack[5], gid2tex, False)

    out = bytearray()
    # Header (48 bytes): magic(4), ver, n_tex, b_v, b_i, b_d, h_v, h_i, h_d, b_bs, b_be, h_bs, h_be (u16x4) + pad(4)
    out += struct.pack(
        "<4s8I4HI",
        b"T5CH", T5CH_VERSION, len(texs),
        len(b_verts), len(b_idx), len(b_draws),
        len(h_verts), len(h_idx), len(h_draws),
        b_bs, b_be, h_bs, h_be, 0,
    )
    assert len(out) == 48

    # Textures: u16 w, u16 h, u8 fmt, u8 mips, u16 pad, u32 data_sz, u8[data_sz]
    for t in texs:
        d = t["data"]
        # Count mip levels in chain
        cw, ch, bpb = t["w"], t["h"], (8 if t["fmt"] == 0 else 16)
        nmips, tot = 0, 0
        while tot < len(d):
            tot += max(1, (cw + 3) // 4) * max(1, (ch + 3) // 4) * bpb
            nmips += 1
            if cw == 1 and ch == 1:
                break
            cw, ch = max(1, cw // 2), max(1, ch // 2)
        if tot != len(d):
            nmips = 1
        out += struct.pack("<HHBBHI", t["w"], t["h"], t["fmt"], nmips, 0, len(d))
        out += d

    # Body + Head vertices (44 bytes each: 3f pos, 2f uv, 4h nrm, 4B col, 4H bone, 4B w)
    for vlist in (b_verts, h_verts):
        for v in vlist:
            out += struct.pack("<3f2f4h4B4H4B", *v)

    # Body + Head indices (u32)
    for ilist in (b_idx, h_idx):
        out += struct.pack(f"<{len(ilist)}I", *ilist)

    # Body + Head draws (32 bytes each: 2I first/count, h tex, 6B ws/wt/cull/aref/blend/flags, 4f diff)
    for dlist in (b_draws, h_draws):
        for d in dlist:
            out += struct.pack(
                "<IIh6B4f",
                d["first"], d["count"], d["tex"],
                d["ws"], d["wt"], d["cull"], d["aref"], d["blend"], d["flags"],
                d["diff"][0], d["diff"][1], d["diff"][2], d["diff"][3],
            )

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(out)

    print(f"Wrote {args.out}: {len(out):,} B ({len(texs)} tex, "
          f"body {len(b_verts)}v/{len(b_idx)//3}t/{len(b_draws)}d, "
          f"head {len(h_verts)}v/{len(h_idx)//3}t/{len(h_draws)}d)")


if __name__ == "__main__":
    main()
