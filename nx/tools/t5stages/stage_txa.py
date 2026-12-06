#!/usr/bin/env python3
"""claude-s2 E14a: T5 texture animation (texanime, 'O_TXA' group tags) -> stage_SS.txa for the tkdr-nx runtime.

The MIF of each model layer (pack item 3) names every NDP3 group (header +0x18 = names table offset, u32 count, then
NUL-terminated strings; record +0x00 = string offset from the table start; E14b: was read 4 bytes late). The names carry Maya-side directives for the engine:
  _O_TXA_N<n>_B<b>_S<s0>_S<s1>  texture animation (Burning Temple fire, Cathedral candles, Hell's Gate, Waterfall...)
  _O_OROT.., _O_UVANIM.., _AIM_CAM2, _O_ODISTA/U.., _ZOFFSET.., _O_CUL, _O_SCI ... (not used here; an 'x' disables)
The frames are textures with CONSECUTIVE GIDX from the submesh's tex0 (Burning Temple: 0x100c0..0x100cb = 12 frames,
0x10080..89 = 10, 0x10040..4d = 14, 0x10000..09 = 10 of 128x128). Length = min(N, consecutive GIDX of the same size):
the run usually equals N (Moonlit 40, Acid Rain 24, Hell's Gate 12, Final Frontier 4), Cathedral's candle texture has
24 consecutive for N12, and some Burning Temple N10 groups have polys on the 12/14-frame textures.
Assumed (not confirmed against the engine): S = game frames (60 Hz) per texture frame (s0 != s1: one in [s0, s1] per
submesh); B = start frame, B >= N = random phase per submesh (Burning Temple has B == N everywhere, Waterfall B 0/4/8).

stage_SS.txa (little-endian):
  'T5TX', u32 version 1, u32 stage, u32 n_entries, u32 n_frames
  entry[n] (12 B): u32 submesh index (.bin order), u16 first frame, u8 n_frames, u8 step (60 Hz frames), u8 phase, 3B pad
  frames[n_frames]: s16 texture index (.bin texture table)
"""
import re
import struct

T5TX_VERSION = 1
TXA_RE = re.compile(r"_O_TXA_N(\d+)_B(\d+)_S(\d+)_S(\d+)")
MAX_FRAMES = 64


def group_names(pack):
    """{(layer, group): name} from the MIF layers of pack item 3."""
    o, s = struct.unpack_from("<2I", pack, 4 + 8 * 3)
    m = pack[o:o + s]
    out = {}
    if len(m) < 4:
        return out
    n, = struct.unpack_from("<I", m, 0)
    for li in range(n):
        lo, ls = struct.unpack_from("<2I", m, 4 + 8 * li)
        L = m[lo:lo + ls]
        if ls < 0x40 or L[:3] != b"MIF":
            continue
        ng, gofs, nb = struct.unpack_from("<III", L, 0x10)
        for g in range(ng):
            no, = struct.unpack_from("<I", L, gofs + g * 0xC0)
            a = nb + no  # claude-s2 E14b (was nb + 4 + no: names lost their first 4 chars)
            e = L.find(b"\0", a)
            if e > a:
                out[(li, g)] = L[a:e].decode("latin1")
    return out


def _hash(i):
    return (i * 2654435761 + 0x9E3779B9) & 0xFFFFFFFF


def build_txa(pack, submeshes, textures, gidx_to_idx):
    """Returns (entries [(sub, first, n, step, phase)], frames [tex idx], stats)."""
    names = group_names(pack)
    entries, frames = [], []
    st = {"subs": 0, "n_mismatch": 0, "single": 0}
    seq_cache = {}
    for si, s in enumerate(submeshes):
        g = s.get("group")
        if g is None:
            continue
        mt = TXA_RE.search(names.get((s["layer"], g), ""))
        if not mt or not s["mat"]["texs"] or s["mat"]["texs"][0]["idx"] < 0:
            continue
        n_tag, b, s0, s1 = (int(x) for x in mt.groups())
        t0 = textures[s["mat"]["texs"][0]["idx"]]
        base = t0["gidx"]
        if base not in seq_cache:
            seq = []
            while len(seq) < MAX_FRAMES and (base + len(seq)) in gidx_to_idx:
                tk = gidx_to_idx[base + len(seq)]
                if (textures[tk]["w"], textures[tk]["h"]) != (t0["w"], t0["h"]):
                    break
                seq.append(tk)
            seq_cache[base] = (len(frames), seq)
            frames.extend(seq)
        first, seq = seq_cache[base]
        if len(seq) != n_tag:
            st["n_mismatch"] += 1
        n = min(len(seq), n_tag)
        if n < 2:
            st["single"] += 1
            continue
        lo, hi = sorted((max(1, s0), max(1, s1)))
        step = lo + _hash(si) % (hi - lo + 1)
        phase = (_hash(si * 7 + 3) % n) if b >= n else b
        entries.append((si, first, n, min(step, 255), phase))
        st["subs"] += 1
    st["seqs"] = sum(1 for _f, q in seq_cache.values() if len(q) >= 2)
    return entries, frames, st


def write_txa(path, stage_id, entries, frames):
    with open(path, "wb") as f:
        f.write(struct.pack("<4sIIII", b"T5TX", T5TX_VERSION, stage_id, len(entries), len(frames)))
        for si, first, n, step, phase in entries:
            f.write(struct.pack("<IHBBB3x", si, first, n, step, phase))
        f.write(struct.pack(f"<{len(frames)}h", *frames))
        return f.tell()
