"""tdrtex.py ST [gid,...]: sheet of TDR pack item-1 (NTPP) textures with their mean colour, original and .pak
-> local/tdrtex/tdrtex_ST_{orig,pak}.png. claude-s2 E31 (diagnostic, read-only)."""
import os, struct, sys
REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "nx", "tools", "t5stages"))
import extract as X, mho_compare as M, ntpp as N
from PIL import Image, ImageDraw

OUT = os.path.join(REPO, "local", "tdrtex")
os.makedirs(OUT, exist_ok=True)


def decode(b, t):
    n = 16 if (t["tf"] & 0xf) == 4 else 256
    wbytes = t["w"] // 2 if n == 16 else t["w"]
    d = b[t["data"]:t["data"] + t["dsz"]]
    if t["tf"] & 0x80:
        d = N._swz(d, wbytes, t["h"], True)
    pal = b[t["pal"]:t["pal"] + 4 * n]
    if n == 16:
        idx = []
        for x in d:
            idx += [x & 15, x >> 4]
    else:
        idx = list(d)
    px = bytearray()
    for i in idx[:t["w"] * t["h"]]:
        px += pal[4 * i:4 * i + 4]
    return Image.frombytes("RGBA", (t["w"], t["h"]), bytes(px))


def read_tdr(st):
    e = open(M.PSP_ELF, "rb").read()
    tab = M.psp_va2off(e, M.FILE_TABLE_VA)
    f, base = M.iso_file(M.ISO, "/PSP_GAME/USRDIR/TKPDATA1.BIN")
    idx = 2699 + 4 * (st - 16)
    sec, sz = struct.unpack_from("<II", e, tab + 40 * idx)
    key, = struct.unpack_from("<I", e, tab + 40 * idx + 32)
    f.seek((base + sec) * 2048)
    return X.t55_decode(f.read(sz), key)[0], key


def sheet(it1, gids, label):
    ts = [t for t in N.parse(it1) if (not gids or (t["gid"] & 0xfff) in gids)]
    cell = 140
    cols = 6
    rows = (len(ts) + cols - 1) // cols
    im = Image.new("RGB", (cols * cell, rows * (cell + 14)), (255, 0, 255))
    dr = ImageDraw.Draw(im)
    for k, t in enumerate(ts):
        x, y = (k % cols) * cell, (k // cols) * (cell + 14)
        try:
            img = decode(it1, t)
        except Exception as ex:
            dr.text((x, y), str(ex)[:20], fill=(0, 0, 0)); continue
        s = min(cell / t["w"], cell / t["h"], 4)
        img = img.resize((max(1, int(t["w"] * s)), max(1, int(t["h"] * s))), Image.NEAREST)
        bg = Image.new("RGBA", img.size, (90, 90, 90, 255))
        bg.alpha_composite(img)
        im.paste(bg.convert("RGB"), (x, y))
        # mean colour of opaque pixels
        px = [p for p in decode(it1, t).getdata() if p[3] > 128]
        mc = tuple(sum(p[c] for p in px) // max(1, len(px)) for c in range(3)) if px else (0, 0, 0)
        dr.text((x + 2, y + cell), f"{t['gid'] & 0xfff:03X} {t['w']}x{t['h']} {mc}", fill=(255, 255, 255))
    p = os.path.join(OUT, f"tdrtex_{label}.png")
    im.save(p)
    print(p)


if __name__ == "__main__":
    st = int(sys.argv[1])
    gids = {int(g, 16) for g in sys.argv[2].split(",")} if len(sys.argv) > 2 else set()
    tdr, key = read_tdr(st)
    sheet(M.pack_items(tdr)[1], gids, f"{st}_orig")
    pak = os.path.join(REPO, "local", "stages", "t5", f"tdr_{st:02d}.pak")
    if os.path.exists(pak):
        new = X.t55_decode(open(pak, "rb").read(), key)[0]
        sheet(M.pack_items(new)[1], gids, f"{st}_pak")
