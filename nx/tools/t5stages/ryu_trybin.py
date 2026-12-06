"""ryu_trybin.py <out.png> [shots_dir] (claude-s2 E4b/E4d; run right after ryu_sweep.py with TKDR_T5_FORCE=NN
TKDR_T5_BLEND_TRY=1). The log has 't5blend: candidato K desde t=' with K = 9 for the flat magenta mark slot and 0..4 for
candidates. For each K, picks the (mark shot, candidate shot) pair 1-2 s apart with the most magenta in the mark shot and
draws one row: full mark shot, full candidate shot, and both cropped to the magenta bounding box (2x)."""
import glob, os, re, sys
import numpy as np
from PIL import Image, ImageDraw

SD = os.environ.get("TKDR_RYU_SD") or os.path.join(os.environ.get("APPDATA", "."), "Ryujinx", "sdcard", "switch", "tkdr-nx")
shots = sys.argv[2] if len(sys.argv) > 2 else SD + "/logs/shots"
logf = shots + "/tkdr-nx.log" if os.path.exists(shots + "/tkdr-nx.log") else SD + "/logs/tkdr-nx.log"  # copy it with the shots
log = open(logf, encoding="utf-8", errors="replace").read().split("NUEVA SESION")[-1]
marks = [(float(t), int(k)) for k, t in re.findall(r"t5blend: candidato (\d) desde t=([\d.]+)s", log)]
NAMES = {0: "0 sA,sA", 1: "1 sA,1-sA", 2: "2 dstC,1-sA", 3: "3 0,1-sA", 4: "4 dstC,srcC"}


def slot_of(t):
    for i, (mt, k) in enumerate(marks):
        nxt = marks[i + 1][0] if i + 1 < len(marks) else 1e9
        if mt + 0.5 <= t < nxt:
            return k
    return None


files = {int(os.path.basename(f)[3:6]): f for f in glob.glob(shots + "/gl_*.ppm")}
slot = {t: slot_of(t) for t in files}
magenta = {}


def mag(t):
    if t not in magenta:
        a = np.asarray(Image.open(files[t]).convert("RGB")).astype(int)
        # mark = constant magenta * src colour (often ~128,0,128): G ~ 0, R ~ B
        m = (a[..., 1] < 15) & (np.abs(a[..., 0] - a[..., 2]) < 12) & (a[..., 0] > 40)
        magenta[t] = m
    return magenta[t]


best = {}
for t, k in slot.items():
    if k is None or k == 9:
        continue
    for dt in (1, 2):
        tm = t - dt
        if slot.get(tm) != 9:
            continue
        n = int(mag(tm).sum())
        if n > best.get(k, (0,))[0]:
            best[k] = (n, tm, t)
print({k: (v[0], v[1], v[2]) for k, v in sorted(best.items())})
W, H = 480, 272
rows = sorted(best)
im = Image.new("RGB", (4 * W, max(1, len(rows)) * H))
d = ImageDraw.Draw(im)
for r, k in enumerate(rows):
    n, tm, tc = best[k]
    m = mag(tm)
    ys, xs = np.nonzero(m)
    pad = 40
    box = (max(0, xs.min() - pad), max(0, ys.min() - pad), min(m.shape[1], xs.max() + pad), min(m.shape[0], ys.max() + pad))
    a, b = Image.open(files[tm]).convert("RGB"), Image.open(files[tc]).convert("RGB")
    for c, src in enumerate((a, b, a.crop(box), b.crop(box))):
        im.paste(src.resize((W, H)), (c * W, r * H))
    d.text((6, r * H + 6), f"mark gl_{tm:03d} ({n} px)", fill=(255, 255, 0))
    d.text((W + 6, r * H + 6), f"{NAMES.get(k, k)} gl_{tc:03d}", fill=(255, 255, 0))
im.save(sys.argv[1])
