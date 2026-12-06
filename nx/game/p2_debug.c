// Research tools for the local VS (F3.1-F3.3). All off unless their environment variable is set; they found the
// CPU flag (+0x1C0), the character code (+0x42) and its writer (f_08832F20). See BITACORA.md.
//   P2_TRACE=1                 every 60 frames: side table, pads, f_0894B63C calls per side
//   P2_DUMP=frame              dump both fighter objects (0x1000 bytes each) once
//   P2_DUMP_T="t1,t2,..."      the same at those guest seconds; P2_DUMP_R="addr,len" adds that range ("p2d 2")
//   P2_HPCAP="k=v"             fighter k's health (+0x6AE) is at most v (fast rounds for tests)
//   P2_POKE="1C4=0,..."        every frame, write bytes of the side-2 fighter
//   P2_W16="addr=val,..[@t0-t1]"  every frame (between guest seconds t0 and t1), write halfwords
//   P2_GDUMP_T="s1,s2.." P2_GDUMP_FILE=path  raw dumps (.1, .2.. after the first) of 0x08A00000 and 0x09A00000 (2 MB each) once
//   TKDR_WATCHW="addr,len"     with the store watch compiled into runtime/recomp.h: who writes there
//   TKDR_WATCHR="addr,len"     with -DTKDR_MEMWATCH_R (runtime/recomp.h): who reads there, once per guest second
//   P2_SELTRACE=1, P2_SEL35="k=v"   character select (F3.5, p2_debug_sel)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp.h"

uint64_t hle_time_us(void);

static int s_init;
static const char *s_poke, *s_w16, *s_gdump_t, *s_gdump_file;
static int s_trace, s_dump_at = -1;

static void env_once(void) {
    if (s_init) return;
    s_init = 1;
    s_trace = getenv("P2_TRACE") != NULL;
    s_dump_at = getenv("P2_DUMP") ? atoi(getenv("P2_DUMP")) : -1;
    s_poke = getenv("P2_POKE");
    s_w16 = getenv("P2_W16");
    s_gdump_t = getenv("P2_GDUMP_T");
    s_gdump_file = getenv("P2_GDUMP_FILE");
}

int p2_debug_trace(void) {
    env_once();
    return s_trace;
}

static void write_list(const char *spec, uint32_t base, int halfwords) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *tk = strtok(buf, ","); tk; tk = strtok(NULL, ",")) {
        char *eq = strchr(tk, '=');
        if (!eq) continue;
        uint32_t a = base + (uint32_t)strtoul(tk, NULL, 16), v = (uint32_t)strtoul(eq + 1, NULL, 0);
        if (halfwords) mem_w16(a, (uint16_t)v);
        else mem_w8(a, (uint8_t)v);
    }
}

// claude-s2 E21b research: TKDR_WATCH_ITEM="item[,off,len]" (+ TKDR_PACKLOG=1, TKDR_MEMWATCH_R): once the TDR stage pack
// read by io.c is decrypted in place (u32 0 = 21 items), point the read watch at that item (any stage).
// (only with the temporary read watch in recomp.h: g_watch_lo/g_watch_len live there)
#ifdef TKDR_MEMWATCH_R
extern uint32_t g_packlog_buf, g_packlog_seq;
static void watch_item(void) {
    static const char *spec = (const char *)1;
    static uint32_t armed_seq;
    if (spec == (const char *)1) spec = getenv("TKDR_WATCH_ITEM");
    if (!spec || !g_packlog_buf || armed_seq == g_packlog_seq || mem_r32(g_packlog_buf) != 21) return;
    unsigned item = 0, off = 0, len = 0;
    if (sscanf(spec, "%u,%i,%i", &item, &off, &len) < 1 || item >= 21) return;
    uint32_t ioff = mem_r32(g_packlog_buf + 4 + 8 * item), isz = mem_r32(g_packlog_buf + 8 + 8 * item);
    if (ioff > 0x400000u) return;  // not decrypted yet
    armed_seq = g_packlog_seq;
    g_watch_lo = (g_packlog_buf + ioff + off) & 0x1FFFFFFFu;
    g_watch_len = len ? (uint32_t)len : isz;
    fprintf(stderr, "packlog: vigilando item %u +%#x (%u B) en %08X\n", item, off, g_watch_len, g_watch_lo);
}
#endif

void p2_debug_frame(void) {
    env_once();
#ifdef TKDR_MEMWATCH_R
    watch_item();
#endif
    static uint32_t frames;
    frames++;
    if (s_w16) {
        char spec[256];
        snprintf(spec, sizeof spec, "%s", s_w16);
        double t = (double)hle_time_us() / 1e6, t0 = 0, t1 = 1e9;
        char *at = strchr(spec, '@');
        if (at) {
            *at = 0;
            sscanf(at + 1, "%lf-%lf", &t0, &t1);
        }
        if (t >= t0 && t <= t1) write_list(spec, 0, 1);
    }
    // P2_HPCAP="k=v": every frame, fighter k's health (+0x6AE, s16; max at +0x6B2, 145) is at most v (F3.8: a round
    // ends with the first hit instead of after minutes)
    static int hpcap_k = -2, hpcap_v;
    if (hpcap_k == -2) {
        const char *h = getenv("P2_HPCAP");
        hpcap_k = -1;
        if (h) sscanf(h, "%d=%d", &hpcap_k, &hpcap_v);
    }
    if (hpcap_k == 0 || hpcap_k == 1) {
        uint32_t f = mem_r32(0x08B75730u + 4u * (uint32_t)hpcap_k);
        if (f >= 0x08800000u && f < 0x0A000000u && (int16_t)mem_r16(f + 0x6AE) > hpcap_v)
            mem_w16(f + 0x6AE, (uint16_t)hpcap_v);
    }
    uint32_t f1 = mem_r32(0x08B75734u);
    if (s_poke && f1 >= 0x08000000u && f1 < 0x0A000000u) write_list(s_poke, f1, 0);
    // P2_GDUMP_T="t1,t2,...": one dump per time; from the second on, the file name gets ".1", ".2"...
    static int gdump_done;
    const char *gt = s_gdump_t;
    for (int k = 0; k < gdump_done && gt; k++) gt = strchr(gt, ','), gt = gt ? gt + 1 : NULL;
    // G36: P2_GDUMP_STATE=n: also a dump 30 frames after each entry into match state n (0x08B786D4)
    static int gst = -2, gst_prev = -1, gst_wait = -1;
    if (gst == -2) gst = getenv("P2_GDUMP_STATE") ? atoi(getenv("P2_GDUMP_STATE")) : -1;
    int gst_now = 0;
    if (gst >= 0) {
        int st = (int)mem_r32(0x08B786D4u);
        if (st == gst && gst_prev != gst) gst_wait = 30;
        gst_prev = st;
        if (gst_wait >= 0 && gst_wait-- == 0) gst_now = 1;
    }
    if (s_gdump_file && (gst_now || (gt && *gt && (double)hle_time_us() / 1e6 >= atof(gt)))) {
        char name[512];
        if (gdump_done) snprintf(name, sizeof name, "%s.%d", s_gdump_file, gdump_done);
        else snprintf(name, sizeof name, "%s", s_gdump_file);
        gdump_done++;
        FILE *g = fopen(name, "wb");
        if (g) {
            if (getenv("P2_GDUMP_ALL")) fwrite(host(0x08800000u), 1, 0x01800000u, g);  // all user RAM
            else {
                fwrite(host(0x08A00000u), 1, 0x00200000u, g);
                fwrite(host(0x09A00000u), 1, 0x00200000u, g);
            }
            fclose(g);
            fprintf(stderr, "p2: volcado global escrito\n");
        }
    }
    // P2_DUMP_T="t1,t2,...": the same dump at each guest second (F3.8: looking for the fighters' health)
    static const char *dump_t;
    static int dump_t_init, dump_t_next;
    if (!dump_t_init) dump_t_init = 1, dump_t = getenv("P2_DUMP_T");
    int dump_now = s_dump_at > 0 && frames == (uint32_t)s_dump_at;
    if (dump_t) {
        const char *p = dump_t;
        for (int k = 0; k < dump_t_next && p; k++) p = strchr(p, ','), p = p ? p + 1 : NULL;
        if (p && *p && (double)hle_time_us() / 1e6 >= atof(p)) dump_now = 1, dump_t_next++;
    }
    if (dump_now) {
        fprintf(stderr, "p2dump t=%.2f\n", (double)hle_time_us() / 1e6);
        for (int p = 0; p < 2; p++) {
            uint32_t f = mem_r32(0x08B75730u + 4u * (uint32_t)p);
            fprintf(stderr, "p2dump %d %08X\n", p, f);
            if (f < 0x08000000u || f >= 0x0A000000u) continue;
            for (uint32_t o = 0; o < 0x1000; o += 16)
                fprintf(stderr, "p2d %d %04X %08X %08X %08X %08X\n", p, o, mem_r32(f + o), mem_r32(f + o + 4),
                        mem_r32(f + o + 8), mem_r32(f + o + 12));
        }
        const char *r = getenv("P2_DUMP_R");  // "addr,len": also that range, as "p2d 2"
        if (r) {
            char *e;
            uint32_t a = (uint32_t)strtoul(r, &e, 16), n = *e == ',' ? (uint32_t)strtoul(e + 1, NULL, 0) : 0x1000;
            for (uint32_t o = 0; o < n; o += 16)
                fprintf(stderr, "p2d 2 %04X %08X %08X %08X %08X\n", o, mem_r32(a + o), mem_r32(a + o + 4),
                        mem_r32(a + o + 8), mem_r32(a + o + 12));
        }
    }
}

// research (F3.5): P2_SELTRACE=1 logs bytes +32..+35 of both cursor records (character select, see p2.c) when they
// change; P2_SEL35="k=v" forces record k's +35 (input side) to v before each update.
void p2_debug_sel(uint32_t obj, uint32_t cur) {
    static int init, trace, force_k = -1, force_v;
    if (!init) {
        init = 1;
        trace = getenv("P2_SELTRACE") != NULL;
        const char *f = getenv("P2_SEL35");
        if (f) sscanf(f, "%d=%d", &force_k, &force_v);
    }
    if (force_k >= 0 && force_k < 2) mem_w8(cur + 120u * (uint32_t)force_k + 35, (uint8_t)force_v);
    if (!trace) return;
    static uint32_t last[2];
    for (uint32_t k = 0; k < 2; k++) {
        uint32_t w = mem_r32(cur + 120u * k + 32);
        if (w != last[k]) {
            last[k] = w;
            fprintf(stderr, "p2sel t=%.2f obj=%08X cur=%08X k=%u +32..35=%02X %02X %02X %02X +0..15=%08X %08X %08X %08X\n",
                    (double)hle_time_us() / 1e6, obj, cur, k, w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF, w >> 24,
                    mem_r32(cur + 120u * k), mem_r32(cur + 120u * k + 4), mem_r32(cur + 120u * k + 8),
                    mem_r32(cur + 120u * k + 12));
        }
    }
}

// store watch (only reached while runtime/recomp.h has it compiled in)
uint32_t g_watch_lo = 0xFFFFFFFFu, g_watch_len;
__attribute__((noinline)) void memwatch_hit(uint32_t a, uint32_t v, int size) {
    static int n;
    static uint32_t last[64];
    uint32_t k = (a - g_watch_lo) & 63;
    if (getenv("TKDR_WATCHW_CHG")) {  // only stores that change the value
        if (last[k] == v + 1) return;
        last[k] = v + 1;
    }
    if (n++ < 400)
        fprintf(stderr, "memwatch: %08X <- %08X (%d bytes) desde host %p t=%.2f\n", a, v, size,
                __builtin_return_address(0), (double)hle_time_us() / 1e6);
}
// read watch (TKDR_MEMWATCH_R compiled into runtime/recomp.h, TKDR_WATCHR="addr,len"): once per guest second,
// every (host caller, address) that read the range, with its count. Host addresses: subtract the anchor, then nm.
__attribute__((noinline)) void memwatch_rhit(uint32_t a) {
    static struct { void *ra; uint32_t a, n; } t[64];
    static int nt, sec = -1;
    int s = (int)(hle_time_us() / 1000000u);
    if (s != sec) {
        for (int k = 0; k < nt; k++) fprintf(stderr, "memr t=%d %p %08X x%u\n", sec, t[k].ra, t[k].a, t[k].n);
        nt = 0;
        sec = s;
    }
    void *ra = __builtin_return_address(0);
    for (int k = 0; k < nt; k++)
        if (t[k].ra == ra && t[k].a == a) {
            t[k].n++;
            return;
        }
    if (nt < 64) t[nt++] = (typeof(t[0])){ra, a, 1};
}
__attribute__((constructor)) static void memwatch_init(void) {
    const char *w = getenv("TKDR_WATCHW");
    if (!w) w = getenv("TKDR_WATCHR");
    if (w) fprintf(stderr, "memwatch: ancla memwatch_rhit=%p\n", (void *)memwatch_rhit);
    if (!w) return;
    char *e;
    g_watch_lo = (uint32_t)strtoul(w, &e, 16) & 0x1FFFFFFFu;
    g_watch_len = *e == ',' ? (uint32_t)strtoul(e + 1, NULL, 0) : 2;
    fprintf(stderr, "memwatch: ancla memwatch_hit=%p\n", (void *)memwatch_hit);
}

