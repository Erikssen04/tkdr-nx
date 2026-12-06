"""dumptex.py <stage_NN.bin> <out_dir> <tex_idx>... (claude-s2 E6b): T5ST texture -> PNG (RGB + alpha), prints means."""
import struct, sys, io, os
from PIL import Image
path, outdir = sys.argv[1], sys.argv[2]
ids = [int(x) for x in sys.argv[3:]]
d = open(path, "rb").read()
os.makedirs(outdir, exist_ok=True)
for i in ids:
    w, h, fmt, gidx, off, sz = struct.unpack_from("<HHIIII", d, 32 + 20 * i)
    four = b"DXT5" if sz == w * h else b"DXT1"
    hdr = struct.pack("<4sIIIIIII", b"DDS ", 124, 0x1007 | 0x80000, h, w, sz, 0, 1) + b"\0" * 44
    hdr += struct.pack("<II4sIIIII", 32, 4, four, 0, 0, 0, 0, 0)
    hdr += struct.pack("<IIIII", 0x1000, 0, 0, 0, 0)
    im = Image.open(io.BytesIO(hdr + d[off:off + sz])).convert("RGBA")
    px = list(im.getdata())
    a = sum(p[3] for p in px) / len(px)
    rgb = [sum(p[c] for p in px) / len(px) for c in range(3)]
    print(i, w, h, four.decode(), "mean rgb", [round(x) for x in rgb], "mean a", round(a))
    big = im.resize((w * 2, h * 2), Image.NEAREST)
    big.save(os.path.join(outdir, f"t{i}.png"))
    # alpha as gray
    im.getchannel("A").resize((w * 2, h * 2), Image.NEAREST).save(os.path.join(outdir, f"t{i}_a.png"))
