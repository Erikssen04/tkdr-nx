"""probe_uv.py <stage_NN.bin> <flags_hex>... (claude-s2 E6b): per-submesh position/UV ranges for materials with those NUD flags."""
import struct, sys
SUB_FMT = "<IIBBhHHBBHHBBI" + "hBBBBH" * 4 + "4x8f"
path = sys.argv[1]; want = sys.argv[2:]
d = open(path, "rb").read()
mg, ver, sid, nt, ns, nv, ni, _ = struct.unpack_from("<4sIIIIIII", d, 0)
so = 32 + 20 * nt; vo = so + 96 * ns; io = vo + 36 * nv
idx = struct.unpack_from(f"<{ni}I", d, io)
for i in range(ns):
    s = struct.unpack_from(SUB_FMT, d, so + 96 * i)
    fi, ic, layer, tc, bone, src, dst, at, af, ar, cull, env, npr, flags = s[:14]
    if f"{flags:08x}" not in want: continue
    t = s[14:38]
    vs = list(set(idx[fi:fi+ic]))
    P = [struct.unpack_from("<7f", d, vo + 36 * v) for v in vs]
    rng = lambda k: (round(min(p[k] for p in P), 2), round(max(p[k] for p in P), 2))
    print(f"{flags:08x} sub{i} L{layer} tris{ic//3} tex{[t[6*k] for k in range(tc)]} uvset{[t[6*k+3] for k in range(tc)]} "
          f"X{rng(0)} Y{rng(1)} Z{rng(2)} u0{rng(3)} v0{rng(4)} u1{rng(5)} v1{rng(6)} col{P[0][7:] if len(P[0])>7 else ''}")
