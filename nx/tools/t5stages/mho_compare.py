"""mho_compare.py [--out DIR] (claude-s2 E8a): compares each T5 stage's MHO (PS3 pack item 15: walls/collision) with the MHO
of its TDR pair (PSP TKPDATA1.BIN). Read-only on the game files.

PSP side: file table at 0x08AFC234 in the EBOOT (40-byte entries: u32 sector, u32 size, 20 bytes (hash?), u32 0,
u32 key, u32 0); same cipher as T5DR PS3 (t55_decode: 0x800-byte XOR stream from the LCG k = 5k + 3, seeded with
`key`). Stage packs are 21-item packs like T5's; TDR stage S (16..35) is file 2699 + 4 * (S - 16).
Similarity = Jaccard of the sets of round coordinates (|v| >= 50, one decimal) found in the MHO: a coarse but
spatial measure (identical wall lines give 1.00)."""
import argparse, math, os, struct, sys, hashlib
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import extract as X

REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
ISO = os.environ.get("TKDR_ISO") or os.path.join(REPO, "local", "Tekken - Dark Resurrection.iso")
PSP_ELF = os.environ.get("TKDR_PSP_ELF") or os.path.join(REPO, "local", "ULUS10139_tkpsp.BIN")
PS3_DIR = os.environ.get("TKDR_PS3_DIR") or os.path.join(REPO, "..", "t5dr-switch", "sd_card", "switch", "t5dr-nx", "game", "dev_hdd0", "game", "NPUB30009", "USRDIR")
FILE_TABLE_VA = 0x08AFC234


def iso_file(iso, want):
    f = open(iso, "rb")
    rd = lambda lba, n: (f.seek(lba * 2048), f.read(n))[1]
    root = rd(16, 2048)[156:190]
    stack = [(struct.unpack_from("<I", root, 2)[0], struct.unpack_from("<I", root, 10)[0], "")]
    while stack:
        lba, size, path = stack.pop()
        d, p = rd(lba, size), 0
        while p < len(d):
            if d[p] == 0:
                p = (p // 2048 + 1) * 2048
                continue
            elba, esz = struct.unpack_from("<I", d, p + 2)[0], struct.unpack_from("<I", d, p + 10)[0]
            nm = d[p + 33:p + 33 + d[p + 32]].decode("latin1").split(";")[0]
            if nm not in ("\0", "\1"):
                full = path + "/" + nm
                if d[p + 25] & 2:
                    stack.append((elba, esz, full))
                elif full.upper() == want:
                    return f, elba
            p += d[p]
    raise SystemExit(f"{want} not in ISO")


def psp_va2off(e, va):
    phoff, = struct.unpack_from("<I", e, 0x1C)
    phnum, = struct.unpack_from("<H", e, 0x2C)
    for i in range(phnum):
        t, off, vaddr, _pa, fsz, _msz = struct.unpack_from("<6I", e, phoff + 32 * i)
        for v in (va, va - 0x08804000):
            if t == 1 and vaddr <= v < vaddr + fsz:
                return off + v - vaddr
    raise SystemExit("file table outside the EBOOT")


def pack_items(pack):
    n, = struct.unpack_from("<I", pack, 0)
    return [pack[o:o + s] for o, s in (struct.unpack_from("<2I", pack, 4 + 8 * i) for i in range(n))]


def coords(m):
    out = set()
    for p in range(0x4D0, len(m) - 3, 4):
        v, = struct.unpack_from("<f", m, p)
        if math.isfinite(v) and 50 <= abs(v) < 1e6 and v == round(v, 1):
            out.add(round(v))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", help="also write t5_NN.mho / tdr_SS.mho here")
    a = ap.parse_args()
    e = open(PSP_ELF, "rb").read()
    tab = psp_va2off(e, FILE_TABLE_VA)
    f, base = iso_file(ISO, "/PSP_GAME/USRDIR/TKPDATA1.BIN")
    pelf, pdata = os.path.join(PS3_DIR, "EBOOT.elf"), os.path.join(PS3_DIR, "T55DATA1.BIN")
    if a.out:
        os.makedirs(a.out, exist_ok=True)
    print("T5 -> TDR   MHO bytes (T5/TDR)  Jaccard  coords solo-T5/solo-TDR  fechas")
    for sid, (toc, name, pair) in sorted(X.T5_STAGES.items()):
        tdr_stage = 35 if sid == 15 else pair
        idx = 2699 + 4 * (tdr_stage - 16)
        sec, sz = struct.unpack_from("<II", e, tab + 40 * idx)
        key, = struct.unpack_from("<I", e, tab + 40 * idx + 32)
        f.seek((base + sec) * 2048)
        tdr_mho = pack_items(X.t55_decode(f.read(sz), key)[0])[15]
        t5_mho = pack_items(X.read_toc_entry(pelf, pdata, toc))[15]
        if tdr_mho[:3] != b"MHO" or t5_mho[:3] != b"MHO":
            raise SystemExit(f"stage {sid}: item 15 is not MHO")
        ct, cd = coords(t5_mho), coords(tdr_mho)
        jac = len(ct & cd) / max(1, len(ct | cd))
        date = lambda m: m[0x11:0x25].decode("latin1").strip("\0")
        print(f"{sid:02d} {name:18s} -> {tdr_stage}  {len(t5_mho):6d}/{len(tdr_mho):6d}  {jac:5.2f}  {len(ct - cd):3d}/{len(cd - ct):3d}"
              f"  {date(t5_mho)} / {date(tdr_mho)}{'  IDENTICO' if t5_mho == tdr_mho else ''}")
        if a.out:
            open(os.path.join(a.out, f"t5_{sid:02d}.mho"), "wb").write(t5_mho)
            open(os.path.join(a.out, f"tdr_{tdr_stage:02d}.mho"), "wb").write(tdr_mho)


if __name__ == "__main__":
    main()
