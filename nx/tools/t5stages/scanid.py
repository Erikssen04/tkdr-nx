"""For each console JPG: is it an ID map? which lotes cover the lower half, and are they outward OROT veils?"""
import collections, glob, os, re, struct, sys, math
from PIL import Image

LOG = sys.argv[1]
SHOTS = sys.argv[2]
STAGES = {"dragons nest": 0, "burning temple": 1, "waterfall": 2, "urban jungle": 3, "city at sunset": 4,
          "pirates cove": 6, "secret garden": 7, "cathedral": 8, "acid rain": 9, "hells gate": 11, "poolside": 13}
TOL = 6


def dec(p):
    r, g, b = p
    qr, qg, qb = round((r - 16) / 32), round((g - 16) / 32), round((b - 8) / 16)
    if not (0 <= qr < 8 and 0 <= qg < 8 and 0 <= qb < 16):
        return None
    if abs(r - (qr * 32 + 16)) > TOL or abs(g - (qg * 32 + 16)) > TOL or abs(b - (qb * 16 + 8)) > TOL:
        return None
    return qr | qg << 3 | qb << 6


sess = open(LOG, encoding="utf-8", errors="replace").read().split("NUEVA SESION")[-1]
blocks, cur = {}, {}
for l in sess.splitlines():
    m = re.match(r"t5id: lote (\d+) (=|\+) sub (\d+)(.*)", l)
    if m:
        cur.setdefault(int(m.group(1)), []).append((int(m.group(3)), m.group(4)))
        continue
    m = re.match(r"t5stage: cargado stage_(\d+)", l)
    if m and cur:
        blocks[int(m.group(1))] = cur
        cur = {}


def outward(stage):
    b = open(f"local/stages/t5/stage_{stage:02d}.bin", "rb").read()
    p = f"local/stages/t5/stage_{stage:02d}.oro"
    if not os.path.exists(p):
        return {}
    oro = open(p, "rb").read()
    _, ver, st, nc, ne = struct.unpack_from("<4sIIII", oro, 0)
    cls = [struct.unpack_from("<5f", oro, 20 + 20 * i) for i in range(nc)]
    mg, ver, sid, ntex, nsub, nv, ni, _ = struct.unpack_from("<4sIIIIIII", b, 0)
    soff = 32 + ntex * 20
    voff = soff + nsub * 96
    idx = struct.unpack_from("<%dI" % ni, b, voff + nv * 36)
    res = {}
    for i in range(ne):
        s, c = struct.unpack_from("<II", oro, 20 + 20 * nc + 8 * i)
        fi, ic = struct.unpack_from("<II", b, soff + s * 96)
        vs = set(idx[fi:fi + ic])
        cx = sum(struct.unpack_from("<f", b, voff + v * 36)[0] for v in vs) / len(vs)
        cz = sum(struct.unpack_from("<f", b, voff + v * 36 + 8)[0] for v in vs) / len(vs)
        r = math.hypot(cx, cz)
        res[s] = (-(cx * cls[c][3] + cz * cls[c][4]) / r) if r > 1 else 0.0
    return res


for f in sorted(glob.glob(os.path.join(SHOTS, "*.jpg"))):
    name = os.path.basename(f).lower()
    st = next((v for k, v in STAGES.items() if name.startswith(k)), None)
    im = Image.open(f).convert("RGB").resize((320, 180))
    px = im.load()
    c = collections.Counter()
    n = 0
    for y in range(90, 180):
        for x in range(320):
            k = dec(px[x, y])
            n += 1
            if k is not None:
                c[k] += 1
    frac = sum(c.values()) / n
    if frac < 0.3 or st is None:
        print(f"{os.path.basename(f)}: normal ({frac:.0%} decodificable)")
        continue
    info = blocks.get(st, {})
    ow = outward(st)
    print(f"{os.path.basename(f)}: IDs, escenario {st:02d}")
    for k, cnt in c.most_common(6):
        subs = info.get(k, [])
        desc = subs[0][1].strip() if subs else "?"
        flags = []
        for s, _ in subs:
            if s in ow:
                flags.append(f"sub {s} Z {'FUERA' if ow[s] < -0.5 else 'dentro'} {ow[s]:+.2f}")
        print(f"   lote {k:4d} {cnt / n:5.1%} subs {[s for s, _ in subs][:6]} {desc[:70]} {'; '.join(flags[:3])}")
