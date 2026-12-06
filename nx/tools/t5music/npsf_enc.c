// B12: PCM -> NPSF (the stage music format of TDR: 0x800 header + PSP ADPCM, two channels interleaved in 0x800
// blocks, although the header says 0x1000). The header is the TDR track's own, read from the ISO, with the data size and the loop start changed, so
// the game plays the new track like the one it replaces. The volume is matched to that track (same RMS).
//   npsf_enc <iso> <offset of the TDR track, hex> <pcm s16le stereo 44100> <skip> <len> <loop> <out.npsf>
// skip / len / loop in samples of the PCM (len 0: to the end; loop -1: none).
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const int k_filter[5][2] = {{0, 0}, {60, 0}, {115, 52}, {98, 55}, {122, 60}};

static int16_t clamp16(int v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

// as runtime/hle/sas.c decodes it
static void decode_frame(const uint8_t *f, int *s1, int *s2, int16_t *out) {
    int shift = f[0] & 15, pred = f[0] >> 4;
    if (pred > 4) pred = 0;
    int c1 = k_filter[pred][0], c2 = -k_filter[pred][1];
    for (int i = 0; i < 28; i++) {
        int d = f[2 + i / 2];
        int n = i & 1 ? (int16_t)((d & 0xF0) << 8) >> shift : (int16_t)((d & 0xF) << 12) >> shift;
        int v = clamp16(n + ((*s1 * c1 + *s2 * c2) >> 6));
        *s2 = *s1;
        *s1 = v;
        out[i] = (int16_t)v;
    }
}

// best filter / shift for 28 samples given the decoder's history (exact simulation of the decoder)
static void encode_frame(const int16_t *x, int *s1, int *s2, uint8_t *f) {
    double best = 1e300;
    int bp = 0, bs = 0;
    for (int p = 0; p < 5; p++)
        for (int sh = 0; sh <= 12; sh++) {
            int c1 = k_filter[p][0], c2 = -k_filter[p][1], a = *s1, b = *s2;
            double e = 0;
            for (int i = 0; i < 28 && e < best; i++) {
                int pr = (a * c1 + b * c2) >> 6;
                double r = (double)(x[i] - pr) * (double)(1 << sh) / 4096.0;
                int n = (int)lrint(r);
                if (n > 7) n = 7;
                if (n < -8) n = -8;
                int v = clamp16(((int16_t)(n << 12) >> sh) + pr);
                e += (double)(x[i] - v) * (double)(x[i] - v);
                b = a;
                a = v;
            }
            if (e < best) {
                best = e;
                bp = p;
                bs = sh;
            }
        }
    int c1 = k_filter[bp][0], c2 = -k_filter[bp][1];
    memset(f, 0, 16);
    f[0] = (uint8_t)(bp << 4 | bs);
    for (int i = 0; i < 28; i++) {
        int pr = (*s1 * c1 + *s2 * c2) >> 6;
        int n = (int)lrint((double)(x[i] - pr) * (double)(1 << bs) / 4096.0);
        if (n > 7) n = 7;
        if (n < -8) n = -8;
        int v = clamp16(((int16_t)(n << 12) >> bs) + pr);
        f[2 + i / 2] |= (uint8_t)((n & 15) << (i & 1 ? 4 : 0));
        *s2 = *s1;
        *s1 = v;
    }
}

int main(int argc, char **argv) {
    if (argc != 8) {
        fprintf(stderr, "uso: npsf_enc iso offset_hex pcm skip len loop out\n");
        return 2;
    }
    FILE *iso = fopen(argv[1], "rb");
    uint64_t off = strtoull(argv[2], NULL, 16);
    if (!iso || fseeko(iso, (off_t)off, SEEK_SET)) return perror(argv[1]), 1;
    uint8_t hdr[0x800];
    if (fread(hdr, 1, sizeof hdr, iso) != sizeof hdr || memcmp(hdr, "NPSF", 4)) {
        fprintf(stderr, "no hay NPSF en %s\n", argv[2]);
        return 1;
    }
    uint32_t il = rd32(hdr + 4), osize = rd32(hdr + 8), ch = rd32(hdr + 12), hlen = rd32(hdr + 16);
    if (il != 0x1000 || ch != 2 || hlen != 0x800 || rd32(hdr + 24) != 44100) {
        fprintf(stderr, "cabecera inesperada\n");
        return 1;
    }
    // B12b: the header says 0x1000, but the channels alternate every 0x800 bytes (L, R, L, R...). With 0x1000 the
    // game played each 0x800 of the left channel followed by the same stretch of the right one (the music sounded
    // doubled) and never the rest.
    il /= 2;
    // RMS of the TDR track
    uint32_t oblocks = (osize + il - 1) / il;
    uint8_t *odata = malloc((size_t)oblocks * il * 2);
    if (fread(odata, 1, (size_t)oblocks * il * 2, iso) != (size_t)oblocks * il * 2) return perror("iso"), 1;
    double osum = 0;
    uint64_t on = 0;
    for (uint32_t c = 0; c < 2; c++) {
        int s1 = 0, s2 = 0;
        int16_t buf[28];
        for (uint32_t k = 0; k < osize / 16; k++) {
            uint32_t pos = 16 * k, blk = pos / il;
            decode_frame(odata + ((size_t)blk * 2 + c) * il + pos % il, &s1, &s2, buf);
            for (int i = 0; i < 28; i++) osum += (double)buf[i] * buf[i];
            on += 28;
        }
    }
    double orms = sqrt(osum / (double)on);

    FILE *pf = fopen(argv[3], "rb");
    if (!pf) return perror(argv[3]), 1;
    fseek(pf, 0, SEEK_END);
    long pbytes = ftell(pf);
    fseek(pf, 0, SEEK_SET);
    long total = pbytes / 4, skip = atol(argv[4]), len = atol(argv[5]), loop = atol(argv[6]);
    if (len <= 0 || skip + len > total) len = total - skip;
    int16_t *pcm = malloc((size_t)total * 4);
    if (fread(pcm, 4, (size_t)total, pf) != (size_t)total) return perror("pcm"), 1;
    int16_t *src = pcm + 2 * skip;
    double nsum = 0;
    for (long i = 0; i < 2 * len; i++) nsum += (double)src[i] * src[i];
    double nrms = sqrt(nsum / (double)(2 * len)), gain = nrms > 0 ? orms / nrms : 1.0;
    long nfr = (len + 27) / 28, clip = 0;
    for (;;) {  // at most 0.01 % of the samples clipped
        long n = 0;
        for (long i = 0; i < 2 * len; i++) n += fabs(src[i] * gain) > 32767.0;
        if (n * 10000 <= 2 * len) break;
        gain *= 0.97;
    }
    int16_t *chs[2];
    for (int c = 0; c < 2; c++) {
        chs[c] = calloc((size_t)nfr * 28, 2);
        for (long i = 0; i < len; i++) {
            long v = lrint(src[2 * i + c] * gain);
            if (v > 32767 || v < -32768) clip++;
            chs[c][i] = clamp16((int)v);
        }
    }
    uint32_t size = (uint32_t)nfr * 16, blocks = (size + il - 1) / il;
    uint8_t *out = calloc((size_t)blocks * il * 2, 1);
    for (int c = 0; c < 2; c++) {
        int s1 = 0, s2 = 0;
        for (long k = 0; k < nfr; k++) {
            uint32_t pos = 16 * (uint32_t)k, blk = pos / il;
            encode_frame(chs[c] + 28 * k, &s1, &s2, out + ((size_t)blk * 2 + c) * il + pos % il);
        }
    }
    double es = 0, ss = 0;  // check: decode what was written, SNR against the input
    for (int c = 0; c < 2; c++) {
        int s1 = 0, s2 = 0;
        int16_t buf[28];
        for (long k = 0; k < nfr; k++) {
            uint32_t pos = 16 * (uint32_t)k, blk = pos / il;
            decode_frame(out + ((size_t)blk * 2 + c) * il + pos % il, &s1, &s2, buf);
            for (int i = 0; i < 28; i++) {
                double x = chs[c][28 * k + i], d = x - buf[i];
                ss += x * x;
                es += d * d;
            }
        }
    }
    printf("SNR %.1f dB, ", 10.0 * log10(ss / (es > 0 ? es : 1)));
    wr32(hdr + 8, size);
    wr32(hdr + 20, loop < 0 ? 0xFFFFFFFFu : (uint32_t)(loop / 28 * 28));
    FILE *of = fopen(argv[7], "wb");
    if (!of || fwrite(hdr, 1, sizeof hdr, of) != sizeof hdr ||
        fwrite(out, 1, (size_t)blocks * il * 2, of) != (size_t)blocks * il * 2 || fclose(of))
        return perror(argv[7]), 1;
    printf("%s: %.1f s (TDR %.1f s), bucle %.1f s, ganancia %.2f (RMS TDR %.0f, T5 %.0f), recortes %.4f %%\n", argv[7],
           len / 44100.0, osize / 16 * 28 / 44100.0, loop < 0 ? -1.0 : loop / 44100.0, gain, orms, nrms,
           100.0 * clip / (2.0 * len));
    return 0;
}
