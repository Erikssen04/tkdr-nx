"""Barrido visual de escenarios T5 en Ryujinx (claude-s2, E0). Requiere el .nro con TKDR_T5_FORCE (E0b+).
uso: python -B nx/tools/t5stages/ryu_sweep.py <nro> <etiqueta> [segundos] [secs_por_escenario] [extra config k=v ...]
Deja en local/sweeps/sweep_<etiqueta>/: stage_XX.png (hoja por escenario) y overview.png.
"""
import glob, os, re, shutil, subprocess, sys, time
from PIL import Image, ImageDraw

SD = os.environ.get("TKDR_RYU_SD") or os.path.join(os.environ.get("APPDATA", "."), "Ryujinx", "sdcard", "switch", "tkdr-nx")
RYU = os.environ.get("TKDR_RYU_EXE", "Ryujinx")
HERE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "local", "sweeps")

nro, tag = sys.argv[1], sys.argv[2]
secs = int(sys.argv[3]) if len(sys.argv) > 3 else 200
per = int(sys.argv[4]) if len(sys.argv) > 4 else 4
extra = sys.argv[5:]

cfg = ["GL_SHOTS=logs/shots", "RENDER_SCALE=2", "TKDR_UNLOCK_ALL=1", "TKDR_GPU_LOAD=0",
       "TKDR_T5_FORCE=all", f"TKDR_T5_FORCE_SECS={per}"]
# config.txt: the first line of a key wins (setenv(.., 0)), so extra k=v replace the defaults here
keys = {e.split("=", 1)[0] for e in extra}
cfg = [c for c in cfg if c.split("=", 1)[0] not in keys] + extra
with open(SD + "/config.txt", "w") as f:
    f.write("# claude-s2: barrido visual (sweep.py)\n" + "\n".join(cfg) + "\n")
shots = SD + "/logs/shots"
shutil.rmtree(shots, ignore_errors=True)
os.makedirs(shots)
p = subprocess.Popen([RYU, os.path.abspath(nro)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(secs)
subprocess.run(["taskkill", "/IM", "Ryujinx.exe", "/F"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(2)

log = open(SD + "/logs/tkdr-nx.log", encoding="utf-8", errors="replace").read()
sess = log.split("NUEVA SESION")[-1]
marks = [(float(t), int(s)) for s, t in re.findall(r"t5force: escenario T5 (\d+) desde t=([\d.]+)s", sess)]
for l in re.findall(r"t5stage: (?:cargado|shader|link|cabecera).*", sess):
    print(l)
out = os.path.join(HERE, f"sweep_{tag}")
shutil.rmtree(out, ignore_errors=True)
os.makedirs(out)
by_stage = {}
for f in sorted(glob.glob(shots + "/gl_*.ppm")):
    t = int(os.path.basename(f)[3:6])
    cur = None
    for i, (mt, sid) in enumerate(marks):
        nxt = marks[i + 1][0] if i + 1 < len(marks) else 1e9
        if mt + 0.5 <= t < nxt:  # skip the switching second
            cur = sid
    if cur is not None:
        by_stage.setdefault(cur, []).append(f)

def sheet(files, path, tw=480, th=272, cols=2, label=None):
    rows = (len(files) + cols - 1) // cols
    im = Image.new("RGB", (cols * tw, max(1, rows) * th))
    d = ImageDraw.Draw(im)
    for i, f in enumerate(files):
        x, y = (i % cols) * tw, (i // cols) * th
        im.paste(Image.open(f).convert("RGB").resize((tw, th)), (x, y))
        d.text((x + 4, y + 4), (label[i] if label else os.path.basename(f)[3:6]), fill=(255, 255, 0))
    im.save(path)

ov, ovl = [], []
for sid in sorted(by_stage):
    fs = by_stage[sid]
    sheet(fs[:6], os.path.join(out, f"stage_{sid:02d}.png"))
    ov.append(fs[len(fs) // 2]); ovl.append(f"{sid:02d}")
    print(f"stage {sid:02d}: {len(fs)} capturas")
if ov:
    sheet(ov, os.path.join(out, "overview.png"), tw=400, th=227, cols=4, label=ovl)
print("salida:", out)
