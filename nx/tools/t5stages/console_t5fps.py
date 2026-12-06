"""FPS y GPU por escenario T5 a partir de tkdr-nx.log (claude-s2, E9a). Necesita la línea [HB-T5] (E9a+).
uso: python -B nx/tools/t5stages/console_t5fps.py <tkdr-nx.log> [min_frac]
Cuenta solo las ventanas del latido (5 s) en las que el escenario T5 se dibujó en al menos min_frac (0,9) de los
fotogramas presentados, para no mezclar menús, cargas ni el cambio de escenario.
claude-s2 E18: fps = pres/s (fotogramas que produce el juego); swap = imágenes que llegan a la pantalla. Antes solo se
miraba pres, que se queda en ~59 aunque se salten imágenes (Moonlit: pres 58,9, swap 33,0 en consola E17). Mirar swap.
"""
import re, sys

path = sys.argv[1]
min_frac = float(sys.argv[2]) if len(sys.argv) > 2 else 0.9
sess = open(path, encoding="utf-8", errors="replace").read().split("NUEVA SESION")[-1]

rows = {}  # (mode, stage) -> list of (pres, gpu, gpu_max)
cur = {}
skip = False  # the window that contains a stage switch also contains its load: not counted
for line in sess.splitlines():
    if line.startswith("t5force:"):
        skip = True
        continue
    m = re.match(r"\[HB\] t=([\d.]+)s mode=(\w+) \| vb=[\d.]+/s pres=([\d.]+)/s swap=([\d.]+)/s", line)
    if m:
        cur = {"t": float(m.group(1)), "mode": m.group(2), "pres": float(m.group(3)), "swap": float(m.group(4))}
        continue
    m = re.match(r"\[HB-SYS\].*gpu=([\d.]+)%\(max ([\d.]+)%\)", line)
    if m and cur:
        cur["gpu"], cur["gmax"] = float(m.group(1)), float(m.group(2))
        continue
    m = re.match(r"\[HB-T5\] escenario=(-?\d+) fotogramas=(\d+) de pres=(\d+)", line)
    if m and cur:
        sid, f, p = int(m.group(1)), int(m.group(2)), int(m.group(3))
        if sid >= 0 and p and f >= min_frac * p and not skip:
            rows.setdefault((cur["mode"], sid), []).append((cur["pres"], cur.get("gpu", -1), cur.get("gmax", -1), cur["swap"]))
        cur = {}
        skip = False

print(f"{'modo':9} esc ventanas  fps_min fps_med  swap_min swap_med  gpu_med gpu_max")
for (mode, sid) in sorted(rows):
    r = rows[(mode, sid)]
    fps = [x[0] for x in r]
    sw = [x[3] for x in r]
    gpu = [x[1] for x in r if x[1] >= 0]
    gmx = [x[2] for x in r if x[2] >= 0]
    g = f"{sum(gpu) / len(gpu):6.1f}% {max(gmx):6.1f}%" if gpu else "    n/d     n/d"
    print(f"{mode:9} {sid:02d}  {len(r):8d}  {min(fps):7.1f} {sum(fps) / len(fps):7.1f}  {min(sw):8.1f} {sum(sw) / len(sw):8.1f}  {g}")
