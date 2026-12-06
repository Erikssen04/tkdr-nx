// Texture dumping and replacement, compatible with PPSSPP texture packs:
// same keys ("<16 hex cachekey><8 hex hash>"), same hash algorithms (quick,
// xxh32, xxh64), and textures.ini [options] / [hashes].
//
//   TEX_DIR  (default "textures/ULUS10139"): the pack folder
//   TEX_DUMP=1: save every new texture as PNG into TEX_DIR/new/
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

#include "gpu.h"
#include "glr.h"
#include "../perf_opts.h"

#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#include "../../third_party/bcdec/bcdec.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "../../third_party/stb/stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../../third_party/stb/stb_image_write.h"

// ---------------------------------------------------------------- hashes

static uint32_t rotl32(uint32_t x, int r) { return (x << r) | (x >> (32 - r)); }
static uint64_t rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static uint32_t xxh32(const uint8_t *p, size_t len, uint32_t seed) {
    const uint32_t P1 = 0x9E3779B1u, P2 = 0x85EBCA77u, P3 = 0xC2B2AE3Du, P4 = 0x27D4EB2Fu, P5 = 0x165667B1u;
    const uint8_t *end = p + len;
    uint32_t h;
    if (len >= 16) {
        uint32_t v1 = seed + P1 + P2, v2 = seed + P2, v3 = seed, v4 = seed - P1;
        for (; p + 16 <= end; p += 16) {
            v1 = rotl32(v1 + rd32(p) * P2, 13) * P1;
            v2 = rotl32(v2 + rd32(p + 4) * P2, 13) * P1;
            v3 = rotl32(v3 + rd32(p + 8) * P2, 13) * P1;
            v4 = rotl32(v4 + rd32(p + 12) * P2, 13) * P1;
        }
        h = rotl32(v1, 1) + rotl32(v2, 7) + rotl32(v3, 12) + rotl32(v4, 18);
    } else {
        h = seed + P5;
    }
    h += (uint32_t)len;
    for (; p + 4 <= end; p += 4) h = rotl32(h + rd32(p) * P3, 17) * P4;
    for (; p < end; p++) h = rotl32(h + *p * P5, 11) * P1;
    h ^= h >> 15; h *= P2; h ^= h >> 13; h *= P3; h ^= h >> 16;
    return h;
}

static uint64_t xxh64_round(uint64_t acc, uint64_t lane) {
    acc += lane * 0xC2B2AE3D27D4EB4Full;
    return rotl64(acc, 31) * 0x9E3779B185EBCA87ull;
}

static uint64_t xxh64(const uint8_t *p, size_t len, uint64_t seed) {
    const uint64_t P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full, P3 = 0x165667B19E3779F9ull,
                   P4 = 0x85EBCA77C2B2AE63ull, P5 = 0x27D4EB2F165667C5ull;
    const uint8_t *end = p + len;
    uint64_t h;
    if (len >= 32) {
        uint64_t v[4] = {seed + P1 + P2, seed + P2, seed, seed - P1};
        for (; p + 32 <= end; p += 32)
            for (int k = 0; k < 4; k++) v[k] = xxh64_round(v[k], rd64(p + 8 * k));
        h = rotl64(v[0], 1) + rotl64(v[1], 7) + rotl64(v[2], 12) + rotl64(v[3], 18);
        for (int k = 0; k < 4; k++) h = (h ^ xxh64_round(0, v[k])) * P1 + P4;
    } else {
        h = seed + P5;
    }
    h += (uint64_t)len;
    for (; p + 8 <= end; p += 8) h = rotl64(h ^ xxh64_round(0, rd64(p)), 27) * P1 + P4;
    if (p + 4 <= end) {
        h = rotl64(h ^ (uint64_t)rd32(p) * P1, 23) * P2 + P3;
        p += 4;
    }
    for (; p < end; p++) h = rotl64(h ^ *p * P5, 11) * P1;
    h ^= h >> 33; h *= P2; h ^= h >> 29; h *= P3; h ^= h >> 32;
    return h;
}

// PPSSPP's "quick" texture hash (identical on every architecture).
static uint32_t quick_hash(const uint8_t *p, uint32_t size) {
    uint32_t check = 0;
    if (((uintptr_t)p & 15) == 0 && (size & 63) == 0) {
        uint16_t cur[8] = {0}, cur2[8] = {0xc00b, 0x9bd9, 0x4b73, 0xb651, 0x4d9b, 0x4309, 0x0083, 0x0001};
        for (uint32_t i = 0; i < size / 16; i += 4) {
            const uint8_t *q = p + i * 16;
            uint16_t a[8], d[8];
            uint32_t b[4], c[4], cur32[4];
            memcpy(a, q, 16);
            memcpy(b, q + 16, 16);
            memcpy(c, q + 32, 16);
            memcpy(d, q + 48, 16);
            for (int j = 0; j < 8; j++) cur[j] = (uint16_t)(cur[j] + (uint16_t)(a[j] * cur2[j]));
            memcpy(cur32, cur, 16);
            for (int j = 0; j < 4; j++) cur32[j] = (cur32[j] ^ b[j]) + c[j];
            memcpy(cur, cur32, 16);
            for (int j = 0; j < 8; j++) cur[j] ^= (uint16_t)(d[j] * cur2[j]);
            for (int j = 0; j < 8; j++) cur2[j] = (uint16_t)(cur2[j] + 0x2455);
        }
        uint32_t c32[4], c2[4];
        memcpy(c32, cur, 16);
        memcpy(c2, cur2, 16);
        for (int j = 0; j < 4; j++) c32[j] += c2[j];
        check = c32[0] + c32[1] + c32[2] + c32[3];
    } else {
        for (uint32_t i = 0; i < size / 8; i++) {
            check += rd32(p + i * 8);
            check ^= rd32(p + i * 8 + 4);
        }
    }
    return check;
}

// ---------------------------------------------------------------- pack index

enum { HASH_QUICK, HASH_XXH32, HASH_XXH64 };

typedef struct {
    uint64_t cachekey;
    uint32_t hash;
    char *file;
    // A4 (F4.1): the decoded image, kept in memory (g_lock): the game redecodes a texture every time its palette
    // or its bytes change (hit sparks), and reading the PNG from the SD card each time made the fight stutter
    // A4b: or the BC7 blocks of a .dds (pack converted by nx/tools/texpack), which go to the GPU as they are
    uint8_t *data;
    size_t bytes;
    int w, h, fmt, state;  // FMT_*, ST_*
    uint64_t used;
    int owner;  // A4b: the first entry with the same file (textures.ini and the file name give two keys): it holds
                // the image for all of them
} PackEntry;
enum { ST_NONE, ST_QUEUED, ST_READY, ST_FAILED };
enum { FMT_RGBA, FMT_BC7 };

static PackEntry *g_entries;
static int g_nentries, g_cap;
static int g_hash_kind = HASH_QUICK;
static char g_dir[512];
static int g_init, g_enabled, g_dump;
static volatile int g_reload, g_epoch, g_set_dump = -1;
static uint32_t g_clut_last_bytes, g_clut_max_bytes;
static struct {
    uint32_t addr;
    uint64_t key;
    uint32_t hash;
} g_aliases[4];

void texrep_set_alias(uint32_t addr, uint64_t cachekey, uint32_t hash) {
    uint32_t a = addr & 0x1FFFFFFFu;
    if (!a) return;
    for (int i = 0; i < 4; i++) {
        uint32_t cur = __atomic_load_n(&g_aliases[i].addr, __ATOMIC_ACQUIRE);
        if (cur == a || cur == 0) {
            g_aliases[i].key = cachekey;
            g_aliases[i].hash = hash;
            __atomic_store_n(&g_aliases[i].addr, a, __ATOMIC_RELEASE);
            return;
        }
    }
    g_aliases[3].key = cachekey;
    g_aliases[3].hash = hash;
    __atomic_store_n(&g_aliases[3].addr, a, __ATOMIC_RELEASE);
}

// index: open addressing on (low 32 bits of the cache key, hash) -> entry + 1
static int *g_index;
static uint32_t g_index_mask;
static uint32_t slot_of(uint32_t lo, uint32_t hash) {
    uint32_t h = lo * 0x9E3779B1u ^ hash * 0x85EBCA77u;
    return (h ^ h >> 15) & g_index_mask;
}
static void index_build(void) {
    free(g_index);
    uint32_t size = 1024;
    while (size < (uint32_t)g_nentries * 2u) size <<= 1;
    g_index = calloc(size, sizeof *g_index);
    g_index_mask = size - 1;
    for (int i = 0; i < g_nentries; i++) {
        uint32_t k = slot_of((uint32_t)g_entries[i].cachekey, g_entries[i].hash);
        while (g_index[k]) k = (k + 1) & g_index_mask;
        g_index[k] = i + 1;
    }
}

// A4: TEX_SKIP=GAMEART/misc,GAMEART/aura (config.txt): pack folders left out (to find which one breaks an effect)
static int skipped(const char *file) {
    const char *s = getenv("TEX_SKIP");
    while (s && *s) {
        const char *e = strchr(s, ',');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        if (n && !strncasecmp(file, s, n) && (file[n] == '/' || file[n] == 0)) return 1;
        s = e ? e + 1 : NULL;
    }
    return 0;
}

static void add_entry(uint64_t key, uint32_t hash, const char *file) {
    if (skipped(file)) return;
    if (g_nentries == g_cap) {
        g_cap = g_cap ? g_cap * 2 : 256;
        g_entries = realloc(g_entries, sizeof *g_entries * (size_t)g_cap);
    }
    g_entries[g_nentries++] = (PackEntry){key, hash, strdup(file), NULL, 0, 0, 0, FMT_RGBA, ST_NONE, 0, 0};
}
// the same texture listed in textures.ini and found again by scan_dir: kept once (the first one, as before)
// A key listed with two different files (pack bug: HUD/misc/3d5b... is listed twice and only the second exists):
// the discarded copies are kept here and tried if the first file does not open.
typedef struct {
    uint64_t cachekey;
    uint32_t hash;
    char *file;
} AltEntry;
static AltEntry *g_alts;
static int g_nalts;
static void dedupe_entries(void) {
    index_build();
    int n = 0;
    char *isdup = calloc((size_t)g_nentries + 1, 1);  // marked first, compacted after (g_entries[j] stays intact)
    for (int i = 0; i < g_nentries; i++) {
        for (uint32_t k = slot_of((uint32_t)g_entries[i].cachekey, g_entries[i].hash); g_index[k];
             k = (k + 1) & g_index_mask) {
            int j = g_index[k] - 1;
            if (j < i && g_entries[j].cachekey == g_entries[i].cachekey && g_entries[j].hash == g_entries[i].hash) {
                isdup[i] = 1;
                if (strcasecmp(g_entries[j].file, g_entries[i].file)) {
                    g_alts = realloc(g_alts, sizeof *g_alts * (size_t)(g_nalts + 1));
                    g_alts[g_nalts++] = (AltEntry){g_entries[i].cachekey, g_entries[i].hash, strdup(g_entries[i].file)};
                }
                break;
            }
        }
    }
    for (int i = 0; i < g_nentries; i++) {
        if (isdup[i]) free(g_entries[i].file);
        else g_entries[n++] = g_entries[i];
    }
    free(isdup);
    // indices moved: rebuild (entries kept in order, so "first one wins" still holds)
    g_nentries = n;
    index_build();
    // A4b: owners by file name (case-insensitive, like the SD card)
    uint32_t size = 1024;
    while (size < (uint32_t)g_nentries * 2u) size <<= 1;
    int *tab = calloc(size, sizeof *tab);
    int files = 0;
    for (int i = 0; i < g_nentries; i++) {
        uint32_t h = 2166136261u;
        for (const char *s = g_entries[i].file; *s; s++) h = (h ^ (uint32_t)tolower((unsigned char)*s)) * 16777619u;
        uint32_t k = h & (size - 1);
        g_entries[i].owner = i;
        for (; tab[k]; k = (k + 1) & (size - 1))
            if (!strcasecmp(g_entries[tab[k] - 1].file, g_entries[i].file)) {
                g_entries[i].owner = tab[k] - 1;
                break;
            }
        if (g_entries[i].owner == i) tab[k] = i + 1, files++;
    }
    free(tab);
    fprintf(stderr, "textures: %d claves, %d archivos\n", g_nentries, files);
}

// ---------------------------------------------------------------- loader (A4 / F4.1)
// TEX_ASYNC=0: load on the GPU thread as before (still cached). TEX_CACHE_MB (default 512): decoded images kept.
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static int g_queue[256], g_qhead, g_qtail, g_busy, g_async = -1;
static int g_ready;  // the index is built (atomic): until then nothing is replaced
static double g_ready_ms;  // S2.31: monotonic timestamp when index became ready
static void scan_pack(void);
static size_t g_cache_bytes, g_cache_limit;
static uint64_t g_tick;
// stats (texrep_stats): loads, failures, ms spent decoding, cache evictions, peak bytes
static uint32_t g_n_loads, g_n_fail, g_n_evict, g_n_hits, g_n_uploads;
static double g_load_ms, g_load_ms_max;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

// G17: defer background preload (Pass 0 during guest SD bursts; Pass 1 during SD bursts
// and active 3D combat) so sdmc: and CPU stay 100% free for stage loading, audio, and 60 fps fights.
// On-demand requests (g_qhead != g_qtail) are never deferred. TEX_PRELOAD_PAUSE=0 disables.
static uint64_t g_io_busy_until_ms;
static uint64_t g_3d_busy_until_ms;

static void bump_until(uint64_t *slot, uint64_t until) {
    uint64_t cur = __atomic_load_n(slot, __ATOMIC_RELAXED);
    while (until > cur && !__atomic_compare_exchange_n(slot, &cur, until, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

void texrep_note_io_busy(uint32_t ms) {
    bump_until(&g_io_busy_until_ms, (uint64_t)now_ms() + (uint64_t)ms);
}

void texrep_note_3d_frame(void) {
    bump_until(&g_3d_busy_until_ms, (uint64_t)now_ms() + 500u);
}

// G25: a 3D combat frame was drawn in the last 500 ms (audio.c: no output lead then)
int texrep_3d_recent(void) {
    return (uint64_t)now_ms() < __atomic_load_n(&g_3d_busy_until_ms, __ATOMIC_RELAXED);
}

static void cache_trim(size_t incoming) {  // g_lock held: evict the least recently used images
    while (g_cache_bytes + incoming > g_cache_limit) {
        int best = -1;
        for (int i = 0; i < g_nentries; i++)
            if (g_entries[i].state == ST_READY && (best < 0 || g_entries[i].used < g_entries[best].used)) best = i;
        if (best < 0) return;
        PackEntry *e = &g_entries[best];
        g_cache_bytes -= e->bytes;
        free(e->data);
        e->data = NULL;
        e->state = ST_NONE;
        g_n_evict++;
    }
}

static int ends_with(const char *s, const char *tail) {
    size_t n = strlen(s), m = strlen(tail);
    return n >= m && !strcasecmp(s + n - m, tail);
}

// A4b: a .dds with BC7 blocks (DX10 header, DXGI_FORMAT_BC7_UNORM / _SRGB), one level used
static uint8_t *load_dds(const char *path, int *rw, int *rh, size_t *rbytes) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t hd[148];
    uint8_t *data = NULL;
    if (fread(hd, 1, sizeof hd, f) == sizeof hd && !memcmp(hd, "DDS ", 4) && !memcmp(hd + 84, "DX10", 4) &&
        (rd32(hd + 128) == 98 || rd32(hd + 128) == 99)) {
        int h = (int)rd32(hd + 12), w = (int)rd32(hd + 16);
        size_t bytes = (size_t)((w + 3) / 4) * (size_t)((h + 3) / 4) * 16;
        if (w > 0 && h > 0 && w <= 8192 && h <= 8192 && (data = malloc(bytes)) && fread(data, 1, bytes, f) == bytes) {
            *rw = w;
            *rh = h;
            *rbytes = bytes;
        } else {
            free(data);
            data = NULL;
        }
    }
    fclose(f);
    return data;
}

static uint32_t *bc7_to_rgba(const uint8_t *blocks, int w, int h) {
    uint32_t *out = malloc((size_t)w * (size_t)h * 4);
    if (!out) return NULL;
    int bw = (w + 3) / 4;
    for (int by = 0; by < (h + 3) / 4; by++)
        for (int bx = 0; bx < bw; bx++) {
            uint32_t px[16];
            bcdec_bc7(blocks + ((size_t)by * (size_t)bw + (size_t)bx) * 16, px, 16);
            for (int y = 0; y < 4 && by * 4 + y < h; y++)
                for (int x = 0; x < 4 && bx * 4 + x < w; x++)
                    out[(size_t)(by * 4 + y) * (size_t)w + (size_t)(bx * 4 + x)] = px[y * 4 + x];
        }
    return out;
}

static void load_entry(int idx) {  // g_lock NOT held; the entry is ST_QUEUED (nobody else touches its pixels)
    char path[1100];
    snprintf(path, sizeof path, "%s/%s", g_dir, g_entries[idx].file);
    int w = 0, h = 0, n, fmt = FMT_RGBA;
    size_t bytes = 0;
    double t0 = now_ms();
    uint8_t *img;
    if (ends_with(path, ".dds")) {
        img = load_dds(path, &w, &h, &bytes);
        fmt = FMT_BC7;
    } else {
        img = stbi_load(path, &w, &h, &n, 4);
        bytes = (size_t)w * (size_t)h * 4;
    }
    for (int a = 0; !img && a < g_nalts; a++) {  // the first file is missing: another one listed for the same key
        if (g_alts[a].cachekey != g_entries[idx].cachekey || g_alts[a].hash != g_entries[idx].hash) continue;
        snprintf(path, sizeof path, "%s/%s", g_dir, g_alts[a].file);
        if (ends_with(path, ".dds")) {
            img = load_dds(path, &w, &h, &bytes);
            fmt = FMT_BC7;
        } else {
            img = stbi_load(path, &w, &h, &n, 4);
            fmt = FMT_RGBA;
            bytes = (size_t)w * (size_t)h * 4;
        }
    }
    double dt = now_ms() - t0;
    pthread_mutex_lock(&g_lock);
    PackEntry *e = &g_entries[idx];
    g_load_ms += dt;
    if (dt > g_load_ms_max) g_load_ms_max = dt;
    if (!img) {
        e->state = ST_FAILED;
        g_n_fail++;
        pthread_mutex_unlock(&g_lock);
        fprintf(stderr, "textures: cannot load %s\n", path);
        return;
    }
    cache_trim(bytes);
    e->data = img;  // RGBA bytes = our ABGR words, or BC7 blocks
    e->bytes = bytes;
    e->fmt = fmt;
    e->w = w;
    e->h = h;
    e->used = ++g_tick;
    e->state = ST_READY;
    g_cache_bytes += bytes;
    g_n_loads++;
    pthread_mutex_unlock(&g_lock);
}

// A4b: TEX_PRELOAD (default 1): after the scan the loader reads the whole pack into memory, while it
// fits in TEX_CACHE_MB (requests from the game go first). G21: three passes — pass 0 preloads Character
// Select first (SELECT SCREEN/, GAMEART/portraits/, GAMEART/team battle/; ~2-3 s on SD, no pause/sleep)
// so entering Character Select right after boot has zero HD pop-in; pass 1 preloads HUD/ and GAMEART/misc/;
// pass 2 preloads the remaining characters/stages/stories with I/O pacing and 3D pause.
static int g_preload = -1, g_preload_next, g_preload_pass, g_preload_done;
static double g_preload_t0;
static int preload_select(const char *file) {
    return !strncasecmp(file, "SELECT SCREEN/", 14) || !strncasecmp(file, "GAMEART/portraits/", 18) ||
           !strncasecmp(file, "GAMEART/team battle/", 20);
}
static int preload_hud(const char *file) {
    return !strncasecmp(file, "HUD/", 4) || !strncasecmp(file, "GAMEART/misc/", 13);
}
static int preload_prio(const char *file) {
    return preload_select(file) || preload_hud(file);
}
// claude-s3 G23: pass 2 = STAGES/ (981 small .dds, ~37 MB) and pass 3 = CHARACTERS/ (~4100 small .dds, ~65 MB)
// before pass 4 (the rest: GAMEART/stories = 120 files, ~238 MB). Passes 2-3 are plain freads (no decode) and keep
// running during 3D combat (only guest I/O pauses them), so a TDR stage not visited yet is already in RAM; in G22
// the 3D pause held pass 2 at 502/6050 for 10 min of Arcade and the stages loaded on demand in the first 1-2 s.
static int preload_stage(const char *file) {
    return !strncasecmp(file, "STAGES/", 7);
}
static int preload_chars(const char *file) {
    return !strncasecmp(file, "CHARACTERS/", 11);
}
static int preload_pick(void) {  // g_lock held: the next entry to preload, or -1
    static const char *const names[] = {"SELECT", "HUD/MISC", "STAGES", "CHARACTERS"};
    if (g_preload <= 0 || g_preload_done) return -1;
    for (;;) {
        while (g_preload_next < g_nentries) {
            PackEntry *e = &g_entries[g_preload_next++];
            if (e->state != ST_NONE || e->owner != (int)(e - g_entries)) continue;
            if (g_preload_pass == 0 && !preload_select(e->file)) continue;
            if (g_preload_pass == 1 && !preload_hud(e->file)) continue;
            if (g_preload_pass == 2 && !preload_stage(e->file)) continue;
            if (g_preload_pass == 3 && !preload_chars(e->file)) continue;
            if (g_cache_bytes >= g_cache_limit - (g_cache_limit >> 4)) {
                g_preload_pass = 4;
                goto done;  // full: never evict to preload
            }
            e->state = ST_QUEUED;
            return (int)(e - g_entries);
        }
        if (g_preload_pass < 4) {
            fprintf(stderr, "textures: precarga prioritaria (%s) terminada en %.1f s, %zu MB en memoria\n",
                    names[g_preload_pass], (now_ms() - g_preload_t0) / 1000, g_cache_bytes >> 20);
            g_preload_pass++;
            g_preload_next = 0;
            continue;
        }
        break;
    }
done:
    g_preload_done = 1;
    fprintf(stderr, "textures: precarga terminada en %.1f s, %zu MB en memoria (%d de %d entradas)\n",
            (now_ms() - g_preload_t0) / 1000, g_cache_bytes >> 20, g_preload_next, g_nentries);
    return -1;
}

static void *loader_main(void *arg) {
    (void)arg;
#ifdef __SWITCH__
    // core 2 (the GL thread's) below every other thread there: it only uses idle time
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1u << 2);
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3D);
#endif
    if (arg) {  // the first scan of the pack
        scan_pack();
        pthread_mutex_lock(&g_lock);
        g_ready_ms = now_ms();
        __atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
        // S2.8: bump epoch so textures decoded before the index was ready (e.g. initial autosave notice) re-lookup HD
        __atomic_fetch_add(&g_epoch, 1, __ATOMIC_RELEASE);
        g_preload_t0 = g_ready_ms;
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_lock);
    }
    pthread_mutex_lock(&g_lock);
    int gap_ms = -1;
    for (;;) {
        int idx = -1;
        int is_bg_preload = 0;
        for (;;) {
            if (g_qhead != g_qtail) break;
            if (perf_opt_get(OPT_TEX_PRELOAD_PAUSE) && g_preload > 0 && !g_preload_done && g_preload_pass >= 2) {
                uint64_t now = (uint64_t)now_ms();
                int io_busy = now < __atomic_load_n(&g_io_busy_until_ms, __ATOMIC_RELAXED);
                int in_3d = g_preload_pass >= 4 && now < __atomic_load_n(&g_3d_busy_until_ms, __ATOMIC_RELAXED);
                if (io_busy || in_3d) {
                    struct timespec ts;
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_nsec += 25000000L;  // 25 ms; woken immediately on demand via g_cond
                    if (ts.tv_nsec >= 1000000000L) {
                        ts.tv_sec += 1;
                        ts.tv_nsec -= 1000000000L;
                    }
                    pthread_cond_timedwait(&g_cond, &g_lock, &ts);
                    continue;
                }
            }
            if ((idx = preload_pick()) >= 0) break;
            pthread_cond_wait(&g_cond, &g_lock);
        }
        if (g_qhead != g_qtail) {
            if (idx >= 0) g_entries[idx].state = ST_NONE, g_preload_next--;  // a request came first: later
            idx = g_queue[g_qhead];
            g_qhead = (g_qhead + 1) % 256;
        } else if (g_preload_pass >= 2) {
            is_bg_preload = 1;
        }
        g_busy = 1;
        pthread_mutex_unlock(&g_lock);
        load_entry(idx);
#ifdef __SWITCH__
        // gemini-s3 G6/G21: Pass 0 (Character Select) runs without sleep so it finishes in ~2-3 s right after boot.
        // Pass 1 (HUD/misc) uses a minimal 1 ms gap; Pass 2 (5000+ background files) uses gap_ms (default 4 ms).
        if (is_bg_preload || g_preload_pass == 1) {
            if (gap_ms < 0) {
                const char *ge = getenv("TEX_PRELOAD_GAP_MS");
                gap_ms = ge ? atoi(ge) : 4;
                if (gap_ms < 0) gap_ms = 0;
            }
            int g = is_bg_preload ? gap_ms : (gap_ms > 0 ? 1 : 0);
            if (g > 0) svcSleepThread((s64)g * 1000000LL);
        }
#else
        (void)is_bg_preload; (void)gap_ms;
#endif
        pthread_mutex_lock(&g_lock);
        g_busy = 0;
        pthread_cond_broadcast(&g_cond);
    }
    return NULL;
}

static void loader_env(void) {
    if (g_async >= 0) return;
    const char *a = getenv("TEX_ASYNC"), *m = getenv("TEX_CACHE_MB"), *pl = getenv("TEX_PRELOAD");
    g_async = !(a && a[0] == '0');
    g_preload = g_async && !(pl && pl[0] == '0');
    g_cache_limit = (size_t)(m ? atoi(m) : 512) << 20;
}

// reload: forget every image (the loader is idle and the queue empty when this returns)
static void cache_clear(void) {
    pthread_mutex_lock(&g_lock);
    g_qhead = g_qtail = 0;
    while (g_busy) pthread_cond_wait(&g_cond, &g_lock);
    for (int i = 0; i < g_nentries; i++)
        free(g_entries[i].data), g_entries[i].data = NULL, g_entries[i].state = ST_NONE;
    g_cache_bytes = 0;
    g_preload_done = 1;  // the entries are about to change: the preload starts again after the scan
    pthread_mutex_unlock(&g_lock);
}

// g_lock held: make sure entry idx is loaded or on its way (TEX_ASYNC=0: loaded here, as before)
static void request(int idx) {
    PackEntry *e = &g_entries[idx];
    if (e->state != ST_NONE) return;
    if (!g_async) {
        e->state = ST_QUEUED;
        pthread_mutex_unlock(&g_lock);
        load_entry(idx);
        pthread_mutex_lock(&g_lock);
    } else if ((g_qtail + 1) % 256 != g_qhead) {
        e->state = ST_QUEUED;
        g_queue[g_qtail] = idx;
        g_qtail = (g_qtail + 1) % 256;
        pthread_cond_signal(&g_cond);
    }
}

static int queue_steal_locked(int idx) {  // g_lock held: remove idx from g_queue if still pending
    int p = g_qhead;
    while (p != g_qtail) {
        if (g_queue[p] == idx) {
            int next = (p + 1) % 256;
            while (next != g_qtail) {
                g_queue[p] = g_queue[next];
                p = next;
                next = (next + 1) % 256;
            }
            g_qtail = p;
            return 1;
        }
        p = (p + 1) % 256;
    }
    return 0;
}

// S2.31c/d: during the first 10 s after index ready (covering both early software frames before
// renderer: GPU starts and the initial GPU frames), load requested textures directly instead of
// waiting behind slow preload reads on the low-priority loader thread.
static void ensure_boot_ready_locked(int idx) {  // g_lock held
    static int boot_sync = -1;
    if (boot_sync < 0) {
        const char *bs = getenv("TEX_BOOT_SYNC");
        boot_sync = !(bs && bs[0] == '0');
    }
    PackEntry *e = &g_entries[idx];
    int in_boot = boot_sync && g_async && g_ready_ms > 0.0 && now_ms() - g_ready_ms < 10000.0;
    if (in_boot && e->state == ST_NONE) {
        e->state = ST_QUEUED;
        pthread_mutex_unlock(&g_lock);
        load_entry(idx);
        pthread_mutex_lock(&g_lock);
    } else if (in_boot && e->state == ST_QUEUED && queue_steal_locked(idx)) {
        pthread_mutex_unlock(&g_lock);
        load_entry(idx);
        pthread_mutex_lock(&g_lock);
    } else {
        request(idx);
        if (in_boot && e->state == ST_QUEUED) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 2;
            while (e->state == ST_QUEUED) {
                if (pthread_cond_timedwait(&g_cond, &g_lock, &ts) != 0) break;
            }
        }
    }
}

// A4b: replacement `rep` (from texrep_lookup): 1 ready, 0 still loading (asked again if it was evicted), -1 never
int texrep_poll(int rep) {
    int idx = rep - 1;
    if (idx < 0 || idx >= g_nentries) return -1;
    pthread_mutex_lock(&g_lock);
    ensure_boot_ready_locked(idx);
    int s = g_entries[idx].state, r = s == ST_READY ? 1 : s == ST_FAILED ? -1 : 0;
    pthread_mutex_unlock(&g_lock);
    return r;
}

// software renderer: a malloc'd RGBA8888 copy, or NULL if it is not in memory
uint32_t *texrep_rgba(int rep, int *rw, int *rh) {
    int idx = rep - 1;
    if (idx < 0 || idx >= g_nentries) return NULL;
    pthread_mutex_lock(&g_lock);
    PackEntry *e = &g_entries[idx];
    uint32_t *p = NULL;
    if (e->state == ST_READY) {
        if (e->fmt == FMT_BC7) {
            p = bc7_to_rgba(e->data, e->w, e->h);
        } else if ((p = malloc(e->bytes))) {
            memcpy(p, e->data, e->bytes);
        }
        *rw = e->w;
        *rh = e->h;
        e->used = ++g_tick;
        g_n_hits++;
    }
    pthread_mutex_unlock(&g_lock);
    return p;
}

// GPU renderer: send it to GL as texture `serial` (glr keeps it: one upload however often the game redecodes
// the original). 0 if it is not in memory (it is asked for).
static uint32_t g_n_deferred;
uint64_t g_texrep_up_total, g_texrep_up_bytes;  // G24: monotonic, for the [PICO] line (glr.c)

int texrep_glr_upload(int rep, uint32_t serial) {
    int idx = rep - 1;
    if (idx < 0 || idx >= g_nentries) return 0;
    pthread_mutex_lock(&g_lock);
    ensure_boot_ready_locked(idx);
    PackEntry *e = &g_entries[idx];
    int ok = e->state == ST_READY;
    if (ok && perf_opt_get(OPT_TEX_UPLOAD_CAP) && !preload_prio(e->file)) {
        // G18/G19/G21 (OPT_TEX_UPLOAD_CAP): pace non-UI HD GL texture uploads during active 3D combat
        // (now < g_3d_busy_until_ms) to <= 2 small tex / <= 512 KB per 16 ms window (~1 large fighter tex/frame),
        // preventing the 95-212 ms first-frame spike and 3-4 s pass2 bloat seen on Acid Rain & Moonlit in G20.
        // UI/SELECT textures (preload_prio) and 2D menus upload instantaneously with zero pop-in.
        double t = now_ms();
        if ((uint64_t)t < __atomic_load_n(&g_3d_busy_until_ms, __ATOMIC_RELAXED)) {
            static double s_win_ms;
            static int s_win_cnt;
            static size_t s_win_bytes;
            if (t - s_win_ms >= 16.0 || t < s_win_ms) {
                s_win_ms = t;
                s_win_cnt = 0;
                s_win_bytes = 0;
            }
            if (s_win_cnt >= 2 || (s_win_cnt >= 1 && s_win_bytes + e->bytes > (512u * 1024u))) {
                g_n_deferred++;
                pthread_mutex_unlock(&g_lock);
                return 0;
            }
            s_win_cnt++;
            s_win_bytes += e->bytes;
        }
    }
    if (ok) {
        if (e->fmt == FMT_RGBA) {
            glr_texture(serial, e->w, e->h, (const uint32_t *)e->data);
        } else if (glr_bc7()) {
            glr_texture_bc7(serial, e->w, e->h, e->data);
        } else {
            uint32_t *p = bc7_to_rgba(e->data, e->w, e->h);
            if (p) glr_texture(serial, e->w, e->h, p);
            ok = p != NULL;
            free(p);
        }
        e->used = ++g_tick;
        g_n_hits++;
        g_n_uploads++;
        __atomic_fetch_add(&g_texrep_up_total, 1, __ATOMIC_RELAXED);  // G24 [PICO]
        __atomic_fetch_add(&g_texrep_up_bytes, (uint64_t)e->bytes, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

void texrep_stats(char *out, size_t n) {
    pthread_mutex_lock(&g_lock);
    snprintf(out, n,
             "tex: cargas=%u fallos=%u usos=%u subidas=%u dif=%u expulsadas=%u cache=%zuMB cola=%d precarga=%d/%d%s "
             "carga=%.0fms (max %.1f)",
             g_n_loads, g_n_fail, g_n_hits, g_n_uploads, g_n_deferred, g_n_evict, g_cache_bytes >> 20,
             (g_qtail - g_qhead + 256) % 256, g_preload_next, g_nentries, g_preload_done ? " fin" : "", g_load_ms,
             g_load_ms_max);
    g_n_loads = g_n_fail = g_n_hits = g_n_evict = g_n_uploads = g_n_deferred = 0;
    g_load_ms = g_load_ms_max = 0;
    pthread_mutex_unlock(&g_lock);
}

static void trim(char *s) {
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    char *b = s;
    while (isspace((unsigned char)*b)) b++;
    memmove(s, b, strlen(b) + 1);
}

static void load_ini(void) {
    char path[600], line[512], section[64] = "";
    snprintf(path, sizeof path, "%s/textures.ini", g_dir);
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *c = strchr(line, '#');
        if (c) *c = 0;
        trim(line);
        if (!*line) continue;
        if (line[0] == '[') {
            snprintf(section, sizeof section, "%s", line);
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = line, *v = eq + 1;
        trim(k);
        trim(v);
        if (!strcasecmp(section, "[options]")) {
            if (!strcasecmp(k, "hash")) g_hash_kind = !strcasecmp(v, "xxh64") ? HASH_XXH64 : !strcasecmp(v, "xxh32") ? HASH_XXH32 : HASH_QUICK;
        } else if (!strcasecmp(section, "[hashes]")) {
            unsigned long long key = 0;
            unsigned hash = 0;
            // keys may be shortened: missing digits mean "any"
            if (sscanf(k, "%16llx%8x", &key, &hash) >= 1 && *v) add_entry(key, hash, v);
        }
    }
    fclose(f);
}

// Files named after their key anywhere in the pack folder.
static void scan_dir(const char *dir, const char *rel) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        char full[1024], relp[600];
        snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
        snprintf(relp, sizeof relp, "%s%s%s", rel, *rel ? "/" : "", de->d_name);
        int dir;
#ifdef DT_DIR
        if (de->d_type != DT_UNKNOWN) {  // A4b: no stat per file (the scan took 6 s on the console)
            dir = de->d_type == DT_DIR;
        } else
#endif
        {
            struct stat st;
            if (stat(full, &st)) continue;
            dir = S_ISDIR(st.st_mode);
        }
        if (dir) {
            if (strcmp(de->d_name, "new")) scan_dir(full, relp);
            continue;
        }
        unsigned long long key;
        unsigned hash;
        int level = 0;
        size_t n = strlen(de->d_name);
        if (n > 4 && (!strcasecmp(de->d_name + n - 4, ".png") || !strcasecmp(de->d_name + n - 4, ".dds")) &&
            sscanf(de->d_name, "%16llx%8x_%d", &key, &hash, &level) >= 2 && level == 0)
            add_entry(key, hash, relp);
    }
    closedir(d);
}

static void texrep_init(void) {
    if ((g_reload || g_set_dump >= 0) && !__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return;  // after the scan
    if (g_reload) {  // requested from the UI; applied on the GPU thread
        g_reload = 0;
        cache_clear();
        for (int i = 0; i < g_nentries; i++) free(g_entries[i].file);
        g_nentries = 0;
        g_hash_kind = HASH_QUICK;
        g_init = 0;
        g_epoch++;
    }
    if (g_set_dump >= 0) {
        if (g_set_dump) setenv("TEX_DUMP", "1", 1);
        else unsetenv("TEX_DUMP");
        g_set_dump = -1;
        g_init = 0;
        g_epoch++;
    }
    if (g_init) return;
    g_init = 1;
    loader_env();
    static int started;
    if (g_async && !started) {  // A4: the first scan (seconds on the SD card) runs on the loader thread
        started = 1;
        pthread_t t;
        if (!pthread_create(&t, NULL, loader_main, (void *)1)) {
            pthread_detach(t);
            return;
        }
        g_async = 0;
    }
    cache_clear();
    scan_pack();
    pthread_mutex_lock(&g_lock);  // reload: preload the new pack
    g_ready_ms = now_ms();
    __atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
    g_preload_next = g_preload_pass = g_preload_done = 0;
    g_preload_t0 = g_ready_ms;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
}

void texrep_start_scan(void) {
    texrep_init();
}

void texrep_wait_ready(int max_ms) {
    const char *env = getenv("TEX_WAIT_BOOT_MS");
    if (env) max_ms = atoi(env);
    if (max_ms <= 0) return;
    texrep_init();
    if (__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return;
    double t0 = now_ms();
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += max_ms / 1000;
    ts.tv_nsec += (max_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&g_lock);
    while (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) {
        if (pthread_cond_timedwait(&g_cond, &g_lock, &ts) != 0) break;
    }
    pthread_mutex_unlock(&g_lock);
    double dt = now_ms() - t0;
    if (dt >= 1.0)
        fprintf(stderr, "textures: espera inicial de indice %.0f ms (ready=%d)\n", dt,
                __atomic_load_n(&g_ready, __ATOMIC_ACQUIRE));
}

// TEX_DUMP_DIR (tests): where TEX_DUMP writes (default TEX_DIR/new; the PC pack is mounted read-only)
static const char *dump_dir(void) {
    static char d[600];
    if (getenv("TEX_DUMP_DIR")) snprintf(d, sizeof d, "%s", getenv("TEX_DUMP_DIR"));
    else snprintf(d, sizeof d, "%s/new", g_dir);
    return d;
}

static void scan_pack(void) {
    double t0 = now_ms();
    for (int i = 0; i < g_nentries; i++) free(g_entries[i].file);
    g_nentries = 0;
    snprintf(g_dir, sizeof g_dir, "%s", getenv("TEX_DIR") ? getenv("TEX_DIR") : "textures/ULUS10139");
    g_dump = getenv("TEX_DUMP") != NULL;
    load_ini();
    scan_dir(g_dir, "");
    dedupe_entries();
    g_enabled = g_nentries > 0;
    if (g_enabled)
        fprintf(stderr, "textures: carga %s, cache %zu MB, indice en %.0f ms\n", g_async ? "asincrona" : "sincrona",
                g_cache_limit >> 20, now_ms() - t0);
    if (g_enabled || g_dump)
        fprintf(stderr, "textures: %d replacements in %s%s\n", g_nentries, g_dir, g_dump ? " (dumping)" : "");
    if (g_dump) {
        char p[600];
        snprintf(p, sizeof p, "%s", dump_dir());
        mkdir("textures", 0755);
        mkdir(g_dir, 0755);
        mkdir(p, 0755);
    }
}

// UI hooks (any thread)
void texrep_request_reload(void) { g_reload = 1; }
void texrep_request_dump(int on) { g_set_dump = on != 0; }
int texrep_epoch(void) {
    texrep_init();
    return __atomic_load_n(&g_epoch, __ATOMIC_ACQUIRE);
}
void texrep_status(int *replacements, int *dumping, const char **dir) {
    *replacements = g_nentries;
    *dumping = g_dump;
    *dir = g_dir;
}

void texrep_clut_loaded(uint32_t bytes) {
    g_clut_last_bytes = bytes;
    if (bytes > g_clut_max_bytes) g_clut_max_bytes = bytes;
}

// Movie frames are textures too; like PPSSPP, never dump or replace them.
// B10: only while the movie plays (a frame written there in the last second) and only direct-colour textures:
// once the menu's movie stops the heap is reused, and the character select's portraits (CLUT8) landed in its
// old frame buffers, so they were never looked up (no HD, and no "sin sustituto" either). TEX_VIDEO_OLD=1: as before.
static struct { uint32_t lo, hi; double t; } g_video[8];
static int g_nvideo;

void texrep_note_video(uint32_t addr, uint32_t bytes) {
    addr &= 0x1FFFFFFF;
    double t = now_ms();
    for (int i = 0; i < g_nvideo; i++)
        if (g_video[i].lo == addr) {
            g_video[i].hi = addr + bytes;
            g_video[i].t = t;
            return;
        }
    int i = g_nvideo < 8 ? g_nvideo++ : (int)(addr % 8);
    g_video[i].lo = addr;
    g_video[i].hi = addr + bytes;
    g_video[i].t = t;
}

static int is_video(uint32_t addr, int fmt) {
    if (!g_nvideo) return 0;
    static int old = -1;
    if (old < 0) old = getenv("TEX_VIDEO_OLD") && getenv("TEX_VIDEO_OLD")[0] == '1';
    if (!old && fmt > 3) return 0;
    addr &= 0x1FFFFFFF;
    for (int i = 0; i < g_nvideo; i++)
        if (addr >= g_video[i].lo && addr < g_video[i].hi) {
            if (old || now_ms() - g_video[i].t < 1000.0) return 1;
        }
    return 0;
}

int texrep_is_video(uint32_t addr, int fmt) { return is_video(addr, fmt); }

// ---------------------------------------------------------------- keys

static const int k_bpp[16] = {16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8, 0, 0, 0, 0, 0};

static uint32_t data_hash(const uint8_t *p, uint32_t n) {
    switch (g_hash_kind) {
    case HASH_XXH32: return xxh32(p, n, 0xBACD7814u);
    case HASH_XXH64: return (uint32_t)xxh64(p, n, 0xBACD7814u);
    default: return quick_hash(p, n);
    }
}

// The key PPSSPP would give this texture (level 0).
static int texture_key(uint32_t addr, int fmt, int w, int h, uint32_t texbufwidth, uint32_t texsize, uint32_t clutfmt,
                       uint64_t *cachekey, uint32_t *hash) {
    static const uint32_t align[11] = {0x7F8, 0x7F8, 0x7F8, 0x7FC, 0x7E0, 0x7F0, 0x7F8, 0x7FC, 0x7FF, 0x7FF, 0x7FF};
    if (fmt > 10) return 0;
    uint32_t bpp = (uint32_t)k_bpp[fmt];
    uint32_t bufw = texbufwidth & align[fmt];
    if (!bufw) bufw = 128 / bpp;
    const uint8_t *p = host(addr);
    if (bufw <= (uint32_t)w) {
        uint32_t size = bpp * (bufw * (uint32_t)h + ((uint32_t)w - bufw)) / 8;
        if ((addr & 0x1FFFFFFF) + size > GUEST_MEM_SIZE) return 0;
        *hash = data_hash(p, size);
    } else {
        uint32_t line = bpp * (uint32_t)w / 8, stride = bpp * bufw / 8, r = 0;
        if ((addr & 0x1FFFFFFF) + (uint32_t)(h - 1) * stride + line > GUEST_MEM_SIZE) return 0;
        for (int y = 0; y < h; y++) r = (r * 11) ^ data_hash(p + (uint32_t)y * stride, line);
        *hash = r;
    }
    uint64_t key = ((uint64_t)(addr & 0x3FFFFFFF) << 32) | (texsize & 0xF0F);
    if (fmt >= 4 && fmt <= 7) {  // CLUT formats: XXH32 of the palette as loaded
        uint32_t entry = (clutfmt & 3) == 3 ? 4 : 2;
        uint32_t base = ((clutfmt >> 16) & 0x1F) * 16 * entry;
        uint32_t n = g_clut_last_bytes + base;
        if (n > g_clut_max_bytes) n = g_clut_max_bytes;
        if (n > sizeof g_ge.clut) n = sizeof g_ge.clut;
        // PPSSPP also xors in the whole CLUTFORMAT command word (opcode included)
        key ^= xxh32((const uint8_t *)g_ge.clut, n, 0xC0108888u) ^ (0xC5000000u | (clutfmt & 0xFFFFFF));
    }
    *cachekey = key;
    return 1;
}

static const PackEntry *find(uint64_t key, uint32_t hash) {
    // 1) exact key  2) same size/palette/content at another address (our heap
    // layout differs from PPSSPP's, and ignoreAddress packs omit it; S2.3: if
    // the pack pins multiple distinct addresses for the same (lo, hash) key —
    // e.g. menu 1920x1080 backgrounds vs MUSIC/CUSTOMIZE 4x4 blank — do not
    // cross-match an unrelated address unless TKDR_TEX_STRICT_ADDR=0)
    // 3) any content at that address (packs with the hash part zeroed)
    // A4: through the index (it was three passes over every entry, on each decode); same order of preference
    static int strict = -1;
    if (strict < 0) {
        const char *e = getenv("TKDR_TEX_STRICT_ADDR");
        strict = !(e && e[0] == '0');
    }
    int exact = -1, lo_any = -1, lo_addr = -1, n_addr = 0, any = -1;
    for (uint32_t k = slot_of((uint32_t)key, hash); g_index[k]; k = (k + 1) & g_index_mask) {
        int i = g_index[k] - 1;
        if ((uint32_t)g_entries[i].cachekey != (uint32_t)key || g_entries[i].hash != hash) continue;
        if (g_entries[i].cachekey == key && (exact < 0 || i < exact)) exact = i;
        if ((g_entries[i].cachekey >> 32) == 0) {
            if (lo_any < 0 || i < lo_any) lo_any = i;
        } else {
            n_addr++;
            if (lo_addr < 0 || i < lo_addr) lo_addr = i;
        }
    }
    if (exact >= 0) return &g_entries[exact];
    if (lo_any >= 0) return &g_entries[lo_any];
    if (lo_addr >= 0 && (!strict || n_addr == 1)) return &g_entries[lo_addr];
    for (uint32_t k = slot_of((uint32_t)key, 0); g_index[k]; k = (k + 1) & g_index_mask) {
        int i = g_index[k] - 1;
        if (g_entries[i].hash == 0 && (g_entries[i].cachekey == key || g_entries[i].cachekey == (uint32_t)key) &&
            (any < 0 || i < any))
            any = i;
    }
    return any >= 0 ? &g_entries[any] : NULL;
}

// Called when a texture is (re)decoded. Returns its replacement (> 0, for texrep_poll / texrep_rgba /
// texrep_glr_upload) or 0; dumps the original if enabled.
// A4: a replacement not in memory yet is asked for here: the caller draws the original meanwhile.
// A4b: the same replacement is the same number however often the game redecodes the original texture.
int texrep_lookup(uint32_t addr, int fmt, int w, int h, uint32_t texbufwidth, uint32_t texsize, uint32_t clutfmt,
                  const uint32_t *decoded) {
    texrep_init();
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) {  // A4: the pack is still being scanned
        static int early;  // B7b: such a texture stays original until the game decodes it again
        if (w >= 128 && h >= 128 && early++ < 16)
            fprintf(stderr, "textures: %dx%d en %08x antes del indice (sin HD)\n", w, h, addr);
        return 0;
    }
    static int stats = -1;  // tests (PC): TEX_STATS=1 logs the loader counters every 5 s
    static double last;
    if (stats < 0) stats = getenv("TEX_STATS") != NULL;
    if (stats && g_enabled && now_ms() - last > 5000) {
        char s[256];
        texrep_stats(s, sizeof s);
        fprintf(stderr, "[tex %.0fs] %s\n", now_ms() / 1000, s);
        last = now_ms();
    }
    if (!g_enabled && !g_dump) return 0;
    if (is_video(addr, fmt)) {
        if (getenv("TEX_LOG") && w >= atoi(getenv("TEX_LOG")))  // tests
            fprintf(stderr, "texlog %08x %dx%d fmt%d video (sin buscar)\n", addr, w, h, fmt);
        return 0;
    }
    uint64_t key = 0;
    uint32_t hash = 0;
    int aliased = 0;
    uint32_t a29 = addr & 0x1FFFFFFFu;
    for (int i = 0; i < 4; i++) {
        uint32_t aa = __atomic_load_n(&g_aliases[i].addr, __ATOMIC_ACQUIRE);
        if (aa && a29 == aa) {
            key = g_aliases[i].key;
            hash = g_aliases[i].hash;
            aliased = 1;
            break;
        }
    }
    if (!aliased && !texture_key(addr, fmt, w, h, texbufwidth, texsize, clutfmt, &key, &hash)) {
        return 0;
    }
    if (g_enabled) {
        const PackEntry *c = find(key, hash);
        static int tlog = -1;  // tests: TEX_LOG=n logs every lookup of a texture with a side >= n (key, match)
        if (tlog < 0) tlog = getenv("TEX_LOG") ? atoi(getenv("TEX_LOG")) : 0;
        if (tlog && (w >= tlog || h >= tlog))
            fprintf(stderr, "texlog %08x %dx%d fmt%d %016llx%08x -> %s\n", addr, w, h, fmt, (unsigned long long)key,
                    hash, c ? c->file : "-");
        if (c) {
            int idx = c->owner;  // the one holding the image
            pthread_mutex_lock(&g_lock);
            request(idx);
            int failed = g_entries[idx].state == ST_FAILED;
            pthread_mutex_unlock(&g_lock);
            if (!failed) return idx + 1;
        }
        // B7b: a big texture (>= 128 on both sides) without a replacement: noted once in the log and saved to
        // textures/missing/ (64 at most) to tell "not in the pack" from "does not match" on the console
        static uint64_t miss_keys[64];
        static uint32_t miss_hash[64];
        static int nmiss;
        if (w >= 128 && h >= 128 && nmiss < 64) {
            int seen = 0;
            for (int i = 0; i < nmiss && !seen; i++) seen = miss_keys[i] == key && miss_hash[i] == hash;
            if (!seen) {
                miss_keys[nmiss] = key;
                miss_hash[nmiss++] = hash;
                // claude-s3 G24: the PNG (encode + SD write on the GE thread, 26 in the G23 log, right at fight
                // start) is a diagnostic: only with TEX_MISSING_DUMP=1. The log line stays.
                static int dump_missing = -1;
                if (dump_missing < 0) {
                    const char *dm = getenv("TEX_MISSING_DUMP");
                    dump_missing = dm && dm[0] == '1';
                }
                char path[700];
                snprintf(path, sizeof path, "textures/missing/%08x%08x%08x.png", 0u, (uint32_t)key, hash);
                fprintf(stderr, "textures: sin sustituto %dx%d fmt%d %08x%s%s\n", w, h, fmt, addr,
                        dump_missing ? " -> " : "", dump_missing ? path : "");
                if (dump_missing) {
                    mkdir("textures/missing", 0755);
                    stbi_write_png(path, w, h, 4, decoded, w * 4);
                }
            }
        }
    }
    if (g_dump) {
        char path[700];
        snprintf(path, sizeof path, "%s/%016llx%08x.png", dump_dir(), (unsigned long long)key, hash);
        struct stat st;
        if (stat(path, &st)) stbi_write_png(path, w, h, 4, decoded, w * 4);
    }
    return 0;
}
