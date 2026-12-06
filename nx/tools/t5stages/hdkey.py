"""claude-s2 E31. hdkey.py ST gid,..: PPSSPP-style keys (quick hash, clut xxh32) of TDR pack textures, original and .pak; looks them up in textures.ini."""
import os, sys, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tdrtex as T, mho_compare as M, extract as X, ntpp as N
INI = os.path.join(T.REPO, "local", "textures", "ULUS10139", "textures.ini")
def xxh32(p, seed):
    P1, P2, P3, P4, P5 = 2654435761, 2246822519, 3266489917, 668265263, 374761393
    m = 0xffffffff; rotl = lambda x, r: ((x << r) | (x >> (32 - r))) & m
    n = len(p); i = 0
    if n >= 16:
        v = [(seed + P1 + P2) & m, (seed + P2) & m, seed, (seed - P1) & m]
        while i + 16 <= n:
            for k in range(4):
                v[k] = (rotl((v[k] + struct.unpack_from("<I", p, i + 4 * k)[0] * P2) & m, 13) * P1) & m
            i += 16
        h = (rotl(v[0], 1) + rotl(v[1], 7) + rotl(v[2], 12) + rotl(v[3], 18)) & m
    else:
        h = (seed + P5) & m
    h = (h + n) & m
    while i + 4 <= n:
        h = (rotl((h + struct.unpack_from("<I", p, i)[0] * P3) & m, 17) * P4) & m; i += 4
    while i < n:
        h = (rotl((h + p[i] * P5) & m, 11) * P1) & m; i += 1
    h ^= h >> 15; h = (h * P2) & m; h ^= h >> 13; h = (h * P3) & m; h ^= h >> 16
    return h
ini = {}
for ln in open(INI, encoding="utf-8", errors="replace"):
    if "=" in ln and not ln.startswith("#"):
        k, v = ln.split("=", 1); k = k.strip()
        if len(k) == 24: ini[k.lower()] = v.strip()
lo_index = {}
for k, v in ini.items():
    lo_index.setdefault(k[8:16], []).append((k, v))
st = int(sys.argv[1]); gids = {int(g, 16) for g in sys.argv[2].split(",")}
tdr, key = T.read_tdr(st)
packs = {"orig": M.pack_items(tdr)[1]}
pak = os.path.join(T.REPO, "local", "stages", "t5", f"tdr_{st:02d}.pak")
if os.path.exists(pak): packs["pak"] = M.pack_items(X.t55_decode(open(pak, "rb").read(), key)[0])[1]
for lab, it in packs.items():
    for t in N.parse(bytearray(it)):
        if (t["gid"] & 0xfff) not in gids: continue
        pal = bytes(it[t["pal"]:t["pal"] + t["psz"]])
        lw, lh = t["w"].bit_length() - 1, t["h"].bit_length() - 1
        texsize = lw | (lh << 8)
        clutfmt = 3 | (0xff << 8)
        lo = (texsize & 0xF0F) ^ xxh32(pal, 0xC0108888) ^ (0xC5000000 | clutfmt)
        hits = lo_index.get(f"{lo:08x}", [])
        print(lab, hex(t["gid"] & 0xfff), f"{t['w']}x{t['h']}", f"lo={lo:08x}", [(k[16:], v) for k, v in hits][:3])
