"""Decodifica el mapa de IDs de lotes T5 (claude-s2 E25a, TKDR_T5_IDMAP=1/2/3) de una captura de GL_SHOTS.
uso: python -B nx/tools/t5stages/idmap_decode.py <gl_NNN.ppm> <tkdr-nx.log> [x,y ...]
Sin puntos: los 25 lotes que más píxeles cubren. Con puntos (coordenadas de la captura, 960x544): el lote de cada uno.
JPG de consola: tolerancia 6 por canal (TKDR_IDMAP_TOL) y voto en 7x7.
Color: R = bits 0-2 (32*n+16), G = bits 3-5, B = bits 6-9 (16*n+8). Los píxeles que no caen en la rejilla (luchadores,
HUD, efectos PSP) se ignoran. El log da las líneas "t5id:" (submallas de cada lote) de la última sesión.
"""
import collections, os, re, sys
from PIL import Image


TOL = 0  # E25a: TKDR_IDMAP_TOL (or a .jpg input: 6) = per-channel slack for console JPG screenshots


def decode(p):
    r, g, b = p
    qr, qg, qb = round((r - 16) / 32), round((g - 16) / 32), round((b - 8) / 16)
    if not (0 <= qr < 8 and 0 <= qg < 8 and 0 <= qb < 16):
        return None
    if abs(r - (qr * 32 + 16)) > TOL or abs(g - (qg * 32 + 16)) > TOL or abs(b - (qb * 16 + 8)) > TOL:
        return None
    return qr | qg << 3 | qb << 6


im = Image.open(sys.argv[1]).convert("RGB")
TOL = int(os.environ.get("TKDR_IDMAP_TOL", "6" if sys.argv[1].lower().endswith((".jpg", ".jpeg")) else "0"))
if im.size != (960, 544):
    print(f"captura {im.size[0]}x{im.size[1]}: coordenadas en ese tamano")
sess = open(sys.argv[2], encoding="utf-8", errors="replace").read().split("NUEVA SESION")[-1]
# the "t5id:" block of a load comes before its "t5stage: cargado stage_NN" line; TKDR_IDMAP_STAGE=NN picks the stage
# (default: the last one loaded)
blocks, cur = {}, {}
last = None
for l in sess.splitlines():
    m = re.match(r"t5id: lote (\d+) (=|\+) (.*)", l)
    if m:
        cur.setdefault(int(m.group(1)), []).append(m.group(2) + " " + m.group(3))
        continue
    m = re.match(r"t5stage: cargado stage_(\d+)", l)
    if m and cur:
        blocks[int(m.group(1))] = cur
        last = int(m.group(1))
        cur = {}
want = int(os.environ.get("TKDR_IDMAP_STAGE", last if last is not None else -1))
info = blocks.get(want, {})
print(f"escenario {want:02d}: {len(info)} lotes en el log")
px = im.load()
W, H = im.size
if len(sys.argv) > 3:
    for a in sys.argv[3:]:
        x, y = (int(v) for v in a.split(","))
        k = decode(px[x, y])
        if k is None:  # JPG: the most common decodable lote in a 7x7 window
            c = collections.Counter(decode(px[i, j]) for i in range(max(0, x - 3), min(W, x + 4))
                                    for j in range(max(0, y - 3), min(H, y + 4)))
            c.pop(None, None)
            k = c.most_common(1)[0][0] if c else None
        print(f"({x},{y}) {px[x, y]} -> lote {k}")
        for s in info.get(k, []):
            print("    ", s)
else:
    c = collections.Counter()
    for y in range(H):
        for x in range(W):
            k = decode(px[x, y])
            if k is not None:
                c[k] += 1
    for k, n in c.most_common(25):
        print(f"lote {k:4d}: {n:6d} px  {info.get(k, ['?'])[0]}")
