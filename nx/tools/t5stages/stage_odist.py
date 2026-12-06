#!/usr/bin/env python3
"""claude-s2 E15b / E21a: T5 distance fades -> stage_SS.odi for t5stage.c.

E15b read the '_O_ODISTA..' / '_O_ODISTU..' group tags. E21a: like OROT (stage_orot.py), the converter turns the tag
into fields of the group's 0xC0-byte MIF record (pack item 3), inherited by the children of the tagged Maya node, so
the record is what counts (Secret Garden: 1 tagged group, 140 flagged ones = the plants of the arena):
  +0x40 f32[3] group origin (row 3 of the matrix at +0x10, world, T5 units), +0x54 u32 flags,
  +0x6c f32 a, +0x70 b, +0x74 c, +0x78 d (T5 units: 1000 = 1 m).
TDR f_089A5E70 (build/gen/funcs_022.c): d = distance from the camera (0x09B88590) to the object's origin;
  mode = flags & 3: 1 = appear (0 at a, 1 at b), 2 = vanish (1 at a, 0 at b), else no fade;
  flags & 4 with mode 1: from d >= b on, (c, d) vanish instead (1 at c, 0 at d).
Classes (metres): (near0, near1, far1, far0) = mode 1 (a, b, 0, 0) or (a, b, c, d) with bit 4, mode 2 (0, 0, a, b).
per_object (every stage but Moonlit, whose plumes travel with the wrapped floor, E8e/E8f): one class per group with
its origin; the runtime computes the alpha per class once per frame and skips the batches at 0 (TDR's behaviour).
Otherwise the old per-vertex fade (k_t5_vs u_fade), one class per distinct fade.

stage_SS.odi (little-endian):
  'T5OD', u32 version 2, u32 stage, u32 n_classes, u32 n_entries
  class[n]: f32 near0, near1, far1, far0 (metres; near1 <= near0 = no near fade, far0 <= far1 = no far fade),
            f32 cx, cy, cz (group origin, T5 units), f32 per_object (1 or 0)
  entry[n]: u32 submesh index (.bin order), u32 class
(version 1: 4-float classes, per vertex; the runtime still reads it)
"""
import struct

T5OD_VERSION = 2
M_TO_UNITS = 1000.0


def mif_odist(pack):
    """{(layer, group): ((near0, near1, far1, far0) in metres, (cx, cy, cz))} for the MIF records with a fade."""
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
            mode = fl & 3
            a, b, c, d = (x / M_TO_UNITS for x in struct.unpack_from("<4f", L, r + 0x6c))
            if mode == 1:
                f = (a, b, c, d) if fl & 4 else (a, b, 0.0, 0.0)
            elif mode == 2 and not fl & 4:
                f = (0.0, 0.0, a, b)
            else:
                continue  # TDR leaves the alpha alone (mode 0/3); mode 2 + bit 4 does not occur in T5
            out[(li, g)] = (f, struct.unpack_from("<3f", L, r + 0x40))
    return out


def build_odi(pack, submeshes, per_object=True):
    """(classes, entries) for the submeshes whose MIF group has a distance fade."""
    mo = mif_odist(pack)
    classes, entries, index = [], [], {}
    for si, s in enumerate(submeshes):
        g = s.get("group")
        if g is None:
            continue
        k = mo.get((s["layer"], g))
        if k is None:
            continue
        f, c = k
        key = (s["layer"], g) if per_object else f
        if key not in index:
            index[key] = len(classes)
            classes.append(f + (tuple(c) + (1.0,) if per_object else (0.0, 0.0, 0.0, 0.0)))
        entries.append((si, index[key]))
    return classes, entries


def write_odi(path, stage_id, classes, entries):
    with open(path, "wb") as f:
        f.write(struct.pack("<4sIIII", b"T5OD", T5OD_VERSION, stage_id, len(classes), len(entries)))
        for c in classes:
            f.write(struct.pack("<8f", *c))
        for si, ci in entries:
            f.write(struct.pack("<II", si, ci))
        return f.tell()
