#!/usr/bin/env python3
"""Extract Tekken 5 classic stages from T5DR PS3 (NPUB30009 EBOOT.elf + T55DATA1.BIN)
into a compact little-endian GLES3-ready binary (T5ST v1) for tkdr-nx.

Nothing derived from the game is stored in the repository; run this script against
your own EBOOT.elf and T55DATA1.BIN to generate stages/t5/stage_XX.bin for the SD card.

Usage:
    python nx/tools/t5stages/extract.py --eboot <EBOOT.elf> --data <T55DATA1.BIN> \
        --stage 0 --out local/stages/t5 --obj
"""
import argparse
import array
import math
import os
import re
import struct
import sys
import zlib

TOC_VA = 0x10053FB0
TOC_LEN = 2345
MAX_STORED = 64 << 20

# Tekken 5 classic stages in T55DATA1.BIN (dir 2129, 3 entries per stage: meta, sfx, pack)
T5_STAGES = {
    0:  (2133, "Dragons_Nest",        17),  # paired with TDR stage 17 (Western Gate)
    1:  (2136, "Burning_Temple",      18),
    2:  (2139, "Waterfall",           19),
    3:  (2142, "Urban_Jungle",        20),
    4:  (2145, "City_at_Sunset",      21),
    5:  (2148, "Moonlit_Wilderness",  22),
    6:  (2151, "Pirates_Cove",        23),
    7:  (2154, "Secret_Garden",       24),
    8:  (2157, "Cathedral",           25),
    9:  (2160, "Acid_Rain",           26),
    10: (2163, "Polar_Paradise",      27),
    11: (2166, "Hells_Gate",          28),
    12: (2169, "Final_Frontier",      29),
    13: (2172, "Poolside",            30),
    15: (2178, "Final_Stage",         35),
}


def elf_read(path: str, va: int, n: int) -> bytes:
    with open(path, "rb") as f:
        hdr = f.read(64)
        if hdr[:4] != b"\x7fELF" or hdr[4] != 2 or hdr[5] != 2:
            raise RuntimeError("Not a big-endian ELF64 (PS3 EBOOT.elf)")
        phoff, = struct.unpack(">Q", hdr[0x20:0x28])
        phent, phnum = struct.unpack(">HH", hdr[0x36:0x3A])
        f.seek(phoff)
        table = f.read(phent * phnum)
        for i in range(phnum):
            p_type, _flags, off, vaddr, _pa, filesz, _memsz, _al = struct.unpack(
                ">IIQQQQQQ", table[i * phent:i * phent + 56])
            if p_type == 1 and vaddr <= va and va + n <= vaddr + filesz:
                f.seek(off + va - vaddr)
                data = f.read(n)
                if len(data) == n:
                    return data
    raise RuntimeError(f"VA 0x{va:X} not found in {path}")


def t55_decode(raw: bytes, key: int):
    n = len(raw)
    stream = bytearray(0x800)
    k = key & 0xFFFFFFFF
    for i in range(0, 0x800, 4):
        stream[i:i + 4] = k.to_bytes(4, "little")
        k = (5 * k + 3) & 0xFFFFFFFF
    full = (n // 0x800) * 0x800
    ks = int.from_bytes(stream, "little")
    out = bytearray(n)
    for o in range(0, full, 0x800):
        out[o:o + 0x800] = (int.from_bytes(raw[o:o + 0x800], "little") ^ ks).to_bytes(0x800, "little")
    tail = n - full
    if tail:
        out[full:] = bytes(a ^ b for a, b in zip(raw[full:], stream[:tail]))
    words = array.array("I")
    words.frombytes(bytes(out[:(n // 4) * 4]))
    if sys.byteorder != "little":
        words.byteswap()
    return bytes(out), sum(words) & 0xFFFFFFFF


def read_toc_entry(elf: str, data: str, index: int) -> bytes:
    sector, stored, size, total, _flag, key, _ptr = struct.unpack(
        ">7I", elf_read(elf, TOC_VA + 28 * index, 28))
    if not (0 < stored <= MAX_STORED and 0 < size <= 4 * MAX_STORED):
        raise RuntimeError(f"Invalid TOC entry {index}: stored={stored} size={size}")
    with open(data, "rb") as f:
        f.seek(sector * 0x800)
        raw = f.read(stored)
    if len(raw) != stored:
        raise RuntimeError(f"Truncated read at entry {index}")
    out, s = t55_decode(raw, key)
    if s != total:
        raise RuntimeError(f"Checksum mismatch at entry {index}: {s:08X} != {total:08X}")
    if stored != size:
        out = zlib.decompress(out)
        if len(out) != size:
            raise RuntimeError(f"Unpacked size mismatch at entry {index}: {len(out)} != {size}")
    return out


def unpack_half(h: int) -> float:
    return struct.unpack(">e", struct.pack(">H", h))[0]


def clamp_u8(v: float) -> int:
    if math.isnan(v) or v <= 0.0:
        return 0
    if v >= 255.0:
        return 255
    return int(round(v))


def parse_ntp3(nt: bytes):
    magic, ver, count = struct.unpack_from(">4sHH", nt, 0)
    if magic != b"NTP3":
        raise RuntimeError(f"Expected NTP3, got {magic!r}")
    textures = []
    gidx_to_idx = {}
    p = 0x10
    for i in range(count):
        tot, _unk, dsz, hsz = struct.unpack_from(">IIIH", nt, p)
        mips = nt[p + 0x10]
        fmt = nt[p + 0x13]
        w, h = struct.unpack_from(">HH", nt, p + 0x14)
        gi = nt.find(b"GIDX", p, p + hsz)
        if gi < 0:
            raise RuntimeError(f"NTP3 texture {i} missing GIDX")
        gid, = struct.unpack_from(">I", nt, gi + 8)
        # Level-0 compressed size (DXT1=8B/block, DXT5=16B/block)
        bw = max(1, (w + 3) // 4)
        bh = max(1, (h + 3) // 4)
        bpb = 8 if fmt == 0 else 16
        lvl0_sz = bw * bh * bpb
        pix = nt[p + hsz:p + hsz + lvl0_sz]
        if len(pix) != lvl0_sz:
            raise RuntimeError(f"NTP3 texture {i} truncated ({len(pix)} != {lvl0_sz})")
        # claude-s2 E22a: the data block is the full mip chain down to 1x1 (dsz = sum of levels, checked on the
        # 15 stages); the byte at +0x10 is not the mip count. Keep the chain when it matches (runtime uploads it).
        if MIPS:
            cw, ch, chain = w, h, 0
            while True:
                chain += max(1, (cw + 3) // 4) * max(1, (ch + 3) // 4) * bpb
                if cw == 1 and ch == 1:
                    break
                cw, ch = max(1, cw // 2), max(1, ch // 2)
            if chain == dsz and p + hsz + dsz <= len(nt):
                pix = nt[p + hsz:p + hsz + dsz]
        gidx_to_idx[gid] = i
        textures.append({
            "gidx": gid,
            "w": w,
            "h": h,
            "fmt": fmt,  # 0=DXT1, 2=DXT5
            "mips": mips,
            "data": pix,
        })
        p += tot
    return textures, gidx_to_idx


def parse_material(ndp: bytes, m0: int, names_base: int, gidx_to_idx: dict) -> dict:
    """claude-s2 E1: NDP3 materials follow Namco's NUD layout (verified on the 15 stages):
      +0x00 u32 flags | +0x08 u16 srcFactor | +0x0A u16 texCount | +0x0C u16 dstFactor
      +0x0E u8 alphaTest | +0x0F u8 alphaFunc | +0x10 u16 alphaRef | +0x12 u16 cullMode (0 / 0x0405)
      +0x20 texCount * 0x18: u32 gidx, 6B, u16 mapMode, u8 wrapS, u8 wrapT, ...
      then named properties {u32 next, u32 name_off, 3B, u8 count, 4B, f32 values[count]} until next==0
      (NUDef_Diffuse, NU_vUVofs, NU_mEnvMap, NU_vUVset, ...)."""
    m = {"flags": 0, "src": 0, "dst": 0, "atest": 0, "afunc": 0, "aref": 0, "cull": 0,
         "texs": [], "envmap": 0, "uvofs": [0.0] * 8, "props": []}
    if not m0 or m0 + 0x20 > len(ndp):
        return m
    m["flags"], = struct.unpack_from(">I", ndp, m0)
    m["src"], tc, m["dst"] = struct.unpack_from(">HHH", ndp, m0 + 0x08)
    m["atest"], m["afunc"] = ndp[m0 + 0x0E], ndp[m0 + 0x0F]
    m["aref"], m["cull"] = struct.unpack_from(">HH", ndp, m0 + 0x10)
    tc = min(tc, 4)
    uvset = [0, 0, 0, 0]
    for k in range(tc):
        t = m0 + 0x20 + 0x18 * k
        gid, = struct.unpack_from(">I", ndp, t)
        mapmode, = struct.unpack_from(">H", ndp, t + 0x0A)
        m["texs"].append({"idx": gidx_to_idx.get(gid, -1), "ws": ndp[t + 0x0C], "wt": ndp[t + 0x0D],
                          "mapmode": mapmode, "uvset": 0})
    p = m0 + 0x20 + 0x18 * tc
    for _ in range(32):
        if p + 0x10 > len(ndp):
            break
        nxt, name_off = struct.unpack_from(">II", ndp, p)
        cnt = ndp[p + 0x0B]
        vals = list(struct.unpack_from(f">{cnt}f", ndp, p + 0x10)) if 0 < cnt <= 16 else []
        e = ndp.find(b"\0", names_base + name_off)
        name = ndp[names_base + name_off:e].decode("latin1") if e > 0 else "?"
        m["props"].append((name, vals))
        if name == "NU_mEnvMap":
            m["envmap"] = 1
        elif name == "NU_vUVofs":
            m["uvofs"] = (vals + [0.0] * 8)[:8]
        elif name == "NU_vUVset":
            uvset = [int(v) for v in (vals + [0, 0, 0, 0])[:4]]
        if nxt == 0:
            break
        p += nxt
    for k, t in enumerate(m["texs"]):
        t["uvset"] = uvset[k]
    return m


def parse_mif_layer(mif: bytes, n_groups: int):
    """claude-s2 E5: pack item 3 ('MIF', one per model layer) holds one 0xC0-byte record per NDP3 group:
      header +0x10 u32 n_groups (== NDP3 group count), +0x14 u32 records offset, +0x24 u32 n_bones
      record +0x04 s32 parent group, +0x10 f32[16] row-major matrix (translation in [12..14]), +0x64 s32 bone.
    Groups without bone are already in world space (their bounding-sphere centre ~= T); groups with bone are
    in local space (centre ~= 0) and the matrix is ABSOLUTE (rest pose in world space: Final Frontier's ring of
    children only lines up without composing the parent). Returns {group: matrix} or {} if absent."""
    if len(mif) < 0x40 or mif[:3] != b"MIF":
        return {}
    ng, gofs = struct.unpack_from("<II", mif, 0x10)
    if ng != n_groups or gofs + ng * 0xC0 > len(mif):
        raise RuntimeError(f"MIF group count/offset mismatch ({ng} != {n_groups})")
    return {g: struct.unpack_from("<16f", mif, gofs + g * 0xC0 + 0x10) for g in range(ng)}


def parse_ndp3_layer(ndp: bytes, layer_idx: int, gidx_to_idx: dict,
                     all_verts: list, all_indices: list, submeshes: list, mif: bytes = b""):
    if len(ndp) < 0x30:
        return
    magic, _fsz, _ver, ng, _bs, _be, poly_start, poly_sz, vtx_sz, vtx_add_sz = \
        struct.unpack_from(">4sIHHHHIIII", ndp, 0)
    if magic != b"NDP3":
        return
    poly_base = poly_start + 0x30
    vtx_base = poly_base + poly_sz
    names_base = vtx_base + vtx_sz + vtx_add_sz
    mats = parse_mif_layer(mif, ng)

    for g in range(ng):
        pbone, pcnt, poff = struct.unpack_from(">hHI", ndp, 0x30 + g * 0x30 + 0x28)
        M = mats.get(g) if pbone >= 0 else None
        for pi in range(pcnt):
            q = poff + pi * 0x30
            ps, vs, _vas, vcnt, vtype, uvsz = struct.unpack_from(">IIIHBB", ndp, q)
            mat0, = struct.unpack_from(">I", ndp, q + 0x10)
            icnt, iflag = struct.unpack_from(">HB", ndp, q + 0x20)
            if vcnt == 0 or icnt < 3:
                continue
            mat = parse_material(ndp, mat0, names_base, gidx_to_idx)

            # Unified vertex: (x, y, z, u0, v0, u1, v1, r, g, b, a, layer_bone)
            # NDP3 layout (vtype 0x00 or 0x04):
            #   0..15: float x, y, z, w
            #   color: uvsz&0xF == 0 -> none (0B); == 2 -> RGBA u8 (4B); == 4 -> RGBA f16 (8B)
            #   uvs  : (uvsz>>4)&0xF pairs of (half u, half v) (4B each); UV0 and UV1 kept
            base_v = len(all_verts)
            vp = vtx_base + vs
            layer_bone = (layer_idx & 0xFF) | ((pbone & 0xFF) << 8)
            n_uv = (uvsz >> 4) & 0xF
            col_kind = uvsz & 0xF
            if vtype not in (0x00, 0x04) or n_uv < 1 or col_kind not in (0, 2, 4):
                raise RuntimeError(f"Unsupported NDP3 vertex format: vtype=0x{vtype:02X} uvsz=0x{uvsz:02X}")
            col_sz = 0 if col_kind == 0 else (4 if col_kind == 2 else 8)
            stride = 16 + col_sz + 4 * n_uv
            uv_off = 16 + col_sz
            for vi in range(vcnt):
                o = vp + vi * stride
                x, y, z = struct.unpack_from(">fff", ndp, o)
                if M is not None:  # E5: bake the rest pose (row vector * M)
                    x, y, z = (x * M[0] + y * M[4] + z * M[8] + M[12],
                               x * M[1] + y * M[5] + z * M[9] + M[13],
                               x * M[2] + y * M[6] + z * M[10] + M[14])
                if col_kind == 0:
                    r, g_c, b_c, a_c = 128, 128, 128, 255
                elif col_kind == 2:
                    r, g_c, b_c, a_c = ndp[o + 16:o + 20]
                    if U8_UNIT:  # claude-s2 E10b: u8 colour 255 = 1.0 (the shader doubles: store half)
                        r, g_c, b_c = r >> 1, g_c >> 1, b_c >> 1
                else:
                    hr, hg, hb, ha = struct.unpack_from(">HHHH", ndp, o + 16)
                    # Half-float colors in NDP3 are in 0..2.0 range (1.0 == 0x80 in u8)
                    r = clamp_u8(unpack_half(hr) * 128.0)
                    g_c = clamp_u8(unpack_half(hg) * 128.0)
                    b_c = clamp_u8(unpack_half(hb) * 128.0)
                    a_c = clamp_u8(unpack_half(ha) * 255.0)
                hu, hv = struct.unpack_from(">HH", ndp, o + uv_off)
                u0, v0 = unpack_half(hu), unpack_half(hv)
                u1, v1 = u0, v0
                if n_uv >= 2:
                    hu1, hv1 = struct.unpack_from(">HH", ndp, o + uv_off + 4)
                    u1, v1 = unpack_half(hu1), unpack_half(hv1)
                all_verts.append((x, y, z, u0, v0, u1, v1,
                                  r, g_c, b_c, a_c, layer_bone))

            # Convert triangle strip (with 0xFFFF restart) or triangle list to triangle list
            ip = poly_base + ps
            raw_idx = struct.unpack_from(f">{icnt}H", ndp, ip)
            first_index = len(all_indices)
            if (iflag & 0x40) != 0:
                # Triangle list
                for k in range(0, icnt - 2, 3):
                    a, b, c_i = raw_idx[k], raw_idx[k + 1], raw_idx[k + 2]
                    if a < vcnt and b < vcnt and c_i < vcnt:
                        all_indices.extend((base_v + a, base_v + b, base_v + c_i))
            else:
                # Triangle strip with 0xFFFF primitive restart
                strip = []
                for idx_v in raw_idx:
                    if idx_v == 0xFFFF:
                        strip.clear()
                        continue
                    strip.append(idx_v)
                    if len(strip) >= 3:
                        a, b, c_i = strip[-3], strip[-2], strip[-1]
                        if a != b and b != c_i and a != c_i and a < vcnt and b < vcnt and c_i < vcnt:
                            if len(strip) & 1:
                                all_indices.extend((base_v + a, base_v + b, base_v + c_i))
                            else:
                                all_indices.extend((base_v + b, base_v + a, base_v + c_i))

            idx_count = len(all_indices) - first_index
            if idx_count > 0:
                submeshes.append({
                    "layer": layer_idx,
                    "bone": pbone,
                    "baked": M is not None,
                    "group": g,  # claude-s2 E14a: NDP3/MIF group (names carry O_TXA)
                    "uvsz": uvsz,
                    "mat": mat,
                    "first_index": first_index,
                    "index_count": idx_count,
                })


SUN = True  # claude-s2 E12a (--no-sun = previous output)
# Poolside: the sun disc (tex 2) + halo (tex 1) are additive (dst 2) layer-0 quads ~210,000 away at ~19.6 deg elevation.
# T5 (PS3) frames it at the very top (real stages/poolside3); TDR's narrower camera never shows it (Ryujinx, even x6).
SUN_ELEV = {13: 9.0}

# gemini-s3 G2/G3: Cathedral (08) has all 23 opaque floor submeshes at Y=0.000, whereas stages whose PSP floor-break
# crack is visible sit below Y=0 (Burning Temple -10, City at Sunset -6.6, Hell's Gate -5, Pirates Cove -20, Acid Rain -20.7).
# G2 (-5.0) revealed only the outer rim of the crack and the 4 central floor medallions (Y=21..23) still wrote depth.
# G3 lowers flat Y=0 floor to -20.0 and flat medallions (Y=21..23) by -38.0.
# gemini-s3 G4: Final Stage (15) also has its 100 opaque + 100 blended floor tiles at Y=0.000 -> lower both to -20.0.
FLOOR_Y_OFS = {8: -20.0, 15: -20.0}
FLOOR_DECAL_OFS = {8: (20.5, 23.5, -38.0), 15: (-0.5, 0.5, -20.0)}


def lower_flat_floor(verts, indices, submeshes, dy, decal_band=None):
    """Shift Y by dy on purely flat opaque floor submeshes at Y~0 (|y| <= 0.5), and optionally flat floor decals."""
    n_sub = 0
    ix = set()
    n_dec = 0
    ix_dec = set()
    for s in submeshes:
        if s["layer"] == 5 or s["index_count"] == 0:
            continue
        si = indices[s["first_index"]:s["first_index"] + s["index_count"]]
        if s["mat"]["dst"] == 0 and all(-0.5 <= verts[k][1] <= 0.5 for k in si):
            ix.update(si)
            n_sub += 1
        elif decal_band and all(decal_band[0] <= verts[k][1] <= decal_band[1] for k in si):
            ix_dec.update(si)
            n_dec += 1
    for k in ix:
        v = list(verts[k])
        v[1] += dy
        verts[k] = tuple(v)
    if decal_band and ix_dec:
        ddy = decal_band[2]
        for k in ix_dec:
            v = list(verts[k])
            v[1] += ddy
            verts[k] = tuple(v)
    print(f"  suelo Y  : {n_sub} submallas planas ({len(ix)} verts) Y+={dy:+.1f}"
          + (f", {n_dec} medallones ({len(ix_dec)} verts) Y+={decal_band[2]:+.1f}" if n_dec else ""))


def lower_sun(verts, indices, submeshes, elev_deg):
    """Rotate every layer-0 dst-2 submesh about the stage origin so their common centre sits at elev_deg."""
    sun = [s for s in submeshes if s["layer"] == 0 and s["mat"]["dst"] == 2]
    ix = sorted({k for s in sun for k in indices[s["first_index"]:s["first_index"] + s["index_count"]]})
    if not ix:
        return
    c = [sum(verts[k][a] for k in ix) / len(ix) for a in range(3)]
    h = math.hypot(c[0], c[2])
    d = math.radians(elev_deg) - math.atan2(c[1], h)
    ux, uz = c[0] / h, c[2] / h  # horizontal unit towards the sun; rotate in the (u, y) plane
    cd, sd = math.cos(d), math.sin(d)
    for k in ix:
        v = list(verts[k])
        r, y = v[0] * ux + v[2] * uz, v[1]
        px, pz = v[0] - r * ux, v[2] - r * uz  # component perpendicular to u stays
        r2, y2 = r * cd - y * sd, r * sd + y * cd
        v[0], v[1], v[2] = px + r2 * ux, y2, pz + r2 * uz
        verts[k] = tuple(v)
    print(f"  sol      : {len(sun)} submallas, {math.degrees(math.atan2(c[1], h)):.1f} -> {elev_deg:.1f} grados")


ANIM = True  # claude-s2 E13a (--no-anim: no stage_SS.anm)
TXA = True  # claude-s2 E14a (--no-txa: no stage_SS.txa)
ODI = True  # claude-s2 E15b (--no-odi: no stage_SS.odi)
ORO = True  # claude-s2 E20a (--no-oro: no stage_SS.oro; view-angle fades, every stage with OROT records)
# claude-s2 E15b: only Moonlit for now (user's report: plumes over the fighters). Other stages carry these tags too (Hell's
# Gate green flames ODISTA6_7, far fades ODISTU in 11 stages) but the near fade is not confirmed against real captures.
ODI_STAGES = {5}
# claude-s2 E21a: the fades come from the MIF records (inherited flags, stage_odist.py): every stage, per object like TDR,
# except Moonlit (per vertex, E15b: its plumes travel with the wrapped floor). Secret Garden's arena plants vanish near the
# camera (console E20a: flowers over the fighters and slowdowns in throws with a low camera).
ODI_STAGES = set(T5_STAGES)
ODI_PER_VERTEX = {5}
# claude-s2 E17b: '_ZFORCE<n>k' / '_ZFORCE<n>m' group tags on layer 0 = draw as if n km / n m away (sky cards). Written in the
# submesh pad (+60, u32 metres; 0 = none) and drawn first, far to near, so the rest of layer 0 covers them. Only Secret
# Garden for now (cloud cards over the mansion, console capture); 7 other stages carry layer-0 ZFORCE and look right.
ZFORCE = True  # --no-zforce: pad stays 0 (previous output)
MIPS = True  # claude-s2 E22a (--no-mips: texture blobs hold level 0 only, previous output)
ZF_STAGES = {7}
ZF_RE = re.compile(r"ZFORCE(\d+)(k|m)")
MOB = True  # claude-s2 E11c: bake the crowd (--no-mob = previous output)


def _mob():
    import mob_anim  # numpy; only needed for the crowd
    return mob_anim


U8_UNIT = True  # claude-s2 E10b: u8 vertex colours 255 = 1.0, stored halved (--u8-raw = v3 behaviour)
# claude-s2 E5: v3 = v2 layout + boned groups baked to the MIF rest pose.
# claude-s2 E10b: v4 = v3 + u8 vertex colours halved (the runtime caps the 2x colour at 2.0 for v4 files).
T5ST_VERSION = 4
SUB_FMT = "<IIBBhHHBBHHBBI" + "hBBBBH" * 4 + "I8f"  # 96 bytes (E17b: +60 u32 zforce, metres)
VTX_FMT = "<fffffffBBBBI"                             # 36 bytes


def write_t5st(out_path: str, stage_id: int, textures: list, verts: list, indices: list, submeshes: list):
    """Write T5ST v3 binary (claude-s2 E1/E5, little-endian; v3 = v2 layout, boned vertices already in world space):
      Header (32B): magic 'T5ST', version=4 (3 with --u8-raw), stage_id, n_tex, n_sub, n_vert, n_idx, reserved
      Texture table (n_tex * 20B): u16 w, h; u32 fmt, gidx, data_off, data_sz
      Submesh table (n_sub * 96B):
        +0  u32 first_index, u32 index_count
        +8  u8 layer, u8 tex_count, s16 bone (NDP3 singleBind, -1 = none)
        +12 u16 src_factor, u16 dst_factor            (NUD blend factors, raw)
        +16 u8 alpha_test, u8 alpha_func, u16 alpha_ref
        +20 u16 cull (0 = two-sided, 0x0405 = cull back), u8 envmap, u8 n_props
        +24 u32 material flags
        +28 tex[4] x 8B: s16 tex_idx, u8 wrap_s, u8 wrap_t, u8 uvset, u8 pad, u16 map_mode
        +60 u32 zforce (claude-s2 E17b: layer-0 ZFORCE tag in metres, 0 = none; was padding)
        +64 f32 uvofs[8] (NU_vUVofs)
      Vertex buffer (n_vert * 36B): f32 x,y,z,u0,v0,u1,v1; u8 r,g,b,a; u32 layer_bone
      Index buffer  (n_idx  *  4B): u32 indices
      Texture pixel blobs (DXT1/DXT5; E22a: full mip chain down to 1x1 unless --no-mips, data_sz covers it)
    """
    hdr_sz = 32
    tex_tbl_sz = len(textures) * 20
    sub_tbl_sz = len(submeshes) * struct.calcsize(SUB_FMT)
    vtx_sz = len(verts) * struct.calcsize(VTX_FMT)
    idx_sz = len(indices) * 4
    blob_base = hdr_sz + tex_tbl_sz + sub_tbl_sz + vtx_sz + idx_sz
    assert struct.calcsize(SUB_FMT) == 96 and struct.calcsize(VTX_FMT) == 36

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(struct.pack("<4sIIIIIII", b"T5ST", T5ST_VERSION, stage_id,
                            len(textures), len(submeshes), len(verts), len(indices), 0))
        cur_off = blob_base
        for t in textures:
            f.write(struct.pack("<HHIIII", t["w"], t["h"], t["fmt"], t["gidx"], cur_off, len(t["data"])))
            cur_off += len(t["data"])
        for s in submeshes:
            m = s["mat"]
            texs = (m["texs"] + [{"idx": -1, "ws": 1, "wt": 1, "uvset": 0, "mapmode": 0}] * 4)[:4]
            tex_fields = []
            for t in texs:
                tex_fields += [t["idx"], t["ws"], t["wt"], t["uvset"], 0, t["mapmode"]]
            f.write(struct.pack(SUB_FMT,
                                s["first_index"], s["index_count"],
                                s["layer"], len(m["texs"]), s["bone"],
                                m["src"], m["dst"],
                                m["atest"], m["afunc"], m["aref"],
                                m["cull"], m["envmap"], min(len(m["props"]), 255),
                                m["flags"],
                                *tex_fields, s.get("zforce", 0), *m["uvofs"]))
        for v in verts:
            f.write(struct.pack(VTX_FMT, *v))
        arr = array.array("I", indices)
        if sys.byteorder != "little":
            arr.byteswap()
        f.write(arr.tobytes())
        for t in textures:
            f.write(t["data"])


def write_obj(obj_path: str, verts: list, indices: list, submeshes: list):
    os.makedirs(os.path.dirname(obj_path), exist_ok=True)
    with open(obj_path, "w", encoding="utf-8") as f:
        f.write("# T5DR stage geometry exported by nx/tools/t5stages/extract.py\n")
        for x, y, z, u, v, *_ in verts:
            f.write(f"v {x:.4f} {y:.4f} {z:.4f}\n")
        for _x, _y, _z, u, v, *_ in verts:
            f.write(f"vt {u:.5f} {1.0 - v:.5f}\n")
        for si, s in enumerate(submeshes):
            t0 = s["mat"]["texs"][0]["idx"] if s["mat"]["texs"] else -1
            f.write(f"g layer{s['layer']}_sub{si}_tex{t0}_bone{s['bone']}\n")
            base = s["first_index"]
            for k in range(0, s["index_count"], 3):
                a = indices[base + k] + 1
                b = indices[base + k + 1] + 1
                c_i = indices[base + k + 2] + 1
                f.write(f"f {a}/{a} {b}/{b} {c_i}/{c_i}\n")


def extract_stage(elf: str, data: str, stage_id: int, out_dir: str, export_obj: bool, dump: bool = False):
    if stage_id not in T5_STAGES:
        raise RuntimeError(f"Unknown T5 stage id {stage_id}")
    toc_idx, name, tdr_pair = T5_STAGES[stage_id]
    pack = read_toc_entry(elf, data, toc_idx)
    n_items, = struct.unpack_from("<I", pack, 0)
    if n_items < 3:
        raise RuntimeError(f"Unexpected pack item count {n_items}")

    off1, sz1 = struct.unpack_from("<2I", pack, 4 + 8 * 1)
    textures, gidx_to_idx = parse_ntp3(pack[off1:off1 + sz1])

    off2, sz2 = struct.unpack_from("<2I", pack, 4 + 8 * 2)
    models = pack[off2:off2 + sz2]
    n_layers, = struct.unpack_from("<I", models, 0)

    off3, sz3 = struct.unpack_from("<2I", pack, 4 + 8 * 3)
    mifs = pack[off3:off3 + sz3]
    n_mif = struct.unpack_from("<I", mifs, 0)[0] if sz3 >= 4 else 0

    verts, indices, submeshes = [], [], []
    # Skip layer 5 (stgmdllayerS shadow quad) for now or include with layer=5 so renderer can filter
    for li in range(n_layers):
        lo, ls = struct.unpack_from("<2I", models, 4 + 8 * li)
        if ls >= 0x30:
            mif = b""
            if li < n_mif:
                mo, ms = struct.unpack_from("<2I", mifs, 4 + 8 * li)
                mif = mifs[mo:mo + ms]
            parse_ndp3_layer(models[lo:lo + ls], li, gidx_to_idx, verts, indices, submeshes, mif)

    # claude-s2 E17b: layer-0 ZFORCE tags -> per-submesh forced distance (metres)
    if ZFORCE and stage_id in ZF_STAGES:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        from stage_txa import group_names
        gn = group_names(pack)
        nzf = 0
        for sm in submeshes:
            m = ZF_RE.search(gn.get((sm["layer"], sm["group"]), "")) if sm["layer"] == 0 and sm.get("group") is not None else None
            if m:
                sm["zforce"] = int(m.group(1)) * (1000 if m.group(2) == "k" else 1)
                nzf += 1
        print(f"  zforce   : {nzf} submallas de la capa 0")

    # claude-s2 E12a: lower the sun (layer-0 additive quads) so the narrower TDR camera frames it
    if stage_id in SUN_ELEV and SUN:
        lower_sun(verts, indices, submeshes, SUN_ELEV[stage_id])

    # gemini-s3 G2/G3: lower flat Y=0 opaque floor (+ flat floor medallions) so PSP crack decal passes depth test
    if stage_id in FLOOR_Y_OFS:
        lower_flat_floor(verts, indices, submeshes, FLOOR_Y_OFS[stage_id], FLOOR_DECAL_OFS.get(stage_id))

    # claude-s2 E11c: crowd (pack items 10-13 + TOC meta entry motions) posed in one frame, baked as static layer-1 geometry
    mob = None
    if MOB and stage_id in _mob().MOB_STAGES:
        meta = read_toc_entry(elf, data, toc_idx - 2)
        # claude-s2 E11d: layer 6 = static fallback (skipped by runtimes that load the animated stage_SS.mob)
        mob = _mob().bake_mob(pack, meta, gidx_to_idx, verts, indices, submeshes, layer=6,
                              parse_material=parse_material, unpack_half=unpack_half)

    out_bin = os.path.join(out_dir, f"stage_{stage_id:02d}.bin")
    write_t5st(out_bin, stage_id, textures, verts, indices, submeshes)

    # claude-s2 E13a: object animation (pack item 19) -> stage_SS.anm (only when there is any)
    if ANIM:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import stage_anim as SA
        trk, amats, ast = SA.build_anim(pack)
        anm_path = os.path.join(out_dir, f"stage_{stage_id:02d}.anm")
        if trk:
            n = SA.write_anm(anm_path, stage_id, trk, amats)
            print(f"  animacion: {ast['tracks']} pistas ({ast['skipped']} sin hueso, {ast.get('spins', 0)} giros continuos, {ast.get('inherited', 0)} heredadas), {ast['frames']} fotogramas, "
                  f"err. reposo {ast['max_err']:.3f}, registros raros {ast['odd']} -> {anm_path} ({n:,} bytes)")
        elif os.path.exists(anm_path):
            os.remove(anm_path)

    # claude-s2 E14a: texture animation (O_TXA group tags: fire, candles...) -> stage_SS.txa (only when there is any)
    txa_path = os.path.join(out_dir, f"stage_{stage_id:02d}.txa")
    if TXA:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import stage_txa as ST
        tent, tfr, tst = ST.build_txa(pack, submeshes, textures, gidx_to_idx)
        if tent:
            n = ST.write_txa(txa_path, stage_id, tent, tfr)
            print(f"  texanim  : {tst['subs']} submallas, {tst['seqs']} secuencias ({len(tfr)} fotogramas), "
                  f"N distinto {tst['n_mismatch']}, sin secuencia {tst['single']} -> {txa_path} ({n:,} bytes)")
        elif os.path.exists(txa_path):
            os.remove(txa_path)

    # claude-s2 E15b: distance fades (O_ODISTA/O_ODISTU group tags: Moonlit plumes...) -> stage_SS.odi
    odi_path = os.path.join(out_dir, f"stage_{stage_id:02d}.odi")
    if ODI and stage_id in ODI_STAGES:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import stage_odist as SO
        ocl, oent = SO.build_odi(pack, submeshes, per_object=stage_id not in ODI_PER_VERTEX)
        if oent:
            n = SO.write_odi(odi_path, stage_id, ocl, oent)
            print(f"  distancia: {len(oent)} submallas, {len(ocl)} clases "
                  f"({'por objeto' if stage_id not in ODI_PER_VERTEX else 'por vertice'}) -> {odi_path} ({n:,} bytes)")
        elif os.path.exists(odi_path):
            os.remove(odi_path)

    # claude-s2 E20a: view-angle fades (MIF records with the OROT flag: edge walls, sky cards...) -> stage_SS.oro
    oro_path = os.path.join(out_dir, f"stage_{stage_id:02d}.oro")
    if ORO:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import stage_orot as SR
        rcl, rent, rng = SR.build_oro(pack, submeshes)
        if rent:
            n = SR.write_oro(oro_path, stage_id, rcl, rent)
            print(f"  angulo   : {rng} grupos, {len(rent)} submallas, {len(rcl)} clases -> {oro_path} ({n:,} bytes)")
        elif os.path.exists(oro_path):
            os.remove(oro_path)

    xs = [v[0] for v in verts]
    ys = [v[1] for v in verts]
    zs = [v[2] for v in verts]
    print(f"[stage {stage_id:02d} {name} (TDR pair={tdr_pair})]")
    print(f"  textures : {len(textures)} (DXT1/DXT5 level-0)")
    print(f"  submeshes: {len(submeshes)} across {n_layers} layers")
    print(f"  geometry : {len(verts)} verts, {len(indices)//3} tris")
    if mob:
        print(f"  publico  : {mob['n']} personas, {mob['v']} verts, {mob['t']} tris (horneado, capa 6)")
        mb = _mob().build_mob(pack, meta, gidx_to_idx, parse_material, unpack_half)
        mob_path = os.path.join(out_dir, f"stage_{stage_id:02d}.mob")
        n = _mob().write_mob(mob_path, stage_id, mb)
        print(f"  animado  : {mob_path} ({n:,} bytes; {len(mb['motions'])} movimientos, {mb['n_mats']} matrices)")
    bsub = [s for s in submeshes if s["bone"] >= 0]
    nb = sum(1 for s in bsub if s["baked"])
    print(f"  huesos   : {len(bsub)} subs ({sum(s['index_count'] for s in bsub)//3} tris), {nb} horneadas en reposo")
    if nb != len(bsub):
        raise RuntimeError("boned submeshes without MIF matrix")
    print(f"  bbox X   : [{min(xs):.1f}, {max(xs):.1f}]")
    print(f"  bbox Y   : [{min(ys):.1f}, {max(ys):.1f}]")
    print(f"  bbox Z   : [{min(zs):.1f}, {max(zs):.1f}]")
    print(f"  output   : {out_bin} ({os.path.getsize(out_bin):,} bytes)")

    if export_obj:
        obj_path = os.path.join(out_dir, f"debug_{stage_id:02d}", f"stage_{stage_id:02d}.obj")
        write_obj(obj_path, verts, indices, submeshes)
        print(f"  debug obj: {obj_path} ({os.path.getsize(obj_path):,} bytes)")
    if dump:
        dump_materials(submeshes)


def dump_materials(submeshes: list):
    """--dump: distinct material signatures (layer, blend, alpha test, cull, textures/uvsets, props)."""
    sig = {}
    for s in submeshes:
        m = s["mat"]
        props = ",".join(sorted({n for n, _ in m["props"] if not n.startswith("NUDef_")}))
        k = (s["layer"], s["bone"] >= 0, m["src"], m["dst"], m["atest"], m["afunc"], m["cull"],
             len(m["texs"]), tuple(t["uvset"] for t in m["texs"]), tuple(t["mapmode"] for t in m["texs"]),
             f"{s['uvsz']:02X}", props)
        e = sig.setdefault(k, [0, 0])
        e[0] += 1
        e[1] += s["index_count"] // 3
    print("  materiales (capa hueso src dst atest afunc cull ntex uvset mapmode uvsz props): n_sub tris")
    for k in sorted(sig):
        lay, bone, src, dst, at, af, cull, nt, uvs, mm, uvsz, props = k
        print(f"    L{lay} {'H' if bone else '-'} src={src:03X} dst={dst:2d} at={at},{af} cull={cull:04X} "
              f"tex={nt} uvset={uvs} mm={mm} uvsz={uvsz} [{props}]: {sig[k][0]} sub, {sig[k][1]} tris")


def main():
    ap = argparse.ArgumentParser(description="Extract T5 stages from T5DR PS3 for tkdr-nx")
    ap.add_argument("--eboot", required=True, help="Path to NPUB30009 EBOOT.elf")
    ap.add_argument("--data", required=True, help="Path to NPUB30009 T55DATA1.BIN")
    ap.add_argument("--stage", type=int, default=0, help="T5 stage id (0=Dragon's Nest)")
    ap.add_argument("--all", action="store_true", help="Extract all 15 classic T5 stages")
    ap.add_argument("--out", default="local/stages/t5", help="Output directory")
    ap.add_argument("--obj", action="store_true", help="Also export Wavefront .obj for inspection")
    ap.add_argument("--dump", action="store_true", help="Print distinct material signatures per stage")
    ap.add_argument("--u8-raw", action="store_true", help="E10b: old v3 output (u8 vertex colour 128 = 1.0)")
    ap.add_argument("--no-anim", action="store_true", help="E13a: do not write stage_SS.anm")
    ap.add_argument("--no-txa", action="store_true", help="E14a: do not write stage_SS.txa")
    ap.add_argument("--no-odi", action="store_true", help="E15b: do not write stage_SS.odi")
    ap.add_argument("--no-oro", action="store_true", help="E20a: do not write stage_SS.oro")
    ap.add_argument("--no-mips", action="store_true", help="E22a: keep only mip level 0 of each texture (previous output)")
    ap.add_argument("--no-zforce", action="store_true", help="E17b: do not write the layer-0 ZFORCE distances")
    ap.add_argument("--no-sun", action="store_true", help="E12a: keep the sun at its T5 elevation")
    ap.add_argument("--no-mob", action="store_true", help="E11c: do not bake the crowd (previous output)")
    args = ap.parse_args()
    global U8_UNIT, T5ST_VERSION, MOB, SUN, ANIM, TXA, ODI, ORO, ZFORCE, MIPS
    ZFORCE = not args.no_zforce
    MIPS = not args.no_mips
    ANIM = not args.no_anim
    TXA = not args.no_txa
    ODI = not args.no_odi
    ORO = not args.no_oro
    SUN = not args.no_sun
    U8_UNIT = not args.u8_raw
    MOB = not args.no_mob
    if args.u8_raw:
        T5ST_VERSION = 3

    ids = sorted(T5_STAGES.keys()) if args.all else [args.stage]
    for sid in ids:
        extract_stage(args.eboot, args.data, sid, args.out, args.obj, args.dump)


if __name__ == "__main__":
    main()
