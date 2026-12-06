#!/usr/bin/env python3
"""Extract Tekken 5 stage music tracks (RIFF ATRAC3plus) directly from T5DR PS3 T55DATA1.BIN.

Outputs t5_02.at3 .. t5_15.at3 and t5_17.at3 into --out.
"""
import argparse
import os
import struct
import sys

NEEDED = {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 17}
START_OFFSET = 0x0AAC5000


def main():
    ap = argparse.ArgumentParser(description="Extract T5 .at3 tracks from T55DATA1.BIN")
    ap.add_argument("--data", required=True, help="Path to T55DATA1.BIN")
    ap.add_argument("--out", required=True, help="Output directory for t5_NN.at3")
    args = ap.parse_args()

    if not os.path.isfile(args.data):
        raise SystemExit(f"ERROR: T55DATA1.BIN not found: {args.data}")

    size = os.path.getsize(args.data)
    if size <= START_OFFSET + 16:
        raise SystemExit("ERROR: T55DATA1.BIN is too small or invalid.")

    os.makedirs(args.out, exist_ok=True)
    idx = 0
    pos = START_OFFSET
    extracted = 0

    with open(args.data, "rb") as f:
        f.seek(pos)
        if f.read(4) != b"RIFF":
            raise SystemExit("ERROR: expected RIFF ATRAC3plus header at 0x0AAC5000 in T55DATA1.BIN.")

        max_idx = max(NEEDED)
        while pos + 16 <= size and idx <= max_idx:
            f.seek(pos)
            hdr = f.read(16)
            if hdr[:4] == b"RIFF" and hdr[8:16] == b"WAVEfmt ":
                riff_len = struct.unpack("<I", hdr[4:8])[0] + 8
                if pos + riff_len > size:
                    raise SystemExit(f"ERROR: truncated RIFF chunk at 0x{pos:08X}")
                if idx in NEEDED:
                    out_path = os.path.join(args.out, f"t5_{idx:02d}_track.at3")
                    f.seek(pos)
                    with open(out_path, "wb") as out:
                        out.write(f.read(riff_len))
                    extracted += 1
                idx += 1
                pos = (pos + riff_len + 0x7FF) & ~0x7FF
            else:
                pos += 0x800

    if extracted != len(NEEDED):
        raise SystemExit(f"ERROR: extracted {extracted}/{len(NEEDED)} T5 music tracks from T55DATA1.BIN.")
    print(f"[T5 Music] Extracted {extracted} .at3 tracks from T55DATA1.BIN")


if __name__ == "__main__":
    main()
