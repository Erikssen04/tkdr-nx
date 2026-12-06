#!/usr/bin/env python3
"""Informe del perfilador de muestreo de tkdr-nx (F2.2, nx/switch/switch_prof.c).

Uso (en el host; necesita la tabla de simbolos de la MISMA build):
    python nx/tools/prof_report.py profile.bin build/switch/tkdr-<hash>.syms.txt [--from S] [--to S] [--top N]

profile.bin: palabras de 32 bits LE.
  muestra: [pc_offset] [lr_offset]   (0x7FFFFFFF = fuera de .text)
  marca:   [0xFFFFFFFF] [segundos]
"""
import argparse
import bisect
import collections
import re
import struct
import sys

MARK = 0xFFFFFFFF
OUTSIDE = 0x7FFFFFFF

RASTER_FUNCS = {
    "draw_prim", "draw_triangle", "draw_rect", "draw_line", "draw_point",
    "glr_vtx", "kick", "mul43", "rd_comp", "to_screen", "submit", "emit_triangle",
    "gpu_draw_prim", "gpu_block_transfer", "gpu_load_clut", "raster_flush",
    "gpu_resolve_all", "gpu_scanout_scaled", "raster_worker", "note_target",
    "surf_get", "surf_resolve_range", "surf_resolve", "surf_upload",
    "surf_vram_hash", "surf_at", "fb_write", "fb_read", "fb_decode16",
    "fb_encode16", "texel_addr", "c16_to_32", "glr_note_fb_access",
}

GE_FUNCS = {
    "run_list", "gpu_thread", "gpu_enqueue", "gpu_update_stall", "gpu_sync",
    "gpu_busy", "gpu_run_interrupts", "gpu_set_callbacks", "sched_wake_idle",
    "hle_time_us",
}

GLR_FUNCS = {
    "glr_state", "glr_vertices", "glr_texture", "glr_has_texture",
    "glr_fb_init", "glr_list_end", "glr_execute", "glr_present",
    "glr_present_pixels", "fbo_get", "buf_add", "blend_factor", "present_quad",
}


def load_syms(path):
    """Lee la salida de nm: 'addr [size] type name'. Solo texto (t/T/w/W)."""
    addrs, names = [], []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.rstrip("\r\n").split(" ", 3)
            if len(parts) < 3:
                continue
            if len(parts) == 4 and re.fullmatch(r"[0-9a-fA-F]+", parts[1]):
                addr, typ, name = parts[0], parts[2], parts[3]
            else:
                addr, typ, name = parts[0], parts[1], " ".join(parts[2:])
            if typ not in "tTwW":
                continue
            try:
                addrs.append(int(addr, 16))
            except ValueError:
                continue
            names.append(name)
    order = sorted(range(len(addrs)), key=lambda i: addrs[i])
    return [addrs[i] for i in order], [names[i] for i in order]


def lookup(addrs, names, pc):
    if pc == OUTSIDE:
        return "?(fuera_de_text)", 0
    i = bisect.bisect_right(addrs, pc) - 1
    if i < 0:
        return "?(%x)" % pc, 0
    return names[i], pc - addrs[i]


def base_sym(name):
    return name.split(".", 1)[0]


def family(name):
    b = base_sym(name)
    if name == "?(fuera_de_text)":
        return "fuera de .text (kernel / GL / mesa)"
    if b in RASTER_FUNCS or b.startswith(("surf_", "fb_", "gpu_")):
        return "raster / geom (raster.c)"
    if b in GE_FUNCS or b.startswith("ge_"):
        return "ge hilo / listas (ge.c)"
    if b in GLR_FUNCS or b.startswith("glr_"):
        return "glr (glr.c)"
    if b.startswith(("texrep_", "stbi")) or b in ("xxh32", "data_hash"):
        return "texreplace / png"
    if re.match(r"f_[0-9A-Fa-f]{8}", b):
        return "guest (f_*)"
    if b.startswith(("svc", "arm")):
        return "kernel (svc)"
    if b.startswith(("pthread", "sched", "_pthread")) or "mutex" in b or "cond" in b:
        return "pthreads / espera"
    if b.startswith(("tkdr_switch",)):
        return "diag / switch"
    if b.startswith(("mem", "str", "cos", "sin", "tan", "sqrt", "pow", "exp", "log", "floor", "ceil", "__", "_")):
        return "libc / libm"
    return "otros"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("profile")
    ap.add_argument("syms")
    ap.add_argument("--from", dest="t_from", type=float, default=0.0)
    ap.add_argument("--to", dest="t_to", type=float, default=1e9)
    ap.add_argument("--top", type=int, default=30)
    ap.add_argument("--pcs", type=int, default=20, help="Top exact PC offsets (for addr2line)")
    ap.add_argument("--base", type=lambda s: int(s, 16), default=None)
    a = ap.parse_args()

    addrs, names = load_syms(a.syms)
    data = open(a.profile, "rb").read()
    words = struct.unpack("<%dI" % (len(data) // 4), data[: len(data) // 4 * 4])

    t = 0
    max_t = 0
    self_cnt = collections.Counter()
    pc_cnt = collections.Counter()
    callers = collections.defaultdict(collections.Counter)
    fam = collections.Counter()
    total = 0

    for i in range(0, len(words) - 1, 2):
        w0, w1 = words[i], words[i + 1]
        if w0 == MARK:
            t = w1
            if t > max_t:
                max_t = t
            continue
        if t < a.t_from or t > a.t_to:
            continue
        pc = w0 if a.base is None or w0 == OUTSIDE else ((w0 - a.base) & 0x7FFFFFFF)
        lr = w1 if a.base is None or w1 == OUTSIDE else ((w1 - a.base) & 0x7FFFFFFF)
        name, _ = lookup(addrs, names, pc)
        lr_name, _ = lookup(addrs, names, lr)
        self_cnt[name] += 1
        pc_cnt[pc] += 1
        fam[family(name)] += 1
        callers[name][lr_name] += 1
        total += 1

    if not total:
        print("sin muestras en tramo [%g, %g] (max t=%d s)" % (a.t_from, a.t_to, max_t))
        return 1

    print("tramo=[%g, %g] s (duracion archivo=%d s)  muestras=%d (%.1f s a 500/s)\n"
          % (a.t_from, min(a.t_to, max_t), max_t, total, total / 500.0))
    print("== por familia ==")
    for k, v in fam.most_common():
        print("%6.2f%%  %7d  %s" % (100.0 * v / total, v, k))

    print("\n== tiempo propio por funcion (top %d) ==" % a.top)
    acc = 0
    for k, v in self_cnt.most_common(a.top):
        acc += v
        print("%6.2f%%  (acum %5.1f%%)  %7d  %s" % (100.0 * v / total, 100.0 * acc / total, v, k))
        for c, n in callers[k].most_common(3):
            print("                          %5.1f%%  <- %s" % (100.0 * n / v, c))

    print("\n== top %d PC exactos (para aarch64-none-elf-addr2line -e tkdr.elf -f -i) ==" % a.pcs)
    for pc, v in pc_cnt.most_common(a.pcs):
        name, off = lookup(addrs, names, pc)
        print("%6.2f%%  %7d  0x%08x  %s+0x%x" % (100.0 * v / total, v, pc, name, off))

    return 0


if __name__ == "__main__":
    sys.exit(main())
