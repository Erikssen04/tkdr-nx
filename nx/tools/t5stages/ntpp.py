"""ntpp.py (claude-s2 E18b): PSP texture pack "NTPP" (item 1 of the TDR stage packs; little-endian sibling of the PS3 NTP3).
u16 count at +6, textures from +0x10. Per texture: u32 total, u32 palette size, u32 data size, u16 header size, u16 colours,
+0x11 mips, +0x12 palette format (3 = RGBA8888), +0x13 pixel format (low nibble: 4 = CLUT4, 5 = CLUT8; 0x80 = PSP swizzle),
+0x14 u16 w, h; "GIDX" in the header (u32 gid at +8, the id materials and effects use). Layout: header, pixels, palette.
Checked on TDR 18 (67 textures, all CLUT4/CLUT8 swizzled): every texture decodes to a sensible image."""
import io, struct


def parse(b):
    assert b[:4] == b"NTPP", b[:4]
    n, = struct.unpack_from("<H", b, 6)
    p, out = 0x10, []
    for i in range(n):
        tot, psz, dsz, hsz, ncol = struct.unpack_from("<IIIHH", b, p)
        w, h = struct.unpack_from("<HH", b, p + 0x14)
        gi = b.find(b"GIDX", p, p + hsz)
        out.append(dict(i=i, off=p, tot=tot, psz=psz, dsz=dsz, hsz=hsz, ncol=ncol, pf=b[p + 0x12], tf=b[p + 0x13], w=w, h=h,
                        gid=struct.unpack_from("<I", b, gi + 8)[0] if gi >= 0 else None,
                        data=p + hsz, pal=p + hsz + dsz))
        p += tot
    return out


def _swz(d, wbytes, h, un):
    """PSP swizzle: 16-byte x 8-row blocks, row-major. un=True: swizzled -> linear."""
    out = bytearray(len(d))
    i = 0
    for by in range(0, h, 8):
        for bx in range(wbytes // 16):
            for y in range(8):
                o = (by + y) * wbytes + bx * 16
                if un:
                    out[o:o + 16] = d[i:i + 16]
                else:
                    out[i:i + 16] = d[o:o + 16]
                i += 16
    return bytes(out)


def clear(b, t):
    """Every palette entry fully transparent (the texture draws nothing)."""
    for k in range(t["pal"] + 3, t["pal"] + t["psz"], 4):
        b[k] = 0


def put_clut8(b, t, img):
    """Writes a PIL RGBA image (resized to the texture) into a swizzled CLUT8 texture with a 256-entry RGBA palette."""
    from PIL import Image
    assert t["tf"] == 0x85 and t["pf"] == 3 and t["psz"] == 1024 and t["dsz"] == t["w"] * t["h"]
    im = img.convert("RGBA").resize((t["w"], t["h"]), Image.LANCZOS)
    q = im.quantize(colors=256, method=Image.Quantize.FASTOCTREE)
    pal = (q.getpalette("RGBA") or [])[:1024]
    pal += [0] * (1024 - len(pal))
    b[t["pal"]:t["pal"] + 1024] = bytes(pal)
    b[t["data"]:t["data"] + t["dsz"]] = _swz(q.tobytes(), t["w"], t["h"], False)


def put_clut(b, t, img):
    """claude-s2 E23a: put_clut8 for CLUT4 or CLUT8 (palette RGBA8888, 16 or 256 entries; CLUT4 = low nibble first)."""
    from PIL import Image
    n = 16 if (t["tf"] & 0xf) == 4 else 256
    assert t["pf"] == 3 and t["psz"] == 4 * n and t["tf"] & 0x80
    wbytes = t["w"] // 2 if n == 16 else t["w"]
    assert t["dsz"] == wbytes * t["h"] and wbytes >= 16
    im = img.convert("RGBA").resize((t["w"], t["h"]), Image.LANCZOS)
    q = im.quantize(colors=n, method=Image.Quantize.FASTOCTREE)
    pal = (q.getpalette("RGBA") or [])[:4 * n]
    pal += [0] * (4 * n - len(pal))
    px = q.tobytes()
    if n == 16:
        px = bytes((px[k] & 15) | ((px[k + 1] & 15) << 4) for k in range(0, len(px), 2))
    b[t["pal"]:t["pal"] + 4 * n] = bytes(pal)
    b[t["data"]:t["data"] + t["dsz"]] = _swz(px, wbytes, t["h"], False)


def tint(b, t, mul):
    """claude-s2 E23a: palette RGB multiplied by mul (3 floats), alpha kept."""
    for k in range(t["pal"], t["pal"] + t["psz"], 4):
        for c in range(3):
            b[k + c] = min(255, round(b[k + c] * mul[c]))


def dds_image(tex):
    """PIL image of an NTP3 texture from extract.parse_ntp3 (DXT1/DXT5, level 0)."""
    from PIL import Image
    w, h, d = tex["w"], tex["h"], tex["data"]
    hdr = struct.pack("<4sIIIIIII", b"DDS ", 124, 0x1007 | 0x80000, h, w, len(d), 0, 1) + b"\0" * 44
    hdr += struct.pack("<II4sIIIII", 32, 4, b"DXT5" if tex["fmt"] == 2 else b"DXT1", 0, 0, 0, 0, 0)
    hdr += struct.pack("<IIIII", 0x1000, 0, 0, 0, 0)
    return Image.open(io.BytesIO(hdr + d)).convert("RGBA")
