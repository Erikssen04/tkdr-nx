#!/usr/bin/env python3
"""claude-s2 E20a: T5 view-angle fades ('_O_OROT<p>_<a>_<b>' group tags) -> stage_SS.oro for t5stage.c.

The converter turns the tag into fields of the group's 0xC0-byte MIF record (pack item 3), inherited by the
children of the tagged Maya node, so the record (not the name) is what counts; TDR's PSP engine does the same:
  +0x10 f32[16] matrix (row 2, +0x30 = local Z axis in the world), +0x54 u32 flags (bit 0x8 = OROT),
  +0x7c f32 p (minimum alpha, tag p / 100), +0x80 f32 a, +0x84 f32 b (degrees).
TDR f_089A37F0 (build/gen/funcs_022.c), called per object when the flag is set:
  V = camera vector at 0x09B785B0 with y = 0; c = dot(V, Z) / (|V| * |Z|) (|Z| in 3D; 0 if degenerate)
  t = 90 * (1 + c)                          (0 = camera looks against Z, 180 = along Z)
  alpha = 1 if t <= a, p if t >= b, else p + (1 - p) * (t - b) / (a - b)
Walls on the arena edge have Z pointing inwards: they vanish (p = 0) or turn to ghosts (p > 0) once the camera
is behind them; sky cards and the like drop out when they are behind the camera.

stage_SS.oro (little-endian):
  'T5OR', u32 version 1, u32 stage, u32 n_classes, u32 n_entries
  class[n]: f32 p, a, b, zx, zz   (zx, zz = horizontal Z components divided by |Z| in 3D, rounded to 1/1024)
  entry[n]: u32 submesh index (.bin order), u32 class
"""
import struct

T5OR_VERSION = 1
OROT_FLAG = 0x8
Q = 1024.0


def mif_orot(pack):
    """{(layer, group): (p, a, b, zx, zz)} for the MIF records with the OROT flag."""
    o, s = struct.unpack_from("<2I", pack, 4 + 8 * 3)
    m = pack[o:o + s]
    out = {}
    if len(m) < 4:
        return out
    n, = struct.unpack_from("<I", m, 0)
    for li in range(n):
        lo, ls = struct.unpack_from("<2I", m, 4 + 8 * li)
        L = m[lo:lo + ls]
        if ls < 0x40 or L[:3] != b"MIF":
            continue
        ng, gofs = struct.unpack_from("<II", L, 0x10)
        for g in range(ng):
            r = gofs + g * 0xC0
            fl, = struct.unpack_from("<I", L, r + 0x54)
            if not fl & OROT_FLAG:
                continue
            zx, zy, zz = struct.unpack_from("<3f", L, r + 0x30)
            p, a, b = struct.unpack_from("<3f", L, r + 0x7c)
            n3 = (zx * zx + zy * zy + zz * zz) ** 0.5
            if n3 > 0.0:
                zx, zz = round(zx / n3 * Q) / Q, round(zz / n3 * Q) / Q
            else:
                zx = zz = 0.0
            out[(li, g)] = (round(p, 4), a, b, zx, zz)
    return out


def build_oro(pack, submeshes):
    """(classes, entries, n_groups) for the submeshes whose group has the OROT flag."""
    mo = mif_orot(pack)
    classes, entries, groups = [], [], set()
    for si, s in enumerate(submeshes):
        g = s.get("group")
        if g is None:
            continue
        c = mo.get((s["layer"], g))
        if c is None:
            continue
        groups.add((s["layer"], g))
        if c not in classes:
            classes.append(c)
        entries.append((si, classes.index(c)))
    return classes, entries, len(groups)


def write_oro(path, stage_id, classes, entries):
    with open(path, "wb") as f:
        f.write(struct.pack("<4sIIII", b"T5OR", T5OR_VERSION, stage_id, len(classes), len(entries)))
        for c in classes:
            f.write(struct.pack("<5f", *c))
        for si, ci in entries:
            f.write(struct.pack("<II", si, ci))
        return f.tell()
