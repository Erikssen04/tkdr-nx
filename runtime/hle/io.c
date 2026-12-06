// File I/O (IoFileMgrForUser): disc0:/umd0: read straight from the ISO image,
// ms0: (memory stick, used for save data) mapped to a host directory.
#include <dirent.h>
#include <errno.h>
#ifndef __EMSCRIPTEN__
#include <pthread.h>
#endif
#ifdef __SWITCH__
#include <switch.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../perf_opts.h"
#include "hle.h"
#include "hle_diag.h"

#define SCE_ERROR_ERRNO_ENOENT 0x80010002u
#define SCE_ERROR_ERRNO_EBADF 0x80010009u
#define SCE_ERROR_ERRNO_EEXIST 0x80010011u
#define SCE_KERNEL_ERROR_ASYNC_BUSY 0x80020329u
#define SCE_KERNEL_ERROR_NOASYNC 0x8002032Au

#define SECTOR 2048u

// ---------------------------------------------------------------- ISO9660

static FILE *g_iso;
static const char *g_ms_root = "ms0";

typedef struct {
    uint32_t lba, size;
    int is_dir;
} IsoEntry;

uint64_t g_iso_read_bytes, g_iso_read_calls;  // stats (FPS=1, native)
#ifdef __EMSCRIPTEN__
// In the browser the ISO is a File held by the main thread (see web/shell.html);
// reads go through a block cache backed by web_read() in web.c.
int web_iso_read(uint64_t off, void *buf, size_t n);
static int iso_read(uint64_t off, void *buf, size_t n) { return web_iso_read(off, buf, n); }
#else
#ifdef __SWITCH__
// D1: the host read in progress, for the crash report (switch_crash.c)
extern volatile uintptr_t g_nx_io_dst;
extern volatile uint32_t g_nx_io_len;
extern volatile int g_nx_io_active;

// D2: read into a page-aligned host bounce buffer instead of g_mem so Horizon
// IPC (fsFileRead) never temporarily restricts access to guest pages while the
// GE thread reads textures from g_mem.
static pthread_mutex_t s_io_bounce_lock = PTHREAD_MUTEX_INITIALIZER;
_Alignas(4096) static uint8_t s_io_bounce[256u * 1024u];

static size_t switch_fread(void *buf, size_t n, FILE *fp) {
    if (!n) return 0;
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;
    pthread_mutex_lock(&s_io_bounce_lock);
    while (done < n) {
        size_t chunk = n - done;
        if (chunk > sizeof s_io_bounce) chunk = sizeof s_io_bounce;
        g_nx_io_dst = (uintptr_t)s_io_bounce;
        g_nx_io_len = (uint32_t)chunk;
        g_nx_io_active = 1;
        size_t got = fread(s_io_bounce, 1, chunk, fp);
        g_nx_io_active = 0;
        if (got) {
            memcpy(dst + done, s_io_bounce, got);
            done += got;
        }
        if (got < chunk) break;
    }
    pthread_mutex_unlock(&s_io_bounce_lock);
    return done;
}
#endif
static pthread_mutex_t g_iso_lock = PTHREAD_MUTEX_INITIALIZER;
static int iso_read(uint64_t off, void *buf, size_t n) {
    pthread_mutex_lock(&g_iso_lock);
    g_iso_read_bytes += n;
    g_iso_read_calls++;
    int rc = 0;
    if (fseeko(g_iso, (off_t)off, SEEK_SET)) {
        rc = -1;
    } else {
#ifdef __SWITCH__
        rc = switch_fread(buf, n, g_iso) == n ? 0 : -1;
#else
        rc = fread(buf, 1, n, g_iso) == n ? 0 : -1;
#endif
    }
    pthread_mutex_unlock(&g_iso_lock);
    return rc;
}

// G18 (OPT_IO_UNBLOCK): dedicated host I/O worker so large reads from sdmc:/ISO
// release the cooperative HLE baton (W_IO) instead of freezing audio/video PSP threads.
typedef struct {
    int kind;  // 0 = iso_read, 1 = fseek+fread(fp), 2 = fread(fp)
    FILE *fp;
    uint64_t off;
    void *dst;
    size_t n;
    size_t got;
    int err;
    volatile int done;
} IoReq;

static pthread_mutex_t g_iow_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_iow_cond = PTHREAD_COND_INITIALIZER;
static IoReq *g_iow_q[32];
static int g_iow_head, g_iow_tail, g_iow_started;

static void *io_worker_main(void *arg) {
    (void)arg;
#ifdef __SWITCH__
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1u << 2);
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x34);  // below GL (0x2C), above t5stage (0x38) and texreplace (0x3D)
#endif
    for (;;) {
        pthread_mutex_lock(&g_iow_lock);
        while (g_iow_head == g_iow_tail) pthread_cond_wait(&g_iow_cond, &g_iow_lock);
        IoReq *r = g_iow_q[g_iow_head];
        g_iow_head = (g_iow_head + 1) & 31;
        pthread_mutex_unlock(&g_iow_lock);

        if (r->kind == 0) {
            r->err = iso_read(r->off, r->dst, r->n);
            r->got = r->err ? 0 : r->n;
        } else if (r->kind == 1) {
            if (!fseek(r->fp, (long)r->off, SEEK_SET)) {
#ifdef __SWITCH__
                r->got = switch_fread(r->dst, r->n, r->fp);
#else
                r->got = fread(r->dst, 1, r->n, r->fp);
#endif
            } else {
                r->got = 0;
            }
        } else {
#ifdef __SWITCH__
            r->got = switch_fread(r->dst, r->n, r->fp);
#else
            r->got = fread(r->dst, 1, r->n, r->fp);
#endif
        }
        __atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
        sched_wake_idle();
    }
    return NULL;
}

static int io_offload_run(IoReq *r) {
    pthread_mutex_lock(&g_iow_lock);
    if (!g_iow_started) {
        pthread_t th;
        if (pthread_create(&th, NULL, io_worker_main, NULL) == 0) {
            pthread_detach(th);
            g_iow_started = 1;
        }
    }
    int next = (g_iow_tail + 1) & 31;
    if (!g_iow_started || next == g_iow_head) {
        pthread_mutex_unlock(&g_iow_lock);
        return 0;  // fallback to sync
    }
    r->done = 0;
    g_iow_q[g_iow_tail] = r;
    g_iow_tail = next;
    pthread_cond_signal(&g_iow_cond);
    pthread_mutex_unlock(&g_iow_lock);
    hle_wait_io(&r->done);
    return 1;
}
#endif

static IsoEntry g_root;

void io_init(const char *iso_path, const char *ms_root) {
    if (ms_root) g_ms_root = ms_root;
#ifndef __EMSCRIPTEN__
    g_iso = fopen(iso_path, "rb");
    if (!g_iso) {
        perror(iso_path);
        exit(1);
    }
#endif
    mkdir(g_ms_root, 0755);
}

// The primary volume descriptor is read on first use (in the browser the main
// thread cannot block on ISO reads, so this must happen on a guest thread).
static void iso_load_root(void) {
    if (g_root.lba) return;
    uint8_t pvd[SECTOR];
    iso_read(16 * SECTOR, pvd, sizeof pvd);
    if (memcmp(pvd + 1, "CD001", 5)) {
        fprintf(stderr, "not an ISO9660 image\n");
        exit(1);
    }
    const uint8_t *root = pvd + 156;
    memcpy(&g_root.lba, root + 2, 4);
    memcpy(&g_root.size, root + 10, 4);
    g_root.is_dir = 1;
}

// Find `name` (case-insensitive, ";1" ignored) inside directory `dir`.
static int iso_find(const IsoEntry *dir, const char *name, size_t len, IsoEntry *out) {
    uint8_t *buf = malloc(dir->size);
    if (!buf || iso_read((uint64_t)dir->lba * SECTOR, buf, dir->size)) {
        free(buf);
        return -1;
    }
    int found = -1;
    for (uint32_t o = 0; o < dir->size;) {
        uint8_t rl = buf[o];
        if (!rl) {  // records never cross sectors: skip to the next one
            o = (o / SECTOR + 1) * SECTOR;
            continue;
        }
        uint8_t nl = buf[o + 32];
        const char *n = (const char *)buf + o + 33;
        size_t cmp = nl;
        for (size_t k = 0; k < nl; k++)
            if (n[k] == ';') { cmp = k; break; }
        if (cmp == len && !strncasecmp(n, name, len)) {
            memcpy(&out->lba, buf + o + 2, 4);
            memcpy(&out->size, buf + o + 10, 4);
            out->is_dir = (buf[o + 25] & 2) != 0;
            found = 0;
            break;
        }
        o += rl;
    }
    free(buf);
    return found;
}

static int iso_lookup(const char *path, IsoEntry *out) {
    iso_load_root();
    *out = g_root;
    while (*path) {
        while (*path == '/') path++;
        if (!*path) break;
        const char *end = strchr(path, '/');
        size_t len = end ? (size_t)(end - path) : strlen(path);
        IsoEntry next;
        if (iso_find(out, path, len, &next)) return -1;
        *out = next;
        path += len;
    }
    return 0;
}

// ---------------------------------------------------------------- file table

typedef struct {
    int used, is_iso, is_dir;
    uint32_t lba, size;  // iso file
    uint64_t pos;
    FILE *f;  // host file
    DIR *d;
    char host_path[512];
    // directory listing for iso dirs
    uint8_t *dir_buf;
    uint32_t dir_pos, dir_size;
    // B12: a T5 track served instead of the disc's from bgm_base on (disc offset of the TDR track's header)
    FILE *bgm;
    uint64_t bgm_base, bgm_len;
    // async
    int async_pending;
    uint64_t async_result;
} OpenFile;

#define MAX_FD 64
static OpenFile g_files[MAX_FD];

static int fd_alloc(void) {
    for (int k = 3; k < MAX_FD; k++)
        if (!g_files[k].used) {
            memset(&g_files[k], 0, sizeof g_files[k]);
            g_files[k].used = 1;
            return k;
        }
    return -1;
}

static OpenFile *fd_get(uint32_t fd) {
    return fd < MAX_FD && g_files[fd].used ? &g_files[fd] : NULL;
}

// Split "dev:/path" -> device kind; returns pointer to the path part.
enum { DEV_DISC, DEV_MS, DEV_OTHER };
static int g_cwd_dev = DEV_DISC;
static char g_cwd[256] = "/PSP_GAME/USRDIR";

static const char *parse_path(const char *p, int *dev, char *tmp, size_t tmpsz) {
    const char *colon = strchr(p, ':');
    if (!colon) {  // relative to the current directory
        *dev = g_cwd_dev;
        snprintf(tmp, tmpsz, "%s/%s", g_cwd, p);
        return tmp;
    }
    if (!strncmp(p, "disc0:", 6) || !strncmp(p, "umd0:", 5) || !strncmp(p, "umd1:", 5) ||
        !strncmp(p, "isofs0:", 7))
        *dev = DEV_DISC;
    else if (!strncmp(p, "ms0:", 4) || !strncmp(p, "fatms0:", 7))
        *dev = DEV_MS;
    else
        *dev = DEV_OTHER;
    return colon + 1;
}

static void host_path(char *out, size_t n, const char *p) {
    snprintf(out, n, "%s/%s", g_ms_root, *p == '/' ? p + 1 : p);
}

// "/sce_lbn0x5fa0_size0x1000": raw sector range on the disc
static int parse_lbn(const char *p, uint32_t *lba, uint32_t *size) {
    const char *s = strstr(p, "sce_lbn");
    if (!s) return 0;
    char *e;
    *lba = (uint32_t)strtoul(s + 7, &e, 0);
    const char *z = strstr(e, "size");
    *size = z ? (uint32_t)strtoul(z + 4, NULL, 0) : 0;
    return 1;
}

#define PSP_O_RDONLY 0x0001
#define PSP_O_WRONLY 0x0002
#define PSP_O_APPEND 0x0100
#define PSP_O_CREAT 0x0200
#define PSP_O_TRUNC 0x0400
#define PSP_O_EXCL 0x0800

static int32_t do_open(uint32_t path_ptr, uint32_t flags) {
    char tmp[512];
    int dev;
    const char *p = parse_path((const char *)host(path_ptr), &dev, tmp, sizeof tmp);
    if (dev == DEV_DISC) {
        uint32_t lba, size;
        IsoEntry e;
        if (parse_lbn(p, &lba, &size)) {
            e.lba = lba;
            e.size = size;
            e.is_dir = 0;
        } else if (iso_lookup(p, &e) || e.is_dir) {
            HLOG("  open %s: not found\n", (char *)host(path_ptr));
            return (int32_t)SCE_ERROR_ERRNO_ENOENT;
        }
        int fd = fd_alloc();
        g_files[fd].is_iso = 1;
        g_files[fd].lba = e.lba;
        g_files[fd].size = e.size;
        HLOG("  open %s -> fd %d (lba %x size %x)\n", (char *)host(path_ptr), fd, e.lba, e.size);
        return fd;
    }
    if (dev == DEV_MS) {
        char hp[512];
        host_path(hp, sizeof hp, p);
        const char *mode;
        if ((flags & PSP_O_EXCL) && (flags & PSP_O_CREAT) && access(hp, F_OK) == 0)
            return (int32_t)SCE_ERROR_ERRNO_EEXIST;
        if (flags & PSP_O_WRONLY) {
            if (flags & PSP_O_TRUNC) mode = (flags & PSP_O_RDONLY) ? "w+b" : "wb";
            else if (access(hp, F_OK) != 0) {
                if (!(flags & PSP_O_CREAT)) return (int32_t)SCE_ERROR_ERRNO_ENOENT;
                mode = "w+b";
            } else mode = "r+b";
        } else {
            mode = "rb";
        }
        FILE *f = fopen(hp, mode);
        if (!f) return (int32_t)SCE_ERROR_ERRNO_ENOENT;
        if (flags & PSP_O_APPEND) fseek(f, 0, SEEK_END);
        int fd = fd_alloc();
        g_files[fd].f = f;
        snprintf(g_files[fd].host_path, sizeof g_files[fd].host_path, "%s", hp);
        HLOG("  open %s -> fd %d (host)\n", hp, fd);
        return fd;
    }
    fprintf(stderr, "io: unsupported device in %s\n", (char *)host(path_ptr));
    return (int32_t)SCE_ERROR_ERRNO_ENOENT;
}

// B12. STAGE BGM = ORIGINAL: the stage music of Tekken 5 instead of TDR's. TDR keeps its music as NPSF tracks
// (0x800 header + PSP ADPCM, 2 channels interleaved in 0x800 blocks; the header says 0x1000) inside TKPDATA1.BIN; the game opens the
// whole file, seeks to the track (file table 0x08AFC234, BGM id -> file 0x08B62870, id = stage - 13), reads the
// header and then streams the data, playing it on SAS voices 29/30. nx/tools/t5music/convert.sh makes, for each
// TDR track with a T5 pair, music/t5/<disc offset of the track>.npsf with that track's header (new size and loop).
// When the game reads a track's header, the read and the following ones inside the new file come from the SD; a
// read elsewhere ends it. Beyond the new file's end: zeros. TKDR_STAGE_BGM=original|redesigned (config.txt) sets
// the start value; the SOUND OPTIONS row changes it (io_set_stage_bgm).
static const uint32_t k_bgm_t5[] = {
    0x5366E000, 0x5C7E9800, 0x53F9E800, 0x54A03000, 0x553AC800, 0x55A81000, 0x561BA800,
    0x564FA000, 0x5D11B000, 0x56D9C800, 0x57673000, 0x57CCC800, 0x5D9BD800, 0x5833A000,
    0x5E026000, 0x58929800, 0x58FA1000, 0x594F5800, 0x5B560000, 0x5ED52000,
};
// B13: RANDOM picks T5 or TDR when a stage track's header is read, and keeps the pick while the game reads that
// same track (its loop) until another music track starts.
static int g_stage_bgm = -1;  // 0 REDESIGNED (TDR), 1 ORIGINAL (T5), 2 RANDOM
static int g_stage_bgm_override = -1;  // S2.16: temporary override for THEATER -> MUSIC (-1: inactive)
static uint64_t g_rand_off;   // track of the current RANDOM pick (0: none)
static int g_rand_t5;

int io_has_t5_bgm(void) {
    static int has = -1;
    if (has >= 0) return has;
    const char *dir = getenv("TKDR_MUSIC_DIR");
    char path[512];
    int found = 0, total = (int)(sizeof k_bgm_t5 / sizeof k_bgm_t5[0]);
    for (int k = 0; k < total; k++) {
        snprintf(path, sizeof path, "%s/%08X.npsf", dir ? dir : "music/t5", k_bgm_t5[k]);
        FILE *m = fopen(path, "rb");
        if (m) {
            fclose(m);
            found++;
        }
    }
    has = (found == total);
    fprintf(stderr, "musica: pistas T5 en %s: %d/%d (%s)\n", dir ? dir : "music/t5", found, total,
            has ? "completas" : "incompletas o ausentes: STAGE BGM oculto");
    return has;
}

int io_stage_bgm(void) {
    if (g_stage_bgm < 0) {
        const char *e = getenv("TKDR_STAGE_BGM");
        g_stage_bgm = !e ? 0 : (e[0] == 'o' || e[0] == 'O' || e[0] == '1') ? 1 : (e[0] == 'r' || e[0] == 'R' || e[0] == '2') && e[1] != 'e' && e[1] != 'E' ? 2 : 0;
    }
    return g_stage_bgm;
}

void io_set_stage_bgm_override(int mode) {
    g_stage_bgm_override = (mode == 0 || mode == 1) ? mode : -1;
}

void io_set_stage_bgm(int mode) {
    if (mode < 0 || mode > 2) mode = 0;
    static const char *const k_name[] = {"REDESIGNED", "ORIGINAL", "RANDOM"};
    if (io_stage_bgm() != mode) fprintf(stderr, "musica: STAGE BGM %s\n", k_name[mode]);
    g_stage_bgm = mode;
}

static void bgm_drop(OpenFile *f) {
    if (f->bgm) fclose(f->bgm);
    f->bgm = NULL;
}

// the read at disc offset abs: 1 if it comes from a T5 file (bgm set up), else 0
extern int t5stage_active(void);
static int bgm_take(OpenFile *f, uint64_t abs) {
    if (f->bgm && abs >= f->bgm_base && abs < f->bgm_base + f->bgm_len) return 1;
    bgm_drop(f);
    int mode;
    if (g_stage_bgm_override >= 0) {
        mode = g_stage_bgm_override;
    } else if ((getenv("TKDR_STAGE_BGM_ROW") && getenv("TKDR_STAGE_BGM_ROW")[0] == '1') || getenv("TKDR_STAGE_BGM")) {
        mode = io_stage_bgm();
    } else {
        // G22: automatic per-stage BGM — T5 stages play T5 music, TDR stages play TDR music
        mode = (t5stage_active() >= 0 && io_has_t5_bgm()) ? 1 : 0;
    }
    if (!mode) return 0;
    for (size_t k = 0; k < sizeof k_bgm_t5 / sizeof k_bgm_t5[0]; k++) {
        if (abs != k_bgm_t5[k]) continue;
        if (mode == 2) {
            if (g_rand_off != abs) {
                static int seeded;
                if (!seeded++) srand((unsigned)time(NULL));
                g_rand_off = abs;
                g_rand_t5 = (rand() >> 4) & 1;
                fprintf(stderr, "musica: RANDOM: %s\n", g_rand_t5 ? "T5" : "TDR");
            }
            if (!g_rand_t5) return 0;
        }
        const char *dir = getenv("TKDR_MUSIC_DIR");
        char path[512];
        snprintf(path, sizeof path, "%s/%08X.npsf", dir ? dir : "music/t5", k_bgm_t5[k]);
        FILE *m = fopen(path, "rb");
        if (!m) {
            static int warned;
            if (!warned++) fprintf(stderr, "musica: falta %s (nx/tools/t5music/convert.sh): la de TDR\n", path);
            return 0;
        }
        fseek(m, 0, SEEK_END);
        f->bgm_len = (uint64_t)ftell(m);
        f->bgm = m;
        f->bgm_base = abs;
        fprintf(stderr, "musica: pista de T5 %s (%llu KB)\n", path, (unsigned long long)(f->bgm_len >> 10));
        return 1;
    }
    return 0;
}

// claude-s2 E8b: walls of the classic T5 stages. A T5 stage is played on its TDR pair (extras.c), whose stage pack
// (TKPDATA1.BIN file 2699 + 4 * (stage - 16): 21 items, item 15 = MHO walls/collision) the game reads through the
// file table at 0x08AFC234 (40 B: u32 sector, u32 size, ..., +32 u32 key) and decrypts in place (f_08950F6C, the same
// LCG XOR as T5DR PS3). nx/tools/t5stages/mho_pack.py writes stages/t5/tdr_SS.pak = that pack with the T5 MHO,
// encrypted with the same key, and tdr_SS.sha. While extras.c selects TDR stage SS for a T5 stage, the read that
// starts at the pack is served from that file (same path as the B12 music) and the table entry gets the new size and
// the new SHA-1 (+8, 20 bytes: SHA-1 of the decrypted file, which the game checks: without it the load hangs on the
// VS screen) until the selection ends. TKDR_T5_MHO=0 turns it off.
#define TKP_FILE_TABLE 0x08AFC234u
static int g_mho_tdr = -1;          // TDR stage whose pack is served (-1: none)
static uint32_t g_mho_ent;          // its file table entry
static uint8_t g_mho_ent_orig[28];  // entry bytes 0..27 (sector, size, SHA-1) to restore
static uint64_t g_mho_abs;          // disc offset of the pack
static char g_mho_path[512];

static uint32_t tkp1_lba(void) {
    static int64_t lba = -1;
    if (lba < 0) {
        IsoEntry e;
        lba = (iso_lookup("/PSP_GAME/USRDIR/TKPDATA1.BIN", &e) == 0 && !e.is_dir) ? e.lba : 0;
    }
    return (uint32_t)lba;
}

int io_tkp1_read_file_slice(uint32_t file_idx, uint32_t offset, void *dst, uint32_t size, uint32_t *out_total_size) {
    uint32_t lba = tkp1_lba();
    if (!lba || file_idx >= 5000u) return -1;
    uint32_t ent = TKP_FILE_TABLE + 40u * file_idx;
    uint32_t sec = mem_r32(ent + 0u);
    uint32_t fsz = mem_r32(ent + 4u);
    uint32_t key = mem_r32(ent + 32u);
    if (out_total_size) *out_total_size = fsz;
    if (fsz == 0xFFFFFFFFu || offset > fsz || size > fsz - offset) return -1;
    if (size == 0u) return 0;
    uint64_t abs_off = ((uint64_t)lba + (uint64_t)sec) * 2048ULL + (uint64_t)offset;
    extern void texrep_note_io_busy(uint32_t ms);
    if (size >= 16384u) texrep_note_io_busy(1000u);
#ifndef __EMSCRIPTEN__
    if (size >= 1024u && perf_opt_get(OPT_IO_UNBLOCK)) {
        IoReq r = {.kind = 0, .off = abs_off, .dst = dst, .n = size};
        if (io_offload_run(&r)) {
            if (r.err) return -1;
        } else if (iso_read(abs_off, dst, size) != 0) {
            return -1;
        }
    } else
#endif
    if (iso_read(abs_off, dst, size) != 0) return -1;
    uint8_t ks[0x800];
    uint32_t k = key;
    for (uint32_t i = 0; i < 0x800u; i += 4u) {
        ks[i + 0u] = (uint8_t)(k & 0xFFu);
        ks[i + 1u] = (uint8_t)((k >> 8) & 0xFFu);
        ks[i + 2u] = (uint8_t)((k >> 16) & 0xFFu);
        ks[i + 3u] = (uint8_t)((k >> 24) & 0xFFu);
        k = 5u * k + 3u;
    }
    uint8_t *p = (uint8_t *)dst;
    uint32_t pos = offset & 0x7FFu;
    for (uint32_t i = 0; i < size; i++) {
        p[i] ^= ks[pos];
        pos = (pos + 1u) & 0x7FFu;
    }
    return 0;
}

void io_t5_mho_select(int tdr) {
    static int off = -1;
    static int asked = -1;  // claude-s2 E10c: last request; without it a stage with no pack retried the SD each frame
    if (off < 0) {
        const char *e = getenv("TKDR_T5_MHO");
        off = (e && e[0] == '0');
    }
    if (off || tdr == asked) return;
    asked = tdr;
    if (g_mho_tdr >= 0) {
        memcpy(host(g_mho_ent), g_mho_ent_orig, sizeof g_mho_ent_orig);
        fprintf(stderr, "muros: tabla del escenario TDR %d restaurada\n", g_mho_tdr);
    }
    g_mho_tdr = -1;
    if (tdr < 16 || tdr > 35 || !tkp1_lba()) return;
    const char *dirs[3] = {getenv("TKDR_T5_STAGES_DIR"), "stages/t5", "local/stages/t5"};
    FILE *m = NULL, *h = NULL;
    for (int i = 0; i < 3 && !m; i++) {
        if (!dirs[i]) continue;
        snprintf(g_mho_path, sizeof g_mho_path, "%s/tdr_%02d.sha", dirs[i], tdr);
        h = fopen(g_mho_path, "rb");
        snprintf(g_mho_path, sizeof g_mho_path, "%s/tdr_%02d.pak", dirs[i], tdr);
        m = fopen(g_mho_path, "rb");
        if (!m || !h) {
            if (m) fclose(m);
            if (h) fclose(h);
            m = h = NULL;
        }
    }
    if (!m) {
        fprintf(stderr, "muros: sin tdr_%02d.pak/.sha: los muros del escenario TDR\n", tdr);
        return;
    }
    uint8_t sha[20];
    size_t got = fread(sha, 1, sizeof sha, h);
    fclose(h);
    fseek(m, 0, SEEK_END);
    uint32_t len = (uint32_t)ftell(m);
    fclose(m);
    if (got != sizeof sha || !len) {
        fprintf(stderr, "muros: tdr_%02d.sha o .pak no valido: los muros del escenario TDR\n", tdr);
        return;
    }
    g_mho_ent = TKP_FILE_TABLE + 40u * (uint32_t)(2699 + 4 * (tdr - 16));
    memcpy(g_mho_ent_orig, host(g_mho_ent), sizeof g_mho_ent_orig);
    uint32_t sec = mem_r32(g_mho_ent), osz = mem_r32(g_mho_ent + 4);
    g_mho_abs = ((uint64_t)tkp1_lba() + sec) * SECTOR;
    mem_w32(g_mho_ent + 4, len);
    memcpy(host(g_mho_ent + 8), sha, sizeof sha);
    g_mho_tdr = tdr;
    fprintf(stderr, "muros: escenario TDR %d con el MHO de T5 (%s; tabla %u -> %u B y su SHA-1)\n", tdr, g_mho_path,
            osz, len);
}

// the read at disc offset abs starts the selected pack: serve it from the SD (via the bgm fields)
static void mho_take(OpenFile *f, uint64_t abs) {
    if (g_mho_tdr < 0 || abs != g_mho_abs || (f->bgm && f->bgm_base == abs)) return;
    FILE *m = fopen(g_mho_path, "rb");
    if (!m) return;
    bgm_drop(f);
    fseek(m, 0, SEEK_END);
    f->bgm_len = (uint64_t)ftell(m);
    f->bgm = m;
    f->bgm_base = abs;
    fprintf(stderr, "muros: pack del escenario TDR %d servido desde %s\n", g_mho_tdr, g_mho_path);
}

// claude-s2 E21b research (TKDR_PACKLOG=1): log the guest buffer of every TDR stage pack read (16..39), so the read
// watch (TKDR_MEMWATCH_R + TKDR_WATCHR) can be pointed at one of its items (offsets from the decrypted pack).
uint32_t g_packlog_buf, g_packlog_seq;  // read by p2_debug_frame (TKDR_WATCH_ITEM)
static void packlog(uint64_t abs, uint32_t buf, uint32_t n) {
    static int on = -1;
    if (on < 0) on = getenv("TKDR_PACKLOG") != NULL;
    if (!on || !tkp1_lba()) return;
    for (int s = 16; s <= 39; s++) {
        uint32_t ent = TKP_FILE_TABLE + 40u * (uint32_t)(2699 + 4 * (s - 16));
        if (((uint64_t)tkp1_lba() + mem_r32(ent)) * SECTOR == abs && (g_packlog_buf = buf, ++g_packlog_seq))
            fprintf(stderr, "packlog: pack del escenario TDR %d -> buf %08X, %u B (tabla %u B)\n", s, buf, n,
                    mem_r32(ent + 4));
    }
}

extern void texrep_note_io_busy(uint32_t ms);

static int32_t do_read(OpenFile *f, uint32_t buf, uint32_t n) {
    if (f->is_iso) {
        if (f->pos >= f->size) return 0;
        if (n > f->size - f->pos) n = (uint32_t)(f->size - f->pos);
        // G17/G18: defer background HD texture preload during guest asset/pack reads (>= 16 KB)
        // so sdmc: is not contended during Now Loading, STAGE SELECT, or Get Ready.
        if (n >= 16384u) texrep_note_io_busy(1000u);
        uint64_t abs = (uint64_t)f->lba * SECTOR + f->pos;
        packlog(abs, buf, n);
        mho_take(f, abs);
        if (bgm_take(f, abs)) {
            uint64_t rel = abs - f->bgm_base, have = f->bgm_len - rel;
            size_t want = (size_t)(have < n ? have : n);
            size_t got = 0;
            if (want >= 16384u) texrep_note_io_busy(1000u);
#ifndef __EMSCRIPTEN__
            if (want >= 1024u && perf_opt_get(OPT_IO_UNBLOCK)) {
                IoReq r = {.kind = 1, .fp = f->bgm, .off = rel, .dst = host(buf), .n = want};
                if (io_offload_run(&r)) {
                    got = r.got;
                } else if (!fseek(f->bgm, (long)rel, SEEK_SET)) {
                    got = fread(host(buf), 1, want, f->bgm);
                }
            } else
#endif
            if (!fseek(f->bgm, (long)rel, SEEK_SET)) {
#ifdef __SWITCH__
                got = switch_fread(host(buf), want, f->bgm);
#else
                got = fread(host(buf), 1, want, f->bgm);
#endif
            }
            if (got < n) memset((uint8_t *)host(buf) + got, 0, n - got);
            f->pos += n;
            return (int32_t)n;
        }
#ifndef __EMSCRIPTEN__
        if (n >= 1024u && perf_opt_get(OPT_IO_UNBLOCK)) {
            IoReq r = {.kind = 0, .off = abs, .dst = host(buf), .n = n};
            if (io_offload_run(&r)) {
                if (r.err) return -1;
            } else if (iso_read(abs, host(buf), n)) {
                return -1;
            }
        } else
#endif
        if (iso_read(abs, host(buf), n)) return -1;
        if (n >= 0x54 && !memcmp(host(buf), "NPSF", 4)) {  // B12: which music track the game starts
            if (abs != g_rand_off) g_rand_off = 0;          // B13: another track: the next stage picks again
            char nm[33];
            memcpy(nm, (char *)host(buf) + 0x34, 32);
            nm[32] = 0;
            fprintf(stderr, "musica: pista %s (disco %llx)\n", nm,
                    (unsigned long long)((uint64_t)f->lba * SECTOR + f->pos));
        }
        f->pos += n;
        return (int32_t)n;
    }
#ifndef __EMSCRIPTEN__
    if (n >= 1024u && perf_opt_get(OPT_IO_UNBLOCK)) {
        IoReq r = {.kind = 2, .fp = f->f, .dst = host(buf), .n = n};
        if (io_offload_run(&r)) return (int32_t)r.got;
    }
#endif
#ifdef __SWITCH__
    return (int32_t)switch_fread(host(buf), n, f->f);
#else
    return (int32_t)fread(host(buf), 1, n, f->f);
#endif
}

static int64_t do_seek(OpenFile *f, int64_t off, int whence) {
    if (f->is_iso) {
        int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)f->pos : (int64_t)f->size;
        if (base + off < 0) return (int64_t)(int32_t)0x80010016u;  // EINVAL
        f->pos = (uint64_t)(base + off);
        return (int64_t)f->pos;
    }
    fseeko(f->f, (off_t)off, whence);
    return (int64_t)ftello(f->f);
}

static void do_close(uint32_t fd) {
    OpenFile *f = fd_get(fd);
    if (!f) return;
    if (f->f) fclose(f->f);
    bgm_drop(f);
    if (f->d) closedir(f->d);
    free(f->dir_buf);
    f->used = 0;
}

// ---------------------------------------------------------------- sync API

void sceIoOpen(Ctx *c) { RET(do_open(ARG(0), ARG(1))); }

void sceIoClose(Ctx *c) {
    if (!fd_get(ARG(0))) { RET(SCE_ERROR_ERRNO_EBADF); return; }
    do_close(ARG(0));
    RET(0);
}

// D1: sceIoRead / sceIoReadAsync results
static int32_t count_read(int32_t r) {
    g_hle_diag.rd_calls++;
    if (r < 0) {
        g_hle_diag.rd_errs++;
        g_hle_diag.rd_last_err = (uint32_t)r;
    } else {
        g_hle_diag.rd_bytes += (uint32_t)r;
    }
    return r;
}

void sceIoRead(Ctx *c) {
    OpenFile *f = fd_get(ARG(0));
    if (!f) { RET(count_read((int32_t)SCE_ERROR_ERRNO_EBADF)); return; }
    RET(count_read(do_read(f, ARG(1), ARG(2))));
}

void sceIoWrite(Ctx *c) {
    uint32_t fd = ARG(0);
    if (fd == 1 || fd == 2 || fd == 0x11 || fd == 0x12) {  // stdout / stderr
        fwrite(host(ARG(1)), 1, ARG(2), stderr);
        RET(ARG(2));
        return;
    }
    OpenFile *f = fd_get(fd);
    if (!f || !f->f) { RET(SCE_ERROR_ERRNO_EBADF); return; }
    RET(fwrite(host(ARG(1)), 1, ARG(2), f->f));
}

// sceIoLseek(fd, s64 offset [a2:a3], whence [t0])
void sceIoLseek(Ctx *c) {
    OpenFile *f = fd_get(ARG(0));
    if (!f) { RET64((uint64_t)(int64_t)(int32_t)SCE_ERROR_ERRNO_EBADF); return; }
    int64_t off = (int64_t)(ARG(2) | ((uint64_t)ARG(3) << 32));
    RET64((uint64_t)do_seek(f, off, (int)ARG(4)));
}

// ---------------------------------------------------------------- async API
// Operations complete immediately; the result is kept until waited for.

static void async_done(OpenFile *f, uint64_t result) {
    f->async_pending = 1;
    f->async_result = result;
}

void sceIoOpenAsync(Ctx *c) {
    int32_t fd = do_open(ARG(0), ARG(1));
    if (fd < 0) {  // the PSP still hands out an fd to report the error through
        int k = fd_alloc();
        g_files[k].is_iso = 1;
        async_done(&g_files[k], (uint64_t)(int64_t)fd);
        RET(k);
        return;
    }
    async_done(&g_files[fd], (uint64_t)fd);
    RET(fd);
}

void sceIoCloseAsync(Ctx *c) {
    OpenFile *f = fd_get(ARG(0));
    if (!f) { RET(SCE_ERROR_ERRNO_EBADF); return; }
    if (f->f) { fclose(f->f); f->f = NULL; }
    async_done(f, 0);
    f->is_dir = -1;  // closed once the result is collected
    RET(0);
}

void sceIoReadAsync(Ctx *c) {
    OpenFile *f = fd_get(ARG(0));
    if (!f) { RET(count_read((int32_t)SCE_ERROR_ERRNO_EBADF)); return; }
    async_done(f, (uint64_t)(int64_t)count_read(do_read(f, ARG(1), ARG(2))));
    RET(0);
}

void sceIoLseekAsync(Ctx *c) {
    OpenFile *f = fd_get(ARG(0));
    if (!f) { RET(SCE_ERROR_ERRNO_EBADF); return; }
    int64_t off = (int64_t)(ARG(2) | ((uint64_t)ARG(3) << 32));
    async_done(f, (uint64_t)do_seek(f, off, (int)ARG(4)));
    RET(0);
}

static void collect(Ctx *c, int poll) {
    (void)poll;
    OpenFile *f = fd_get(ARG(0));
    if (!f) { RET(SCE_ERROR_ERRNO_EBADF); return; }
    if (!f->async_pending) { RET(SCE_KERNEL_ERROR_NOASYNC); return; }
    mem_w32(ARG(1), (uint32_t)f->async_result);
    mem_w32(ARG(1) + 4, (uint32_t)(f->async_result >> 32));
    f->async_pending = 0;
    if (f->is_dir == -1) do_close(ARG(0));
    RET(0);
}
void sceIoWaitAsync(Ctx *c) { collect(c, 0); }
void sceIoWaitAsyncCB(Ctx *c) { collect(c, 0); }
void sceIoPollAsync(Ctx *c) { collect(c, 1); }

// ---------------------------------------------------------------- metadata

// st_private[0] holds the start sector of UMD files (games use it to build
// "sce_lbn" raw paths).
static void write_stat(uint32_t p, int is_dir, uint64_t size, uint32_t lba) {
    memset(host(p), 0, 0x58);
    mem_w32(p + 0x40, lba);
    mem_w32(p, is_dir ? 0x11FF : 0x21FF);
    mem_w32(p + 4, is_dir ? 0x10 : 0x20);
    mem_w32(p + 8, (uint32_t)size);
    mem_w32(p + 12, (uint32_t)(size >> 32));
    for (uint32_t t = 0x10; t < 0x40; t += 0x10) {  // ScePspDateTime: 2006-06-24
        mem_w16(p + t, 2006);
        mem_w16(p + t + 2, 6);
        mem_w16(p + t + 4, 24);
    }
}

void sceIoGetstat(Ctx *c) {
    char tmp[512];
    int dev;
    const char *p = parse_path((const char *)host(ARG(0)), &dev, tmp, sizeof tmp);
    if (dev == DEV_DISC) {
        IsoEntry e;
        if (iso_lookup(p, &e)) { RET(SCE_ERROR_ERRNO_ENOENT); return; }
        write_stat(ARG(1), e.is_dir, e.size, e.lba);
        RET(0);
        return;
    }
    char hp[512];
    host_path(hp, sizeof hp, p);
    struct stat st;
    if (dev != DEV_MS || stat(hp, &st)) { RET(SCE_ERROR_ERRNO_ENOENT); return; }
    write_stat(ARG(1), S_ISDIR(st.st_mode), (uint64_t)st.st_size, 0);
    RET(0);
}

void sceIoChstat(Ctx *c) { RET(0); }

static int ms_op(Ctx *c, uint32_t path_ptr, char *hp, size_t n) {
    char tmp[512];
    int dev;
    const char *p = parse_path((const char *)host(path_ptr), &dev, tmp, sizeof tmp);
    if (dev != DEV_MS) return -1;
    (void)c;
    host_path(hp, n, p);
    return 0;
}

void sceIoMkdir(Ctx *c) {
    char hp[512];
    if (ms_op(c, ARG(0), hp, sizeof hp)) { RET(SCE_ERROR_ERRNO_ENOENT); return; }
    RET(mkdir(hp, 0755) == 0 ? 0 : (errno == EEXIST ? SCE_ERROR_ERRNO_EEXIST : SCE_ERROR_ERRNO_ENOENT));
}
void sceIoRmdir(Ctx *c) {
    char hp[512];
    if (ms_op(c, ARG(0), hp, sizeof hp)) { RET(SCE_ERROR_ERRNO_ENOENT); return; }
    RET(rmdir(hp) == 0 ? 0 : SCE_ERROR_ERRNO_ENOENT);
}
void sceIoRemove(Ctx *c) {
    char hp[512];
    if (ms_op(c, ARG(0), hp, sizeof hp)) { RET(SCE_ERROR_ERRNO_ENOENT); return; }
    RET(unlink(hp) == 0 ? 0 : SCE_ERROR_ERRNO_ENOENT);
}
void sceIoRename(Ctx *c) {
    char a[512], b[512];
    if (ms_op(c, ARG(0), a, sizeof a) || ms_op(c, ARG(1), b, sizeof b)) {
        RET(SCE_ERROR_ERRNO_ENOENT);
        return;
    }
    RET(rename(a, b) == 0 ? 0 : SCE_ERROR_ERRNO_ENOENT);
}

void sceIoChdir(Ctx *c) {
    char tmp[512];
    int dev;
    const char *p = parse_path((const char *)host(ARG(0)), &dev, tmp, sizeof tmp);
    g_cwd_dev = dev;
    snprintf(g_cwd, sizeof g_cwd, "%s", p);
    RET(0);
}

// ---------------------------------------------------------------- directories

void sceIoDopen(Ctx *c) {
    char tmp[512];
    int dev;
    const char *p = parse_path((const char *)host(ARG(0)), &dev, tmp, sizeof tmp);
    int fd = fd_alloc();
    if (fd < 0) { RET(SCE_ERROR_ERRNO_ENOENT); return; }
    OpenFile *f = &g_files[fd];
    if (dev == DEV_DISC) {
        IsoEntry e;
        if (iso_lookup(p, &e) || !e.is_dir) { f->used = 0; RET(SCE_ERROR_ERRNO_ENOENT); return; }
        f->is_iso = f->is_dir = 1;
        f->dir_buf = malloc(e.size);
        f->dir_size = e.size;
        iso_read((uint64_t)e.lba * SECTOR, f->dir_buf, e.size);
    } else {
        char hp[512];
        host_path(hp, sizeof hp, p);
        f->d = opendir(hp);
        if (!f->d) { f->used = 0; RET(SCE_ERROR_ERRNO_ENOENT); return; }
        f->is_dir = 1;
        snprintf(f->host_path, sizeof f->host_path, "%s", hp);
    }
    RET(fd);
}

void sceIoDread(Ctx *c) {
    OpenFile *f = fd_get(ARG(0));
    if (!f || !f->is_dir) { RET(SCE_ERROR_ERRNO_EBADF); return; }
    uint32_t ent = ARG(1);
    memset(host(ent), 0, 0x58 + 256);
    if (f->is_iso) {
        while (f->dir_pos < f->dir_size) {
            uint8_t *r = f->dir_buf + f->dir_pos, rl = r[0];
            if (!rl) { f->dir_pos = (f->dir_pos / SECTOR + 1) * SECTOR; continue; }
            f->dir_pos += rl;
            uint8_t nl = r[32];
            if (nl == 1 && (r[33] == 0 || r[33] == 1)) continue;  // "." and ".."
            uint32_t size, lba;
            memcpy(&size, r + 10, 4);
            memcpy(&lba, r + 2, 4);
            write_stat(ent, (r[25] & 2) != 0, size, lba);
            char *name = (char *)host(ent + 0x58);
            int k = 0;
            for (; k < nl && r[33 + k] != ';'; k++) name[k] = (char)r[33 + k];
            name[k] = 0;
            RET(1);
            return;
        }
        RET(0);
        return;
    }
    struct dirent *de;
    while ((de = readdir(f->d)) && de->d_name[0] == '.' && (!de->d_name[1] || de->d_name[1] == '.'))
        ;
    if (!de) { RET(0); return; }
    char full[1024];
    snprintf(full, sizeof full, "%s/%s", f->host_path, de->d_name);
    struct stat st;
    stat(full, &st);
    write_stat(ent, S_ISDIR(st.st_mode), (uint64_t)st.st_size, 0);
    snprintf((char *)host(ent + 0x58), 256, "%s", de->d_name);
    RET(1);
}

void sceIoDclose(Ctx *c) {
    if (!fd_get(ARG(0))) { RET(SCE_ERROR_ERRNO_EBADF); return; }
    do_close(ARG(0));
    RET(0);
}

// sceIoDevctl(dev, cmd, indata, inlen, outdata, outlen)
void sceIoDevctl(Ctx *c) {
    uint32_t cmd = ARG(1), out = ARG(4), outlen = ARG(5);
    HLOG("  devctl %s cmd=%08X\n", (char *)host(ARG(0)), cmd);
    switch (cmd) {
    case 0x02425818:  // ms0: free space -> pointer to a 5-word struct
        if (ARG(2)) {
            uint32_t p = mem_r32(ARG(2));
            mem_w32(p, 0x10000);  // total clusters
            mem_w32(p + 4, 0x8000);  // free clusters
            mem_w32(p + 8, 0x8000);
            mem_w32(p + 12, 512);  // sector size
            mem_w32(p + 16, 64);  // sectors per cluster
        }
        break;
    case 0x02425823:  // ms0: inserted?
    case 0x02025806:
        if (out && outlen >= 4) mem_w32(out, 1);
        break;
    default:
        if (out && outlen >= 4) mem_w32(out, 0);
        break;
    }
    RET(0);
}
