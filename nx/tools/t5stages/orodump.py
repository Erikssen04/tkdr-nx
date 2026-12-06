"""Dump OROT groups (MIF record matrix) with their submeshes' centres. usage: orodump.py <eboot> <data> <stage> <outdir>"""
import os, struct, sys
sys.path.insert(0, os.path.join(os.getcwd(), "nx", "tools", "t5stages"))
import stage_orot as SR
import extract as EX

orig = SR.build_oro


def dump(pack, submeshes):
    o, s = struct.unpack_from("<2I", pack, 4 + 8 * 3)
    m = pack[o:o + s]
    n, = struct.unpack_from("<I", m, 0)
    recs = {}
    for li in range(n):
        lo, ls = struct.unpack_from("<2I", m, 4 + 8 * li)
        L = m[lo:lo + ls]
        if ls < 0x40 or L[:3] != b"MIF":
            continue
        ng, gofs = struct.unpack_from("<II", L, 0x10)
        for g in range(ng):
            r = gofs + g * 0xC0
            fl, = struct.unpack_from("<I", L, r + 0x54)
            mat = struct.unpack_from("<16f", L, r + 0x10)
            recs[(li, g)] = (fl, mat, struct.unpack_from("<3f", L, r + 0x7c))
    byg = {}
    for si, sm in enumerate(submeshes):
        if sm.get("group") is None:
            continue
        byg.setdefault((sm["layer"], sm["group"]), []).append(si)
    for k in sorted(byg):
        fl, mat, pab = recs.get(k, (0, None, None))
        if not fl & 8:
            continue
        rows = [mat[i * 4:i * 4 + 4] for i in range(4)]
        print(f"grupo capa {k[0]} g {k[1]} flags {fl:#x} p,a,b {tuple(round(x, 2) for x in pab)}")
        for i, rw in enumerate(rows):
            print(f"   fila {i}: " + " ".join(f"{x:9.3f}" for x in rw))
        for si in byg[k]:
            print(f"   sub {si}")
    return orig(pack, submeshes)


SR.build_oro = dump
sys.modules["stage_orot"] = SR
EX.extract_stage(sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4], False)
