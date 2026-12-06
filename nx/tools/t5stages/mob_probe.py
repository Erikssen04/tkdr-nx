#!/usr/bin/env python3
"""claude-s2 E11: probe the T5 stage crowd ("mob") data. Read-only; prints, writes nothing derived from the game.

Findings (see nx/docs/CLAUDE-S2.md, E11 entry):
  pack item 10 = container (u32 n=32, (off,size) pairs) of skinned NDP3 mob models (hi/lo LOD pairs, vtype 0x11)
  pack item 11 = their MIF, item 12 = per-model skeleton block (+ zeroed runtime workspace)
  pack item 13 = 'POS' placement: hdr +0x48 u32 count, u32 offset; records of 0x70 bytes:
                 f32[16] matrix (row-major, T at [12..14]), f32[4] euler, f32[4] scale, i32[4] (id, motion, type, model)
  TOC meta entry (pack index - 2) = container of motion banks; each bank = container of 6, sub 0 = Tekken 0x64 motion
                 set: u16 0x64, u16 n_motions, u16 n_bones (23 humans, 18 Polar, 22 Hell's Gate), u16 desc[n_bones],
                 u32 offsets[n_motions] (4-byte aligned; repeated offsets = shared motion); motion: u16 frames, ...

Usage:
  python -B mob_probe.py --eboot EBOOT.elf --data T55DATA1.BIN --stage 3 pos|models|skel|motions
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import extract as X  # noqa: E402


def container(b: bytes):
    n, = struct.unpack_from("<I", b, 0)
    return [struct.unpack_from("<2I", b, 4 + 8 * k) for k in range(n)]


def item(pack: bytes, it: int) -> bytes:
    o, s = struct.unpack_from("<2I", pack, 4 + 8 * it)
    return pack[o:o + s]


def cmd_pos(pack):
    b = item(pack, 13)
    if b[:3] != b"POS":
        print("sin POS")
        return
    n, off = struct.unpack_from("<II", b, 0x48)
    print(f"POS: {n} registros")
    for r in range(n):
        o = off + r * 0x70
        M = struct.unpack_from("<16f", b, o)
        e = struct.unpack_from("<3f", b, o + 0x40)
        iv = struct.unpack_from("<4i", b, o + 0x60)
        print(f"{r:3d} T({M[12]:8.0f},{M[13]:6.0f},{M[14]:8.0f}) yaw {e[1]:6.2f} id {iv[0]:3d} mot {iv[1]:3d} "
              f"tipo {iv[2]} modelo {iv[3]}")


def cmd_models(pack):
    cont = item(pack, 10)
    for k, (so, ss) in enumerate(container(cont)):
        if not ss:
            continue
        ndp = cont[so:so + ss]
        _m, _fsz, _ver, ng, bs, be, ps, psz, vsz, vasz = struct.unpack_from(">4sIHHHHIIII", ndp, 0)
        texs = set()
        nv = 0
        for g in range(ng):
            _pb, pcnt, poff = struct.unpack_from(">hHI", ndp, 0x30 + g * 0x30 + 0x28)
            for pi in range(pcnt):
                q = poff + pi * 0x30
                vcnt, = struct.unpack_from(">H", ndp, q + 12)
                mat0, = struct.unpack_from(">I", ndp, q + 0x10)
                nv += vcnt
                texs.add(struct.unpack_from(">I", ndp, mat0 + 0x20)[0])
        print(f"modelo {k:2d}: {ng} grupos, huesos {bs}..{be}, {nv} vertices, vadd {vasz} B (64 B/vert), "
              f"tex {' '.join(f'{t:08x}' for t in sorted(texs))}")


def cmd_skel(pack):
    cont = item(pack, 12)
    for k, (so, ss) in enumerate(container(cont)):
        if not ss:
            continue
        b = cont[so:so + ss]
        (ao, asz), (bo, bsz) = container(b)[:2]
        a = b[ao:ao + asz]
        w0, nb = struct.unpack_from("<HH", a, 0)
        sc, = struct.unpack_from("<f", a, 4)
        po, to, ro = struct.unpack_from("<3I", a, 8)
        par = struct.unpack_from(f"<{nb}i", a, po)
        t0 = struct.unpack_from("<3f", a, to)
        zero = all(v == 0 for v in b[bo:bo + bsz])
        print(f"esqueleto {k:2d}: {nb} huesos (u16 {w0}), escala {sc:.2f}, padres {list(par)}, "
              f"T0 ({t0[0]:.0f},{t0[1]:.0f},{t0[2]:.0f}); bloque B {bsz} B {'a cero' if zero else 'con datos'}")


def cmd_motions(elf, data, toc_idx):
    meta = X.read_toc_entry(elf, data, toc_idx - 2)
    for k, (o, s) in enumerate(container(meta)):
        bank = meta[o:o + s]
        so, ss = container(bank)[0]
        m = bank[so:so + ss]
        typ, n, nb = struct.unpack_from("<3H", m, 0)
        desc = struct.unpack_from(f"<{nb}H", m, 6)
        offs = struct.unpack_from(f"<{n}I", m, (6 + 2 * nb + 3) & ~3)  # offset table is 4-byte aligned
        frames = [struct.unpack_from("<H", m, x)[0] for x in offs]
        print(f"banco {k}: tipo 0x{typ:x}, {n} movimientos, {nb} huesos, desc {' '.join(f'{d:x}' for d in desc)}")
        print(f"   fotogramas {frames}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--eboot", required=True)
    ap.add_argument("--data", required=True)
    ap.add_argument("--stage", type=int, required=True)
    ap.add_argument("what", choices=["pos", "models", "skel", "motions"])
    a = ap.parse_args()
    toc_idx = X.T5_STAGES[a.stage][0]
    if a.what == "motions":
        cmd_motions(a.eboot, a.data, toc_idx)
        return
    pack = X.read_toc_entry(a.eboot, a.data, toc_idx)
    {"pos": cmd_pos, "models": cmd_models, "skel": cmd_skel}[a.what](pack)


if __name__ == "__main__":
    main()
