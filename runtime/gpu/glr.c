// GPU renderer (see glr.h).
#include "glr.h"
#include "t5stage.h"
#include "t5char.h"
#include "../perf_opts.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SWITCH__)
#include <GLES3/gl32.h>
#elif defined(__EMSCRIPTEN__)
#include <GLES3/gl3.h>
#elif defined(__APPLE__)
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#else
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#endif

int g_glr_active;

// ---------------------------------------------------------------- command stream
// The GE thread writes into a private buffer and hands it over when a display
// list ends; the GL thread takes everything handed over at each frame.

enum {
    CMD_STATE = 1,
    CMD_DRAW,
    CMD_TEX,
    CMD_TEX_FREE,
    CMD_FB_INIT,
    CMD_TNL_STATE,
    CMD_TNL_BONES,
    CMD_TNL_DRAW,
    CMD_TNL_XFORM,  // F2.6b: GlrTnlXform (per-object state)
    CMD_T5_STAGE,   // S2.38: classic Tekken 5 stage draw (T5ST v1)
    CMD_T5_CHAR,    // G10: Tekken 5 purple Jinpachi draw (T5CH v1)
};
typedef struct {
    float vp[16];
    float zmap[2];
    int32_t has_body;
    int32_t has_head;
    float body_mats[T5CHAR_BODY_BONES * 12];
    float head_mats[T5CHAR_HEAD_BONES * 12];
} T5CharCmd;
typedef struct {
    int32_t stage_id;
    float vp[16];
    float zmap[2];
    float origin[3];
    float focus[2];  // claude-s2 E8e: LookAt target X/Z (absolute), centre of the wrapped floor tiles
    float camdir[3];  // claude-s2 E20a: camera vector of the OROT view-angle fades
} T5StageCmd;
typedef struct {
    uint32_t type, size;  // size of the payload that follows
} CmdHdr;
typedef struct {
    uint32_t prim, n;
} DrawHdr;
typedef struct {
    uint32_t serial, w, h, fmt;  // fmt: 0 RGBA8888, 1 BC7 (A4b: HD pack converted with nx/tools/texpack)
} TexHdr;
typedef struct {
    uint32_t fb, w, h;
} FbHdr;
typedef struct {
    uint32_t nw;
} BonesHdr;

typedef struct {
    uint8_t *d;
    size_t n, cap;
    // G18 (OPT_GLR_FAST_EXEC): pre-accumulated pass0 counts so glr_execute skips scanning g_exec
    size_t nv, tnl_vb, tnl_ib, tnl_db, max_batches, nbones_max;
} Buf;

static void buf_zero_meta(Buf *b) {
    b->n = b->nv = b->tnl_vb = b->tnl_ib = b->tnl_db = b->max_batches = b->nbones_max = 0;
}

static void buf_maybe_shrink(Buf *b) {
    // G18 (OPT_GLR_HEAP_CAP): release oversized command buffers (> 8 MB) once drained
    if (b->n == 0 && b->cap > (8u << 20) && perf_opt_get(OPT_GLR_HEAP_CAP)) {
        free(b->d);
        b->d = NULL;
        b->cap = 0;
    }
}

static Buf g_rec;      // GE thread only
static Buf g_pending;  // handed over, not yet taken (under g_lock)
static Buf g_exec;     // GL thread only
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_taken = PTHREAD_COND_INITIALIZER;
static int g_lists_pending;
static long g_open_draw = -1;  // offset in g_rec of the draw being extended
static GlrTnlState g_last_ts;
static GlrTnlXform g_last_xf;
static float g_last_bones[8 * 12];  // as the GE has them (12 floats per bone)
static int g_have_last_ts, g_have_last_xf, g_last_nbones;

static void *buf_add(Buf *b, size_t n) {
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : (1 << 20);
        while (cap < b->n + n) cap *= 2;
        b->d = realloc(b->d, cap);
        b->cap = cap;
    }
    void *p = b->d + b->n;
    b->n += n;
    return p;
}

static void *cmd(uint32_t type, size_t size) {
    CmdHdr *h = buf_add(&g_rec, sizeof *h + size);
    h->type = type;
    h->size = (uint32_t)size;
    return h + 1;
}

void glr_state(const GlrState *s) {
    g_open_draw = -1;
    memcpy(cmd(CMD_STATE, sizeof *s), s, sizeof *s);
}

GlrVtx *glr_vertices(int prim, int n) {
    g_rec.nv += (size_t)n;
    if (g_open_draw >= 0) {
        DrawHdr *d = (DrawHdr *)(g_rec.d + g_open_draw + sizeof(CmdHdr));
        if ((int)d->prim == prim) {
            void *p = buf_add(&g_rec, sizeof(GlrVtx) * (size_t)n);
            d = (DrawHdr *)(g_rec.d + g_open_draw + sizeof(CmdHdr));  // buf_add may move it
            d->n += (uint32_t)n;
            ((CmdHdr *)(g_rec.d + g_open_draw))->size += (uint32_t)(sizeof(GlrVtx) * (size_t)n);
            return p;
        }
    }
    g_open_draw = (long)g_rec.n;
    DrawHdr *d = cmd(CMD_DRAW, sizeof *d + sizeof(GlrVtx) * (size_t)n);
    d->prim = (uint32_t)prim;
    d->n = (uint32_t)n;
    return (GlrVtx *)(d + 1);
}

// Textures the GL side holds, by serial, least recently used evicted first.
#define TEX_SLOTS 2048
#define TEX_KEEP 1024
static struct {
    uint32_t serial, used;
} g_tex_slots[TEX_SLOTS];
static int g_tex_count;
static uint32_t g_tex_tick;

static int tex_find(uint32_t serial) {
    for (uint32_t k = serial * 2654435761u % TEX_SLOTS, i = 0; i < TEX_SLOTS; i++, k = (k + 1) % TEX_SLOTS) {
        if (g_tex_slots[k].serial == serial) return (int)k;
        if (!g_tex_slots[k].serial) return -1 - (int)k;
    }
    return -TEX_SLOTS - 1;
}

static void tex_forget(uint32_t serial) {  // remove from the open-addressing table
    int k = tex_find(serial);
    if (k < 0) return;
    g_tex_slots[k].serial = 0;
    g_tex_count--;
    // re-insert the cluster that follows
    for (int j = (k + 1) % TEX_SLOTS; g_tex_slots[j].serial; j = (j + 1) % TEX_SLOTS) {
        uint32_t s = g_tex_slots[j].serial, u = g_tex_slots[j].used;
        g_tex_slots[j].serial = 0;
        int f = -1 - tex_find(s);
        g_tex_slots[f].serial = s;
        g_tex_slots[f].used = u;
    }
}

int glr_has_texture(uint32_t serial) {
    int k = tex_find(serial);
    if (k < 0) return 0;
    g_tex_slots[k].used = ++g_tex_tick;
    return 1;
}

static TexHdr *tex_cmd(uint32_t serial, int w, int h, uint32_t fmt, size_t bytes) {
    if (g_tex_count >= TEX_KEEP) {  // evict the least recently used
        int best = -1;
        for (int k = 0; k < TEX_SLOTS; k++)
            if (g_tex_slots[k].serial && (best < 0 || g_tex_slots[k].used < g_tex_slots[best].used)) best = k;
        uint32_t old = g_tex_slots[best].serial;
        tex_forget(old);
        *(uint32_t *)cmd(CMD_TEX_FREE, 4) = old;
    }
    int f = -1 - tex_find(serial);
    g_tex_slots[f].serial = serial;
    g_tex_slots[f].used = ++g_tex_tick;
    g_tex_count++;
    g_open_draw = -1;
    TexHdr *t = cmd(CMD_TEX, sizeof *t + bytes);
    t->serial = serial;
    t->w = (uint32_t)w;
    t->h = (uint32_t)h;
    t->fmt = fmt;
    return t;
}

void glr_texture(uint32_t serial, int w, int h, const uint32_t *pixels) {
    memcpy(tex_cmd(serial, w, h, 0, (size_t)w * (size_t)h * 4) + 1, pixels, (size_t)w * (size_t)h * 4);
}

// A4b: BC7 blocks as they come from the .dds (only if glr_bc7() says the GPU takes them)
static volatile int g_glr_bc7;
int glr_bc7(void) { return g_glr_bc7; }
void glr_texture_bc7(uint32_t serial, int w, int h, const void *blocks) {
    size_t bytes = (size_t)((w + 3) / 4) * (size_t)((h + 3) / 4) * 16;
    memcpy(tex_cmd(serial, w, h, 1, bytes) + 1, blocks, bytes);
}

void glr_fb_init(uint32_t fb, int w, int h, const uint32_t *pixels) {
    g_open_draw = -1;
    FbHdr *f = cmd(CMD_FB_INIT, sizeof *f + (size_t)w * (size_t)h * 4);
    f->fb = fb;
    f->w = (uint32_t)w;
    f->h = (uint32_t)h;
    memcpy(f + 1, pixels, (size_t)w * (size_t)h * 4);
}

static inline void tnl_draw_sizes(const GlrTnlDraw *d, size_t *vb, size_t *vba, size_t *ib, size_t *iba) {
    size_t v = (size_t)d->nverts * (size_t)d->vstride;
    size_t isz = d->idx_fmt == 1 ? 1u : (d->idx_fmt == 2 ? 2u : 0u);
    size_t i = (size_t)d->nidx * isz;
    *vb = v;
    *vba = (v + 3u) & ~(size_t)3u;
    *ib = i;
    *iba = (i + 3u) & ~(size_t)3u;
}

extern GlrStats g_glr_stats;

// F2.5a: which parts of the TnL state differ from the previous one (1 << GLR_TSD_*)
static unsigned xf_diff(const GlrTnlXform *a, const GlrTnlXform *b) {
    unsigned m = 0;
    if (memcmp(a->mat, b->mat, sizeof a->mat) || memcmp(a->world_r, b->world_r, sizeof a->world_r))
        m |= 1u << GLR_TSD_XF;
    if (memcmp(a->uv, b->uv, sizeof a->uv)) m |= 1u << GLR_TSD_UV;
    if (memcmp(a->mat_col, b->mat_col, sizeof a->mat_col)) m |= 1u << GLR_TSD_MAT;
    return m;
}

static unsigned ts_diff(const GlrTnlState *a, const GlrTnlState *b) {
#define NE(f) (memcmp(&a->f, &b->f, sizeof a->f) != 0)
    unsigned m = 0;
    if (NE(zmap)) m |= 1u << GLR_TSD_ZMAP;
    if (NE(ga) || NE(base_out) || NE(base_alpha) || NE(spec_exp) || NE(mu)) m |= 1u << GLR_TSD_MAT;
    if (NE(nlights) || NE(need_wp) || NE(rev_norm)) m |= 1u << GLR_TSD_LGEO;
    for (int i = 0; i < 4; i++) {
        const GlrTnlLight *x = &a->lights[i], *y = &b->lights[i];
        if (memcmp(x->la_ma, y->la_ma, sizeof x->la_ma) || memcmp(x->ld_md, y->ld_md, sizeof x->ld_md) ||
            memcmp(x->ls_ms, y->ls_ms, sizeof x->ls_ms))
            m |= 1u << GLR_TSD_MAT;
        if (memcmp(x->la, y->la, sizeof x->la) || memcmp(x->ld, y->ld, sizeof x->ld) || memcmp(x->ls, y->ls, sizeof x->ls))
            m |= 1u << GLR_TSD_LCOL;
        if (memcmp(x->L, y->L, sizeof x->L) || memcmp(x->H, y->H, sizeof x->H) || memcmp(x->D, y->D, sizeof x->D) ||
            x->ka != y->ka || x->kb != y->kb || x->kc != y->kc || x->cutoff != y->cutoff || x->ex != y->ex ||
            x->kind != y->kind || x->comp != y->comp)
            m |= 1u << GLR_TSD_LGEO;
    }
    if (NE(pos_scale) || NE(nrm_scale) || NE(wt_scale) || NE(col_fmt) || NE(tc_on) || NE(nw) || NE(lit) || NE(flat))
        m |= 1u << GLR_TSD_FMT;
#undef NE
    return m;
}

void glr_t5stage_draw(int stage_id, const float vp[16], const float zmap[2],
                      const float origin[3], const float focus[2], const float camdir[3]) {
    g_open_draw = -1;
    T5StageCmd *c = (T5StageCmd *)cmd(CMD_T5_STAGE, sizeof *c);
    c->stage_id = stage_id;
    memcpy(c->vp, vp, sizeof c->vp);
    memcpy(c->zmap, zmap, sizeof c->zmap);
    memcpy(c->origin, origin, sizeof c->origin);
    memcpy(c->focus, focus, sizeof c->focus);
    memcpy(c->camdir, camdir, sizeof c->camdir);
}

void glr_t5char_draw(const float vp[16], const float zmap[2],
                     const float *body_mats, int has_body,
                     const float *head_mats, int has_head) {
    g_open_draw = -1;
    T5CharCmd *c = (T5CharCmd *)cmd(CMD_T5_CHAR, sizeof *c);
    memcpy(c->vp, vp, sizeof c->vp);
    memcpy(c->zmap, zmap, sizeof c->zmap);
    c->has_body = has_body;
    c->has_head = has_head;
    if (has_body && body_mats) memcpy(c->body_mats, body_mats, sizeof c->body_mats);
    if (has_head && head_mats) memcpy(c->head_mats, head_mats, sizeof c->head_mats);
}

void glr_tnl_draw(const GlrTnlState *ts, const GlrTnlXform *xf, const float *bones12, const GlrTnlDraw *d,
                  const void *vdata, const void *idata, uint32_t idx_bias) {
    g_open_draw = -1;
    int new_ts = !g_have_last_ts || memcmp(&g_last_ts, ts, sizeof *ts) != 0;
    int new_xf = !g_have_last_xf || memcmp(&g_last_xf, xf, sizeof *xf) != 0;
    if (new_ts || new_xf) {  // F2.5a stats: detailed diff breakdown (opt-in via TKDR_GLR_DIFF_STATS=1 in S2.34)
        static int diff_stats = -1;
        if (diff_stats < 0) diff_stats = getenv("TKDR_GLR_DIFF_STATS") != NULL;
        g_glr_stats.ts_sent++;
        if (diff_stats) {
            unsigned m = (new_ts ? ts_diff(&g_last_ts, ts) : 0u) | (new_xf ? xf_diff(&g_last_xf, xf) : 0u);
            if (!m) m = 1u << GLR_TSD_LIST;
            int only = !(m & (m - 1u));
            for (int i = 0; i < GLR_TSD_N; i++)
                if (m & (1u << i)) {
                    g_glr_stats.ts_any[i]++;
                    if (only) g_glr_stats.ts_only[i]++;
                }
        }
    }
    if (new_ts) {
        g_last_ts = *ts;
        g_have_last_ts = 1;
        memcpy(cmd(CMD_TNL_STATE, sizeof *ts), ts, sizeof *ts);
    }
    if (new_xf) {
        g_last_xf = *xf;
        g_have_last_xf = 1;
        memcpy(cmd(CMD_TNL_XFORM, sizeof *xf), xf, sizeof *xf);
    }
    if (d->nw > 0 && bones12) {
        size_t raw = (size_t)d->nw * 12 * sizeof(float);
        if (g_last_nbones != d->nw || memcmp(g_last_bones, bones12, raw) != 0) {
            memcpy(g_last_bones, bones12, raw);
            g_last_nbones = d->nw;
            // the shader's layout: per bone 3 rows of (x, y, z, translation); the GE's is column-major 4x3
            BonesHdr *bh = cmd(CMD_TNL_BONES, sizeof *bh + raw);
            bh->nw = d->nw;
            float *o = (float *)(bh + 1);
            for (int i = 0; i < d->nw; i++, o += 12) {
                const float *b = bones12 + i * 12;
                for (int r = 0; r < 3; r++) {
                    o[r * 4 + 0] = b[r];
                    o[r * 4 + 1] = b[3 + r];
                    o[r * 4 + 2] = b[6 + r];
                    o[r * 4 + 3] = b[9 + r];
                }
            }
        }
    }
    size_t vbytes, vbytes_al, ibytes, ibytes_al;
    tnl_draw_sizes(d, &vbytes, &vbytes_al, &ibytes, &ibytes_al);
    {
        uint32_t cnt = d->idx_fmt ? d->nidx : d->nverts;
        uint32_t ntris = cnt < 3u ? 0u : (d->prim == GLR_TRIANGLES ? cnt / 3u : cnt - 2u);
        if (ntris > 0u) {
            g_rec.tnl_vb += (size_t)d->nverts * (size_t)d->vstride + 3u;
            g_rec.tnl_ib += (size_t)ntris * 3u * sizeof(uint16_t) + 3u;
            g_rec.tnl_db += (size_t)d->nverts * 2u + 3u;
            g_rec.nbones_max += d->nw;
            g_rec.max_batches++;
        }
    }
    uint8_t *dst = cmd(CMD_TNL_DRAW, sizeof *d + vbytes_al + ibytes_al);
    memcpy(dst, d, sizeof *d);
    uint8_t *vd = dst + sizeof *d;
    memcpy(vd, vdata, vbytes);
    if (ibytes > 0 && idata) {
        uint8_t *id = vd + vbytes_al;
        if (idx_bias == 0) {
            memcpy(id, idata, ibytes);
        } else if (d->idx_fmt == 1) {
            const uint8_t *src = idata;
            for (uint32_t i = 0; i < d->nidx; i++) id[i] = (uint8_t)(src[i] - idx_bias);
        } else {
            const uint16_t *src = idata;
            uint16_t *out = (uint16_t *)id;
            for (uint32_t i = 0; i < d->nidx; i++) out[i] = (uint16_t)(src[i] - idx_bias);
        }
    }
}

void glr_list_end(void) {
    g_open_draw = -1;
    g_have_last_ts = 0;
    g_have_last_xf = 0;
    g_last_nbones = 0;
    // claude-s2 E22b: TKDR_GL_AHEAD (default 1; before, 3). glr_execute draws every pending list, so with 3 the
    // GL thread drew ~3.5 guest frames per swap once one frame cost more than 16.7 ms and stuck at 15 swaps/s
    // (console E22a, Waterfall: exec=15.4/s, pres=54.5/s, pass2=890 ms/s). With 1 the guest waits instead.
    // G20: wait BEFORE appending g_rec to g_pending so g_lists_pending never exceeds `ahead`. Previously the
    // wait ran AFTER memcpy into g_pending, letting 2 full frames pile into a single glr_execute() call
    // whenever one GL frame exceeded 16.7 ms -> positive feedback loop (49-52 fps for 5-8 s on Acid Rain).
    static int ahead = -1;
    if (ahead < 0) {
        const char *e = getenv("TKDR_GL_AHEAD");
        ahead = e && e[0] >= '1' && e[0] <= '9' ? e[0] - '0' : 1;
        fprintf(stderr, "glr: TKDR_GL_AHEAD=%d (listas por delante del hilo GL)\n", ahead);
    }
    pthread_mutex_lock(&g_lock);
    if (g_lists_pending >= ahead && g_glr_active) g_glr_stats.ahead_waits++;
    while (g_lists_pending >= ahead && g_glr_active) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&g_taken, &g_lock, &ts);
    }
    if (!g_pending.n) {
        Buf t = g_pending;
        g_pending = g_rec;
        g_rec = t;
    } else {
        memcpy(buf_add(&g_pending, g_rec.n), g_rec.d, g_rec.n);
        g_pending.nv += g_rec.nv;
        g_pending.tnl_vb += g_rec.tnl_vb;
        g_pending.tnl_ib += g_rec.tnl_ib;
        g_pending.tnl_db += g_rec.tnl_db;
        g_pending.max_batches += g_rec.max_batches;
        g_pending.nbones_max += g_rec.nbones_max;
    }
    buf_zero_meta(&g_rec);
    buf_maybe_shrink(&g_rec);
    g_lists_pending++;
    pthread_mutex_unlock(&g_lock);
}

// ---------------------------------------------------------------- GL side

static int g_gles, g_scale = 1;
// F2.7 (TKDR_EARLYZ=1): no gl_FragDepth, so the GPU keeps early Z
// S2.32 (TKDR_FS_SPLIT=1): separate fragment shaders without discard for opaque draws (Tegra X1 early-Z)
// S2.34 (TKDR_GL_BASEVTX=1): glDrawElementsBaseVertex to avoid rebinding vertex attribs on every batch
static int g_earlyz, g_fs_split, g_base_vtx;
#ifndef GL_DEPTH_CLAMP
#define GL_DEPTH_CLAMP 0x864F
#endif
#ifndef GL_CLIP_DISTANCE0
#define GL_CLIP_DISTANCE0 0x3000
#endif

static int gl_has_ext(const char *name) {
    GLint n = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; i++) {
        const char *e = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (e && !strcmp(e, name)) return 1;
    }
    return 0;
}
static GLuint g_progs[6], g_vao, g_vbo, g_tnl_vao, g_tnl_vbo, g_tnl_ebo, g_samplers[8];
static GLuint g_blank;  // 1x1 texture bound when nothing is sampled (WebGL rejects a
                        // draw while the target FBO's own texture is bound, even unused)
static GLuint g_present_prog, g_present_vao, g_present_vbo, g_present_tex;
static int g_present_tw, g_present_th;
typedef struct {
    GLint tex_on, func, rgba, dbl, env, atest, afunc, aref, amask, srcfix, fixa, tex, texrect;
} FsLocs;
static FsLocs g_fs_u[6];
typedef struct {
    GLint zmap, scales, ga, base;
    GLint col_fmt, tc_on, nw, lit, need_wp, rev_norm, mu, nlights;
    GLint l_L, l_H, l_D, l_att, l_spot, l_la, l_ld, l_ls, l_la_ma, l_ld_md, l_ls_ms, l_kind, l_comp;
} TnlLocs;
static TnlLocs g_tnl_u[4];
typedef struct {
    int valid, lit_valid, lights_valid, lights_n;
    GlrTnlState ts;
    GlrTnlLight lights[4];
} TnlCache;
static TnlCache g_tnl_cache[4];
// F2.6b: per-object records and bones go to one uniform buffer per execute, read through
// windows of g_dr records / g_br bones; each TnL vertex carries its record index (g_tnl_dbo).
// G18 (OPT_GLR_FAST_EXEC): g_tnl_bone_ubo holds bones separately to avoid a per-frame memmove.
static GLuint g_tnl_ubo, g_tnl_bone_ubo, g_tnl_dbo;
static int g_dr = 256, g_br = 1024, g_merge = 1;
static GLint g_ubo_align = 256;
static GLint g_present_u_tex, g_present_u_min, g_present_u_max;

#define FB_LOGICAL 512  // FBOs cover 512 x 512 PSP pixels
typedef struct {
    uint32_t fb;
    GLuint fbo, color, depth;
    uint64_t seq;  // F2.6a: g_draw_seq of the last draw into it (which image it holds)
} Fbo;
static uint64_t g_draw_seq, g_present_seq;
#define MAX_FBOS 16
static Fbo g_fbos[MAX_FBOS];
static int g_fbo_created;  // fbo_get changed GL bindings behind the state cache

#define GPU_TEX_SLOTS 4096
static struct {
    uint32_t serial;
    GLuint tex;
    uint16_t w, h;  // G28: RGBA8 originals only (0 = not reusable: BC7)
} g_gpu_tex[GPU_TEX_SLOTS];

static GLuint gpu_tex_get(uint32_t serial) {
    for (uint32_t k = serial * 2654435761u % GPU_TEX_SLOTS, i = 0; i < GPU_TEX_SLOTS; i++, k = (k + 1) % GPU_TEX_SLOTS) {
        if (g_gpu_tex[k].serial == serial) return g_gpu_tex[k].tex;
        if (!g_gpu_tex[k].serial) return 0;
    }
    return 0;
}

static void gpu_tex_put2(uint32_t serial, GLuint tex, uint16_t w, uint16_t h) {
    for (uint32_t k = serial * 2654435761u % GPU_TEX_SLOTS, i = 0; i < GPU_TEX_SLOTS; i++, k = (k + 1) % GPU_TEX_SLOTS)
        if (!g_gpu_tex[k].serial || g_gpu_tex[k].serial == serial) {
            g_gpu_tex[k].serial = serial;
            g_gpu_tex[k].tex = tex;
            g_gpu_tex[k].w = w;
            g_gpu_tex[k].h = h;
            return;
        }
}
static void gpu_tex_put(uint32_t serial, GLuint tex) { gpu_tex_put2(serial, tex, 0, 0); }

static int tpool_keep(GLuint tex, uint32_t w, uint32_t h);

static void gpu_tex_del(uint32_t serial) {
    uint32_t k = serial * 2654435761u % GPU_TEX_SLOTS;
    for (uint32_t i = 0; i < GPU_TEX_SLOTS; i++, k = (k + 1) % GPU_TEX_SLOTS) {
        if (!g_gpu_tex[k].serial) return;
        if (g_gpu_tex[k].serial == serial) break;
    }
    if (g_gpu_tex[k].serial != serial) return;
    if (!(g_gpu_tex[k].w && tpool_keep(g_gpu_tex[k].tex, g_gpu_tex[k].w, g_gpu_tex[k].h)))
        glDeleteTextures(1, &g_gpu_tex[k].tex);
    g_gpu_tex[k].serial = 0;
    for (uint32_t j = (k + 1) % GPU_TEX_SLOTS; g_gpu_tex[j].serial; j = (j + 1) % GPU_TEX_SLOTS) {
        uint32_t s = g_gpu_tex[j].serial;
        GLuint t = g_gpu_tex[j].tex;
        uint16_t w = g_gpu_tex[j].w, h = g_gpu_tex[j].h;
        g_gpu_tex[j].serial = 0;
        gpu_tex_put2(s, t, w, h);
    }
}

// G28 (TKDR_TEX_POOL, on by default; =0 as G27): reserve of GL texture objects for small RGBA8 originals.
// G27 measured the fight-start spike as 75 new original textures (804 KB) in one exec: ~0.66 ms each inside
// glTexImage2D whatever the size (a fixed cost per new texture). Here each size (w x h) remembers its largest burst
// in one exec; in execs with no texture uploads, up to ~1 ms is spent creating empty textures of those sizes
// (glTexImage2D with no data) until each size has that many spare, and textures freed by the LRU go back to the
// reserve. CMD_TEX of a size with a spare one fills it with glTexSubImage2D instead of creating it.
#define TPOOL_DIMS 128
#define TPOOL_PER 32
#define TPOOL_MAX_TEX_BYTES (256u * 1024u)
#define TPOOL_MAX_BYTES (6u << 20)
typedef struct {
    uint16_t w, h;
    uint8_t peak, burst, n;
    GLuint t[TPOOL_PER];
} TPool;
static TPool g_tpool[TPOOL_DIMS];
static int g_tpool_ndims;
static size_t g_tpool_bytes;
static uint64_t g_tpool_made, g_tpool_kept;  // totals: created ahead / kept from the LRU

static int tpool_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_TEX_POOL");
        on = !(e && e[0] == '0');
    }
    return on;
}

static TPool *tpool_find(uint32_t w, uint32_t h, int add) {
    if (!tpool_on() || !w || !h || (size_t)w * h * 4 > TPOOL_MAX_TEX_BYTES) return NULL;
    for (int i = 0; i < g_tpool_ndims; i++)
        if (g_tpool[i].w == w && g_tpool[i].h == h) return &g_tpool[i];
    if (!add || g_tpool_ndims >= TPOOL_DIMS) return NULL;
    TPool *pl = &g_tpool[g_tpool_ndims++];
    memset(pl, 0, sizeof *pl);
    pl->w = (uint16_t)w;
    pl->h = (uint16_t)h;
    return pl;
}

static int tpool_keep(GLuint tex, uint32_t w, uint32_t h) {
    TPool *pl = tpool_find(w, h, 0);
    size_t bytes = (size_t)w * h * 4;
    if (!pl || pl->n >= pl->peak || g_tpool_bytes + bytes > TPOOL_MAX_BYTES) return 0;
    pl->t[pl->n++] = tex;
    g_tpool_bytes += bytes;
    g_tpool_kept++;
    return 1;
}

static const char *k_vs =
    "in vec4 a_pos;\n"
    "in vec2 a_uv;\n"
    "in vec4 a_col;\n"
    "out vec2 v_uv;\n"
    "out vec4 v_col;\n"
    "#ifndef GLR_EARLYZ\n"
    "out vec2 v_zw;\n"
    "#endif\n"
    "void main() {\n"
    "  gl_Position = a_pos; v_uv = a_uv; v_col = a_col;\n"
    "#ifndef GLR_EARLYZ\n"
    "  v_zw = vec2(a_pos.z, a_pos.w);\n"
    "#endif\n"
    "}\n";

// 3D TnL vertex shader (transform, skinning, GE lighting) matching raster.c
static const char *k_tnl_vs =
    "in vec3 a_pos;\n"
    "in vec2 a_tc;\n"
    "in uint a_col_raw;\n"
    "in vec3 a_nrm;\n"
    "in vec4 a_w0;\n"
    "in vec4 a_w1;\n"
    "in uint a_rec;\n"  // F2.6b: which per-object record (GlrTnlXform) this vertex uses
    // GlrTnlXform records, 10 vec4 each: mat (4 columns), world (3 rows), uv, mat_col, bone_base
    "layout(std140) uniform TnlRecs { vec4 u_r[GLR_DR * 10]; };\n"
    // bone matrices, 3 rows each
    "layout(std140) uniform TnlBones { vec4 u_b[GLR_BR * 3]; };\n"
    "uniform vec2 u_zmap;\n"
    "uniform vec4 u_scales, u_ga, u_base;\n"  // scales: pos, nrm, wt, spec_exp
    "uniform int u_col_fmt, u_tc_on, u_nw, u_lit, u_need_wp, u_rev_norm, u_mu, u_nlights;\n"
    "uniform vec3 u_l_L[4], u_l_H[4], u_l_D[4], u_l_att[4];\n"
    "uniform vec2 u_l_spot[4];\n"
    "uniform vec3 u_l_la[4], u_l_ld[4], u_l_ls[4];\n"
    "uniform vec3 u_l_la_ma[4], u_l_ld_md[4], u_l_ls_ms[4];\n"
    "uniform int u_l_kind[4], u_l_comp[4];\n"
    "out vec2 v_uv;\n"
    "#ifndef GLR_EARLYZ\n"
    "out vec2 v_zw;\n"
    "#endif\n"
    "#ifdef TNL_FLAT\n"
    "flat out vec4 v_col;\n"
    "#else\n"
    "out vec4 v_col;\n"
    "#endif\n"
    "float safe_pow(float b, float e) {\n"
    "  return b > 0.0 ? pow(b, e) : (e == 0.0 ? 1.0 : 0.0);\n"
    "}\n"
    "void main() {\n"
    "  int r = int(a_rec) * 10;\n"
    "  mat4 M = mat4(u_r[r], u_r[r + 1], u_r[r + 2], u_r[r + 3]);\n"
    "  vec4 w0 = u_r[r + 4], w1 = u_r[r + 5], w2 = u_r[r + 6];\n"
    "  vec4 uvso = u_r[r + 7];\n"
    "  int bb = int(u_r[r + 9].x) * 3;\n"
    "  vec3 p = a_pos * u_scales.x;\n"
    "  vec3 n = a_nrm * u_scales.y;\n"
    "  vec4 c;\n"
    "  if (u_col_fmt == 0) {\n"
    "    c = u_r[r + 8];\n"
    "  } else {\n"
    "    uint v = a_col_raw;\n"
    "    if (u_col_fmt == 7) {\n"
    "      c = vec4(float(v & 255u), float((v >> 8) & 255u), float((v >> 16) & 255u), float(v >> 24)) / 255.0;\n"
    "    } else if (u_col_fmt == 4) {\n"
    "      c = vec4(float(((v & 31u) * 255u) / 31u), float((((v >> 5) & 63u) * 255u) / 63u), float((((v >> 11) & 31u) * 255u) / 31u), 255.0) / 255.0;\n"
    "    } else if (u_col_fmt == 5) {\n"
    "      c = vec4(float(((v & 31u) * 255u) / 31u), float((((v >> 5) & 31u) * 255u) / 31u), float((((v >> 10) & 31u) * 255u) / 31u), (v >> 15) != 0u ? 255.0 : 0.0) / 255.0;\n"
    "    } else {\n"
    "      c = vec4(float((v & 15u) * 17u), float(((v >> 4) & 15u) * 17u), float(((v >> 8) & 15u) * 17u), float(((v >> 12) & 15u) * 17u)) / 255.0;\n"
    "    }\n"
    "  }\n"
    "  if (u_nw > 0) {\n"
    "    float ws[8] = float[8](a_w0.x, a_w0.y, a_w0.z, a_w0.w, a_w1.x, a_w1.y, a_w1.z, a_w1.w);\n"
    "    vec3 sp = vec3(0.0), sn = vec3(0.0);\n"
    "    for (int i = 0; i < 8; i++) {\n"
    "      if (i >= u_nw) break;\n"
    "      float w = ws[i] * u_scales.z;\n"
    "      if (w == 0.0) continue;\n"
    "      vec4 b0 = u_b[bb + i * 3], b1 = u_b[bb + i * 3 + 1], b2 = u_b[bb + i * 3 + 2];\n"
    "      vec4 p1 = vec4(p, 1.0);\n"
    "      sp += vec3(dot(b0, p1), dot(b1, p1), dot(b2, p1)) * w;\n"
    "      if (u_lit != 0) sn += vec3(dot(b0.xyz, n), dot(b1.xyz, n), dot(b2.xyz, n)) * w;\n"
    "    }\n"
    "    p = sp;\n"
    "    n = sn;\n"
    "  }\n"
    "  vec3 wp = vec3(0.0);\n"
    "  if (u_nw > 0 || u_need_wp != 0) {\n"
    "    vec4 p1 = vec4(p, 1.0);\n"
    "    wp = vec3(dot(w0, p1), dot(w1, p1), dot(w2, p1));\n"
    "    gl_Position = M * vec4(wp, 1.0);\n"
    "  } else {\n"
    "    gl_Position = M * vec4(p, 1.0);\n"
    "  }\n"
    "  float z_psp = gl_Position.z;\n"
    "  float z_gl = z_psp * u_zmap.x + gl_Position.w * u_zmap.y;\n"
    "#ifdef GLR_EARLYZ\n"
    // F2.7: hardware depth = the PSP depth (depth clamp instead of far clipping), near plane by clip distance
    "  gl_Position.z = z_gl;\n"
    "  gl_ClipDistance[0] = z_psp + gl_Position.w;\n"
    "#else\n"
    "  v_zw = vec2(z_gl, gl_Position.w);\n"
    "  gl_Position.z = (z_psp + gl_Position.w) * (1.0 / 256.0) - gl_Position.w;\n"
    "#endif\n"
    "  if (u_lit != 0) {\n"
    "    vec3 wn = vec3(dot(w0.xyz, n), dot(w1.xyz, n), dot(w2.xyz, n));\n"
    "    float len = length(wn);\n"
    "    if (len > 0.0) wn *= (u_rev_norm != 0 ? -1.0 : 1.0) / len;\n"
    "    vec3 outc = ((u_mu & 1) != 0) ? (u_base.rgb + c.rgb * u_ga.rgb) : u_base.rgb;\n"
    "    float alpha = ((u_mu & 1) != 0) ? (c.a * u_ga.a) : u_base.a;\n"
    "    vec3 spec = vec3(0.0);\n"
    "    for (int li = 0; li < 4; li++) {\n"
    "      if (li >= u_nlights) break;\n"
    "      int kind = u_l_kind[li];\n"
    "      int comp = u_l_comp[li];\n"
    "      vec3 Lv;\n"
    "      float k = 1.0;\n"
    "      if (kind == 0) {\n"
    "        Lv = u_l_L[li];\n"
    "      } else {\n"
    "        vec3 dv = u_l_L[li] - wp;\n"
    "        float d = length(dv);\n"
    "        Lv = d > 0.0 ? dv / d : dv;\n"
    "        vec3 ac = u_l_att[li];\n"
    "        float den = ac.x + ac.y * d + ac.z * d * d;\n"
    "        float att = den > 0.0 ? min(1.0 / den, 1.0) : 0.0;\n"
    "        float spot = 1.0;\n"
    "        if (kind == 2) {\n"
    "          float sd = dot(u_l_D[li], Lv);\n"
    "          spot = sd >= u_l_spot[li].x ? safe_pow(max(sd, 0.0), u_l_spot[li].y) : 0.0;\n"
    "        }\n"
    "        k = att * spot;\n"
    "      }\n"
    "      float ndotl = dot(wn, Lv);\n"
    "      float diff = max(ndotl, 0.0);\n"
    "      if (comp == 2) diff = safe_pow(diff, u_scales.w);\n"
    "      vec3 am = ((u_mu & 1) != 0) ? (u_l_la[li] * c.rgb) : u_l_la_ma[li];\n"
    "      vec3 dm = ((u_mu & 2) != 0) ? (u_l_ld[li] * c.rgb) : u_l_ld_md[li];\n"
    "      outc += k * (am + dm * diff);\n"
    "      if (comp == 1 && ndotl > 0.0) {\n"
    "        float ndoth;\n"
    "        if (kind == 0) {\n"
    "          ndoth = dot(wn, u_l_H[li]);\n"
    "        } else {\n"
    "          vec3 h = Lv + vec3(0.0, 0.0, 1.0);\n"
    "          float hl = length(h);\n"
    "          ndoth = hl > 0.0 ? dot(wn, h) / hl : 0.0;\n"
    "        }\n"
    "        float s = ndoth > 0.0 ? safe_pow(ndoth, u_scales.w) : 0.0;\n"
    "        vec3 sm = ((u_mu & 4) != 0) ? (u_l_ls[li] * c.rgb) : u_l_ls_ms[li];\n"
    "        spec += k * sm * s;\n"
    "      }\n"
    "    }\n"
    "    c = vec4(clamp(outc + spec, 0.0, 1.0), clamp(alpha, 0.0, 1.0));\n"
    "  }\n"
    "  v_uv = a_tc * uvso.xy + uvso.zw;\n"
    "  v_col = c;\n"
    "}\n";

// The GE's texture functions and alpha test (raster.c shade() is the reference)
static const char *k_fs =
    "uniform sampler2D u_tex;\n"
    "uniform int u_tex_on, u_func, u_rgba, u_dbl, u_atest, u_afunc, u_aref, u_amask, u_srcfix;\n"
    "uniform vec3 u_env, u_fixa;\n"
    "uniform vec4 u_texrect;\n"  // F2.9: texture window (FBO sampling); (1, 1, 0, 0) for normal textures
    "in vec2 v_uv;\n"
    "#ifndef GLR_EARLYZ\n"
    "in vec2 v_zw;\n"
    "#endif\n"
    "#ifdef TNL_FLAT\n"
    "flat in vec4 v_col;\n"
    "#else\n"
    "in vec4 v_col;\n"
    "#endif\n"
    "out vec4 o_col;\n"
    "void main() {\n"
    "  vec4 c = v_col;\n"
    "  if (u_tex_on != 0) {\n"
    "    vec4 t = texture(u_tex, v_uv * u_texrect.xy + u_texrect.zw);\n"
    "    if (u_func == 0) { c.rgb *= t.rgb; if (u_rgba != 0) c.a *= t.a; }\n"
    "    else if (u_func == 1) { c.rgb = u_rgba != 0 ? mix(c.rgb, t.rgb, t.a) : t.rgb; }\n"
    "    else if (u_func == 2) { c.rgb = mix(c.rgb, u_env, t.rgb); if (u_rgba != 0) c.a *= t.a; }\n"
    "    else if (u_func == 3) { c.rgb = t.rgb; if (u_rgba != 0) c.a = t.a; }\n"
    "    else { c.rgb = min(c.rgb + t.rgb, vec3(1.0)); if (u_rgba != 0) c.a *= t.a; }\n"
    "    if (u_dbl != 0) c.rgb = min(c.rgb * 2.0, vec3(1.0));\n"
    "  }\n"
    "#ifndef GLR_NO_ATEST\n"
    "  if (u_atest != 0) {\n"
    "    int a = int(c.a * 255.0 + 0.5) & u_amask, r = u_aref & u_amask;\n"
    "    bool pass;\n"
    "    if (u_afunc == 0) pass = false;\n"
    "    else if (u_afunc == 1) pass = true;\n"
    "    else if (u_afunc == 2) pass = a == r;\n"
    "    else if (u_afunc == 3) pass = a != r;\n"
    "    else if (u_afunc == 4) pass = a < r;\n"
    "    else if (u_afunc == 5) pass = a <= r;\n"
    "    else if (u_afunc == 6) pass = a > r;\n"
    "    else pass = a >= r;\n"
    "    if (!pass) discard;\n"
    "  }\n"
    "#endif\n"
    "  if (u_srcfix != 0) c.rgb *= u_fixa;  // fixed source blend factor\n"
    "#ifndef GLR_EARLYZ\n"  // F2.7: with it, a 16-bit depth buffer quantizes instead (and early Z stays on)
    "  float psp_z = clamp(0.5 * (v_zw.x / v_zw.y) + 0.5, 0.0, 1.0);\n"
    "  gl_FragDepth = floor(psp_z * 65535.0) / 65535.0;  // the GE's 16-bit depth: coplanar layers tie as on the PSP\n"
    "#endif\n"
    "  o_col = c;\n"
    "}\n";

static const char *k_present_vs =
    "in vec2 a_pos;\n"
    "in vec2 a_uv;\n"
    "out vec2 v_uv;\n"
    "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_uv; }\n";
static const char *k_present_fs =
    "uniform sampler2D u_tex;\n"
    "uniform vec2 u_min;\n"
    "uniform vec2 u_max;\n"
    "in vec2 v_uv;\n"
    "out vec4 o_col;\n"
    "void main() { o_col = vec4(texture(u_tex, clamp(v_uv, u_min, u_max)).rgb, 1.0); }\n";

// Some drivers (Apple's) judge completeness from the texture's own parameters
// even when a sampler object is bound: give every texture a single level.
static void tex_single_level(void) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
}

// G27 (TKDR_TEX_PARAMS_FIRST=1, off by default): set MAX_LEVEL=0 and a non-mipmap filter BEFORE glTexImage2D in
// CMD_TEX. With the default min filter (a mipmap one) Mesa may allocate storage for the whole mip chain on the first
// glTexImage2D; knowing it has one level first, it allocates just that. Measured in [PICO] (orig=/bc7=/teximage=).
static int tex_params_first(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_TEX_PARAMS_FIRST");
        on = e && e[0] == '1';
    }
    return on;
}

static GLuint compile(GLenum type, const char *def, const char *src) {
    const char *head = g_gles ? "#version 300 es\nprecision highp float;\nprecision highp int;\n" : "#version 330 core\n";
    if (g_earlyz)  // F2.7 (#extension must precede any other token)
        head = g_gles ? "#version 300 es\n#extension GL_EXT_clip_cull_distance : require\n#define GLR_EARLYZ 1\n"
                        "precision highp float;\nprecision highp int;\n"
                      : "#version 330 core\n#define GLR_EARLYZ 1\n";
    const char *parts[3] = {head, def ? def : "", src};
    GLuint s = glCreateShader(type);
    glShaderSource(s, 3, parts, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "glr: shader error:\n%s\n", log);
        return 0;
    }
    return s;
}

static GLuint glr_link_prog(const char *def, const char *vs, const char *fs, const char *const *attribs, int nattribs) {
    GLuint v = compile(GL_VERTEX_SHADER, def, vs), f = compile(GL_FRAGMENT_SHADER, def, fs);
    if (!v || !f) return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    for (int i = 0; i < nattribs; i++) glBindAttribLocation(p, (GLuint)i, attribs[i]);
    glLinkProgram(p);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "glr: link error:\n%s\n", log);
        return 0;
    }
    return p;
}

static void fs_locs_init(GLuint p, FsLocs *u) {
#define LOC(n) u->n = glGetUniformLocation(p, "u_" #n)
    LOC(tex_on); LOC(func); LOC(rgba); LOC(dbl); LOC(env); LOC(atest); LOC(afunc); LOC(aref); LOC(amask);
    LOC(srcfix); LOC(fixa); LOC(tex); LOC(texrect);
#undef LOC
    glUseProgram(p);
    glUniform1i(u->tex, 0);
}

static void tnl_locs_init(GLuint p, TnlLocs *u) {
#define LOC(n) u->n = glGetUniformLocation(p, "u_" #n)
    LOC(zmap); LOC(scales); LOC(ga); LOC(base);
    LOC(col_fmt); LOC(tc_on); LOC(nw); LOC(lit); LOC(need_wp); LOC(rev_norm); LOC(mu); LOC(nlights);
    LOC(l_L); LOC(l_H); LOC(l_D); LOC(l_att); LOC(l_spot); LOC(l_la); LOC(l_ld); LOC(l_ls);
    LOC(l_la_ma); LOC(l_ld_md); LOC(l_ls_ms); LOC(l_kind); LOC(l_comp);
#undef LOC
    glUniformBlockBinding(p, glGetUniformBlockIndex(p, "TnlRecs"), 0);
    glUniformBlockBinding(p, glGetUniformBlockIndex(p, "TnlBones"), 1);
}

int glr_init(int gles) {
    g_gles = gles;
    {  // F2.7: early Z needs a near plane without gl_Position.z (clip distance) and depth clamp
        int clip = !gles || gl_has_ext("GL_EXT_clip_cull_distance");
        int clamp = !gles || gl_has_ext("GL_EXT_depth_clamp");
        const char *e = getenv("TKDR_EARLYZ");
        int want = !(e && e[0] == '0');  // F2.7b: on by default (console 9b97906: x2/x3 good, no glitches)
        g_earlyz = want && clip && clamp;
        fprintf(stderr, "glr: early-Z F2.7: pedido=%d clip_cull_distance=%d depth_clamp=%d -> %s\n", want, clip, clamp,
                g_earlyz ? "ACTIVO" : "no");
        if (g_earlyz) glEnable(GL_DEPTH_CLAMP);
    }
    const char *fs_env = getenv("TKDR_FS_SPLIT");
    g_fs_split = !(fs_env && fs_env[0] == '0');
    static const char *const attribs[] = {"a_pos", "a_uv", "a_col"};
    static const char *const tattribs[] = {"a_pos", "a_tc", "a_col_raw", "a_nrm", "a_w0", "a_w1", "a_rec"};
    static const char *const pattribs[] = {"a_pos", "a_uv"};
    g_progs[0] = glr_link_prog(g_fs_split ? "#define GLR_NO_ATEST 1\n" : NULL, k_vs, k_fs, attribs, 3);
    GLint maxblk = 16384;
    glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE, &maxblk);
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &g_ubo_align);
    if (g_ubo_align < 16) g_ubo_align = 16;
    g_dr = maxblk / 160 < 256 ? maxblk / 160 : 256;  // GlrTnlXform: 160 bytes
    g_br = maxblk / 48 < 1024 ? maxblk / 48 : 1024;  // bone: 3 vec4
    const char *merge = getenv("TKDR_TNL_MERGE");
    g_merge = !(merge && merge[0] == '0');
    char def_s[128], def_f[160], def_s_at[128], def_f_at[160];
    snprintf(def_s_at, sizeof def_s_at, "#define GLR_DR %d\n#define GLR_BR %d\n", g_dr, g_br);
    snprintf(def_f_at, sizeof def_f_at, "%s#define TNL_FLAT 1\n", def_s_at);
    snprintf(def_s, sizeof def_s, "%s%s", g_fs_split ? "#define GLR_NO_ATEST 1\n" : "", def_s_at);
    snprintf(def_f, sizeof def_f, "%s%s", g_fs_split ? "#define GLR_NO_ATEST 1\n" : "", def_f_at);
    g_progs[1] = glr_link_prog(def_s, k_tnl_vs, k_fs, tattribs, 7);
    g_progs[2] = glr_link_prog(def_f, k_tnl_vs, k_fs, tattribs, 7);
    if (g_fs_split) {
        g_progs[3] = glr_link_prog(NULL, k_vs, k_fs, attribs, 3);
        g_progs[4] = glr_link_prog(def_s_at, k_tnl_vs, k_fs, tattribs, 7);
        g_progs[5] = glr_link_prog(def_f_at, k_tnl_vs, k_fs, tattribs, 7);
        if (!g_progs[3] || !g_progs[4] || !g_progs[5]) return 0;
    }
    g_present_prog = glr_link_prog(NULL, k_present_vs, k_present_fs, pattribs, 2);
    if (!g_progs[0] || !g_progs[1] || !g_progs[2] || !g_present_prog) return 0;
    int nprogs = g_fs_split ? 6 : 3;
    for (int i = 0; i < nprogs; i++) fs_locs_init(g_progs[i], &g_fs_u[i]);
    tnl_locs_init(g_progs[1], &g_tnl_u[0]);
    tnl_locs_init(g_progs[2], &g_tnl_u[1]);
    if (g_fs_split) {
        tnl_locs_init(g_progs[4], &g_tnl_u[2]);
        tnl_locs_init(g_progs[5], &g_tnl_u[3]);
    }
    fprintf(stderr, "glr: FS split S2.32 (sin discard en opacos): %s\n", g_fs_split ? "ACTIVO" : "no");
#ifndef __EMSCRIPTEN__
    {
        const char *bv = getenv("TKDR_GL_BASEVTX");
        g_base_vtx = !(bv && bv[0] == '0');
    }
#else
    g_base_vtx = 0;
#endif
    fprintf(stderr, "glr: BaseVertex S2.34: %s\n", g_base_vtx ? "ACTIVO" : "no");
    memset(g_tnl_cache, 0, sizeof g_tnl_cache);
    g_present_u_tex = glGetUniformLocation(g_present_prog, "u_tex");
    g_present_u_min = glGetUniformLocation(g_present_prog, "u_min");
    g_present_u_max = glGetUniformLocation(g_present_prog, "u_max");

    glGenVertexArrays(1, &g_vao);
    glBindVertexArray(g_vao);
    glGenBuffers(1, &g_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GlrVtx), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GlrVtx), (void *)16);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GlrVtx), (void *)24);

    glGenVertexArrays(1, &g_tnl_vao);
    glBindVertexArray(g_tnl_vao);
    glGenBuffers(1, &g_tnl_vbo);
    glGenBuffers(1, &g_tnl_ebo);
    glGenBuffers(1, &g_tnl_dbo);
    glGenBuffers(1, &g_tnl_ubo);
    glGenBuffers(1, &g_tnl_bone_ubo);
    fprintf(stderr, "glr: TnL F2.6b: %d registros y %d huesos por ventana (bloque max %d, alineacion %d), merge=%d\n",
            g_dr, g_br, (int)maxblk, (int)g_ubo_align, g_merge);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_tnl_ebo);

    glGenVertexArrays(1, &g_present_vao);
    glBindVertexArray(g_present_vao);
    glGenBuffers(1, &g_present_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_present_vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
    glBindVertexArray(0);
    glFrontFace(GL_CCW);

    glGenSamplers(8, g_samplers);
    for (int k = 0; k < 8; k++) {
        GLint filt = (k & 1) ? GL_LINEAR : GL_NEAREST;
        glSamplerParameteri(g_samplers[k], GL_TEXTURE_MIN_FILTER, filt);
        glSamplerParameteri(g_samplers[k], GL_TEXTURE_MAG_FILTER, filt);
        glSamplerParameteri(g_samplers[k], GL_TEXTURE_WRAP_S, (k & 2) ? GL_CLAMP_TO_EDGE : GL_REPEAT);
        glSamplerParameteri(g_samplers[k], GL_TEXTURE_WRAP_T, (k & 4) ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    }
    static const uint32_t white = 0xFFFFFFFFu;
    glGenTextures(1, &g_blank);
    glBindTexture(GL_TEXTURE_2D, g_blank);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    tex_single_level();
    g_glr_bc7 = gl_has_ext("GL_EXT_texture_compression_bptc") || gl_has_ext("GL_ARB_texture_compression_bptc");
    t5stage_gl_init(gles, g_earlyz);
    t5char_gl_init(gles, g_earlyz);
    fprintf(stderr, "glr: GPU renderer ready (%s), BC7 %s\n", (const char *)glGetString(GL_VERSION),
            g_glr_bc7 ? "si" : "no (las .dds se descomprimen en CPU)");
    return 1;
}

static Fbo *fbo_get(uint32_t fb) {
    fb &= 0x0FFFFFF0u;
    Fbo *freeslot = NULL;
    for (int k = 0; k < MAX_FBOS; k++) {
        if (g_fbos[k].fbo && g_fbos[k].fb == fb) return &g_fbos[k];
        if (!g_fbos[k].fbo && !freeslot) freeslot = &g_fbos[k];
    }
    if (!freeslot) {  // recycle the first one
        freeslot = &g_fbos[0];
        glDeleteFramebuffers(1, &freeslot->fbo);
        glDeleteTextures(1, &freeslot->color);
        glDeleteRenderbuffers(1, &freeslot->depth);
        memset(freeslot, 0, sizeof *freeslot);
    }
    Fbo *f = freeslot;
    int size = FB_LOGICAL * g_scale;
    f->fb = fb;
    g_fbo_created = 1;
    glGenTextures(1, &f->color);
    glBindTexture(GL_TEXTURE_2D, f->color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    tex_single_level();
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenRenderbuffers(1, &f->depth);
    glBindRenderbuffer(GL_RENDERBUFFER, f->depth);
    glRenderbufferStorage(GL_RENDERBUFFER, g_earlyz ? GL_DEPTH_COMPONENT16 : GL_DEPTH_COMPONENT24, size, size);  // F2.7: 16 bits like the GE
    glGenFramebuffers(1, &f->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, f->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, f->color, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, f->depth);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 0);
    glClearDepthf(0);
    glColorMask(1, 1, 1, 1);
    glDepthMask(1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    return f;
}

void glr_set_scale(int scale) {
    if (scale < 1) scale = 1;
    if (scale == g_scale) return;
    g_scale = scale;
    for (int k = 0; k < MAX_FBOS; k++)
        if (g_fbos[k].fbo) {
            glDeleteFramebuffers(1, &g_fbos[k].fbo);
            glDeleteTextures(1, &g_fbos[k].color);
            glDeleteRenderbuffers(1, &g_fbos[k].depth);
            memset(&g_fbos[k], 0, sizeof g_fbos[k]);
        }
}

static const GLenum k_zfunc[8] = {GL_NEVER, GL_ALWAYS, GL_EQUAL, GL_NOTEQUAL, GL_LESS, GL_LEQUAL, GL_GREATER, GL_GEQUAL};

// PSP blend factor -> GL. Source and destination differ only for codes 0/1;
// the doubled-alpha factors are approximated by the plain ones.
static GLenum blend_factor(int f, int is_src) {
    switch (f) {
    case 0: return is_src ? GL_DST_COLOR : GL_SRC_COLOR;
    case 1: return is_src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
    case 2: case 6: return GL_SRC_ALPHA;
    case 3: case 7: return GL_ONE_MINUS_SRC_ALPHA;
    case 4: case 8: return GL_DST_ALPHA;
    case 5: case 9: return GL_ONE_MINUS_DST_ALPHA;
    default: return is_src ? GL_ONE : GL_CONSTANT_COLOR;  // fixed: source done in the shader
    }
}

static void rgb_of(uint32_t c, float *o) {
    o[0] = (float)(c & 0xFF) / 255.f;
    o[1] = (float)(c >> 8 & 0xFF) / 255.f;
    o[2] = (float)(c >> 16 & 0xFF) / 255.f;
}

// Last applied values, to skip redundant GL calls (they are slow in WebGL).
typedef struct {
    int valid, tex_on, func, rgba, dbl, atest, afunc, aref, amask, srcfix;
    uint32_t env, fixa;
    float texrect[4];  // F2.9
} FsCache;

static struct {
    GLuint fbo, tex, sampler;
    int scissor[4], depth_test, depth_func, depth_mask, blend, bsrc, bdst, beq, cmask, cull_en, cull_cw;
    uint32_t blend_color;
    int pipe_valid, cur_prog, cur_vao, clip_on;  // clip_on: F2.7 GL_CLIP_DISTANCE0 (TnL programs only)
    FsCache u[6];
} S;

// F2.9: the colour texture of framebuffer fb's FBO, to sample it. If it is the target being drawn (target),
// sample a copy instead (a feedback loop is undefined). 0 if that framebuffer has no FBO.
static GLuint g_snap_tex;
static int g_snap_size;
static uint32_t g_snap_fb;
static uint64_t g_snap_seq;
static int g_snap_in_self_run;  // G18 (OPT_FBO_SNAP_CACHE): consecutive self-sampling strips share one snapshot

static GLuint fbo_sample_tex(uint32_t fb, const Fbo *target) {
    fb &= 0x0FFFFFF0u;
    for (int k = 0; k < MAX_FBOS; k++) {
        if (!g_fbos[k].fbo || g_fbos[k].fb != fb) continue;
        if (&g_fbos[k] != target) return g_fbos[k].color;
        int size = FB_LOGICAL * g_scale;
        if (perf_opt_get(OPT_FBO_SNAP_CACHE) && g_snap_tex && g_snap_size == size &&
            g_snap_fb == fb && (g_snap_seq == target->seq || g_snap_in_self_run)) {
            g_glr_stats.fbo_snap_hits++;
            return g_snap_tex;
        }
        if (!g_snap_tex || g_snap_size != size) {
            if (!g_snap_tex) glGenTextures(1, &g_snap_tex);
            glBindTexture(GL_TEXTURE_2D, g_snap_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            tex_single_level();
            g_snap_size = size;
        } else {
            glBindTexture(GL_TEXTURE_2D, g_snap_tex);
        }
        // S2.32: only the active 480x272 PSP region holds pixels (halves copy bandwidth vs 512x512)
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, 480 * g_scale, 272 * g_scale);  // the target FBO is bound for reading
        S.tex = g_snap_tex;
        g_snap_fb = fb;
        g_snap_seq = target->seq;
        g_glr_stats.fbo_snap_copies++;
        return g_snap_tex;
    }
    return 0;
}

static int apply(const GlrState *st, int base_pidx) {
    int atest = !st->clear && st->alpha_test;
    int pidx = (g_fs_split && atest) ? (base_pidx + 3) : base_pidx;
    if (S.cur_prog != pidx) {
        glUseProgram(g_progs[pidx]);
        S.cur_prog = pidx;
    }
    if (g_earlyz && S.clip_on != (base_pidx != 0)) {  // F2.7: only the TnL shaders write gl_ClipDistance
        if (base_pidx) glEnable(GL_CLIP_DISTANCE0);
        else glDisable(GL_CLIP_DISTANCE0);
        S.clip_on = base_pidx != 0;
    }
    Fbo *f = fbo_get(st->fb);
    f->seq = ++g_draw_seq;
    if (g_fbo_created) {
        g_fbo_created = 0;
        S.pipe_valid = 0;
        S.cull_cw = -1;
    }
    int size = FB_LOGICAL * g_scale;
    if (!S.pipe_valid || S.fbo != f->fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, f->fbo);
        glViewport(0, 0, size, size);
        S.fbo = f->fbo;
    }
    int sc[4] = {st->sx1 * g_scale, st->sy1 * g_scale, (st->sx2 - st->sx1 + 1) * g_scale,
                 (st->sy2 - st->sy1 + 1) * g_scale};
    if (sc[2] < 0) sc[2] = 0;
    if (sc[3] < 0) sc[3] = 0;
    if (!S.pipe_valid || memcmp(sc, S.scissor, sizeof sc)) {
        glScissor(sc[0], sc[1], sc[2], sc[3]);
        memcpy(S.scissor, sc, sizeof sc);
    }
    int clear = st->clear;
    int cull_en = !clear && st->cull_en;
    if (!S.pipe_valid || S.cull_en != cull_en) {
        if (cull_en) glEnable(GL_CULL_FACE);
        else glDisable(GL_CULL_FACE);
        S.cull_en = cull_en;
    }
    if (cull_en && S.cull_cw != st->cull_cw) {
        glCullFace(st->cull_cw ? GL_BACK : GL_FRONT);
        S.cull_cw = st->cull_cw;
    }
    int depth_test = clear ? 1 : st->z_test;
    int depth_func = clear ? 1 : st->z_func;
    int depth_mask = clear ? st->clear_depth : (st->z_test && st->z_write);
    if (!S.pipe_valid || S.depth_test != depth_test) {
        if (depth_test) glEnable(GL_DEPTH_TEST);
        else glDisable(GL_DEPTH_TEST);
        S.depth_test = depth_test;
    }
    if (!S.pipe_valid || S.depth_func != depth_func) {
        glDepthFunc(k_zfunc[depth_func & 7]);
        S.depth_func = depth_func;
    }
    if (!S.pipe_valid || S.depth_mask != depth_mask) {
        glDepthMask((GLboolean)depth_mask);
        S.depth_mask = depth_mask;
    }
    // colour write mask: a channel is written unless fully masked
    int cmask;
    if (clear) cmask = (st->clear_color ? 7 : 0) | (st->clear_alpha ? 8 : 0);
    else {
        uint32_t m = st->write_mask;
        cmask = ((m & 0xFF) != 0xFF ? 1 : 0) | ((m >> 8 & 0xFF) != 0xFF ? 2 : 0) | ((m >> 16 & 0xFF) != 0xFF ? 4 : 0) |
                ((m >> 24) != 0xFF ? 8 : 0);
        if (st->blend) cmask &= 7;  // blending never changes alpha (it holds the stencil)
    }
    if (!S.pipe_valid || S.cmask != cmask) {
        glColorMask(cmask & 1, (cmask >> 1) & 1, (cmask >> 2) & 1, (cmask >> 3) & 1);
        S.cmask = cmask;
    }
    int blend = !clear && st->blend;
    if (!S.pipe_valid || S.blend != blend) {
        if (blend) glEnable(GL_BLEND);
        else glDisable(GL_BLEND);
        S.blend = blend;
    }
    int srcfix = 0;
    if (blend) {
        int bsrc = (int)blend_factor(st->bl_src, 1), bdst = (int)blend_factor(st->bl_dst, 0);
        static const GLenum eqs[6] = {GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX, GL_FUNC_ADD};
        int beq = (int)eqs[st->bl_eq < 6 ? st->bl_eq : 0];
        srcfix = st->bl_src >= 10;
        if (!S.pipe_valid || S.bsrc != bsrc || S.bdst != bdst) {
            glBlendFuncSeparate((GLenum)bsrc, (GLenum)bdst, GL_ZERO, GL_ONE);
            S.bsrc = bsrc;
            S.bdst = bdst;
        }
        if (!S.pipe_valid || S.beq != beq) {
            glBlendEquation((GLenum)beq);
            S.beq = beq;
        }
        if (st->bl_dst >= 10 && (!S.pipe_valid || S.blend_color != st->fix_b)) {
            float c[3];
            rgb_of(st->fix_b, c);
            glBlendColor(c[0], c[1], c[2], 1.f);
            S.blend_color = st->fix_b;
        }
    }
    // shader inputs
    int tex_on = !clear && (st->tex_serial != 0 || st->tex_fb != 0);
    static const float k_rect_id[4] = {1.f, 1.f, 0.f, 0.f};
    const float *rect = k_rect_id;
    GLuint tex = 0;
    if (tex_on && st->tex_fb) {  // F2.9: render to texture
        int self_fb = ((st->tex_fb & 0x0FFFFFF0u) == f->fb);
        tex = fbo_sample_tex(st->tex_fb, f);
        rect = st->tex_rect;
        g_snap_in_self_run = self_fb;
    } else if (tex_on) {
        tex = gpu_tex_get(st->tex_serial);
        g_snap_in_self_run = 0;
    } else {
        g_snap_in_self_run = 0;
    }
    if (tex_on && !tex) tex_on = 0;  // never uploaded (should not happen)
    const FsLocs *fl = &g_fs_u[pidx];
    FsCache *fc = &S.u[pidx];
#define SETI(field, val) \
    if (!fc->valid || fc->field != (val)) { glUniform1i(fl->field, (val)); fc->field = (val); }
    SETI(tex_on, tex_on);
    if (tex_on) {
        SETI(func, st->tex_func);
        SETI(rgba, st->tex_rgba);
        SETI(dbl, st->tex_dbl);
        if (!fc->valid || fc->env != st->env) {
            float c[3];
            rgb_of(st->env, c);
            glUniform3f(fl->env, c[0], c[1], c[2]);
            fc->env = st->env;
        }
        if (!S.pipe_valid || S.tex != tex) {
            glBindTexture(GL_TEXTURE_2D, tex);
            S.tex = tex;
        }
        GLuint sm = g_samplers[(st->tex_linear ? 1 : 0) | (st->tex_clamp_u ? 2 : 0) | (st->tex_clamp_v ? 4 : 0)];
        if (!S.pipe_valid || S.sampler != sm) {
            glBindSampler(0, sm);
            S.sampler = sm;
        }
    } else if (!S.pipe_valid || S.tex != g_blank) {
        glBindTexture(GL_TEXTURE_2D, g_blank);
        S.tex = g_blank;
    }
    if (!g_fs_split || atest) {
        SETI(atest, atest);
        if (atest) {
            SETI(afunc, st->at_func);
            SETI(aref, st->at_ref);
            SETI(amask, st->at_mask);
        }
    }
    SETI(srcfix, srcfix);
    if (srcfix && (!fc->valid || fc->fixa != st->fix_a)) {
        float c[3];
        rgb_of(st->fix_a, c);
        glUniform3f(fl->fixa, c[0], c[1], c[2]);
        fc->fixa = st->fix_a;
    }
#undef SETI
    if (tex_on && (!fc->valid || memcmp(fc->texrect, rect, sizeof fc->texrect))) {
        glUniform4fv(fl->texrect, 1, rect);
        memcpy(fc->texrect, rect, sizeof fc->texrect);
    }
    fc->valid = 1;
    S.pipe_valid = 1;
    return pidx;
}

static uint8_t *g_verts;  // all GlrVtx vertices of one execute, uploaded at once
static size_t g_verts_cap;
static uint8_t *g_tnl_vb, *g_tnl_ib;  // all raw TnL vertices and indices of one execute
static size_t g_tnl_vb_cap, g_tnl_ib_cap;
static uint8_t *g_tnl_db, *g_ubo_stage, *g_bone_stage;  // F2.6b: record index per vertex; records + bones
static size_t g_tnl_db_cap, g_ubo_stage_cap, g_bone_stage_cap;
static uint32_t *g_p2_ops;  // G18 (OPT_GLR_FAST_EXEC): compact list of command offsets for pass 2
static size_t g_p2_ops_cap;

static void tnl_upload_state(int tidx, const TnlLocs *u, const GlrTnlState *ts) {
    static int ucache = -1;
    if (ucache < 0) {
        const char *e = getenv("TKDR_TNL_UCACHE");
        ucache = !(e && e[0] == '0');
    }
    TnlCache *c = &g_tnl_cache[tidx];
    int v = ucache && c->valid;
    if (!v || c->ts.zmap[0] != ts->zmap[0] || c->ts.zmap[1] != ts->zmap[1]) {
        glUniform2fv(u->zmap, 1, ts->zmap);
        c->ts.zmap[0] = ts->zmap[0];
        c->ts.zmap[1] = ts->zmap[1];
    }
    if (!v || c->ts.pos_scale != ts->pos_scale || c->ts.nrm_scale != ts->nrm_scale ||
        c->ts.wt_scale != ts->wt_scale || (ts->lit && c->ts.spec_exp != ts->spec_exp)) {
        float se = ts->lit ? ts->spec_exp : (v ? c->ts.spec_exp : ts->spec_exp);
        glUniform4f(u->scales, ts->pos_scale, ts->nrm_scale, ts->wt_scale, se);
        c->ts.pos_scale = ts->pos_scale;
        c->ts.nrm_scale = ts->nrm_scale;
        c->ts.wt_scale = ts->wt_scale;
        c->ts.spec_exp = se;
    }
#define SET1I(field) \
    if (!v || c->ts.field != ts->field) { glUniform1i(u->field, ts->field); c->ts.field = ts->field; }
    SET1I(col_fmt);
    SET1I(tc_on);
    SET1I(nw);
    SET1I(lit);
    if (ts->lit) {
        int lv = ucache && c->lit_valid;
        if (!lv || memcmp(c->ts.ga, ts->ga, sizeof ts->ga) != 0) {
            glUniform4fv(u->ga, 1, ts->ga);
            memcpy(c->ts.ga, ts->ga, sizeof ts->ga);
        }
        if (!lv || memcmp(c->ts.base_out, ts->base_out, sizeof ts->base_out) != 0 ||
            c->ts.base_alpha != ts->base_alpha) {
            glUniform4f(u->base, ts->base_out[0], ts->base_out[1], ts->base_out[2], ts->base_alpha);
            memcpy(c->ts.base_out, ts->base_out, sizeof ts->base_out);
            c->ts.base_alpha = ts->base_alpha;
        }
#define SET1IL(field) \
    if (!lv || c->ts.field != ts->field) { glUniform1i(u->field, ts->field); c->ts.field = ts->field; }
        SET1IL(need_wp);
        SET1IL(rev_norm);
        SET1IL(mu);
        SET1IL(nlights);
#undef SET1IL
        c->lit_valid = 1;
        if (ts->nlights > 0) {
            int n = ts->nlights;
            if (!ucache || !c->lights_valid || c->lights_n != n ||
                memcmp(c->lights, ts->lights, (size_t)n * sizeof(GlrTnlLight)) != 0) {
                float L[12], H[12], D[12], att[12], spot[8], la[12], ld[12], ls[12], la_ma[12], ld_md[12], ls_ms[12];
                int kind[4], comp[4];
                for (int i = 0; i < n; i++) {
                    const GlrTnlLight *q = &ts->lights[i];
                    memcpy(L + i * 3, q->L, 12);
                    memcpy(H + i * 3, q->H, 12);
                    memcpy(D + i * 3, q->D, 12);
                    att[i * 3 + 0] = q->ka; att[i * 3 + 1] = q->kb; att[i * 3 + 2] = q->kc;
                    spot[i * 2 + 0] = q->cutoff; spot[i * 2 + 1] = q->ex;
                    memcpy(la + i * 3, q->la, 12);
                    memcpy(ld + i * 3, q->ld, 12);
                    memcpy(ls + i * 3, q->ls, 12);
                    memcpy(la_ma + i * 3, q->la_ma, 12);
                    memcpy(ld_md + i * 3, q->ld_md, 12);
                    memcpy(ls_ms + i * 3, q->ls_ms, 12);
                    kind[i] = q->kind;
                    comp[i] = q->comp;
                }
                glUniform3fv(u->l_L, n, L);
                glUniform3fv(u->l_H, n, H);
                glUniform3fv(u->l_D, n, D);
                glUniform3fv(u->l_att, n, att);
                glUniform2fv(u->l_spot, n, spot);
                glUniform3fv(u->l_la, n, la);
                glUniform3fv(u->l_ld, n, ld);
                glUniform3fv(u->l_ls, n, ls);
                glUniform3fv(u->l_la_ma, n, la_ma);
                glUniform3fv(u->l_ld_md, n, ld_md);
                glUniform3fv(u->l_ls_ms, n, ls_ms);
                glUniform1iv(u->l_kind, n, kind);
                glUniform1iv(u->l_comp, n, comp);
                memcpy(c->lights, ts->lights, (size_t)n * sizeof(GlrTnlLight));
                c->lights_n = n;
                c->lights_valid = 1;
            }
        }
    } else {
        SET1I(need_wp);
    }
#undef SET1I
    c->valid = 1;
}

// F2.6c: enabled arrays of g_tnl_vao (only tnl_bind_attribs changes them) and whether a disabled
// array's constant value has been set (current values are context state; nothing else touches 1-5)
static int8_t g_attr_en[7] = {-1, -1, -1, -1, -1, -1, -1};

static int attr_enable(int i, int on) {  // 1 if it was just disabled (set its constant value)
    if (g_attr_en[i] == on) return 0;
    if (on) glEnableVertexAttribArray((GLuint)i);
    else glDisableVertexAttribArray((GLuint)i);
    g_attr_en[i] = (int8_t)on;
    return !on;
}

static void tnl_bind_attribs(const GlrTnlDraw *d, size_t voff, size_t doff, int lit) {
    // F2.6b: record index per vertex (uint16 stream in g_tnl_dbo, same vertex order as the batch)
    glBindBuffer(GL_ARRAY_BUFFER, g_tnl_dbo);
    attr_enable(6, 1);
    glVertexAttribIPointer(6, 1, GL_UNSIGNED_SHORT, 2, (void *)(uintptr_t)doff);
    glBindBuffer(GL_ARRAY_BUFFER, g_tnl_vbo);
    static const GLenum sfmt[4] = {GL_FLOAT, GL_BYTE, GL_SHORT, GL_FLOAT};
    static const GLenum ufmt[4] = {GL_FLOAT, GL_UNSIGNED_BYTE, GL_UNSIGNED_SHORT, GL_FLOAT};
    static const uint8_t usz[4] = {0, 1, 2, 4};
    attr_enable(0, 1);
    glVertexAttribPointer(0, 3, sfmt[d->pos_fmt & 3], GL_FALSE, d->vstride, (void *)(uintptr_t)(voff + d->off_pos));
    if (d->tc_fmt) {
        attr_enable(1, 1);
        glVertexAttribPointer(1, 2, ufmt[d->tc_fmt & 3], GL_FALSE, d->vstride, (void *)(uintptr_t)(voff + d->off_tc));
    } else if (attr_enable(1, 0)) {
        glVertexAttrib2f(1, 0.f, 0.f);
    }
    if (d->col_fmt) {
        attr_enable(2, 1);
        glVertexAttribIPointer(2, 1, d->col_fmt == 7 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, d->vstride,
                               (void *)(uintptr_t)(voff + d->off_col));
    } else if (attr_enable(2, 0)) {
        glVertexAttribI4ui(2, 0u, 0u, 0u, 0u);
    }
    if (d->nrm_fmt && lit) {
        attr_enable(3, 1);
        glVertexAttribPointer(3, 3, sfmt[d->nrm_fmt & 3], GL_FALSE, d->vstride, (void *)(uintptr_t)(voff + d->off_nrm));
    } else if (attr_enable(3, 0)) {
        glVertexAttrib3f(3, 0.f, 0.f, 0.f);
    }
    if (d->nw > 0 && d->wt_fmt) {
        GLenum wt = ufmt[d->wt_fmt & 3];
        int w0n = d->nw > 4 ? 4 : d->nw;
        attr_enable(4, 1);
        glVertexAttribPointer(4, w0n, wt, GL_FALSE, d->vstride, (void *)(uintptr_t)(voff + d->off_wt));
        if (d->nw > 4) {
            attr_enable(5, 1);
            glVertexAttribPointer(5, d->nw - 4, wt, GL_FALSE, d->vstride,
                                  (void *)(uintptr_t)(voff + d->off_wt + 4u * usz[d->wt_fmt & 3]));
        } else if (attr_enable(5, 0)) {
            glVertexAttrib4f(5, 0.f, 0.f, 0.f, 0.f);
        }
    } else {
        if (attr_enable(4, 0)) glVertexAttrib4f(4, 0.f, 0.f, 0.f, 0.f);
        if (attr_enable(5, 0)) glVertexAttrib4f(5, 0.f, 0.f, 0.f, 0.f);
    }
}

typedef struct {
    size_t first_cmd_off, voff, ioff, doff;  // doff: record-index stream (bytes)
    size_t roff, boff;                       // F2.6b: uniform-buffer windows (bytes)
    GLint base_v;                            // S2.34: glDrawElementsBaseVertex offset inside layout section
    uint32_t nverts, nidx;
    GlrTnlDraw fmt;
} TnlBatch;
static TnlBatch *g_batches;
static size_t g_batches_cap;

static int tnl_layout_eq(const GlrTnlDraw *a, const GlrTnlDraw *b) {
    return a->vstride == b->vstride && a->pos_fmt == b->pos_fmt && a->tc_fmt == b->tc_fmt &&
           a->col_fmt == b->col_fmt && a->nrm_fmt == b->nrm_fmt && a->wt_fmt == b->wt_fmt &&
           a->nw == b->nw && a->off_pos == b->off_pos && a->off_tc == b->off_tc &&
           a->off_col == b->off_col && a->off_nrm == b->off_nrm && a->off_wt == b->off_wt;
}

// F2.6c: one loop per index format and primitive (the GL thread spent ~10 % here deciding the
// format at every index)
#define EMIT_TRIS(GET)                                                                    \
    do {                                                                                  \
        if (d->prim == GLR_TRIANGLES) {                                                   \
            for (uint32_t k = 0; k + 2u < cnt; k += 3u, n += 3u) {                        \
                out[n] = GET(k); out[n + 1u] = GET(k + 1u); out[n + 2u] = GET(k + 2u);    \
            }                                                                             \
        } else if (d->prim == GLR_TRIANGLE_STRIP) {                                       \
            uint16_t a = GET(0u), b = GET(1u);                                            \
            for (uint32_t k = 0; k + 2u < cnt; k++, n += 3u) {                            \
                uint16_t c = GET(k + 2u);                                                 \
                if (k & 1u) { out[n] = b; out[n + 1u] = a; }                              \
                else { out[n] = a; out[n + 1u] = b; }                                     \
                out[n + 2u] = c;                                                          \
                a = b;                                                                    \
                b = c;                                                                    \
            }                                                                             \
        } else {                                                                          \
            uint16_t i0 = GET(0u);                                                        \
            for (uint32_t k = 1u; k + 1u < cnt; k++, n += 3u) {                           \
                out[n] = i0; out[n + 1u] = GET(k); out[n + 2u] = GET(k + 1u);             \
            }                                                                             \
        }                                                                                 \
    } while (0)

static uint32_t emit_tris_u16(const GlrTnlDraw *d, const uint8_t *idata, uint32_t base_v, uint16_t *out) {
    uint32_t cnt = d->idx_fmt ? d->nidx : d->nverts;
    if (cnt < 3u) return 0u;
    uint32_t n = 0;
    if (d->idx_fmt == 0) {
#define GET0(k) ((uint16_t)(base_v + (k)))
        EMIT_TRIS(GET0);
#undef GET0
    } else if (d->idx_fmt == 1) {
#define GET1(k) ((uint16_t)(base_v + idata[(k)]))
        EMIT_TRIS(GET1);
#undef GET1
    } else {
        const uint16_t *ix = (const uint16_t *)idata;
#define GET2(k) ((uint16_t)(base_v + ix[(k)]))
        EMIT_TRIS(GET2);
#undef GET2
    }
    return n;
}
#undef EMIT_TRIS

// stats (GL thread): draws, vertices, texture uploads and time spent in glr_execute
uint64_t g_glr_draws, g_glr_verts, g_glr_tex_uploads, g_glr_exec_us;
uint64_t hle_time_us(void);

GlrStats g_glr_stats;

static void stats_cut(unsigned causes) {  // a TnL batch started after another one
    g_glr_stats.brk++;
    int only = causes && !(causes & (causes - 1u));
    for (int i = 0; i < GLR_BRK_N; i++)
        if (causes & (1u << i)) {
            g_glr_stats.brk_any[i]++;
            if (only) g_glr_stats.brk_only[i]++;
        }
}

// G24 [PICO]: the slowest glr_execute since the last swap, split in its passes (GL thread)
static uint64_t s_spk_execs, s_spk_max, s_spk_p1, s_spk_up, s_spk_p2, s_spk_tex, s_spk_ntex;
static uint64_t s_exec_tex_us, s_exec_ntex;  // G25: CMD_TEX time inside the current glr_execute
// G27: CMD_TEX split by format (original RGBA8 / HD BC7): count, KB, us; the glTexImage call alone; slowest one
typedef struct {
    uint64_t on, ob, ous, bn, bb, bus, img_us, max_us;
    uint32_t max_w, max_h, max_fmt;
    uint64_t rn, rus;  // G28: originals that reused a reserved texture (count, us)
} TexSplit;
static uint64_t s_spk_pre, s_spk_warm, s_warm_us;  // G28: exec time before pass 1 (T5 stage step); last warm-up
static TexSplit s_exec_ts, s_spk_ts;
uint64_t g_glr_orig_dup;  // G27: originals uploaded because their HD replacement was deferred (raster.c)

void glr_note_swap(uint64_t wait_us, uint64_t gap_us, uint32_t new_guest_frames) {
    // claude-s3 G24: a swap more than 40 ms after the previous one logs what that frame did (at most 400 per
    // session; TKDR_PICO_LOG=0 turns it off). In G23 the 58-85 ms gaps at fight start could not be split with the
    // 500 Hz profile: this tells GL work (exec passes), HD uploads and GE-thread texture decodes apart.
    extern uint64_t g_texrep_up_total, g_texrep_up_bytes, g_tex_decodes, g_tex_decode_us;
    static int s_on = -1, s_logged;
    static uint64_t s_up, s_upb, s_dec, s_decus, s_dup;
    if (s_on < 0) {
        const char *e = getenv("TKDR_PICO_LOG");
        s_on = !(e && e[0] == '0');
    }
    uint64_t up = __atomic_load_n(&g_texrep_up_total, __ATOMIC_RELAXED);
    uint64_t upb = __atomic_load_n(&g_texrep_up_bytes, __ATOMIC_RELAXED);
    uint64_t dec = __atomic_load_n(&g_tex_decodes, __ATOMIC_RELAXED);
    uint64_t decus = __atomic_load_n(&g_tex_decode_us, __ATOMIC_RELAXED);
    uint64_t dup = __atomic_load_n(&g_glr_orig_dup, __ATOMIC_RELAXED);
    if (s_on && gap_us > 40000 && s_logged < 400) {
        s_logged++;
        fprintf(stderr,
                "[PICO] t=%.1fs hueco=%.1fms frames_juego=%u | execs=%llu exec_max=%.1fms (p1=%.1f up=%.1f p2=%.1f) | "
                "hd_subidas=%llu (%lluKB) | tex_gl=%llu (%.1fms) | ge_decod=%llu (%.1fms) | "
                "orig=%llu (%lluKB %.1fms) bc7=%llu (%lluKB %.1fms) teximage=%.1fms max=%.2fms %ux%u f%u "
                "orig_por_hd_dif=%llu%s | pre_p1=%.1fms | reserva: usadas=%llu (%.1fms) tam=%d MB=%.1f creadas=%llu "
                "recuperadas=%llu calentar=%.2fms%s\n",
                (double)hle_time_us() / 1e6, (double)gap_us / 1000.0, new_guest_frames,
                (unsigned long long)s_spk_execs, (double)s_spk_max / 1000.0, (double)s_spk_p1 / 1000.0,
                (double)s_spk_up / 1000.0, (double)s_spk_p2 / 1000.0, (unsigned long long)(up - s_up),
                (unsigned long long)((upb - s_upb) >> 10), (unsigned long long)s_spk_ntex,
                (double)s_spk_tex / 1000.0, (unsigned long long)(dec - s_dec),
                (double)(decus - s_decus) / 1000.0, (unsigned long long)s_spk_ts.on,
                (unsigned long long)(s_spk_ts.ob >> 10), (double)s_spk_ts.ous / 1000.0,
                (unsigned long long)s_spk_ts.bn, (unsigned long long)(s_spk_ts.bb >> 10),
                (double)s_spk_ts.bus / 1000.0, (double)s_spk_ts.img_us / 1000.0, (double)s_spk_ts.max_us / 1000.0,
                s_spk_ts.max_w, s_spk_ts.max_h, s_spk_ts.max_fmt, (unsigned long long)(dup - s_dup),
                tex_params_first() ? " params_antes" : "", (double)s_spk_pre / 1000.0,
                (unsigned long long)s_spk_ts.rn, (double)s_spk_ts.rus / 1000.0, g_tpool_ndims,
                (double)g_tpool_bytes / 1048576.0, (unsigned long long)g_tpool_made, (unsigned long long)g_tpool_kept,
                (double)s_spk_warm / 1000.0, tpool_on() ? "" : " (reserva apagada)");
    }
    s_up = up, s_upb = upb, s_dec = dec, s_decus = decus, s_dup = dup;
    memset(&s_spk_ts, 0, sizeof s_spk_ts);
    s_spk_pre = s_spk_warm = 0;
    s_spk_execs = s_spk_max = s_spk_p1 = s_spk_up = s_spk_p2 = s_spk_tex = s_spk_ntex = 0;
    g_glr_stats.swaps++;
    g_glr_stats.swap_wait_us += wait_us;
    if (gap_us > 20000) g_glr_stats.swap_late++;
    if (gap_us > g_glr_stats.swap_gap_max_us) g_glr_stats.swap_gap_max_us = gap_us;
    if (new_guest_frames == 0) g_glr_stats.guest_rep++;
    else if (new_guest_frames > 1) g_glr_stats.guest_skip += new_guest_frames - 1;
}

void glr_pacing_line(char *buf, size_t n, GlrStats *prev) {
    GlrStats c = g_glr_stats, *p = prev;
    double sw = (double)(c.swaps - p->swaps);
    snprintf(buf, n,
             "swaps=%.0f rep=%llu skip=%llu tarde=%llu hueco_max=%.1fms espera_swap=%.1fms/swap | "
             "pres=%llu igual=%llu atras=%llu",
             sw, (unsigned long long)(c.guest_rep - p->guest_rep), (unsigned long long)(c.guest_skip - p->guest_skip),
             (unsigned long long)(c.swap_late - p->swap_late), (double)c.swap_gap_max_us / 1000.0,
             sw > 0 ? (double)(c.swap_wait_us - p->swap_wait_us) / 1000.0 / sw : 0.0,
             (unsigned long long)(c.presents - p->presents), (unsigned long long)(c.present_same - p->present_same),
             (unsigned long long)(c.present_back - p->present_back));
    g_glr_stats.swap_gap_max_us = 0;
    *prev = c;
}

void glr_stats_line(char *buf, size_t n, GlrStats *prev, double frames, double dt) {
    GlrStats c = g_glr_stats, *p = prev;
    if (frames < 1.0) frames = 1.0;
    if (dt <= 0.0) dt = 1.0;
#define PF(f) ((double)(c.f - p->f) / frames)
#define MS(f) ((double)(c.f - p->f) / (1000.0 * dt))
    double batches = PF(batches), tnl = PF(tnl_in);
    static const char *const k_names[GLR_BRK_N] = {"bones", "ts", "st", "lay", "draw", "tex", "fb", "64k", "xf", "ventana"};
    int k = snprintf(buf, n,
                     "tnl=%.0f/f batch=%.0f/f (%.2f tnl/batch) | sube/f ts=%.0f huesos=%.0f regs=%.0f ubo=%.0fKB enlaces=%.0f attr=%.0f | "
                     "cortes/f=%.0f [causa presente/unica]",
                     tnl, batches, batches > 0.0 ? tnl / batches : 0.0, PF(ts_up), PF(bones_up), PF(recs), PF(ubo_bytes) / 1024.0, PF(ubo_binds),
                     PF(attr_bind),
                     PF(brk));
    for (int i = 0; i < GLR_BRK_N && k > 0 && (size_t)k < n; i++)
        k += snprintf(buf + k, n - (size_t)k, " %s=%.0f/%.0f", k_names[i], PF(brk_any[i]), PF(brk_only[i]));
    static const char *const k_ts_names[GLR_TSD_N] = {"xf", "uv", "zmap", "mat", "lgeo", "lcol", "fmt", "lista"};
    if (k > 0 && (size_t)k < n) k += snprintf(buf + k, n - (size_t)k, " | ts/f=%.0f", PF(ts_sent));
    for (int i = 0; i < GLR_TSD_N && k > 0 && (size_t)k < n; i++)
        k += snprintf(buf + k, n - (size_t)k, " %s=%.0f/%.0f", k_ts_names[i], PF(ts_any[i]), PF(ts_only[i]));
    if (k > 0 && (size_t)k < n)
        snprintf(buf + k, n - (size_t)k, " | exec=%.1f/s pass1=%.1f upload=%.1f pass2=%.1f ms/s | listas/exec=%.2f esperas=%llu snap=%llu/%llu",
                 (double)(c.execs - p->execs) / dt, MS(pass1_us), MS(upload_us), MS(pass2_us),
                 c.execs > p->execs ? (double)(c.exec_lists - p->exec_lists) / (double)(c.execs - p->execs) : 0.0,
                 (unsigned long long)(c.ahead_waits - p->ahead_waits),
                 (unsigned long long)(c.fbo_snap_copies - p->fbo_snap_copies),
                 (unsigned long long)(c.fbo_snap_hits - p->fbo_snap_hits));
#undef PF
#undef MS
    *prev = c;
}

static inline void p2_push(uint32_t **ops, size_t *cap, size_t *n, size_t off) {
    if (*n >= *cap) {
        size_t nc = *cap ? *cap * 2 : 1024;
        *ops = realloc(*ops, nc * sizeof(uint32_t));
        *cap = nc;
    }
    (*ops)[(*n)++] = (uint32_t)off;
}

void glr_execute(void) {
    uint64_t exec_t0 = hle_time_us();
    s_exec_tex_us = s_exec_ntex = 0;
    memset(&s_exec_ts, 0, sizeof s_exec_ts);
    for (int i = 0; i < g_tpool_ndims; i++) g_tpool[i].burst = 0;  // G28
    pthread_mutex_lock(&g_lock);
    Buf t = g_exec;
    g_exec = g_pending;
    g_pending = t;
    buf_zero_meta(&g_pending);
    int nlists = g_lists_pending;
    g_lists_pending = 0;
    pthread_cond_broadcast(&g_taken);
    pthread_mutex_unlock(&g_lock);
    t5stage_gl_preload();  // claude-s2 E22d
    if (!g_exec.n) return;
    g_glr_stats.execs++;
    g_glr_stats.exec_lists += (uint64_t)nlists;
    uint64_t t_pass1 = hle_time_us();
    const int fast_exec = perf_opt_get(OPT_GLR_FAST_EXEC);

    // pass 1: gather GlrVtx and coalesce consecutive compatible TnL draws into indexed triangles
    size_t nv = 0, tnl_vb = 0, tnl_ib = 0, tnl_db = 0, max_batches = 0, nbones_max = 0;
    if (fast_exec) {
        nv = g_exec.nv;
        tnl_vb = g_exec.tnl_vb;
        tnl_ib = g_exec.tnl_ib;
        tnl_db = g_exec.tnl_db;
        max_batches = g_exec.max_batches;
        nbones_max = g_exec.nbones_max;
    } else {
        for (size_t o = 0; o < g_exec.n;) {
            CmdHdr *h = (CmdHdr *)(g_exec.d + o);
            if (h->type == CMD_DRAW) nv += ((DrawHdr *)(h + 1))->n;
            else if (h->type == CMD_TNL_DRAW) {
                const GlrTnlDraw *d = (const GlrTnlDraw *)(h + 1);
                uint32_t cnt = d->idx_fmt ? d->nidx : d->nverts;
                uint32_t ntris = cnt < 3u ? 0u : (d->prim == GLR_TRIANGLES ? cnt / 3u : cnt - 2u);
                if (ntris > 0u) {
                    tnl_vb += (size_t)d->nverts * (size_t)d->vstride + 3u;
                    tnl_ib += (size_t)ntris * 3u * sizeof(uint16_t) + 3u;
                    tnl_db += (size_t)d->nverts * 2u + 3u;
                    nbones_max += d->nw;
                    max_batches++;
                }
            }
            o += sizeof *h + h->size;
        }
    }
    // F2.6b: worst case one record and one bone set per draw, plus alignment per window and one
    // full window of slack at the end (a bound range must cover the whole uniform block)
    size_t rec_cap = max_batches * ((size_t)g_ubo_align + sizeof(GlrTnlXform)) + (size_t)g_dr * sizeof(GlrTnlXform) +
                     (size_t)g_ubo_align;
    size_t bone_cap = max_batches * (size_t)g_ubo_align + nbones_max * 48u + (size_t)g_br * 48u + (size_t)g_ubo_align;
    if (tnl_db > g_tnl_db_cap) {
        g_tnl_db_cap = tnl_db * 2;
        g_tnl_db = realloc(g_tnl_db, g_tnl_db_cap);
    }
    uint8_t *rec_stage, *bone_stage;
    if (fast_exec) {
        if (rec_cap > g_ubo_stage_cap) {
            g_ubo_stage_cap = rec_cap * 2;
            g_ubo_stage = realloc(g_ubo_stage, g_ubo_stage_cap);
        }
        if (bone_cap > g_bone_stage_cap) {
            g_bone_stage_cap = bone_cap * 2;
            g_bone_stage = realloc(g_bone_stage, g_bone_stage_cap);
        }
        rec_stage = g_ubo_stage;
        bone_stage = g_bone_stage;
    } else {
        if (rec_cap + bone_cap > g_ubo_stage_cap) {
            g_ubo_stage_cap = (rec_cap + bone_cap) * 2;
            g_ubo_stage = realloc(g_ubo_stage, g_ubo_stage_cap);
        }
        rec_stage = g_ubo_stage;
        bone_stage = g_ubo_stage + rec_cap;
    }
    if (nv * sizeof(GlrVtx) > g_verts_cap) {
        g_verts_cap = nv * sizeof(GlrVtx) * 2;
        g_verts = realloc(g_verts, g_verts_cap);
    }
    if (tnl_vb > g_tnl_vb_cap) {
        g_tnl_vb_cap = tnl_vb * 2;
        g_tnl_vb = realloc(g_tnl_vb, g_tnl_vb_cap);
    }
    if (tnl_ib > g_tnl_ib_cap) {
        g_tnl_ib_cap = tnl_ib * 2;
        g_tnl_ib = realloc(g_tnl_ib, g_tnl_ib_cap);
    }
    if (max_batches > g_batches_cap) {
        g_batches_cap = max_batches * 2;
        g_batches = realloc(g_batches, g_batches_cap * sizeof *g_batches);
    }
    size_t at = 0, vb_at = 0, ib_at = 0, db_at = 0, rec_at = 0, bone_at = 0, nbatches = 0, n_p2 = 0;
    TnlBatch *cur_b = NULL;
    unsigned cut = 0;  // F2.5a: what cut the batch since the last TnL draw (1 << GLR_BRK_*)
    // F2.6b: current per-object state, and whether the batch's windows already hold it
    const GlrTnlXform *p_xf = NULL;
    const float *p_bones = NULL;
    uint32_t p_nb = 0, nrec = 0, nbone = 0, cur_rec = 0, bone_base = 0;
    int rec_ok = 0, bones_ok = 0, win_valid = 0;
    size_t win_roff = 0, win_boff = 0;
    // S2.34: contiguous layout sections so consecutive batches with identical vertex format share VAO pointers
    int sec_valid = 0;
    size_t sec_voff = 0, sec_doff = 0;
    uint32_t sec_nverts = 0;
    GlrTnlDraw sec_fmt;
    const size_t align = (size_t)g_ubo_align;
    for (size_t o = 0; o < g_exec.n;) {
        CmdHdr *h = (CmdHdr *)(g_exec.d + o);
        if (h->type == CMD_DRAW) {
            DrawHdr *d = (DrawHdr *)(h + 1);
            memcpy(g_verts + at * sizeof(GlrVtx), d + 1, d->n * sizeof(GlrVtx));
            at += d->n;
            cur_b = NULL;
            cut |= 1u << GLR_BRK_DRAW;
            if (fast_exec) p2_push(&g_p2_ops, &g_p2_ops_cap, &n_p2, o);
        } else if (h->type == CMD_T5_STAGE || h->type == CMD_T5_CHAR) {
            cur_b = NULL;
            cut |= 1u << GLR_BRK_DRAW;
            if (fast_exec) p2_push(&g_p2_ops, &g_p2_ops_cap, &n_p2, o);
        } else if (h->type == CMD_TNL_DRAW) {
            const GlrTnlDraw *d = (const GlrTnlDraw *)(h + 1);
            uint32_t cnt = d->idx_fmt ? d->nidx : d->nverts;
            if (cnt >= 3u) {
                size_t vb, vba, ib, iba;
                tnl_draw_sizes(d, &vb, &vba, &ib, &iba);
                const uint8_t *vsrc = (const uint8_t *)(d + 1);
                const uint8_t *isrc = vsrc + vba;
                g_glr_stats.tnl_in++;
                int need_bones = d->nw > 0 && p_bones;
                // F2.6e: the uniform-buffer windows outlive batches; only a full window forces new ones
                // (and a cut), so a batch cut by STATE/TNL_STATE keeps the window, its records and bones
                int copy_bones = need_bones && !bones_ok;
                int win_full = !win_valid || (copy_bones && nbone + p_nb > (uint32_t)g_br) ||
                               ((!rec_ok || copy_bones) && nrec + 1u > (uint32_t)g_dr);
                if (cur_b) {
                    if (!tnl_layout_eq(&cur_b->fmt, d)) cut |= 1u << GLR_BRK_LAYOUT;
                    else if (cur_b->nverts + d->nverts > 65536u) cut |= 1u << GLR_BRK_64K;
                    else if (win_full) cut |= 1u << GLR_BRK_RANGE;
                    if (cut) cur_b = NULL;
                }
                if (win_full) {
                    rec_at = (rec_at + align - 1u) / align * align;
                    bone_at = (bone_at + align - 1u) / align * align;
                    win_roff = rec_at;
                    win_boff = bone_at;
                    win_valid = 1;
                    nrec = nbone = bone_base = 0;
                    rec_ok = bones_ok = 0;
                    cur_b = NULL;
                }
                if (!cur_b) {
                    if (nbatches) stats_cut(cut);
                    if (fast_exec) p2_push(&g_p2_ops, &g_p2_ops_cap, &n_p2, o);
                    ib_at = (ib_at + 3u) & ~(size_t)3u;
                    cur_b = &g_batches[nbatches++];
                    cur_b->first_cmd_off = o;
                    cur_b->ioff = ib_at;
                    cur_b->roff = win_roff;
                    cur_b->boff = win_boff;
                    cur_b->nverts = 0;
                    cur_b->nidx = 0;
                    cur_b->fmt = *d;
                    if (g_base_vtx && sec_valid && tnl_layout_eq(&sec_fmt, d) &&
                        vb_at == sec_voff + (size_t)sec_nverts * (size_t)sec_fmt.vstride &&
                        db_at == sec_doff + (size_t)sec_nverts * 2u) {
                        cur_b->voff = sec_voff;
                        cur_b->doff = sec_doff;
                        cur_b->base_v = (GLint)sec_nverts;
                    } else {
                        vb_at = (vb_at + 3u) & ~(size_t)3u;
                        db_at = (db_at + 3u) & ~(size_t)3u;
                        sec_voff = vb_at;
                        sec_doff = db_at;
                        sec_nverts = 0;
                        sec_fmt = *d;
                        sec_valid = 1;
                        cur_b->voff = vb_at;
                        cur_b->doff = db_at;
                        cur_b->base_v = 0;
                    }
                }
                if (need_bones && !bones_ok) {  // this bone set into the batch's bone window
                    memcpy(bone_stage + bone_at, p_bones, (size_t)p_nb * 48u);
                    bone_base = nbone;
                    nbone += p_nb;
                    bone_at += (size_t)p_nb * 48u;
                    bones_ok = 1;
                    rec_ok = 0;  // the record carries bone_base
                    g_glr_stats.bones_up++;
                }
                if (!rec_ok) {
                    GlrTnlXform *r = (GlrTnlXform *)(rec_stage + rec_at);
                    if (p_xf) *r = *p_xf;
                    else memset(r, 0, sizeof *r);
                    r->bone_base[0] = (float)bone_base;
                    cur_rec = nrec++;
                    rec_at += sizeof *r;
                    rec_ok = 1;
                    g_glr_stats.recs++;
                }
                {
                    uint16_t *dv = (uint16_t *)(g_tnl_db + db_at);
                    uint32_t k = 0, nv_d = d->nverts;
                    uint64_t r4 = (uint64_t)(uint16_t)cur_rec * 0x0001000100010001ull;
                    for (; k + 4u <= nv_d; k += 4u) memcpy(dv + k, &r4, 8);
                    for (; k < nv_d; k++) dv[k] = (uint16_t)cur_rec;
                }
                db_at += (size_t)d->nverts * 2u;
                if (vb) memcpy(g_tnl_vb + vb_at, vsrc, vb);
                vb_at += vb;
                uint32_t added = emit_tris_u16(d, isrc, cur_b->nverts, (uint16_t *)(g_tnl_ib + ib_at));
                ib_at += (size_t)added * sizeof(uint16_t);
                cur_b->nverts += d->nverts;
                sec_nverts += d->nverts;
                cur_b->nidx += added;
                cut = 0;
            }
        } else if (h->type == CMD_TNL_XFORM) {
            p_xf = (const GlrTnlXform *)(h + 1);
            rec_ok = 0;
            if (!g_merge) {  // F2.5b behaviour: a new object cuts the batch
                cur_b = NULL;
                cut |= 1u << GLR_BRK_XF;
            }
        } else if (h->type == CMD_TNL_BONES) {
            const BonesHdr *bh = (const BonesHdr *)(h + 1);
            p_bones = (const float *)(bh + 1);
            p_nb = bh->nw;
            bones_ok = 0;
            if (!g_merge) {
                cur_b = NULL;
                cut |= 1u << GLR_BRK_BONES;
            }
        } else {
            cur_b = NULL;
            if (fast_exec) p2_push(&g_p2_ops, &g_p2_ops_cap, &n_p2, o);
            switch (h->type) {
            case CMD_STATE: cut |= 1u << GLR_BRK_STATE; break;
            case CMD_TNL_STATE: cut |= 1u << GLR_BRK_TNL_STATE; break;
            case CMD_TEX: case CMD_TEX_FREE: cut |= 1u << GLR_BRK_TEX; break;
            default: cut |= 1u << GLR_BRK_FB; break;  // CMD_FB_INIT
            }
        }
        o += sizeof *h + h->size;
    }
    uint64_t t_upload = hle_time_us();
    g_glr_stats.pass1_us += t_upload - t_pass1;
    size_t bone_region = 0;
    if (vb_at) {
        glBindBuffer(GL_ARRAY_BUFFER, g_tnl_dbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)db_at, g_tnl_db, GL_STREAM_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, g_tnl_vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)vb_at, g_tnl_vb, GL_STREAM_DRAW);
        // records, then bones, each followed by one full window so every bound range fits
        size_t rec_end = rec_at + (size_t)g_dr * sizeof(GlrTnlXform);
        size_t bone_total = bone_at + (size_t)g_br * 48u;
        if (fast_exec) {
            glBindBuffer(GL_UNIFORM_BUFFER, g_tnl_ubo);
            glBufferData(GL_UNIFORM_BUFFER, (GLsizeiptr)rec_end, rec_stage, GL_STREAM_DRAW);
            glBindBuffer(GL_UNIFORM_BUFFER, g_tnl_bone_ubo);
            glBufferData(GL_UNIFORM_BUFFER, (GLsizeiptr)bone_total, bone_stage, GL_STREAM_DRAW);
            g_glr_stats.ubo_bytes += rec_end + bone_total;
        } else {
            bone_region = (rec_end + align - 1u) / align * align;
            size_t total = bone_region + bone_total;
            memmove(g_ubo_stage + bone_region, bone_stage, bone_at);
            glBindBuffer(GL_UNIFORM_BUFFER, g_tnl_ubo);
            glBufferData(GL_UNIFORM_BUFFER, (GLsizeiptr)total, g_ubo_stage, GL_STREAM_DRAW);
            g_glr_stats.ubo_bytes += total;
        }
    }
    if (ib_at) {
        glBindVertexArray(g_tnl_vao);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_tnl_ebo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)ib_at, g_tnl_ib, GL_STREAM_DRAW);
    }
    glUseProgram(g_progs[0]);
    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    if (nv) glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * sizeof(GlrVtx)), g_verts, GL_STREAM_DRAW);
    uint64_t t_pass2 = hle_time_us();
    g_glr_stats.upload_us += t_pass2 - t_upload;
    glEnable(GL_SCISSOR_TEST);
    S.pipe_valid = 0;
    S.cull_cw = -1;
    S.cur_prog = 0;
    S.cur_vao = 0;
    glBindTexture(GL_TEXTURE_2D, g_blank);

    // pass 2: run
    const GlrState *st = NULL;
    const GlrTnlState *cur_ts = NULL;
    uint32_t ts_gen = 0;
    uint32_t up_ts_gen[4] = {0, 0, 0, 0};
    size_t bound_roff = (size_t)-1, bound_boff = (size_t)-1;
    size_t bound_voff = (size_t)-1, bound_doff = (size_t)-1;
    int bound_lit = -1;
    GlrTnlDraw bound_fmt;
    memset(&bound_fmt, 0, sizeof bound_fmt);
    size_t first = 0, bi = 0, p2i = 0;
    g_snap_in_self_run = 0;
    for (size_t o = 0; fast_exec ? (p2i < n_p2) : (o < g_exec.n);) {
        if (fast_exec) o = g_p2_ops[p2i++];
        CmdHdr *h = (CmdHdr *)(g_exec.d + o);
        void *p = h + 1;
        switch (h->type) {
        case CMD_STATE: st = p; break;
        case CMD_TNL_STATE:
            cur_ts = p;
            ts_gen++;
            break;
        case CMD_TNL_BONES:
        case CMD_TNL_XFORM: break;  // F2.6b: already in the uniform buffer (pass 1)
        case CMD_T5_STAGE: {
            const T5StageCmd *sc = p;
            if (st) {
                Fbo *f = fbo_get(st->fb);
                f->seq = ++g_draw_seq;
                g_snap_in_self_run = 0;
                glBindFramebuffer(GL_FRAMEBUFFER, f->fbo);
                glViewport(0, 0, FB_LOGICAL * g_scale, FB_LOGICAL * g_scale);
                if (g_earlyz) glEnable(GL_CLIP_DISTANCE0);
                t5stage_gl_render(sc->stage_id, sc->vp, sc->zmap, sc->origin, sc->focus, sc->camdir, k_zfunc[st->z_func & 7]);
                S.fbo = f->fbo;
                S.pipe_valid = 0;
                S.cull_cw = -1;
                S.cur_prog = -1;
                S.cur_vao = -1;
                S.tex = 0;
                S.sampler = -1;
                S.clip_on = g_earlyz ? 1 : 0;
            }
            break;
        }
        case CMD_T5_CHAR: {
            const T5CharCmd *cc = p;
            if (st) {
                Fbo *f = fbo_get(st->fb);
                f->seq = ++g_draw_seq;
                g_snap_in_self_run = 0;
                glBindFramebuffer(GL_FRAMEBUFFER, f->fbo);
                glViewport(0, 0, FB_LOGICAL * g_scale, FB_LOGICAL * g_scale);
                if (g_earlyz) glEnable(GL_CLIP_DISTANCE0);
                t5char_gl_render(cc->vp, cc->zmap, cc->body_mats, cc->has_body, cc->head_mats, cc->has_head,
                                 k_zfunc[st->z_func & 7]);
                S.fbo = f->fbo;
                S.pipe_valid = 0;
                S.cull_cw = -1;
                S.cur_prog = -1;
                S.cur_vao = -1;
                S.tex = 0;
                S.sampler = -1;
                S.clip_on = g_earlyz ? 1 : 0;
            }
            break;
        }
        case CMD_DRAW: {
            DrawHdr *d = p;
            if (st) {
                apply(st, 0);
                if (S.cur_vao != 0) {
                    glBindVertexArray(g_vao);
                    S.cur_vao = 0;
                }
                glDrawArrays(d->prim == GLR_LINES ? GL_LINES : GL_TRIANGLES, (GLint)first, (GLsizei)d->n);
                g_glr_draws++;
                g_glr_verts += d->n;
            }
            first += d->n;
            break;
        }
        case CMD_TNL_DRAW: {
            if (bi < nbatches && o == g_batches[bi].first_cmd_off) {
                const TnlBatch *b = &g_batches[bi++];
                if (st && cur_ts && b->nidx) {
                    int base_pidx = cur_ts->flat ? 2 : 1;
                    int pidx = apply(st, base_pidx);
                    int tidx = (pidx >= 3) ? (pidx - 2) : (pidx - 1);
                    if (S.cur_vao != 1) {
                        glBindVertexArray(g_tnl_vao);
                        glBindBuffer(GL_ARRAY_BUFFER, g_tnl_vbo);
                        S.cur_vao = 1;
                    }
                    if (up_ts_gen[tidx] != ts_gen) {
                        tnl_upload_state(tidx, &g_tnl_u[tidx], cur_ts);
                        up_ts_gen[tidx] = ts_gen;
                        g_glr_stats.ts_up++;
                    }
                    if (bound_roff != b->roff) {
                        glBindBufferRange(GL_UNIFORM_BUFFER, 0, g_tnl_ubo, (GLintptr)b->roff,
                                          (GLsizeiptr)((size_t)g_dr * sizeof(GlrTnlXform)));
                        bound_roff = b->roff;
                        g_glr_stats.ubo_binds++;
                    }
                    if (bound_boff != b->boff) {
                        glBindBufferRange(GL_UNIFORM_BUFFER, 1, fast_exec ? g_tnl_bone_ubo : g_tnl_ubo,
                                          (GLintptr)(fast_exec ? b->boff : (bone_region + b->boff)),
                                          (GLsizeiptr)((size_t)g_br * 48u));
                        bound_boff = b->boff;
                        g_glr_stats.ubo_binds++;
                    }
                    if (bound_voff != b->voff || bound_doff != b->doff || bound_lit != cur_ts->lit ||
                        !tnl_layout_eq(&bound_fmt, &b->fmt)) {
                        tnl_bind_attribs(&b->fmt, b->voff, b->doff, cur_ts->lit);
                        bound_voff = b->voff;
                        bound_doff = b->doff;
                        bound_lit = cur_ts->lit;
                        bound_fmt = b->fmt;
                        g_glr_stats.attr_bind++;
                    }
                    g_glr_stats.batches++;
#ifndef __EMSCRIPTEN__
                    if (g_base_vtx && b->base_v != 0)
                        glDrawElementsBaseVertex(GL_TRIANGLES, (GLsizei)b->nidx, GL_UNSIGNED_SHORT,
                                                 (void *)(uintptr_t)b->ioff, b->base_v);
                    else
#endif
                        glDrawElements(GL_TRIANGLES, (GLsizei)b->nidx, GL_UNSIGNED_SHORT, (void *)(uintptr_t)b->ioff);
                    g_glr_verts += b->nidx;
                    g_glr_draws++;
                }
            }
            break;
        }
        case CMD_TEX: {
            TexHdr *th = p;
            g_glr_tex_uploads++;
            uint64_t tex_t0 = hle_time_us();  // G25 [PICO]
            GLuint tex;
            TPool *pl = th->fmt == 0 ? tpool_find(th->w, th->h, 1) : NULL;  // G28
            if (pl && pl->burst < 255) {
                pl->burst++;
                if (pl->burst > pl->peak) pl->peak = pl->burst > TPOOL_PER ? TPOOL_PER : pl->burst;
            }
            int reused = pl && pl->n;
            if (reused) {
                tex = pl->t[--pl->n];
                g_tpool_bytes -= (size_t)th->w * th->h * 4;
            } else {
                glGenTextures(1, &tex);
            }
            glBindTexture(GL_TEXTURE_2D, tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            if (!reused && tex_params_first()) tex_single_level();  // G27 experiment: one level known before the storage
            uint64_t img_t0 = hle_time_us();
            if (reused)
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)th->w, (GLsizei)th->h, GL_RGBA, GL_UNSIGNED_BYTE, th + 1);
            else if (th->fmt == 1)
                glCompressedTexImage2D(GL_TEXTURE_2D, 0, 0x8E8C /* COMPRESSED_RGBA_BPTC_UNORM */, (GLsizei)th->w,
                                       (GLsizei)th->h, 0, (GLsizei)(((th->w + 3) / 4) * ((th->h + 3) / 4) * 16), th + 1);
            else
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)th->w, (GLsizei)th->h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                             th + 1);
            uint64_t img_t1 = hle_time_us();
            if (!reused && !tex_params_first()) tex_single_level();
            gpu_tex_put2(th->serial, tex, th->fmt == 0 ? (uint16_t)th->w : 0, th->fmt == 0 ? (uint16_t)th->h : 0);
            glBindTexture(GL_TEXTURE_2D, g_blank);
            S.tex = g_blank;
            uint64_t tex_us = hle_time_us() - tex_t0;
            s_exec_tex_us += tex_us;
            s_exec_ntex++;
            {  // G27 [PICO] split
                uint64_t bytes = th->fmt == 1 ? (uint64_t)((th->w + 3) / 4) * ((th->h + 3) / 4) * 16
                                              : (uint64_t)th->w * th->h * 4;
                TexSplit *x = &s_exec_ts;
                if (th->fmt == 1) x->bn++, x->bb += bytes, x->bus += tex_us;
                else x->on++, x->ob += bytes, x->ous += tex_us;
                x->img_us += img_t1 - img_t0;
                if (reused) x->rn++, x->rus += tex_us;
                if (tex_us > x->max_us) x->max_us = tex_us, x->max_w = th->w, x->max_h = th->h, x->max_fmt = th->fmt;
            }
            break;
        }
        case CMD_TEX_FREE: {
            uint32_t serial = *(uint32_t *)p;
            GLuint tex = gpu_tex_get(serial);
            if (tex && S.tex == tex) S.tex = 0;
            gpu_tex_del(serial);
            break;
        }
        case CMD_FB_INIT: {  // VRAM contents -> FBO (drawn as a textured quad at the FBO's scale)
            FbHdr *fh = p;
            Fbo *f = fbo_get(fh->fb);
            f->seq = ++g_draw_seq;
            g_snap_in_self_run = 0;
            if (S.clip_on) {  // F2.7: the quad below does not write gl_ClipDistance
                glDisable(GL_CLIP_DISTANCE0);
                S.clip_on = 0;
            }
            GLuint tex;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)fh->w, (GLsizei)fh->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, fh + 1);
            tex_single_level();
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glBindFramebuffer(GL_FRAMEBUFFER, f->fbo);
            int size = FB_LOGICAL * g_scale;
            glViewport(0, 0, (GLsizei)fh->w * g_scale, (GLsizei)fh->h * g_scale);
            glDisable(GL_SCISSOR_TEST);
            glDisable(GL_CULL_FACE);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_BLEND);
            glColorMask(1, 1, 1, 1);
            glUseProgram(g_present_prog);
            glBindSampler(0, 0);
            glUniform1i(g_present_u_tex, 0);
            glUniform2f(g_present_u_min, 0.f, 0.f);
            glUniform2f(g_present_u_max, 1.f, 1.f);
            // rows go down in PSP memory and up in GL: v = 0 at the bottom of the quad
            float q[16] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
            glBindVertexArray(g_present_vao);
            glBindBuffer(GL_ARRAY_BUFFER, g_present_vbo);
            glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STREAM_DRAW);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glDeleteTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, g_blank);
            (void)size;
            // back to drawing
            glUseProgram(g_progs[0]);
            glBindVertexArray(g_vao);
            glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
            glEnable(GL_SCISSOR_TEST);
            S.pipe_valid = 0;
            S.cull_cw = -1;
            S.cur_prog = 0;
            S.cur_vao = 0;
            break;
        }
        }
        if (!fast_exec) o += sizeof *h + h->size;
    }
    if (S.clip_on) {  // F2.7: present_quad and the UI do not write gl_ClipDistance
        glDisable(GL_CLIP_DISTANCE0);
        S.clip_on = 0;
    }
    glBindVertexArray(0);
    glBindSampler(0, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glColorMask(1, 1, 1, 1);
    glDepthMask(1);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    g_snap_in_self_run = 0;
    buf_zero_meta(&g_exec);
    buf_maybe_shrink(&g_exec);
    uint64_t t_end = hle_time_us();
    g_glr_stats.pass2_us += t_end - t_pass2;
    g_glr_exec_us += t_end - exec_t0;
    s_spk_execs++;  // G24 [PICO]
    if (t_end - exec_t0 > s_spk_max) {
        s_spk_max = t_end - exec_t0;
        s_spk_p1 = t_upload - t_pass1;
        s_spk_up = t_pass2 - t_upload;
        s_spk_p2 = t_end - t_pass2;
        s_spk_tex = s_exec_tex_us;
        s_spk_ntex = s_exec_ntex;
        s_spk_ts = s_exec_ts;
        s_spk_pre = t_pass1 - exec_t0;
    }
    // G28: refill the texture reserve in execs that uploaded nothing (<= ~1 ms; not counted in exec time above)
    s_warm_us = 0;
    if (!s_exec_ntex && g_tpool_ndims) {
        uint64_t w0 = hle_time_us();
        int made = 0;
        glActiveTexture(GL_TEXTURE0);
        for (int i = 0; i < g_tpool_ndims && hle_time_us() - w0 < 1000; i++) {
            TPool *pl = &g_tpool[i];
            while (pl->n < pl->peak && g_tpool_bytes + (size_t)pl->w * pl->h * 4 <= TPOOL_MAX_BYTES &&
                   hle_time_us() - w0 < 1000) {
                GLuint tex;
                glGenTextures(1, &tex);
                glBindTexture(GL_TEXTURE_2D, tex);
                tex_single_level();
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, pl->w, pl->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
                pl->t[pl->n++] = tex;
                g_tpool_bytes += (size_t)pl->w * pl->h * 4;
                g_tpool_made++;
                made++;
            }
        }
        if (made) {
            glBindTexture(GL_TEXTURE_2D, g_blank);
            S.tex = g_blank;
        }
        s_warm_us = hle_time_us() - w0;
        if (s_warm_us > s_spk_warm) s_spk_warm = s_warm_us;
    }
}

// B14: `texels` = the texture's side in pixels when only [0, u1] x [0, v1] of it holds the picture (FBOs), 0 when
// it is all picture. Scaling to the window with a linear filter, the last row and column of the screen blended
// up to ~12 % of the texels just outside that area (docked: 816 rows of the FBO -> 1080), which nothing draws on
// purpose; the coordinates are clamped to the centre of the last texel inside. TKDR_PRESENT_CLAMP=0: as before.
static void present_quad(GLuint tex, float u1, float v1, int x, int y, int w, int h, int flip, int texels) {
    glViewport(x, y, w, h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glUseProgram(g_present_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glBindSampler(0, 0);
    glUniform1i(g_present_u_tex, 0);
    static int clampon = -1;
    if (clampon < 0) {
        const char *e = getenv("TKDR_PRESENT_CLAMP");
        clampon = !(e && e[0] == '0');
    }
    if (clampon && texels > 0) {
        glUniform2f(g_present_u_min, 0.5f / (float)texels, 0.5f / (float)texels);
        glUniform2f(g_present_u_max, u1 - 0.5f / (float)texels, v1 - 0.5f / (float)texels);
    } else {
        glUniform2f(g_present_u_min, 0.f, 0.f);
        glUniform2f(g_present_u_max, 1.f, 1.f);
    }
    // the screen's top shows v = 0 for FBOs (PSP row 0 is GL row 0)
    float vt = flip ? 0.f : v1, vb = flip ? v1 : 0.f;
    float q[16] = {-1, -1, 0, vb, 1, -1, u1, vb, -1, 1, 0, vt, 1, 1, u1, vt};
    glBindVertexArray(g_present_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_present_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
}

// Read framebuffer `fb` back (480x272 times the scale, RGBA, top row first); 0 if no FBO.
int glr_read_fb(uint32_t fb, uint32_t *out, int *scale) {
    fb &= 0x0FFFFFF0u;
    for (int k = 0; k < MAX_FBOS; k++)
        if (g_fbos[k].fbo && g_fbos[k].fb == fb) {
            glBindFramebuffer(GL_FRAMEBUFFER, g_fbos[k].fbo);
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glReadPixels(0, 0, 480 * g_scale, 272 * g_scale, GL_RGBA, GL_UNSIGNED_BYTE, out);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            *scale = g_scale;
            return 1;
        }
    return 0;
}

int glr_present(uint32_t fb, int x, int y, int w, int h) {
    fb &= 0x0FFFFFF0u;
    for (int k = 0; k < MAX_FBOS; k++)
        if (g_fbos[k].fbo && g_fbos[k].fb == fb) {
            g_glr_stats.presents++;
            if (g_fbos[k].seq == g_present_seq) g_glr_stats.present_same++;
            else if (g_fbos[k].seq < g_present_seq) g_glr_stats.present_back++;
            g_present_seq = g_fbos[k].seq;
            present_quad(g_fbos[k].color, 480.f / FB_LOGICAL, 272.f / FB_LOGICAL, x, y, w, h, 1, FB_LOGICAL * g_scale);
            return 1;
        }
    return 0;
}

void glr_present_pixels(const uint32_t *px, int w, int h, int x, int y, int vw, int vh) {
    if (!g_present_tex) glGenTextures(1, &g_present_tex);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_present_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (w != g_present_tw || h != g_present_th) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        tex_single_level();
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, w > 480 ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        g_present_tw = w;
        g_present_th = h;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    }
    present_quad(g_present_tex, 1.f, 1.f, x, y, vw, vh, 1, 0);
}
