"""List OROT classes with their subs' centres: does Z point from the wall towards the arena centre?"""
import struct, sys, math
b = open(sys.argv[1], "rb").read()
oro = open(sys.argv[2], "rb").read()
only = set(int(a) for a in sys.argv[3:])
_, ver, st, nc, ne = struct.unpack_from("<4sIIII", oro, 0)
cls = [struct.unpack_from("<5f", oro, 20 + 20 * i) for i in range(nc)]
eo = 20 + 20 * nc
bycls = {}
for i in range(ne):
    s, c = struct.unpack_from("<II", oro, eo + 8 * i)
    bycls.setdefault(c, []).append(s)
mg, ver, sid, ntex, nsub, nv, ni, _ = struct.unpack_from("<4sIIIIIII", b, 0)
soff = 32 + ntex * 20
voff = soff + nsub * 96
ioff = voff + nv * 36
idx = struct.unpack_from("<%dI" % ni, b, ioff)
for c in sorted(bycls):
    if only and c not in only:
        continue
    p, a, bb, zx, zz = cls[c]
    print(f"clase {c}: p {p:.2f} a {a:.0f} b {bb:.0f} Z ({zx:+.2f},{zz:+.2f})")
    for s in sorted(bycls[c]):
        o = soff + s * 96
        fi, ic = struct.unpack_from("<II", b, o)
        layer = b[o + 8]
        at = b[o + 16]
        src = struct.unpack_from("<H", b, o + 12)[0]
        vs = set(idx[fi:fi + ic])
        pos = [struct.unpack_from("<3f", b, voff + v * 36) for v in vs]
        if not pos:
            continue
        cx = sum(q[0] for q in pos) / len(pos)
        cz = sum(q[2] for q in pos) / len(pos)
        al = [b[voff + v * 36 + 31] for v in vs]
        r = math.hypot(cx, cz)
        # inward = Z points from the sub towards the centre: dot(Z, -centre) > 0
        inward = (-(cx * zx + cz * zz) / r) if r > 1 else 0
        print(f"   sub {s:4d} capa {layer} {'pas2' if src else 'opaca'} at {at} centro ({cx:7.0f},{cz:7.0f}) Z hacia dentro {inward:+.2f} alfa_v [{min(al)}..{max(al)}]")
