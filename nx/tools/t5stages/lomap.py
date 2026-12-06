"""claude-s2 E31c. lomap.py ST lo,lo,..: which item-1 textures of TDR stage pack ST (original and .pak) have these keys.
The `lo` is the 2nd group of 8 hex digits of a `texlog` line (TEX_LOG=n in config.txt): `texlog ADDR WxH fmtN ADDRLOHASH -> HD`.
Textures not found here are outside the stage pack (e.g. 0x08E9xxxx = resident per-stage landing-effect bank)."""
import os, sys, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tdrtex as T, mho_compare as M, extract as X, ntpp as N
_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "hdkey.py")).read()
exec(_src[_src.index("def xxh32"):_src.index("ini = {}")])
st = int(sys.argv[1]); want = set(sys.argv[2].lower().split(","))
tdr, key = T.read_tdr(st)
packs = {"orig": M.pack_items(tdr)[1]}
pak = os.path.join(T.REPO, "local", "stages", "t5", f"tdr_{st:02d}.pak")
if os.path.exists(pak): packs["pak"] = M.pack_items(X.t55_decode(open(pak, "rb").read(), key)[0])[1]
for lab, it in packs.items():
    for t in N.parse(bytearray(it)):
        pal = bytes(it[t["pal"]:t["pal"] + t["psz"]])
        lw, lh = t["w"].bit_length() - 1, t["h"].bit_length() - 1
        lo = ((lw | (lh << 8)) & 0xF0F) ^ xxh32(pal, 0xC0108888) ^ (0xC5000000 | 0xff03)
        if f"{lo:08x}" in want: print(st, lab, hex(t["gid"] & 0xfff), f"{t['w']}x{t['h']}", f"{lo:08x}")
