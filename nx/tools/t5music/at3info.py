"""at3info.py file.at3 -> "delay total loop_start" in 48 kHz samples (fact and smpl chunks of a RIFF ATRAC3plus).
The decoder output starts with `delay` samples of encoder priming; the track is the next `total` samples and loops
back to `loop_start` (counted from the track's start; -1 without a loop)."""
import struct
import sys

d = open(sys.argv[1], 'rb').read()
i, fact, loop = 12, None, None
while i + 8 <= len(d):
    cid, n = d[i:i + 4], struct.unpack_from('<I', d, i + 4)[0]
    if cid == b'fact':
        fact = struct.unpack_from('<%dI' % (n // 4), d, i + 8)
    elif cid == b'smpl' and struct.unpack_from('<I', d, i + 36)[0] >= 1:
        loop = struct.unpack_from('<6I', d, i + 44)[2]
    elif cid == b'data':
        break
    i += 8 + n + (n & 1)
total, delay = fact[0], fact[-1]
print(delay, total, -1 if loop is None else loop - delay)
