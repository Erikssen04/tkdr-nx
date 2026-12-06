#include "perf_opts.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    const char *env;
    const char *short_name;
    const char *label;
    int def_val;
} OptMeta;

static const OptMeta k_meta[OPT_COUNT] = {
    {"TKDR_OPT_IO_UNBLOCK",        "IO",   "1. I/O sin bloquear audio/video (W_IO)",           1},
    {"TKDR_OPT_T5_BUDGET",         "T5B",  "2. T5 carga <=3ms/f + borrado dif. + bg batches",  1},
    {"TKDR_OPT_T5_SAMPLERS",       "T5S",  "3. T5 Sampler Objects + DepthMask cache",          1},
    {"TKDR_OPT_TEX_UPLOAD_CAP",    "TXC",  "4. Tope subida HD/frame (<=4 tex / 2MB)",          1},
    {"TKDR_OPT_TEX_PRELOAD_PAUSE", "TXP",  "5. Pausa precarga HD en I/O y combate 3D",         1},
    {"TKDR_OPT_FBO_SNAP_CACHE",    "FBO",  "6. FBO snapshot cache (blur/flash f,f+2)",         1},
    {"TKDR_OPT_GLR_FAST_EXEC",     "GLR",  "7. GLR sin pass0, 2 UBOs y pass2 compacto",        1},
    {"TKDR_OPT_GLR_HEAP_CAP",      "HEAP", "8. Recorte cmdbuf GLR >8MB (proteger heap)",       1},
};

static volatile int g_vals[OPT_COUNT] = {1, 1, 1, 1, 1, 1, 1, 1};
static volatile int g_hb_ms = 2000;
static volatile int g_inited = 0;
static volatile uint32_t g_mark_seq = 0;

static double mono_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void ensure_init(void) {
    if (__atomic_load_n(&g_inited, __ATOMIC_ACQUIRE)) return;
    perf_opts_init();
}

void perf_opts_init(void) {
    if (__atomic_exchange_n(&g_inited, 1, __ATOMIC_ACQ_REL)) return;
    for (int i = 0; i < OPT_COUNT; i++) {
        const char *e = getenv(k_meta[i].env);
        int v = k_meta[i].def_val;
        if (i == OPT_TEX_PRELOAD_PAUSE && !e) {
            const char *legacy = getenv("TEX_PRELOAD_PAUSE");
            if (legacy && legacy[0] == '0') v = 0;
        }
        if (e && e[0]) v = (e[0] != '0');
        __atomic_store_n(&g_vals[i], v, __ATOMIC_RELAXED);
    }
    const char *hb = getenv("TKDR_HB_MS");
    int ms = 2000;
    if (hb && hb[0]) {
        ms = atoi(hb);
        if (ms < 500) ms = 500;
        if (ms > 10000) ms = 10000;
    }
    __atomic_store_n(&g_hb_ms, ms, __ATOMIC_RELAXED);
    char sum[160];
    perf_opts_summary(sum, sizeof sum);
    fprintf(stderr, "[PERF-OPT] inicio | %s | hb=%.1fs\n", sum, (double)ms / 1000.0);
    fflush(stderr);
}

int perf_opt_get(PerfOpt opt) {
    if ((unsigned)opt >= OPT_COUNT) return 0;
    ensure_init();
    return __atomic_load_n(&g_vals[opt], __ATOMIC_RELAXED);
}

void perf_opt_set(PerfOpt opt, int on) {
    if ((unsigned)opt >= OPT_COUNT) return;
    ensure_init();
    int v = on ? 1 : 0;
    int prev = __atomic_exchange_n(&g_vals[opt], v, __ATOMIC_RELAXED);
    if (prev == v) return;
    char sum[160];
    perf_opts_summary(sum, sizeof sum);
    fprintf(stderr, "[PERF-OPT] t=%.1fs cambio %s -> %s | %s | hb=%.1fs\n",
            mono_s(), k_meta[opt].short_name, v ? "ON" : "OFF", sum, (double)perf_hb_ms_get() / 1000.0);
    fflush(stderr);
}

void perf_opt_set_all(int on) {
    ensure_init();
    int v = on ? 1 : 0;
    for (int i = 0; i < OPT_COUNT; i++) __atomic_store_n(&g_vals[i], v, __ATOMIC_RELAXED);
    char sum[160];
    perf_opts_summary(sum, sizeof sum);
    fprintf(stderr, "[PERF-OPT] t=%.1fs TODAS -> %s | %s | hb=%.1fs\n",
            mono_s(), v ? "ON" : "OFF", sum, (double)perf_hb_ms_get() / 1000.0);
    fflush(stderr);
}

const char *perf_opt_key(PerfOpt opt) { return (unsigned)opt < OPT_COUNT ? k_meta[opt].env : ""; }
const char *perf_opt_short(PerfOpt opt) { return (unsigned)opt < OPT_COUNT ? k_meta[opt].short_name : ""; }
const char *perf_opt_label(PerfOpt opt) { return (unsigned)opt < OPT_COUNT ? k_meta[opt].label : ""; }

void perf_opts_bits(char *out, size_t n) {
    ensure_init();
    if (!out || n < OPT_COUNT + 1) return;
    for (int i = 0; i < OPT_COUNT; i++)
        out[i] = __atomic_load_n(&g_vals[i], __ATOMIC_RELAXED) ? '1' : '0';
    out[OPT_COUNT] = '\0';
}

void perf_opts_summary(char *out, size_t n) {
    ensure_init();
    size_t pos = 0;
    for (int i = 0; i < OPT_COUNT && pos + 1 < n; i++) {
        int w = snprintf(out + pos, n - pos, "%s%s=%d", i ? " " : "", k_meta[i].short_name,
                         __atomic_load_n(&g_vals[i], __ATOMIC_RELAXED));
        if (w < 0) break;
        pos += (size_t)w;
    }
}

void perf_opts_log_mark(const char *tag) {
    ensure_init();
    uint32_t id = __atomic_add_fetch(&g_mark_seq, 1u, __ATOMIC_RELAXED);
    char sum[160];
    perf_opts_summary(sum, sizeof sum);
    fprintf(stderr, "[PERF-MARK] #%u t=%.1fs %s | %s | hb=%.1fs\n",
            id, mono_s(), (tag && *tag) ? tag : "marca", sum, (double)perf_hb_ms_get() / 1000.0);
    fflush(stderr);
}

int perf_hb_ms_get(void) {
    ensure_init();
    return __atomic_load_n(&g_hb_ms, __ATOMIC_RELAXED);
}

void perf_hb_ms_set(int ms) {
    ensure_init();
    if (ms < 500) ms = 500;
    if (ms > 10000) ms = 10000;
    int prev = __atomic_exchange_n(&g_hb_ms, ms, __ATOMIC_RELAXED);
    if (prev == ms) return;
    char sum[160];
    perf_opts_summary(sum, sizeof sum);
    fprintf(stderr, "[PERF-OPT] t=%.1fs cambio HB -> %.1fs | %s\n", mono_s(), (double)ms / 1000.0, sum);
    fflush(stderr);
}
