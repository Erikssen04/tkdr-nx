"""mho_pack.py [--out DIR] [--all] (claude-s2 E8b): for each T5 stage whose walls differ from its TDR pair (mho_compare.py),
writes DIR/tdr_SS.pak (+ tdr_SS.sha, its SHA-1 for the file table) = the TDR stage pack (PSP TKPDATA1.BIN file 2699 + 4 * (SS - 16)) with item 15 (MHO) replaced by
the T5 one, items re-laid contiguously (16-byte aligned, as the originals) and encrypted again with the same key, so
the game reads and decrypts it as its own. io.c serves it when that TDR stage is loaded as the pair of a selected T5
stage. Default: only the 9 stages with different walls (--all: the 15). Read-only on the game files."""
import argparse, hashlib, os, struct, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import extract as X
import mho_compare as M
import ntpp as N


# claude-s2 E12b: Acid Rain (TDR 26) does not load with its pack (it grows +9,408 B; console, E10c-E11a): user confirmed it
# opens without tdr_26.pak/.sha, so it keeps the TDR walls.
SKIP = {26}


# claude-s2 E12c / gemini-s3 G4: Final Stage is played on TDR 16 Ground Zero (was 31 Playroom, which has no floor-break
# model; Ground Zero has the same 29,632 B open MHO, no weather, and full floor break in item 4 slots 1/2/10). tdr_16.pak
# = Ground Zero with Inferno's (TDR 35) empty mob items (10-13); Ground Zero walls kept. Served while Final Stage is
# selected (TKDR_T5_FS_PAIR=16 in config.txt until extras.c default is updated in the next .nro build).
FS_PAIR, FS_MOB_FROM, MOB_ITEMS = 16, 35, (10, 11, 12, 13)


# claude-s2 E15e: TDR weather (falling snow and cold breath in Ominous Mist 25 = Cathedral's pair; petals in Heaven's Gate
# 28 = Hell's Gate's pair) lives in pack item 0: u32 5, then (offset, size) pairs (0x30, 0xa0) (0xd0, n) (.., 0) (.., 0x10)
# and the total size; section 1 (0xd0, n = 0x1c0 in 18/25/26/28/34/35, starts 00 15 07 05 + type) is the weather. The
# stages without weather (Great Plains 22...) have it empty: item 0 = 0xe0 bytes. Rebuilt the same way (own sections 0
# and 3 kept). Only for these pairs while their T5 stage is selected (the pack is served then); TDR itself is untouched.
# claude-s2 E16b: + Autumn Temple 18 (Burning Temple's pair; type 1 like 28: falling autumn leaves).
WEATHER_OFF = {18, 25, 28}
# claude-s2 E17c (discarded in E18a): clearing section 0's +0x54 (1 only in 18) did not stop the leaves (console E17).
# claude-s2 E18a: Autumn Temple 18 has a "mob" (items 10-13) with 2 POS records of type 5 at the origin, like Playroom's
# falling heart balloons (E12c): the autumn leaves thrown up when a fighter lands (console, Burning Temple after E16b/E17c).
# Same fix: Inferno's (35) empty mob items. Hypothesis until the console says so.
# claude-s2 E18b: E18a did not stop them either (console). Autumn Temple's effect table (item 8 "EFP") and item 7 are the
# same as Burning Temple's T5 pack: TDR only changed the textures. Particle gid 0x1002015E is a dust/smoke texture in T5
# (128x128 DXT5) and a maple leaf in TDR (texture 46 of item 1 "NTPP", 32x32 CLUT8); 0x10020179 and 0x10020178 (47, 58) are
# other leaves T5 does not have. 46 gets T5's dust (resized and quantised), 47 and 58 a transparent palette. The TDR
# stage geometry is not drawn on a T5 stage, so only TDR effects use these. Same pack size, only bytes change.
# claude-s2 E19a: console E18b: the T5 dust shows as flying grey squares (T5 draws it differently) and, on the paved part,
# the floor gets a grey cracked-stone decal (TDR-only textures 53/54/55/57/60, gids below, none in T5). All transparent.
MOB_OFF = {18}
# claude-s2 E22e: console E20a: Cathedral (pair 25) throws snow when a fighter lands, Hell's Gate (pair 28) green chunks of
# Heaven's Gate's floor. Item 9 is not it (it is a count + 32-byte entries {type, 2 floats, RGB, 0, 0}; no textures). Same
# fix as 18, by sight on the item 1 sheets (no console capture): 25 = frost spray 65 and snow puffs 19; 28 = the green floor
# 14/15 and green shard 47. Hypothesis until the console says so.
# claude-s2 E30d: console E29 (captures vs the real T5): Burning Temple has no crack when a fighter lands (the real one
# has it) -> the crack decals 0x084 (cracked centre) and 0x172 (thin cracks), the same images as T5's 0x0B0/0x0AF, are
# kept and tinted to the floor's warm colour; 0x174 (the grey plate), 0x138 and 0x15A stay transparent. Hell's Gate's
# crack is light (Heaven's Gate's): 0x0EF <- T5 0x0B1 (its dark crack), the break pieces 0x0E0 and chips 0x0F2 <- T5
# 0x0B0 (brown rock), darkened. Hypothesis until the console says so.
LEAF_TEX = {18: (1, {}, (0x1002015E, 0x10020179, 0x10020178,  # leaves / dust particles
                         0x10020138, 0x1002015A, 0x10020174)),  # grey plate of the floor decal
            25: (8, {0x10020156: 0x100201A1, 0x10020157: 0x100201B3}, (0x1002018E, 0x1002014A)),  # claude-s2 E31c
            21: (4, {}, ()),  # claude-s2 E31c: only TINT
            28: (11, {0x100200EF: 0x100200B1, 0x100200E0: 0x100200B0, 0x100200F2: 0x100200B0},
                 (0x1002005C, 0x1002005D, 0x10020077)),
            19: (2, {0x10020183: 0x100202A8, 0x1002016D: 0x100202A8, 0x10020162: 0x100202A8, 0x1002017A: 0x100202A9}, ()),
            22: (5, {}, ()),
            16: (15, {}, ())}  # gemini-s3 G4b: only TINT (Final Stage sobre Ground Zero)
# claude-s2 E30e: console E29: Moonlit has no petals when the fighters move. Its pair (Great Plains 22) throws grass
# blades (effect type 2 in every EFP record; texture 0x169, 32x16, tan; seen flying in Ryujinx). T5's petals are untextured
# white models (item 4 slots 0-3, 8x8 grey texture), so the blade becomes a generated bluish-white petal. Hypothesis.
PETAL = {22: (0x10020169,)}


def petal_img(w, h):
    from PIL import Image, ImageDraw, ImageFilter
    im = Image.new("RGBA", (w * 4, h * 4), (226, 232, 248, 0))
    ImageDraw.Draw(im).ellipse((w * 0.6, h * 0.5, w * 3.4, h * 3.5), fill=(226, 232, 248, 255))
    a = im.getchannel("A").filter(ImageFilter.GaussianBlur(w * 0.15))
    im.putalpha(a)
    return im.resize((w, h), Image.LANCZOS)
# TDR stage: (T5 stage id, {TDR gid: T5 gid whose image it gets}, gids made transparent)
# claude-s2 E23a: console E22d (capture): Waterfall's floor-break debris is grey stone, the real one earth brown. The break
# model is item 4 of both packs: TDR 19 draws it with 0x183 (grey stone, 16 refs) and crack 0x182 (17); T5 Waterfall with
# 0x083 (grey) + 0x2A8/0x2AA (brown earth) + crack 0x082. 0x183 gets T5's 0x2A8; the crack is tinted brown (TINT).
# claude-s2 E24d: console E23a: the crack turned brown but the flying chunks stay grey: they are not 0x183 (that is the cracked
# plate). The other rock textures of TDR 19's break model (item 4 refs): 0x16D (24), 0x162 (8), 0x17A (8) -> T5 earth too.
# claude-s2 E31a: console E30: both cracks still too light. Measured on the captures (7x7 means): Burning Temple's crack
# (102,86,64 in the pack) shows ~(115,98,63), grey-beige; the real floor/crack (103..119, 63..75, 36). Hell's Gate's pieces
# (57,48,36 in the pack) show (105..161, 99..141, 66..100), i.e. the game lights them ~x2.5; the real ones (18..34, 20..34,
# 9..17). Tints recomputed from the source images to land on those values.
# claude-s2 E31c: console E31 (TEX_LOG keys mapped with local/hdkey.py): Waterfall's flying slabs ARE T5's 0x2A8 (in 0x16D,
# 0x162, 0x17A, 0x183), but that "earth" is grey-beige (88,81,66) and the pair's cool light turns it grey -> tinted like the
# crack. City at Sunset: crack 0x286 and slabs 0x287 get the City Lights HD (grey stone) -> tinted to the floor's brown
# (console ~106,79,49); modified textures lose the HD. Cathedral: 0x156 (crack, drawn but lost on the dark floor) <- T5
# Cathedral's crack 0x1A1 and 0x157 (slabs) <- T5 0x1B3; its snow is not in the pack (a resident per-stage effect texture,
# 0x08E93E40 32x32, no HD) and the EFP picks it -> item 8 = T5 Cathedral's (EFP_T5). Final Stage (Playroom 31) has no break
# model at all: no data fix.
TINT = {19: {0x10020182: (1.0, 0.78, 0.55),
             0x1002016D: (1.15, 0.85, 0.55), 0x10020162: (1.15, 0.85, 0.55),  # claude-s2 E31c
             0x1002017A: (1.1, 0.82, 0.53), 0x10020183: (1.15, 0.85, 0.55)},
        21: {0x10020286: (1.1, 0.8, 0.5), 0x10020287: (1.18, 0.87, 0.53)},  # claude-s2 E31c
        18: {0x10020084: (0.95, 0.6, 0.33), 0x10020172: (0.95, 0.6, 0.33)},  # claude-s2 E30d, E31a
        28: {0x100200E0: (0.22, 0.23, 0.14), 0x100200F2: (0.22, 0.23, 0.14),  # claude-s2 E31a (E30d: 0.7, 0.7, 0.65)
             0x100200EF: (0.21, 0.21, 0.125)},
        # gemini-s3 G4b: console G4 showed Ground Zero's crack (0x10020219, mean RGB 91) and debris (0x10020012, 139)
        # as cool light grey against Final Stage's dark warm olive-brown floor -> darken and warm to match final stage real.
        16: {0x10020219: (0.55, 0.43, 0.23), 0x10020012: (0.42, 0.33, 0.18)}}
# claude-s2 E23b: console E22d: Cathedral (pair 25) still has the cold breath. Section 0 word at +0x74 (item 0 +0xa4) has bit
# 0x40000 only in the cold stages (TDR 25 Ominous Mist 0x44000, TDR 27 and T5 Polar Paradise 0x48080); T5 Cathedral 0.
# gemini-s3 G1: console E31c: EFP_T5 did not stop Cathedral's snow spray on landing. TDR 25's item 0 also has +0x60=0x8 (unique
# to Winter Palace; T5 Cathedral=0) and +0xa4 bit 0x4000 (only Meteor Shower 19 and Winter Palace 25; T5 Cathedral=0), and its
# item 17 (UNDNEW) has snow zones 1 (0x401, 9 polys at Y=1) and 2 (0x1000, at Y=30) on top of zone 0 (0x81, solid floor Y=0).
# Clear +0x60 and +0xa4 (0x44000), strip UNDNEW to zone 0 only, and revert EFP_T5 so TDR 25 uses its native item 4 slots.
SEC0_CLEAR = {25: ((0x60, 0x8), (0xa4, 0x44000))}  # TDR stage: tuple of (item 0 offset, bits cleared)
EFP_T5 = set()  # gemini-s3 G1: reverted E31c (did not stop snow spray in console E31c)
UND_ZONE0_ONLY = {25}  # gemini-s3 G1: strip item 17 (UNDNEW) to zone 0 only (removes snow zones 0x401/0x1000)


def strip_undnew_zone0(it17):
    cnt, off = struct.unpack_from("<II", it17, 0x30)
    if cnt <= 1 or off != 0x40:
        return None
    zsz, = struct.unpack_from("<I", it17, off + 24)
    out = bytearray(it17[:off + zsz])
    struct.pack_into("<I", out, 0x30, 1)
    return bytes(out)


def strip_weather(it0):
    w = struct.unpack_from("<10I", it0, 0)
    if w[0] != 5 or w[1:3] != (0x30, 0xa0) or w[3] != 0xd0 or w[4] == 0:
        return None
    s3o, s3n = w[7], w[8]
    out = bytearray(0x30)
    struct.pack_into("<10I", out, 0, 5, 0x30, 0xa0, 0xd0, 0, 0xd0, 0, 0xd0, s3n, 0xd0 + s3n)
    out += it0[0x30:0xd0] + it0[s3o:s3o + s3n]
    return bytes(out)


def build(pack, repl):
    """repl: {item index: new bytes}; items re-laid contiguously, 16-byte aligned."""
    items = M.pack_items(pack)
    for i, b in repl.items():
        items[i] = b
    first = struct.unpack_from("<I", pack, 4)[0]  # header (count + table + padding) kept as is
    out = bytearray(pack[:first])
    pos = first
    for i, it in enumerate(items):
        if len(it) == 0:
            struct.pack_into("<2I", out, 4 + 8 * i, pos, 0)
            continue
        pos = (pos + 15) & ~15
        out += b"\0" * (pos - len(out))
        struct.pack_into("<2I", out, 4 + 8 * i, pos, len(it))
        out += it
        pos += len(it)
    out += b"\0" * (((len(out) + 15) & ~15) - len(out))
    return bytes(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(M.REPO, "local", "stages", "t5"))
    ap.add_argument("--all", action="store_true")
    a = ap.parse_args()
    e = open(M.PSP_ELF, "rb").read()
    tab = M.psp_va2off(e, M.FILE_TABLE_VA)
    f, base = M.iso_file(M.ISO, "/PSP_GAME/USRDIR/TKPDATA1.BIN")
    pelf, pdata = os.path.join(M.PS3_DIR, "EBOOT.elf"), os.path.join(M.PS3_DIR, "T55DATA1.BIN")
    os.makedirs(a.out, exist_ok=True)
    def read_tdr(st):
        idx = 2699 + 4 * (st - 16)
        sec, sz = struct.unpack_from("<II", e, tab + 40 * idx)
        key, = struct.unpack_from("<I", e, tab + 40 * idx + 32)
        f.seek((base + sec) * 2048)
        return X.t55_decode(f.read(sz), key)[0], key, sz

    for sid, (toc, name, pair) in sorted(X.T5_STAGES.items()):
        st = FS_PAIR if sid == 15 else pair
        if st in SKIP:
            print(f"{sid:02d} {name:18s} -> {st}: excluido (no carga con pack), sin pack")
            continue
        tdr, key, sz = read_tdr(st)
        if sid == 15:
            inf = M.pack_items(read_tdr(FS_MOB_FROM)[0])
            repl = {i: inf[i] for i in MOB_ITEMS}
        else:
            t5m = M.pack_items(X.read_toc_entry(pelf, pdata, toc))[15]
            old = M.pack_items(tdr)[15]
            if not a.all and M.coords(t5m) == M.coords(old) and st not in WEATHER_OFF and st not in LEAF_TEX:
                print(f"{sid:02d} {name:18s} -> {st}: mismos muros, sin pack")
                continue
            repl = {15: t5m} if M.coords(t5m) != M.coords(old) or a.all else {}
        if st in WEATHER_OFF:
            w0 = strip_weather(M.pack_items(tdr)[0])
            if w0:
                repl[0] = w0
                print(f"   {st}: clima quitado (item 0 {len(M.pack_items(tdr)[0])} -> {len(w0)} B)")
        if st in SEC0_CLEAR:
            i0 = bytearray(repl.get(0, M.pack_items(tdr)[0]))
            for off, bits in SEC0_CLEAR[st]:
                v, = struct.unpack_from("<I", i0, off)
                struct.pack_into("<I", i0, off, v & ~bits)
                print(f"   {st}: item 0 +{off:#x}: {v:#x} -> {v & ~bits:#x}")
            repl[0] = bytes(i0)
        if st in UND_ZONE0_ONLY:
            u0 = strip_undnew_zone0(M.pack_items(tdr)[17])
            if u0:
                repl[17] = u0
                print(f"   {st}: UNDNEW (item 17) solo zona 0 ({len(M.pack_items(tdr)[17])} -> {len(u0)} B)")
        if st in MOB_OFF:
            inf = M.pack_items(read_tdr(FS_MOB_FROM)[0])
            repl.update({i: inf[i] for i in MOB_ITEMS})
            print(f"   {st}: publico quitado (items 10-13 {[len(M.pack_items(tdr)[i]) for i in MOB_ITEMS]} -> "
                  f"{[len(inf[i]) for i in MOB_ITEMS]} B)")
        if st in EFP_T5:  # claude-s2 E31c
            efp = M.pack_items(X.read_toc_entry(pelf, pdata, toc))[8]
            assert len(efp) == len(M.pack_items(tdr)[8])
            repl[8] = efp
            print(f"   {st}: EFP (item 8) = el de T5")
        if st in LEAF_TEX:
            t5sid, from_t5, cleared = LEAF_TEX[st]
            t5tex, t5g = X.parse_ntp3(M.pack_items(X.read_toc_entry(pelf, pdata, X.T5_STAGES[t5sid][0]))[1])
            it1 = bytearray(M.pack_items(tdr)[1])
            byg = {t["gid"]: t for t in N.parse(it1)}
            for gid, src in from_t5.items():
                N.put_clut(it1, byg[gid], N.dds_image(t5tex[t5g[src]]))
            for gid in cleared:
                N.clear(it1, byg[gid])
            for gid, mul in TINT.get(st, {}).items():
                N.tint(it1, byg[gid], mul)
            for gid in PETAL.get(st, ()):  # claude-s2 E30e
                N.put_clut(it1, byg[gid], petal_img(byg[gid]["w"], byg[gid]["h"]))
                print(f"   {st}: {gid:#x} = petalo generado")
            assert len(it1) == len(M.pack_items(tdr)[1])
            repl[1] = bytes(it1)
            print(f"   {st}: texturas: {[(hex(g), hex(s)) for g, s in from_t5.items()]} <- T5, "
                  f"{[hex(g) for g in cleared]} transparentes, tintadas {[hex(g) for g in TINT.get(st, {})]}")
        new = build(tdr, repl)
        chk = M.pack_items(new)
        assert all(chk[i] == (repl[i] if i in repl else M.pack_items(tdr)[i]) for i in range(21))
        enc = X.t55_decode(new, key)[0]
        assert X.t55_decode(enc, key)[0] == new
        path = os.path.join(a.out, f"tdr_{st:02d}.pak")
        open(path, "wb").write(enc)
        # the file table's 20 bytes are the SHA-1 of the decrypted file, and the game checks it: io.c puts this one
        open(os.path.join(a.out, f"tdr_{st:02d}.sha"), "wb").write(hashlib.sha1(new).digest())
        print(f"{sid:02d} {name:18s} -> {st}: {path} ({len(enc)} B, original {sz} B, {len(enc) - sz:+d})")


if __name__ == "__main__":
    main()
