// Software rasterizer for the PSP GE.
//
// Pipeline: decode vertices -> (skin, morph) -> transform or "through" mode ->
// near-plane clip -> rasterize (triangles, rectangles, lines, points) ->
// texture + texture function -> alpha test -> depth test -> blend -> masks.
// Not yet: lighting, fog, stencil, logic ops, dithering, splines.
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "glr.h"
#include "gpu.h"
#include "t5char.h"
#include "t5stage.h"

static float g_t5_vp[16];
static uint32_t g_t5_last_fb = 0xFFFFFFFFu;
static uint32_t g_3d_note_fb = 0xFFFFFFFFu;
static uint32_t g_t5char_last_fb = 0xFFFFFFFFu;
static int g_t5_draw_new;         // claude-s2 E25b: the T5 stage was just drawn (PSP draw counter restarts)
static uint32_t g_t5_draw_count;  // claude-s2 E25b: frames with the T5 stage

#define R(reg_) (g_ge.cmd[reg_])

static uint32_t g_prims;
uint32_t g_flush_reason[5];  // stats: list end, texture, transfer, targets full, state wrap
uint32_t gpu_stat_prims(void) {
    uint32_t n = g_prims;
    g_prims = 0;
    return n;
}

// ---------------------------------------------------------------- vertices

typedef struct {
    float x, y, z, w;  // clip space (transform) or screen (through)
    float u, v;
    float c[4];  // r g b a, 0..255
} Vtx;

static const uint8_t k_tcsize[4] = {0, 2, 4, 8}, k_tcalign[4] = {0, 1, 2, 4};
static const uint8_t k_colsize[8] = {0, 0, 0, 0, 2, 2, 2, 4}, k_colalign[8] = {0, 0, 0, 0, 2, 2, 2, 4};
static const uint8_t k_nrmsize[4] = {0, 3, 6, 12}, k_nrmalign[4] = {0, 1, 2, 4};
static const uint8_t k_possize[4] = {3, 3, 6, 12}, k_posalign[4] = {1, 1, 2, 4};
static const uint8_t k_wtsize[4] = {0, 1, 2, 4}, k_wtalign[4] = {0, 1, 2, 4};

typedef struct {
    uint32_t vt;
    int tc, col, nrm, pos, wt, nw, nmorph, idx, through;
    int off_wt, off_tc, off_col, off_nrm, off_pos, size;
} VFormat;

static uint32_t align_up(uint32_t v, uint32_t a) { return a > 1 ? (v + a - 1) & ~(a - 1) : v; }

static void vformat(VFormat *f, uint32_t vt) {
    f->vt = vt;
    f->tc = vt & 3;
    f->col = (vt >> 2) & 7;
    f->nrm = (vt >> 5) & 3;
    f->pos = (vt >> 7) & 3;
    f->wt = (vt >> 9) & 3;
    f->idx = (vt >> 11) & 3;
    f->nw = ((vt >> 14) & 7) + 1;
    f->nmorph = ((vt >> 18) & 7) + 1;
    f->through = (vt >> 23) & 1;
    uint32_t s = 0, big = 1;
    if (f->wt) {
        f->off_wt = (int)s;
        s += k_wtsize[f->wt] * (uint32_t)f->nw;
        if (k_wtalign[f->wt] > big) big = k_wtalign[f->wt];
    }
    if (f->tc) {
        s = align_up(s, k_tcalign[f->tc]);
        f->off_tc = (int)s;
        s += k_tcsize[f->tc];
        if (k_tcalign[f->tc] > big) big = k_tcalign[f->tc];
    }
    if (f->col) {
        s = align_up(s, k_colalign[f->col]);
        f->off_col = (int)s;
        s += k_colsize[f->col];
        if (k_colalign[f->col] > big) big = k_colalign[f->col];
    }
    if (f->nrm) {
        s = align_up(s, k_nrmalign[f->nrm]);
        f->off_nrm = (int)s;
        s += k_nrmsize[f->nrm];
        if (k_nrmalign[f->nrm] > big) big = k_nrmalign[f->nrm];
    }
    s = align_up(s, k_posalign[f->pos]);
    f->off_pos = (int)s;
    s += k_possize[f->pos];
    if (k_posalign[f->pos] > big) big = k_posalign[f->pos];
    f->size = (int)align_up(s, big);
}

static inline void rd_vec3(const uint8_t *p, int kind, int through, int is_signed, float *out) {
    switch (kind) {
    case 1: {
        const float s = through ? 1.f : (1.f / 128.f);
        if (is_signed) {
            out[0] = (float)(int8_t)p[0] * s; out[1] = (float)(int8_t)p[1] * s; out[2] = (float)(int8_t)p[2] * s;
        } else {
            out[0] = (float)p[0] * s; out[1] = (float)p[1] * s; out[2] = (float)p[2] * s;
        }
        return;
    }
    case 2: {
        int16_t h[3];
        memcpy(h, p, 6);
        const float s = through ? 1.f : (1.f / 32768.f);
        if (is_signed) {
            out[0] = (float)h[0] * s; out[1] = (float)h[1] * s; out[2] = (float)h[2] * s;
        } else {
            out[0] = (float)(uint16_t)h[0] * s; out[1] = (float)(uint16_t)h[1] * s; out[2] = (float)(uint16_t)h[2] * s;
        }
        return;
    }
    case 3:
        memcpy(out, p, 12);
        return;
    default:
        out[0] = out[1] = out[2] = 0.f;
        return;
    }
}

static inline void rd_vec2_tc(const uint8_t *p, int kind, int through, float *out) {
    switch (kind) {
    case 1: {
        const float s = through ? 1.f : (1.f / 128.f);
        out[0] = (float)p[0] * s; out[1] = (float)p[1] * s;
        return;
    }
    case 2: {
        uint16_t h[2];
        memcpy(h, p, 4);
        const float s = through ? 1.f : (1.f / 32768.f);
        out[0] = (float)h[0] * s; out[1] = (float)h[1] * s;
        return;
    }
    case 3:
        memcpy(out, p, 8);
        return;
    default:
        out[0] = out[1] = 0.f;
        return;
    }
}

static inline void rd_weights(const uint8_t *p, int kind, int nw, float *out) {
    switch (kind) {
    case 1:
        for (int i = 0; i < nw; i++) out[i] = (float)p[i] * (1.f / 128.f);
        return;
    case 2: {
        uint16_t h[8];
        memcpy(h, p, (size_t)nw * 2);
        for (int i = 0; i < nw; i++) out[i] = (float)h[i] * (1.f / 32768.f);
        return;
    }
    case 3:
        memcpy(out, p, (size_t)nw * 4);
        return;
    }
}

static inline void decode_color(const uint8_t *p, int fmt, float *c) {
    if (fmt == 7) {
        uint32_t v;
        memcpy(&v, p, 4);
        c[0] = (float)(v & 0xFF); c[1] = (float)(v >> 8 & 0xFF); c[2] = (float)(v >> 16 & 0xFF); c[3] = (float)(v >> 24);
        return;
    }
    uint16_t v;
    memcpy(&v, p, 2);
    if (fmt == 4) {  // 565
        c[0] = (float)((v & 31) * 255 / 31); c[1] = (float)((v >> 5 & 63) * 255 / 63);
        c[2] = (float)((v >> 11 & 31) * 255 / 31); c[3] = 255.f;
    } else if (fmt == 5) {  // 5551
        c[0] = (float)((v & 31) * 255 / 31); c[1] = (float)((v >> 5 & 31) * 255 / 31);
        c[2] = (float)((v >> 10 & 31) * 255 / 31); c[3] = (v >> 15) ? 255.f : 0.f;
    } else {  // 4444
        c[0] = (float)((v & 15) * 17); c[1] = (float)((v >> 4 & 15) * 17);
        c[2] = (float)((v >> 8 & 15) * 17); c[3] = (float)((v >> 12 & 15) * 17);
    }
}

// 4x3 matrix (column-major, 4 columns of xyz) times point
static inline void mul43(const float *m, const float *p, float *o) {
    for (int i = 0; i < 3; i++) o[i] = m[i] * p[0] + m[3 + i] * p[1] + m[6 + i] * p[2] + m[9 + i];
}

// 4x4 column-major P times 4x3 column-major M -> 4x4 column-major O
static void mul44_43(const float *p, const float *m, float *o) {
    for (int c = 0; c < 3; c++) {
        const float *mc = m + c * 3;
        float *oc = o + c * 4;
        for (int r = 0; r < 4; r++) oc[r] = p[r] * mc[0] + p[4 + r] * mc[1] + p[8 + r] * mc[2];
    }
    const float *mc = m + 9;
    float *oc = o + 12;
    for (int r = 0; r < 4; r++) oc[r] = p[r] * mc[0] + p[4 + r] * mc[1] + p[8 + r] * mc[2] + p[12 + r];
}

static void material_color(float *c) {
    uint32_t amb = R(GE_MATERIALAMBIENT);
    c[0] = (float)(amb & 0xFF); c[1] = (float)(amb >> 8 & 0xFF); c[2] = (float)(amb >> 16 & 0xFF);
    c[3] = (float)(R(GE_MATERIALALPHA) & 0xFF);
}

// ---------------------------------------------------------------- lighting

static inline void rgb24(uint32_t v, float *c) {
    c[0] = (float)(v & 0xFF); c[1] = (float)(v >> 8 & 0xFF); c[2] = (float)(v >> 16 & 0xFF);
}

typedef struct {
    float L[3], H[3], D[3];
    float ka, kb, kc, cutoff, ex;
    float la[3], ld[3], ls[3];
    float la_ma[3], ld_md[3], ls_ms[3];
    uint8_t kind, comp;
} LightOne;

typedef struct {
    LightOne lights[4];
    int nlights, rev_norm, need_wp;
    uint32_t mu;
    float ga[4], spec_exp, base_out[3], base_alpha;
} LightDraw;

typedef struct {
    float vp[16], mvp[16];
    float u_scale, u_off, v_scale, v_off;
    float mat_col[4];
    int lit, need_wp;
    LightDraw ld;
} GeomDraw;

static void light_draw_init(LightDraw *ld, int has_color) {
    // F2.5b: fields a light kind does not use (H, D, attenuation, spot...) must not carry stack
    // garbage: glr_fill_tnl_state copies them into GlrTnlState, whose memcmp dedup then failed.
    memset(ld, 0, sizeof *ld);
    const float inv255 = 1.f / 255.f;
    ld->rev_norm = R(GE_REVERSENORMAL) & 1;
    uint32_t mu = has_color ? (R(GE_MATERIALUPDATE) & 7) : 0;
    ld->mu = mu;
    float ma[4], md[3], ms[3], me[3], ga[4];
    if (!(mu & 1)) { rgb24(R(GE_MATERIALAMBIENT), ma); ma[3] = (float)(R(GE_MATERIALALPHA) & 0xFF); }
    if (!(mu & 2)) rgb24(R(GE_MATERIALDIFFUSE), md);
    if (!(mu & 4)) rgb24(R(GE_MATERIALSPECULAR), ms);
    rgb24(R(GE_MATERIALEMISSIVE), me);
    rgb24(R(GE_AMBIENTCOLOR), ga);
    ga[3] = (float)(R(GE_AMBIENTALPHA) & 0xFF);
    for (int i = 0; i < 4; i++) ld->ga[i] = ga[i] * inv255;
    if (mu & 1) {
        for (int i = 0; i < 3; i++) ld->base_out[i] = me[i];
        ld->base_alpha = 0.f;
    } else {
        for (int i = 0; i < 3; i++) ld->base_out[i] = me[i] + ma[i] * ld->ga[i];
        ld->base_alpha = ma[3] * ld->ga[3];
    }
    ld->spec_exp = ge_float(R(GE_MATERIALSPECULARCOEF));
    ld->nlights = 0;
    ld->need_wp = 0;
    for (int l = 0; l < 4; l++) {
        if (!(R(GE_LIGHTENABLE0 + l) & 1)) continue;
        LightOne *q = &ld->lights[ld->nlights++];
        uint32_t type = R(GE_LIGHTTYPE0 + l);
        q->kind = (uint8_t)(type >> 8 & 3);
        q->comp = (uint8_t)(type & 3);
        q->L[0] = ge_float(R(GE_LX0 + 3 * l));
        q->L[1] = ge_float(R(GE_LX0 + 3 * l + 1));
        q->L[2] = ge_float(R(GE_LX0 + 3 * l + 2));
        if (q->kind == 0) {
            float d = sqrtf(q->L[0] * q->L[0] + q->L[1] * q->L[1] + q->L[2] * q->L[2]);
            if (d > 0.f) {
                float id = 1.f / d;
                q->L[0] *= id; q->L[1] *= id; q->L[2] *= id;
            }
            if (q->comp == 1) {
                float hx = q->L[0], hy = q->L[1], hz = q->L[2] + 1.f;
                float hl = sqrtf(hx * hx + hy * hy + hz * hz);
                if (hl > 0.f) {
                    float ih = 1.f / hl;
                    q->H[0] = hx * ih; q->H[1] = hy * ih; q->H[2] = hz * ih;
                } else {
                    q->H[0] = q->H[1] = q->H[2] = 0.f;
                }
            }
        } else {
            ld->need_wp = 1;
            q->ka = ge_float(R(GE_LKA0 + 3 * l));
            q->kb = ge_float(R(GE_LKA0 + 3 * l + 1));
            q->kc = ge_float(R(GE_LKA0 + 3 * l + 2));
            if (q->kind == 2) {
                float dx = ge_float(R(GE_LDX0 + 3 * l));
                float dy = ge_float(R(GE_LDX0 + 3 * l + 1));
                float dz = ge_float(R(GE_LDX0 + 3 * l + 2));
                float dl = sqrtf(dx * dx + dy * dy + dz * dz);
                if (dl > 0.f) {
                    float id = -1.f / dl;
                    q->D[0] = dx * id; q->D[1] = dy * id; q->D[2] = dz * id;
                } else {
                    q->D[0] = q->D[1] = q->D[2] = 0.f;
                }
                q->cutoff = ge_float(R(GE_LKO0 + l));
                q->ex = ge_float(R(GE_LKS0 + l));
            }
        }
        float la[3], ld_c[3], ls[3];
        rgb24(R(GE_LAC0 + 3 * l), la);
        rgb24(R(GE_LAC0 + 3 * l + 1), ld_c);
        rgb24(R(GE_LAC0 + 3 * l + 2), ls);
        for (int i = 0; i < 3; i++) {
            float lai = la[i] * inv255, ldi = ld_c[i] * inv255, lsi = ls[i] * inv255;
            q->la[i] = lai; q->ld[i] = ldi; q->ls[i] = lsi;
            if (!(mu & 1)) q->la_ma[i] = lai * ma[i];
            if (!(mu & 2)) q->ld_md[i] = ldi * md[i];
            if (!(mu & 4)) q->ls_ms[i] = lsi * ms[i];
        }
    }
}

static void geom_draw_init(GeomDraw *gd, const VFormat *f) {
    gd->u_scale = ge_float(R(GE_TEXSCALEU));
    gd->u_off = ge_float(R(GE_TEXOFFSETU));
    gd->v_scale = ge_float(R(GE_TEXSCALEV));
    gd->v_off = ge_float(R(GE_TEXOFFSETV));
    if (f->col == 0) material_color(gd->mat_col);
    if (f->through) {
        gd->lit = 0;
        gd->need_wp = 0;
        return;
    }
    gd->lit = (R(GE_LIGHTINGENABLE) & 1) != 0;
    if (gd->lit) light_draw_init(&gd->ld, f->col != 0);
    gd->need_wp = gd->lit && gd->ld.need_wp;
    mul44_43(g_ge.proj, g_ge.view, gd->vp);
    if (!f->wt && !gd->need_wp) mul44_43(gd->vp, g_ge.world, gd->mvp);
}

// GE vertex lighting, in world space. col: vertex color (in/out, 0..255).
static void light_vertex(const LightDraw *ld, const float *wp, float *n, float *col) {
    float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (len > 0.f) {
        float ilen = (ld->rev_norm ? -1.f : 1.f) / len;
        n[0] *= ilen; n[1] *= ilen; n[2] *= ilen;
    }
    uint32_t mu = ld->mu;
    float out[3], spec[3] = {0, 0, 0};
    if (mu & 1) {
        for (int i = 0; i < 3; i++) out[i] = ld->base_out[i] + col[i] * ld->ga[i];
    } else {
        for (int i = 0; i < 3; i++) out[i] = ld->base_out[i];
    }
    float alpha = (mu & 1) ? col[3] * ld->ga[3] : ld->base_alpha;
    for (int li = 0; li < ld->nlights; li++) {
        const LightOne *q = &ld->lights[li];
        const float *Lv;
        float Ltmp[3], k = 1.f;
        if (q->kind == 0) {
            Lv = q->L;
        } else {  // point/spot: vector from the vertex to the light
            Ltmp[0] = q->L[0] - wp[0]; Ltmp[1] = q->L[1] - wp[1]; Ltmp[2] = q->L[2] - wp[2];
            float d = sqrtf(Ltmp[0] * Ltmp[0] + Ltmp[1] * Ltmp[1] + Ltmp[2] * Ltmp[2]);
            if (d > 0.f) {
                float id = 1.f / d;
                Ltmp[0] *= id; Ltmp[1] *= id; Ltmp[2] *= id;
            }
            Lv = Ltmp;
            float den = q->ka + q->kb * d + q->kc * d * d;
            float att = den > 0.f ? fminf(1.f / den, 1.f) : 0.f;
            float spot = 1.f;
            if (q->kind == 2) {
                float sd = q->D[0] * Lv[0] + q->D[1] * Lv[1] + q->D[2] * Lv[2];
                spot = sd >= q->cutoff ? powf(fmaxf(sd, 0.f), q->ex) : 0.f;
            }
            k = att * spot;
        }
        float ndotl = n[0] * Lv[0] + n[1] * Lv[1] + n[2] * Lv[2];
        float diff = ndotl > 0.f ? ndotl : 0.f;
        if (q->comp == 2) diff = powf(diff, ld->spec_exp);  // powered diffuse
        for (int i = 0; i < 3; i++) {
            float am = (mu & 1) ? q->la[i] * col[i] : q->la_ma[i];
            float dm = (mu & 2) ? q->ld[i] * col[i] : q->ld_md[i];
            out[i] += k * (am + dm * diff);
        }
        if (q->comp == 1 && ndotl > 0.f) {  // specular, viewer along +z
            float ndoth;
            if (q->kind == 0) {
                ndoth = n[0] * q->H[0] + n[1] * q->H[1] + n[2] * q->H[2];
            } else {
                float hx = Lv[0], hy = Lv[1], hz = Lv[2] + 1.f;
                float hl = sqrtf(hx * hx + hy * hy + hz * hz);
                ndoth = hl > 0.f ? (n[0] * hx + n[1] * hy + n[2] * hz) / hl : 0.f;
            }
            float sp = ndoth > 0.f ? powf(ndoth, ld->spec_exp) : 0.f;
            for (int i = 0; i < 3; i++) spec[i] += k * ((mu & 4) ? q->ls[i] * col[i] : q->ls_ms[i]) * sp;
        }
    }
    for (int i = 0; i < 3; i++) {
        float v = out[i] + spec[i];
        col[i] = v > 255.f ? 255.f : v;
    }
    col[3] = alpha > 255.f ? 255.f : alpha;
}

static inline void decode_vertex(const VFormat *f, const GeomDraw *gd, uint32_t base, Vtx *out) {
    float pos[3], tc[2] = {0}, col[4], w[8], nrm[3] = {0};
    int have_col = f->col != 0;
    int pos_signed = f->pos != 1 || !f->through;
    if (f->nmorph == 1) {
        const uint8_t *vp = host(base);
        rd_vec3(vp + f->off_pos, f->pos, f->through, pos_signed, pos);
        if (f->tc) rd_vec2_tc(vp + f->off_tc, f->tc, f->through, tc);
        if (have_col) decode_color(vp + f->off_col, f->col, col);
        else memcpy(col, gd->mat_col, sizeof col);
        if (f->wt) rd_weights(vp + f->off_wt, f->wt, f->nw, w);
        if (f->nrm && gd->lit) rd_vec3(vp + f->off_nrm, f->nrm, 0, 1, nrm);
    } else {
        pos[0] = pos[1] = pos[2] = 0.f;
        memset(col, 0, sizeof col);
        memset(w, 0, sizeof w);
        // morphing: blend every component of the morph targets
        for (int m = 0; m < f->nmorph; m++) {
            const uint8_t *vp = host(base + (uint32_t)(m * f->size));
            float k = g_ge.morph[m];
            float p[3];
            rd_vec3(vp + f->off_pos, f->pos, f->through, pos_signed, p);
            for (int i = 0; i < 3; i++) pos[i] += k * p[i];
            if (f->tc) {
                float t[2];
                rd_vec2_tc(vp + f->off_tc, f->tc, f->through, t);
                tc[0] += k * t[0]; tc[1] += k * t[1];
            }
            if (have_col) {
                float c[4];
                decode_color(vp + f->off_col, f->col, c);
                for (int i = 0; i < 4; i++) col[i] += k * c[i];
            }
            if (f->wt) {
                float wm[8];
                rd_weights(vp + f->off_wt, f->wt, f->nw, wm);
                for (int i = 0; i < f->nw; i++) w[i] += k * wm[i];
            }
            if (f->nrm && gd->lit) {
                float nm[3];
                rd_vec3(vp + f->off_nrm, f->nrm, 0, 1, nm);
                for (int i = 0; i < 3; i++) nrm[i] += k * nm[i];
            }
        }
        if (!have_col) memcpy(col, gd->mat_col, sizeof col);
    }
    if (f->through && f->pos == 2) pos[2] = (float)(uint16_t)(int16_t)pos[2];  // z is unsigned

    if (f->through) {
        out->x = pos[0]; out->y = pos[1]; out->z = pos[2]; out->w = 1.f;
        out->u = tc[0]; out->v = tc[1];
    } else {
        if (!f->wt && !gd->need_wp) {
            if (gd->lit) {
                const float *m = g_ge.world;
                float wn[3] = {
                    m[0] * nrm[0] + m[3] * nrm[1] + m[6] * nrm[2],
                    m[1] * nrm[0] + m[4] * nrm[1] + m[7] * nrm[2],
                    m[2] * nrm[0] + m[5] * nrm[1] + m[8] * nrm[2],
                };
                light_vertex(&gd->ld, NULL, wn, col);
            }
            const float *p = gd->mvp;
            out->x = p[0] * pos[0] + p[4] * pos[1] + p[8] * pos[2] + p[12];
            out->y = p[1] * pos[0] + p[5] * pos[1] + p[9] * pos[2] + p[13];
            out->z = p[2] * pos[0] + p[6] * pos[1] + p[10] * pos[2] + p[14];
            out->w = p[3] * pos[0] + p[7] * pos[1] + p[11] * pos[2] + p[15];
        } else {
            float wp[3], wn[3] = {0, 0, 0}, mn[3] = {nrm[0], nrm[1], nrm[2]};
            if (f->wt) {  // skinning: weighted sum of bone transforms
                wp[0] = wp[1] = wp[2] = 0.f;
                float sn[3] = {0, 0, 0};
                for (int i = 0; i < f->nw; i++) {
                    float wi = w[i];
                    if (wi == 0.f) continue;
                    float t[3];
                    mul43(g_ge.bone[i], pos, t);
                    for (int j = 0; j < 3; j++) wp[j] += wi * t[j];
                    if (gd->lit) {
                        const float *b = g_ge.bone[i];
                        for (int j = 0; j < 3; j++) sn[j] += wi * (b[j] * nrm[0] + b[3 + j] * nrm[1] + b[6 + j] * nrm[2]);
                    }
                }
                float t[3] = {wp[0], wp[1], wp[2]};
                mul43(g_ge.world, t, wp);
                memcpy(mn, sn, sizeof mn);
            } else {
                mul43(g_ge.world, pos, wp);
            }
            if (gd->lit) {
                const float *m = g_ge.world;
                for (int j = 0; j < 3; j++) wn[j] = m[j] * mn[0] + m[3 + j] * mn[1] + m[6 + j] * mn[2];
                light_vertex(&gd->ld, wp, wn, col);
            }
            const float *p = gd->vp;
            out->x = p[0] * wp[0] + p[4] * wp[1] + p[8] * wp[2] + p[12];
            out->y = p[1] * wp[0] + p[5] * wp[1] + p[9] * wp[2] + p[13];
            out->z = p[2] * wp[0] + p[6] * wp[1] + p[10] * wp[2] + p[14];
            out->w = p[3] * wp[0] + p[7] * wp[1] + p[11] * wp[2] + p[15];
        }
        // texture coordinates: scale/offset (texmapmode 0); others not yet
        out->u = tc[0] * gd->u_scale + gd->u_off;
        out->v = tc[1] * gd->v_scale + gd->v_off;
    }
    memcpy(out->c, col, sizeof col);
}

// ---------------------------------------------------------------- screen mapping

typedef struct {
    float x, y, z;  // screen pixels, depth 0..65535
    float iw;  // 1/w for perspective correction
    float u, v;  // divided by w (transform mode)
    float c[4];  // divided by w
} SVtx;

static void to_screen(const Vtx *v, SVtx *s, int through, int scale) {
    if (through) {
        s->x = v->x * (float)scale; s->y = v->y * (float)scale; s->z = v->z; s->iw = 1.f;
        s->u = v->u; s->v = v->v;
        memcpy(s->c, v->c, sizeof s->c);
        return;
    }
    float iw = 1.f / v->w;
    float ox = (float)(R(GE_OFFSETX) & 0xFFFF) / 16.f, oy = (float)(R(GE_OFFSETY) & 0xFFFF) / 16.f;
    s->x = v->x * iw * ge_float(R(GE_VIEWPORTXSCALE)) + ge_float(R(GE_VIEWPORTXCENTER)) - ox;
    s->y = v->y * iw * ge_float(R(GE_VIEWPORTYSCALE)) + ge_float(R(GE_VIEWPORTYCENTER)) - oy;
    s->x *= (float)scale;
    s->y *= (float)scale;
    s->z = v->z * iw * ge_float(R(GE_VIEWPORTZSCALE)) + ge_float(R(GE_VIEWPORTZCENTER));
    s->iw = iw;
    s->u = v->u * iw;
    s->v = v->v * iw;
    for (int i = 0; i < 4; i++) s->c[i] = v->c[i] * iw;
}

// ---------------------------------------------------------------- framebuffer

typedef struct {
    uint32_t fb, fb_stride, fb_fmt, zb, zb_stride;
    int sx1, sy1, sx2, sy2;  // scissor, inclusive (in drawing pixels: scaled with `scale`)
    int scale;               // internal resolution multiplier for this target
    int mshift;              // log2(scale) when it is a power of two, else -1
    uint32_t *scol;          // scaled color surface (decoded RGBA, quantized to fb_fmt), or NULL
    uint16_t *sz;            // scaled depth surface, or NULL
    uint8_t *cmark, *zmark;  // drawn-pixel marks (guest resolution) of those surfaces
    int sw;                  // row length of scol/sz in pixels
} Target;

static void target(Target *t) {
    t->fb = 0x04000000u | (R(GE_FRAMEBUFPTR) & 0xFFFFF0u);
    t->fb_stride = R(GE_FRAMEBUFWIDTH) & 0x7FC;
    t->fb_fmt = R(GE_FRAMEBUFPIXFORMAT) & 3;
    t->zb = 0x04000000u | (R(GE_ZBUFPTR) & 0xFFFFF0u);
    t->zb_stride = R(GE_ZBUFWIDTH) & 0x7FC;
    t->sx1 = (int)(R(GE_SCISSOR1) & 0x3FF);
    t->sy1 = (int)(R(GE_SCISSOR1) >> 10 & 0x3FF);
    t->sx2 = (int)(R(GE_SCISSOR2) & 0x3FF);
    t->sy2 = (int)(R(GE_SCISSOR2) >> 10 & 0x3FF);
    t->scale = 1;
    t->mshift = 0;
    t->scol = NULL;
    t->sz = NULL;
    t->cmark = t->zmark = NULL;
    t->sw = 0;
}

static uint32_t fb_decode16(uint32_t v, uint32_t fmt) {
    uint32_t r, g, b, al;
    switch (fmt) {
    case 0: r = (v & 31) << 3 | (v & 31) >> 2; g = (v >> 5 & 63) << 2 | (v >> 5 & 63) >> 4;
            b = (v >> 11 & 31) << 3 | (v >> 11 & 31) >> 2; al = 0; break;
    case 1: r = (v & 31) << 3 | (v & 31) >> 2; g = (v >> 5 & 31) << 3 | (v >> 5 & 31) >> 2;
            b = (v >> 10 & 31) << 3 | (v >> 10 & 31) >> 2; al = (v >> 15) ? 255 : 0; break;
    default: r = (v & 15) * 17; g = (v >> 4 & 15) * 17; b = (v >> 8 & 15) * 17; al = (v >> 12) * 17; break;
    }
    return r | g << 8 | b << 16 | al << 24;
}

static uint32_t fb_encode16(uint32_t c, uint32_t fmt) {
    uint32_t r = c & 0xFF, g = c >> 8 & 0xFF, b = c >> 16 & 0xFF, al = c >> 24;
    switch (fmt) {
    case 0: return r >> 3 | (g >> 2) << 5 | (b >> 3) << 11;
    case 1: return r >> 3 | (g >> 3) << 5 | (b >> 3) << 10 | (al >= 0x80 ? 0x8000u : 0u);
    default: return r >> 4 | (g >> 4) << 4 | (b >> 4) << 8 | (al >> 4) << 12;
    }
}

// fb_decode16(fb_encode16(c)), with masks: what a 16-bit pixel can hold.
static inline uint32_t fb_quantize(uint32_t c, uint32_t fmt) {
    switch (fmt) {
    case 0: {  // 565, no alpha
        uint32_t rb = c & 0xF800F8u, g = c & 0xFC00u;
        return rb | (rb >> 5 & 0x070007u) | g | (g >> 6 & 0x300u);
    }
    case 1: {  // 5551
        uint32_t rgb = c & 0xF8F8F8u;
        return rgb | (rgb >> 5 & 0x070707u) | ((c & 0x80000000u) ? 0xFF000000u : 0u);
    }
    default: {  // 4444
        uint32_t v = c & 0xF0F0F0F0u;
        return v | v >> 4;
    }
    }
}

static uint32_t fb_read(const Target *t, int x, int y) {
    uint32_t a = t->fb + (uint32_t)(y * (int)t->fb_stride + x) * (t->fb_fmt == 3 ? 4 : 2);
    if (t->fb_fmt == 3) return mem_r32(a);
    return fb_decode16(mem_r16(a), t->fb_fmt);
}

static void fb_write(const Target *t, int x, int y, uint32_t c, uint32_t mask) {
    uint32_t a = t->fb + (uint32_t)(y * (int)t->fb_stride + x) * (t->fb_fmt == 3 ? 4 : 2);
    if (t->fb_fmt == 3) {
        if (mask) c = (c & ~mask) | (mem_r32(a) & mask);
        mem_w32(a, c);
        return;
    }
    uint32_t v = fb_encode16(c, t->fb_fmt);
    if (mask) {
        uint32_t old = mem_r16(a), m16;
        switch (t->fb_fmt) {
        case 0: m16 = (mask & 0xF8 ? 0x1F : 0) | (mask & 0xFC00 ? 0x7E0 : 0) | (mask & 0xF80000 ? 0xF800 : 0); break;
        case 1: m16 = (mask & 0xF8 ? 0x1F : 0) | (mask & 0xF800 ? 0x3E0 : 0) | (mask & 0xF80000 ? 0x7C00 : 0) |
                      (mask & 0x80000000u ? 0x8000 : 0); break;
        default: m16 = (mask & 0xF0 ? 0xF : 0) | (mask & 0xF000 ? 0xF0 : 0) | (mask & 0xF00000 ? 0xF00 : 0) |
                       (mask & 0xF0000000u ? 0xF000 : 0); break;
        }
        v = (v & ~m16) | (old & m16);
    }
    mem_w16(a, (uint16_t)v);
}

// ---------------------------------------------------------------- internal resolution
// With a render scale N > 1, color and depth targets are drawn into host-side
// surfaces N times larger than the PSP's. Guest VRAM is kept coherent: when a
// display list ends, or before something else reads the target (a texture, a
// block transfer), the surface is downsampled into VRAM ("resolve"). If VRAM
// changed behind our back (CPU writes, transfers, 1x drawing) the surface is
// rebuilt from it before the next draw, detected by hashing.

#define MAX_SURFS 12
#define SURF_MAX_ROWS 512
typedef struct {
    uint32_t addr, stride, fmt;  // fmt 0..3 color, 4 depth
    int rows, scale;              // guest rows covered
    void *pix;                    // uint32_t (color) or uint16_t (depth), (stride*scale) x (rows*scale)
    uint8_t *mark;                // guest pixels drawn since the last resolve (stride x rows)
    int dirty_lo, dirty_hi;       // guest rows drawn since the last resolve (lo > hi: clean)
    int verified;                 // VRAM known to match the surface since the last resolve
    uint64_t vram_hash;           // hash of the guest rows after the last resolve
    uint32_t last_use;
} Surf;

static Surf g_surfs[MAX_SURFS];
static int g_scale = 1, g_scale_req = 0;
static uint32_t g_surf_tick;
static pthread_mutex_t g_surf_lock = PTHREAD_MUTEX_INITIALIZER;  // vs. the frontend's scanout

static uint64_t hash_bytes(const uint8_t *p, size_t n);
static int g_band_shift = 3;  // raster band strip height: 8 rows at 1x, 16 at 2-3x, 32 at 4x

// GPU renderer: wanted (setting), available (a GL context runs glr_execute).
// Switched at the end of a display list (gpu_resolve_all), a safe point.
static volatile int g_gpu_pref = 1, g_gpu_avail;
static void glr_switched(void);
void gpu_set_gpu_renderer(int on) { g_gpu_pref = on != 0; }
int gpu_renderer_wanted(void) { return g_gpu_pref; }
void gpu_glr_available(int on) { g_gpu_avail = on != 0; }

void gpu_set_render_scale(int n) { g_scale_req = n < 1 ? 1 : n > 4 ? 4 : n; }
int gpu_render_scale(void) { return g_scale_req ? g_scale_req : g_scale; }

static uint32_t surf_bpp(const Surf *f) { return f->fmt == 3 ? 4 : 2; }
static uint32_t surf_bytes(const Surf *f) { return f->stride * (uint32_t)f->rows * surf_bpp(f); }

static uint64_t surf_vram_hash(const Surf *f) {
    if ((f->addr & 0x1FFFFFFF) + surf_bytes(f) > GUEST_MEM_SIZE) return 0;
    return hash_bytes(host(f->addr), surf_bytes(f));
}

// Surface <- VRAM (nearest).
static void surf_upload(Surf *f) {
    int S = f->scale, sw = (int)f->stride * S;
    for (int y = 0; y < f->rows; y++)
        for (int x = 0; x < (int)f->stride; x++) {
            uint32_t a = f->addr + (uint32_t)(y * (int)f->stride + x) * surf_bpp(f);
            if (f->fmt == 4) {
                uint16_t z = mem_r16(a);
                uint16_t *d = (uint16_t *)f->pix + (y * S) * sw + x * S;
                for (int j = 0; j < S; j++)
                    for (int i = 0; i < S; i++) d[j * sw + i] = z;
            } else {
                uint32_t c = f->fmt == 3 ? mem_r32(a) : fb_decode16(mem_r16(a), f->fmt);
                uint32_t *d = (uint32_t *)f->pix + (y * S) * sw + x * S;
                for (int j = 0; j < S; j++)
                    for (int i = 0; i < S; i++) d[j * sw + i] = c;
            }
        }
    f->verified = 1;
    f->vram_hash = surf_vram_hash(f);
}

// VRAM <- surface (box filter) for the rows drawn since the last resolve.
static void surf_resolve(Surf *f) {
    if (f->dirty_lo > f->dirty_hi) return;
    int S = f->scale, sw = (int)f->stride * S, n = S * S;
    int lo = f->dirty_lo, hi = f->dirty_hi < f->rows - 1 ? f->dirty_hi : f->rows - 1;
    // only pixels actually drawn: the CPU may have put other data in the rest meanwhile
    for (int y = lo; y <= hi; y++)
        for (int x = 0; x < (int)f->stride; x++) {
            uint8_t *m = &f->mark[y * (int)f->stride + x];
            if (!*m) continue;
            *m = 0;
            uint32_t a = f->addr + (uint32_t)(y * (int)f->stride + x) * surf_bpp(f);
            if (f->fmt == 4) {
                mem_w16(a, ((uint16_t *)f->pix)[(y * S) * sw + x * S]);
                continue;
            }
            const uint32_t *src = (const uint32_t *)f->pix + (y * S) * sw + x * S;
            uint32_t acc[4] = {0, 0, 0, 0};
            for (int j = 0; j < S; j++)
                for (int i = 0; i < S; i++) {
                    uint32_t c = src[j * sw + i];
                    acc[0] += c & 0xFF; acc[1] += c >> 8 & 0xFF; acc[2] += c >> 16 & 0xFF; acc[3] += c >> 24;
                }
            uint32_t c = (acc[0] / n) | (acc[1] / n) << 8 | (acc[2] / n) << 16 | (acc[3] / n) << 24;
            if (f->fmt == 3) mem_w32(a, c);
            else mem_w16(a, (uint16_t)fb_encode16(c, f->fmt));
        }
    f->dirty_lo = 1 << 30;
    f->dirty_hi = -1;
    f->vram_hash = surf_vram_hash(f);
    f->verified = 0;  // check VRAM again before the next draw
}

static void surf_drop(Surf *f) {
    surf_resolve(f);
    free(f->pix);
    free(f->mark);
    memset(f, 0, sizeof *f);
}

// Resolve every surface overlapping [lo, hi) (something is about to read it).
static void surf_resolve_range(uint32_t lo, uint32_t hi) {
    lo &= 0x1FFFFFFF;
    hi &= 0x1FFFFFFF;
    for (int k = 0; k < MAX_SURFS; k++) {
        Surf *f = &g_surfs[k];
        uint32_t a = f->addr & 0x1FFFFFFF;
        if (f->pix && f->dirty_lo <= f->dirty_hi && lo < a + surf_bytes(f) && a < hi) {
            raster_flush();
            pthread_mutex_lock(&g_surf_lock);
            surf_resolve(f);
            pthread_mutex_unlock(&g_surf_lock);
        }
    }
}

// VRAM in [lo, hi) is about to be written by something other than the
// rasterizer: put pending pixels there first so the write lands on top.
static void surf_vram_written(uint32_t lo, uint32_t hi, const void *except) {
    surf_resolve_range(lo, hi);
    lo &= 0x1FFFFFFF;
    hi &= 0x1FFFFFFF;
    for (int k = 0; k < MAX_SURFS; k++) {
        Surf *f = &g_surfs[k];
        uint32_t a = f->addr & 0x1FFFFFFF;
        if (f->pix && f != except && lo < a + surf_bytes(f) && a < hi) f->verified = 0;
    }
}

// The color surface holding guest pixel (x, y) of a buffer at addr/stride, or NULL.
static Surf *surf_at(uint32_t addr, uint32_t stride, uint32_t bpp, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                     int *sx, int *sy) {
    uint32_t a0 = (addr & 0x1FFFFFFF) + (y * stride + x) * bpp;
    for (int k = 0; k < MAX_SURFS; k++) {
        Surf *f = &g_surfs[k];
        if (!f->pix || f->fmt == 4 || f->stride != stride || surf_bpp(f) != bpp) continue;
        uint32_t fa = f->addr & 0x1FFFFFFF;
        if (a0 < fa || (a0 - fa) % bpp) continue;
        uint32_t off = (a0 - fa) / bpp, ry = off / stride, rx = off % stride;
        if (rx + w > stride || ry + h > (uint32_t)f->rows) continue;
        *sx = (int)rx;
        *sy = (int)ry;
        return f;
    }
    return NULL;
}

// Block transfer into a surface (already done in VRAM): apply it to the surface
// too, at full resolution when the source is a surface, instead of letting the
// whole surface be rebuilt from VRAM. Returns 1 if handled.
static Surf *g_transfer_target;  // the surface surf_transfer updated

static int surf_transfer(uint32_t src, uint32_t sstride, uint32_t sx, uint32_t sy, uint32_t dst, uint32_t dstride,
                         uint32_t dx, uint32_t dy, uint32_t w, uint32_t h, uint32_t bpp) {
    int fx, fy, gx, gy;
    Surf *d = surf_at(dst, dstride, bpp, dx, dy, w, h, &fx, &fy);
    g_transfer_target = d;
    if (!d) return 0;
    Surf *sf = surf_at(src, sstride, bpp, sx, sy, w, h, &gx, &gy);
    if (sf && (sf->scale != d->scale || sf->fmt != d->fmt)) sf = NULL;
    int S = d->scale, dw = (int)d->stride * S;
    pthread_mutex_lock(&g_surf_lock);
    if (sf) {
        int sw = (int)sf->stride * S;
        for (int y = 0; y < (int)h * S; y++)
            memmove((uint32_t *)d->pix + (fy * S + y) * dw + fx * S, (uint32_t *)sf->pix + (gy * S + y) * sw + gx * S,
                    (size_t)w * (size_t)S * 4);
    } else {
        for (int y = 0; y < (int)h; y++)
            for (int x = 0; x < (int)w; x++) {
                uint32_t a = d->addr + (uint32_t)((fy + y) * (int)d->stride + fx + x) * bpp;
                uint32_t c = d->fmt == 3 ? mem_r32(a) : fb_decode16(mem_r16(a), d->fmt);
                uint32_t *o = (uint32_t *)d->pix + ((fy + y) * S) * dw + (fx + x) * S;
                for (int j = 0; j < S; j++)
                    for (int i = 0; i < S; i++) o[j * dw + i] = c;
            }
    }
    if (d->verified) d->vram_hash = surf_vram_hash(d);  // still in sync
    pthread_mutex_unlock(&g_surf_lock);
    return 1;
}

// End of a display list: make VRAM match what was drawn. Also applies a
// pending scale change. Called on the GPU thread with the queue drained.
void gpu_resolve_all(void) {
    int want = g_gpu_pref && g_gpu_avail && !getenv("HEADLESS");
    if (want != g_glr_active) {
        g_glr_active = want;
        glr_switched();
        fprintf(stderr, "renderer: %s\n", want ? "GPU" : "software");
    }
    pthread_mutex_lock(&g_surf_lock);
    if (g_scale_req && g_scale_req != g_scale) {
        for (int k = 0; k < MAX_SURFS; k++)
            if (g_surfs[k].pix) surf_drop(&g_surfs[k]);
        g_scale = g_scale_req;
        g_band_shift = g_scale >= 4 ? 5 : g_scale >= 2 ? 4 : 3;  // the queue is drained here
        fprintf(stderr, "render scale %dx\n", g_scale);
    }
    g_scale_req = 0;
    for (int k = 0; k < MAX_SURFS; k++)
        if (g_surfs[k].pix) surf_resolve(&g_surfs[k]);
    pthread_mutex_unlock(&g_surf_lock);
}

// The surface for (addr, stride, fmt) with at least `rows` rows; may flush.
static Surf *surf_get(uint32_t addr, uint32_t stride, uint32_t fmt, int rows) {
    rows = rows <= 272 ? 272 : (rows + 15) & ~15;
    uint32_t bpp = fmt == 3 ? 4 : 2;
    uint32_t lo = addr & 0x1FFFFFFF, hi = lo + stride * (uint32_t)rows * bpp;
    Surf *hit = NULL, *free_slot = NULL, *lru = NULL;
    for (int k = 0; k < MAX_SURFS; k++) {
        Surf *f = &g_surfs[k];
        if (!f->pix) {
            if (!free_slot) free_slot = f;
            continue;
        }
        if (f->addr == addr && f->stride == stride && f->fmt == fmt && f->rows >= rows && f->scale == g_scale) {
            hit = f;
            continue;
        }
        if (!lru || f->last_use < lru->last_use) lru = f;
    }
    // anything else covering the same memory goes (VRAM keeps its pixels)
    for (int k = 0; k < MAX_SURFS; k++) {
        Surf *f = &g_surfs[k];
        uint32_t a = f->addr & 0x1FFFFFFF;
        if (f->pix && f != hit && lo < a + surf_bytes(f) && a < hi) {
            raster_flush();
            pthread_mutex_lock(&g_surf_lock);
            surf_drop(f);
            pthread_mutex_unlock(&g_surf_lock);
            if (!free_slot) free_slot = f;
        }
    }
    if (hit) {
        if (!hit->verified) {
            if (surf_vram_hash(hit) != hit->vram_hash) {
                raster_flush();
                pthread_mutex_lock(&g_surf_lock);
                surf_upload(hit);
                pthread_mutex_unlock(&g_surf_lock);
            }
            hit->verified = 1;
        }
        hit->last_use = ++g_surf_tick;
        return hit;
    }
    Surf *f = free_slot;
    if (!f) {
        raster_flush();
        pthread_mutex_lock(&g_surf_lock);
        surf_drop(lru);
        pthread_mutex_unlock(&g_surf_lock);
        f = lru;
    }
    size_t n = (size_t)stride * (size_t)g_scale * (size_t)rows * (size_t)g_scale;
    void *pix = malloc(n * (fmt == 4 ? 2 : 4));
    uint8_t *mark = calloc((size_t)stride * (size_t)rows, 1);
    if (!pix || !mark) {
        free(pix);
        free(mark);
        return NULL;
    }
    pthread_mutex_lock(&g_surf_lock);
    *f = (Surf){.addr = addr, .stride = stride, .fmt = fmt, .rows = rows, .scale = g_scale, .pix = pix, .mark = mark,
                .dirty_lo = 1 << 30, .dirty_hi = -1, .last_use = ++g_surf_tick};
    surf_upload(f);
    pthread_mutex_unlock(&g_surf_lock);
    return f;
}

// Attach scaled surfaces to a target about to be drawn (GPU thread).
static void target_scale(Target *t, int uses_depth) {
    if (g_scale <= 1 || g_glr_active || t->fb_stride == 0 || t->sy2 >= SURF_MAX_ROWS) return;
    int rows = t->sy2 + 1;
    Surf *c = surf_get(t->fb, t->fb_stride, t->fb_fmt, rows);
    if (!c) return;
    Surf *z = NULL;
    if (uses_depth && t->zb_stride) {
        z = surf_get(t->zb, t->zb_stride, 4, rows);
        if (!z || t->zb_stride != t->fb_stride) return;  // keep it simple: one row length
    }
    // surf_get may have dropped c while making room for z
    if (c->addr != t->fb || c->fmt != t->fb_fmt || !c->pix) return;
    int S = g_scale;
    t->scale = S;
    t->mshift = S == 2 ? 1 : S == 4 ? 2 : -1;
    t->scol = (uint32_t *)c->pix;
    t->sz = z ? (uint16_t *)z->pix : NULL;
    t->cmark = c->mark;
    t->zmark = z ? z->mark : NULL;
    t->sw = (int)t->fb_stride * S;
    t->sx1 *= S;
    t->sy1 *= S;
    t->sx2 = (t->sx2 + 1) * S - 1;
    t->sy2 = (t->sy2 + 1) * S - 1;
    // the surfaces end where the buffer does (VRAM would wrap; we must not overrun)
    if (t->sx2 > (int)t->fb_stride * S - 1) t->sx2 = (int)t->fb_stride * S - 1;
    if (t->sy2 > c->rows * S - 1) t->sy2 = c->rows * S - 1;
    if (z && t->sy2 > z->rows * S - 1) t->sy2 = z->rows * S - 1;
    int lo = t->sy1 / S, hi = t->sy2 / S;
    if (lo < c->dirty_lo) c->dirty_lo = lo;
    if (hi > c->dirty_hi) c->dirty_hi = hi;
    if (z) {
        if (lo < z->dirty_lo) z->dirty_lo = lo;
        if (hi > z->dirty_hi) z->dirty_hi = hi;
    }
}

// Frontend: copy the displayed framebuffer at full internal resolution if a
// surface for it is in sync with VRAM. Returns the scale used (0: none).
int gpu_scanout_scaled(uint32_t addr, uint32_t stride, uint32_t fmt, uint32_t *out, int max_scale) {
    int got = 0;
    pthread_mutex_lock(&g_surf_lock);
    for (int k = 0; k < MAX_SURFS && !got; k++) {
        Surf *f = &g_surfs[k];
        if (!f->pix || f->addr != addr || f->stride != stride || f->fmt != fmt || f->scale > max_scale) continue;
        if (f->rows < 272 || surf_vram_hash(f) != f->vram_hash) break;
        int S = f->scale, sw = (int)stride * S;
        for (int y = 0; y < 272 * S; y++) {
            const uint32_t *src = (const uint32_t *)f->pix + y * sw;
            uint32_t *dst = out + y * 480 * S;
            for (int x = 0; x < 480 * S; x++) dst[x] = src[x] | 0xFF000000u;
        }
        got = S;
    }
    pthread_mutex_unlock(&g_surf_lock);
    return got;
}

// ---------------------------------------------------------------- textures

typedef struct {
    const uint32_t *pix;  // decoded RGBA8888 texels (texture cache)
    int pw, ph;           // size of pix: w x h, or larger for a replacement
    uint32_t serial;      // identifies these texels (GPU renderer cache)
    int rep;              // A4b (GPU renderer): HD replacement (texrep_glr_upload) drawn instead, if in memory
    uint32_t rep_serial;  // its GL texture
    float psx, psy;       // pw / w, ph / h
    int enabled, fmt, swizzle, w, h, stride, clamp_u, clamp_v, linear, func, rgba, dbl;
    uint32_t addr;
    float env[3];
    int clut_fmt, clut_shift, clut_mask, clut_off;
    uint32_t fbo_fb;      // F2.9 (GPU renderer): the texture lies in this framebuffer's FBO, sample it there
    float fbo_rect[4];    // texture window inside the FBO (normalized): scale u, v, offset u, v
} TexState;

static void tex_state(TexState *t) {
    t->enabled = R(GE_TEXTUREMAPENABLE) & 1;
    if (!t->enabled) return;
    t->fmt = (int)(R(GE_TEXFORMAT) & 0xF);
    t->swizzle = R(GE_TEXMODE) & 1;
    t->w = 1 << (R(GE_TEXSIZE0) & 0xF);
    t->h = 1 << (R(GE_TEXSIZE0) >> 8 & 0xF);
    t->stride = (int)(R(GE_TEXBUFWIDTH0) & 0x7FF);
    t->addr = (R(GE_TEXADDR0) & 0xFFFFF0u) | ((R(GE_TEXBUFWIDTH0) << 8) & 0x0F000000u);
    t->clamp_u = R(GE_TEXWRAP) & 1;
    t->clamp_v = R(GE_TEXWRAP) >> 8 & 1;
    t->linear = (R(GE_TEXFILTER) >> 8) & 1;
    t->func = (int)(R(GE_TEXFUNC) & 7);
    t->rgba = R(GE_TEXFUNC) >> 8 & 1;
    t->dbl = R(GE_TEXFUNC) >> 16 & 1;
    uint32_t env = R(GE_TEXENVCOLOR);
    t->env[0] = (float)(env & 0xFF); t->env[1] = (float)(env >> 8 & 0xFF); t->env[2] = (float)(env >> 16 & 0xFF);
    uint32_t cf = R(GE_CLUTFORMAT);
    t->clut_fmt = (int)(cf & 3);
    t->clut_shift = (int)(cf >> 2 & 0x1F);
    t->clut_mask = (int)(cf >> 8 & 0xFF);
    t->clut_off = (int)((cf >> 16 & 0x1F) << 4);
}

static uint32_t c16_to_32(uint32_t v, int fmt) {
    uint32_t r, g, b, a;
    switch (fmt) {
    case 0: r = (v & 31) << 3 | (v & 31) >> 2; g = (v >> 5 & 63) << 2 | (v >> 5 & 63) >> 4;
            b = (v >> 11 & 31) << 3 | (v >> 11 & 31) >> 2; a = 255; break;
    case 1: r = (v & 31) << 3 | (v & 31) >> 2; g = (v >> 5 & 31) << 3 | (v >> 5 & 31) >> 2;
            b = (v >> 10 & 31) << 3 | (v >> 10 & 31) >> 2; a = (v >> 15) ? 255 : 0; break;
    default: r = (v & 15) * 17; g = (v >> 4 & 15) * 17; b = (v >> 8 & 15) * 17; a = (v >> 12) * 17; break;
    }
    return r | g << 8 | b << 16 | a << 24;
}

static uint32_t clut_lookup(const TexState *t, uint32_t idx) {
    idx = ((idx >> t->clut_shift) & (uint32_t)t->clut_mask) | (uint32_t)t->clut_off;
    if (t->clut_fmt == 3) return g_ge.clut[idx & 255];
    const uint16_t *c16 = (const uint16_t *)g_ge.clut;
    return c16_to_32(c16[idx & 511], t->clut_fmt);
}

// Byte address of texel (x, y) for a texture with `bpp_bits` bits per texel.
static uint32_t texel_addr(const TexState *t, int x, int y, int bpp_bits) {
    uint32_t row_bytes = (uint32_t)t->stride * (uint32_t)bpp_bits / 8;
    uint32_t xb = (uint32_t)x * (uint32_t)bpp_bits / 8;
    if (!t->swizzle) return t->addr + (uint32_t)y * row_bytes + xb;
    // swizzled: 16-byte x 8-row blocks laid out linearly
    uint32_t blocks_per_row = row_bytes / 16;
    uint32_t block = ((uint32_t)y / 8) * blocks_per_row + xb / 16;
    return t->addr + block * 128 + ((uint32_t)y % 8) * 16 + xb % 16;
}

static uint32_t dxt_color(uint32_t a, int x, int y, int alpha_mode);

static uint32_t fetch(const TexState *t, int x, int y) {
    switch (t->fmt) {
    case 0: case 1: case 2: return c16_to_32(mem_r16(texel_addr(t, x, y, 16)), t->fmt);
    case 3: return mem_r32(texel_addr(t, x, y, 32));
    case 4: {
        uint8_t b = mem_r8(texel_addr(t, x, y, 4));
        return clut_lookup(t, (x & 1) ? b >> 4 : b & 15);
    }
    case 5: return clut_lookup(t, mem_r8(texel_addr(t, x, y, 8)));
    case 6: return clut_lookup(t, mem_r16(texel_addr(t, x, y, 16)));
    case 7: return clut_lookup(t, mem_r32(texel_addr(t, x, y, 32)));
    default: {  // DXT1/3/5: 4x4 blocks
        int bsize = t->fmt == 8 ? 8 : 16;
        uint32_t blocks_per_row = (uint32_t)(t->stride / 4);
        uint32_t a = t->addr + (((uint32_t)y / 4) * blocks_per_row + (uint32_t)x / 4) * (uint32_t)bsize;
        return dxt_color(a, x & 3, y & 3, t->fmt);
    }
    }
}

static uint32_t rgb565(uint16_t v) { return c16_to_32(v, 0) & 0xFFFFFFu; }

static uint32_t dxt_color(uint32_t a, int x, int y, int fmt) {
    uint32_t cblk = fmt == 8 ? a : a + 8;  // DXT3/5: alpha first
    uint16_t c0 = mem_r16(cblk), c1 = mem_r16(cblk + 2);
    uint32_t bits = mem_r32(cblk + 4), code = (bits >> ((y * 4 + x) * 2)) & 3;
    uint32_t p0 = rgb565(c0), p1 = rgb565(c1), col;
#define MIX(a_, b_, n, d) ((((a_ & 0xFF) * n + (b_ & 0xFF) * (d - n)) / d) | ((((a_ >> 8 & 0xFF) * n + (b_ >> 8 & 0xFF) * (d - n)) / d) << 8) | ((((a_ >> 16 & 0xFF) * n + (b_ >> 16 & 0xFF) * (d - n)) / d) << 16))
    if (code == 0) col = p0;
    else if (code == 1) col = p1;
    else if (c0 > c1 || fmt != 8) col = code == 2 ? MIX(p0, p1, 2, 3) : MIX(p0, p1, 1, 3);
    else col = code == 2 ? MIX(p0, p1, 1, 2) : 0;
#undef MIX
    uint32_t alpha = 255;
    if (fmt == 8) alpha = (c0 <= c1 && code == 3) ? 0 : 255;
    else if (fmt == 9) alpha = ((mem_r16(a + (uint32_t)y * 2) >> (x * 4)) & 15) * 17;
    else {
        uint32_t a0 = mem_r8(a), a1 = mem_r8(a + 1);
        uint64_t ab = 0;
        for (int i = 0; i < 6; i++) ab |= (uint64_t)mem_r8(a + 2 + (uint32_t)i) << (8 * i);
        uint32_t ac = (uint32_t)(ab >> ((y * 4 + x) * 3)) & 7;
        if (ac == 0) alpha = a0;
        else if (ac == 1) alpha = a1;
        else if (a0 > a1) alpha = ((8 - ac) * a0 + (ac - 1) * a1) / 7;
        else alpha = ac == 6 ? 0 : ac == 7 ? 255 : ((6 - ac) * a0 + (ac - 1) * a1) / 5;
    }
    return col | alpha << 24;
}

static inline __attribute__((always_inline)) int wrap(int c, int size, int clamp) {
    if (clamp) return c < 0 ? 0 : c >= size ? size - 1 : c;
    if (!(size & (size - 1))) return c & (size - 1);
    c %= size;  // replacement textures need not be powers of two
    return c < 0 ? c + size : c;
}

// ---------------------------------------------------------------- texture cache
// Decoded textures are kept across frames. When something may have written
// texture memory (TEXFLUSH, block transfers, a new frame) the generation
// changes and entries are re-validated by hashing their source bytes.

#define TEX_SETS 256
#define TEX_WAYS 8
#define TEX_CACHE (TEX_SETS * TEX_WAYS)
typedef struct {
    uint32_t addr, key_fmt, key_size, key_clut, clut_hash, gen;
    int epoch;  // texture pack generation (texrep_epoch)
    uint64_t data_hash;
    uint64_t last_used;
    uint32_t *pix;
    int pw, ph, cap;  // pixel size (a replacement may be larger), allocated texels
    uint32_t serial;  // changes whenever pix is redecoded
    int rep;          // A4b: its replacement in the HD pack (texrep_lookup), 0 none
    int rep_sw;       // software renderer: pix is still the original (the replacement is loading)
} TexEntry;
static TexEntry g_tex_cache[TEX_CACHE];
static uint32_t g_tex_gen = 1;
static uint64_t g_tex_use_tick;

void gpu_tex_invalidate(void) { g_tex_gen++; g_ge.dirty |= GE_DIRTY_PIX; }

static uint64_t hash_bytes(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 1099511628211ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

static uint32_t tex_bytes(const TexState *t) {
    static const int bpp[16] = {16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8, 0, 0, 0, 0, 0};
    uint32_t rows = (uint32_t)t->h, stride = (uint32_t)(t->stride < t->w ? t->w : t->stride);
    if (t->fmt >= 8) rows = (rows + 3) / 4 * 4;
    return rows * stride * (uint32_t)bpp[t->fmt] / 8;
}

void raster_flush(void);

// Framebuffer ranges that queued (not yet drawn) primitives write to. A
// texture only needs the queue drained if it reads from one of them.
#define MAX_PENDING_TARGETS 8
static struct { uint32_t lo, hi; } g_pending_targets[MAX_PENDING_TARGETS];
static int g_n_pending_targets;

static void note_target(uint32_t lo, uint32_t hi) {
    lo &= 0x1FFFFFFF;
    hi &= 0x1FFFFFFF;
    for (int k = 0; k < g_n_pending_targets; k++)
        if (g_pending_targets[k].lo == lo && g_pending_targets[k].hi == hi) return;
    if (g_n_pending_targets == MAX_PENDING_TARGETS) {
        g_flush_reason[3]++;
        raster_flush();
    }
    g_pending_targets[g_n_pending_targets].lo = lo;
    g_pending_targets[g_n_pending_targets].hi = hi;
    g_n_pending_targets++;
}

static void flush_if_rendering_to(uint32_t lo, uint32_t hi) {
    lo &= 0x1FFFFFFF;
    hi &= 0x1FFFFFFF;
    for (int k = 0; k < g_n_pending_targets; k++)
        if (lo < g_pending_targets[k].hi && g_pending_targets[k].lo < hi) {
            g_flush_reason[1]++;
            raster_flush();
            return;
        }
}

// Texel buffers replaced while primitives using them may still be queued;
// freed once the queue has drained (raster_flush).
#define MAX_RETIRED 256
static void *g_retired[MAX_RETIRED];
static int g_nretired;
static size_t g_retired_bytes;

static void tex_free_retired(void) {
    for (int k = 0; k < g_nretired; k++) free(g_retired[k]);
    g_nretired = 0;
    g_retired_bytes = 0;
}

static void tex_retire(void *pix, int texels) {
    if (!pix) return;
    if (g_nretired == MAX_RETIRED || g_retired_bytes > (64u << 20)) raster_flush();  // frees them
    g_retired[g_nretired++] = pix;
    g_retired_bytes += (size_t)texels * 4;
}

static uint32_t g_tex_serial;

static void tex_retire(void *pix, int texels);
static void tex_use(TexState *t, TexEntry *e) {
    if (e->rep_sw) {  // A4: software renderer: once the replacement is in memory, swap the pixels (new serial)
        int rw, rh, r = texrep_poll(e->rep);
        uint32_t *rep = r > 0 ? texrep_rgba(e->rep, &rw, &rh) : NULL;
        if (r < 0 || rep) e->rep_sw = 0;
        if (rep) {
            tex_retire(e->pix, e->cap);
            e->pix = rep;
            e->pw = rw;
            e->ph = rh;
            e->cap = rw * rh;
            e->serial = ++g_tex_serial;
        }
    }
    // A4b: GPU renderer: the replacement is its own GL texture, one per pack entry (the draw picks it if it is
    // in memory, else the original): no copy and no upload each time the game redecodes the original
    t->rep = g_glr_active ? e->rep : 0;
    t->rep_serial = 0x80000000u | (uint32_t)(e->epoch & 0x7F) << 24 | (uint32_t)(e->rep - 1);
    t->pix = e->pix;
    t->serial = e->serial;
    t->pw = e->pw;
    t->ph = e->ph;
    t->psx = (float)e->pw / (float)t->w;
    t->psy = (float)e->ph / (float)t->h;
}

static void glr_note_fb_access(const char *what, uint32_t lo, uint32_t hi);
static int glr_fb_texture(TexState *t);

// stats: texture redecodes by cause (slot held by another texture / same texture, other palette /
// same key, pixels changed / empty slot) and bytes hashed to validate cached textures
uint64_t g_tex_miss_slot, g_tex_miss_clut, g_tex_miss_data, g_tex_miss_empty, g_tex_hashed_bytes;
uint64_t g_tex_decodes, g_tex_decode_us;  // G24: for the [PICO] line (glr.c)
uint64_t hle_time_us(void);

static uint32_t g_clut_hash;
static int g_clut_dirty = 1;

void gpu_clut_dirty(void) { g_clut_dirty = 1; g_ge.dirty |= GE_DIRTY_PIX; }

static void tex_cache_lookup(TexState *t) {
    t->fbo_fb = 0;
    if (g_glr_active && glr_fb_texture(t)) return;  // F2.9: render to texture
    uint32_t key_fmt = (uint32_t)t->fmt | (uint32_t)t->swizzle << 8 | (uint32_t)t->stride << 16;
    uint32_t key_size = (uint32_t)t->w | (uint32_t)t->h << 16;
    uint32_t key_clut = (uint32_t)t->clut_fmt | (uint32_t)t->clut_shift << 4 | (uint32_t)t->clut_mask << 12 |
                        (uint32_t)t->clut_off << 20;
    uint32_t clut_hash = 0;
    if (t->fmt >= 4 && t->fmt <= 7) {
        if (g_clut_dirty) {
            g_clut_hash = (uint32_t)hash_bytes((const uint8_t *)g_ge.clut, sizeof g_ge.clut);
            g_clut_dirty = 0;
        }
        clut_hash = g_clut_hash;
    }
    uint32_t set = (t->addr * 2654435761u ^ key_fmt ^ key_size * 31u ^ key_clut * 131u ^ clut_hash) & (TEX_SETS - 1);
    TexEntry *base = &g_tex_cache[set * TEX_WAYS];
    int epoch = texrep_epoch() * 2 + g_glr_active;  // A4b: the renderer changes how replacements are kept
    TexEntry *match = NULL;
    for (int k = 0; k < TEX_WAYS; k++) {
        TexEntry *e = &base[k];
        if (!e->pix) continue;
        if (e->addr == t->addr && e->key_fmt == key_fmt && e->key_size == key_size &&
            e->key_clut == key_clut && e->clut_hash == clut_hash && e->epoch == epoch) {
            if (e->gen == g_tex_gen) {
                e->last_used = ++g_tex_use_tick;
                tex_use(t, e);
                return;
            }
            match = e;
            break;
        }
    }
    uint32_t n = tex_bytes(t);
    int is_vid = (t->w == 512 && t->h == 512 && t->fmt <= 3 && texrep_is_video(t->addr, t->fmt));
    if (is_vid) {
        uint32_t vid_n = 272u * 512u * (t->fmt == 3 ? 4u : 2u);
        if (vid_n < n) n = vid_n;
    }
    if (g_glr_active) glr_note_fb_access("texture", t->addr, t->addr + n);
    flush_if_rendering_to(t->addr, t->addr + n);  // the source may still be being drawn
    surf_resolve_range(t->addr, t->addr + n);     // or only exist at the internal resolution
    uint64_t h = (t->addr & 0x1FFFFFFF) + n <= GUEST_MEM_SIZE ? hash_bytes(host(t->addr), n) : 0;
    g_tex_hashed_bytes += n;
    if (match && match->data_hash == h) {
        match->gen = g_tex_gen;
        match->last_used = ++g_tex_use_tick;
        tex_use(t, match);
        return;
    }
    TexEntry *e = match;
    if (e) {
        g_tex_miss_data++;
    } else {
        for (int k = 0; k < TEX_WAYS; k++) {
            if (!base[k].pix) { e = &base[k]; break; }
            if (!e || base[k].last_used < e->last_used) e = &base[k];
        }
        if (!e->pix) g_tex_miss_empty++;
        else if (e->addr == t->addr && e->key_fmt == key_fmt && e->key_size == key_size) g_tex_miss_clut++;
        else g_tex_miss_slot++;
    }
    // queued primitives may still sample the old pixels: never reuse them in place
    tex_retire(e->pix, e->cap);
    e->pix = malloc((size_t)t->w * (size_t)t->h * 4);
    e->cap = t->w * t->h;
    t->pix = NULL;  // fetch() decodes from guest memory
    int dec_h = is_vid ? 272 : t->h;
    uint64_t dec_t0 = hle_time_us();
    for (int y = 0; y < dec_h; y++)
        for (int x = 0; x < t->w; x++) e->pix[y * t->w + x] = fetch(t, x, y);
    if (is_vid) {
        // S2.28: pad the 512x512 video texture on the host side only (guest buffers are contiguous 512x272):
        // duplicate col 479 -> 480, col 0 -> 511, row 271 -> 272..273, row 0 -> 511, clear 274..510.
        for (int y = 0; y < 272; y++) {
            e->pix[y * 512 + 480] = e->pix[y * 512 + 479];
            e->pix[y * 512 + 511] = e->pix[y * 512 + 0];
        }
        memcpy(&e->pix[272 * 512], &e->pix[271 * 512], 512 * 4);
        memcpy(&e->pix[273 * 512], &e->pix[271 * 512], 512 * 4);
        memset(&e->pix[274 * 512], 0, (511 - 274) * 512 * 4);
        memcpy(&e->pix[511 * 512], &e->pix[0], 512 * 4);
    }
    e->pw = t->w;
    e->ph = t->h;
    e->rep = texrep_lookup(t->addr, t->fmt, t->w, t->h, R(GE_TEXBUFWIDTH0), R(GE_TEXSIZE0), R(GE_CLUTFORMAT),
                           e->pix);
    e->rep_sw = e->rep && !g_glr_active;
    g_tex_decodes++;  // G24 [PICO]: GE-thread decode + HD lookup cost of this miss
    g_tex_decode_us += hle_time_us() - dec_t0;
    e->addr = t->addr; e->key_fmt = key_fmt; e->key_size = key_size; e->key_clut = key_clut;
    e->clut_hash = clut_hash; e->gen = g_tex_gen; e->data_hash = h; e->epoch = epoch;
    e->serial = ++g_tex_serial;
    e->last_used = ++g_tex_use_tick;
    tex_use(t, e);
}

// a + (b - a) * w / 256 on each byte, w in 0..256
static inline uint32_t lerp8(uint32_t a, uint32_t b, uint32_t w) {
    uint32_t iw = 256 - w;
    uint32_t rb = (((a & 0x00FF00FFu) * iw + (b & 0x00FF00FFu) * w + 0x00800080u) >> 8) & 0x00FF00FFu;
    uint32_t ag = ((a >> 8 & 0x00FF00FFu) * iw + (b >> 8 & 0x00FF00FFu) * w + 0x00800080u) & 0xFF00FF00u;
    return rb | ag;
}

// u, v in texels
static inline __attribute__((always_inline)) void sample(const TexState *t, float u, float v, float *out) {
    const uint32_t *p = t->pix;
    int w = t->pw, h = t->ph;
    if (w != t->w) u *= t->psx;
    if (h != t->h) v *= t->psy;
    if (!t->linear) {
        int x = wrap((int)floorf(u), w, t->clamp_u), y = wrap((int)floorf(v), h, t->clamp_v);
        uint32_t c = p[y * w + x];
        out[0] = (float)(c & 0xFF); out[1] = (float)(c >> 8 & 0xFF);
        out[2] = (float)(c >> 16 & 0xFF); out[3] = (float)(c >> 24);
        return;
    }
    u -= 0.5f;
    v -= 0.5f;
    int x0 = (int)floorf(u), y0 = (int)floorf(v);
    float fx = u - (float)x0, fy = v - (float)y0;
    int xa = wrap(x0, w, t->clamp_u), xb = wrap(x0 + 1, w, t->clamp_u);
    int ya = wrap(y0, h, t->clamp_v) * w, yb = wrap(y0 + 1, h, t->clamp_v) * w;
    // fixed point, two channels per 32-bit lane (weights out of 256)
    uint32_t wx = (uint32_t)(fx * 256.f), wy = (uint32_t)(fy * 256.f);
    uint32_t top = lerp8(p[ya + xa], p[ya + xb], wx), bot = lerp8(p[yb + xa], p[yb + xb], wx);
    uint32_t c = lerp8(top, bot, wy);
    out[0] = (float)(c & 0xFF); out[1] = (float)(c >> 8 & 0xFF);
    out[2] = (float)(c >> 16 & 0xFF); out[3] = (float)(c >> 24);
}

// ---------------------------------------------------------------- per-pixel

typedef struct {
    Target tg;
    TexState tex;
    int clear, clear_color, clear_alpha, clear_depth;
    int alpha_test, at_func, at_ref, at_mask;
    int z_test, z_func, z_write;
    int blend, bl_src, bl_dst, bl_eq;
    uint32_t fix_a, fix_b, write_mask;
    int through;
} PixState;

static void pix_state(PixState *p, int through) {
    target(&p->tg);
    tex_state(&p->tex);
    if (p->tex.enabled) tex_cache_lookup(&p->tex);
    p->through = through;
    uint32_t cm = R(GE_CLEARMODE);
    int uses_depth = (R(GE_ZTESTENABLE) & 1) || ((cm & 1) && (cm >> 10 & 1));
    target_scale(&p->tg, uses_depth);
    p->clear = cm & 1;
    p->clear_color = cm >> 8 & 1;
    p->clear_alpha = cm >> 9 & 1;
    p->clear_depth = cm >> 10 & 1;
    p->alpha_test = R(GE_ALPHATESTENABLE) & 1;
    p->at_func = (int)(R(GE_ALPHATEST) & 7);
    p->at_ref = (int)(R(GE_ALPHATEST) >> 8 & 0xFF);
    p->at_mask = (int)(R(GE_ALPHATEST) >> 16 & 0xFF);
    p->z_test = R(GE_ZTESTENABLE) & 1;
    p->z_func = (int)(R(GE_ZTEST) & 7);
    p->z_write = !(R(GE_ZWRITEDISABLE) & 1);
    p->blend = R(GE_ALPHABLENDENABLE) & 1;
    p->bl_src = (int)(R(GE_BLENDMODE) & 0xF);
    p->bl_dst = (int)(R(GE_BLENDMODE) >> 4 & 0xF);
    p->bl_eq = (int)(R(GE_BLENDMODE) >> 8 & 7);
    p->fix_a = R(GE_BLENDFIXEDA);
    p->fix_b = R(GE_BLENDFIXEDB);
    p->write_mask = (R(GE_MASKRGB) & 0xFFFFFF) | (R(GE_MASKALPHA) & 0xFF) << 24;
}

static inline __attribute__((always_inline)) int cmp(int func, int a, int b) {
    switch (func) {
    case 0: return 0;
    case 1: return 1;
    case 2: return a == b;
    case 3: return a != b;
    case 4: return a < b;
    case 5: return a <= b;
    case 6: return a > b;
    default: return a >= b;
    }
}

// All three channels of a blend factor at once.
static inline __attribute__((always_inline)) void blend_factors(int f, int is_src, const float *s, const float *d, uint32_t fix, float *o) {
    const float k = 1.f / 255.f;
    float v;
    switch (f) {
    case 0: for (int i = 0; i < 3; i++) o[i] = (is_src ? d[i] : s[i]) * k; return;
    case 1: for (int i = 0; i < 3; i++) o[i] = 1.f - (is_src ? d[i] : s[i]) * k; return;
    case 2: v = s[3] * k; break;
    case 3: v = 1.f - s[3] * k; break;
    case 4: v = d[3] * k; break;
    case 5: v = 1.f - d[3] * k; break;
    case 6: v = 2.f * s[3] * k; break;
    case 7: v = 1.f - 2.f * s[3] * k; break;
    case 8: v = 2.f * d[3] * k; break;
    case 9: v = 1.f - 2.f * d[3] * k; break;
    default: for (int i = 0; i < 3; i++) o[i] = (float)(fix >> (8 * i) & 0xFF) * k; return;
    }
    o[0] = o[1] = o[2] = v;
}

static float blend_factor(int f, int is_src, const float *s, const float *d, uint32_t fix, int ch) {
    float sa = s[3] / 255.f, da = d[3] / 255.f;
    switch (f) {
    case 0: return is_src ? d[ch] / 255.f : s[ch] / 255.f;
    case 1: return is_src ? 1.f - d[ch] / 255.f : 1.f - s[ch] / 255.f;
    case 2: return sa;
    case 3: return 1.f - sa;
    case 4: return da;
    case 5: return 1.f - da;
    case 6: return 2.f * sa;
    case 7: return 1.f - 2.f * sa;
    case 8: return 2.f * da;
    case 9: return 1.f - 2.f * da;
    default: return (float)(fix >> (8 * ch) & 0xFF) / 255.f;
    }
}

static inline float clamp255(float v) { return v < 0.f ? 0.f : v > 255.f ? 255.f : v; }

// ---------------------------------------------------------------- parallel bands
// With RASTER_THREADS > 0, primitives are queued and drawn by worker threads.
// The screen is cut into strips of rows, interleaved over NBANDS bands; each
// band is an in-order stream over the queue that any idle worker can take, so
// faster cores simply draw more bands (Apple chips mix fast and slow cores).
#define NBANDS 32
static int g_nbands = 1;     // 1: no workers, everything drawn inline
uint64_t g_worker_busy_us[64], g_worker_px[64];  // stats (index: worker / band)
uint64_t hle_time_us(void);
static __thread int tl_band;
// `band` is read from tl_band once per primitive: thread-locals are slow on some platforms
static inline int owns_row(int y, int band) {
    return g_nbands == 1 || ((y >> g_band_shift) & (NBANDS - 1)) == band;
}
// Does this band own any row in [y0, y1]? Lets workers skip most small primitives before setup.
static inline int owns_any_row(int y0, int y1, int band) {
    if (g_nbands == 1) return 1;
    int b0 = y0 >> g_band_shift, b1 = y1 >> g_band_shift;
    if (b1 - b0 + 1 >= NBANDS) return 1;
    for (int b = b0; b <= b1; b++)
        if ((b & (NBANDS - 1)) == band) return 1;
    return 0;
}

// Pixel access: VRAM, or the scaled surfaces when the target has them.
static inline __attribute__((always_inline)) int mark_index(const Target *t, int x, int y) {
    if (t->mshift >= 0) return (y >> t->mshift) * (int)t->fb_stride + (x >> t->mshift);
    return (y / t->scale) * (int)t->fb_stride + x / t->scale;
}
static inline __attribute__((always_inline)) uint32_t px_read(const Target *t, int x, int y) {
    return t->scol ? t->scol[y * t->sw + x] : fb_read(t, x, y);
}
static inline __attribute__((always_inline)) void px_write(const Target *t, int x, int y, uint32_t c, uint32_t mask) {
    if (!t->scol) {
        fb_write(t, x, y, c, mask);
        return;
    }
    uint32_t *d = &t->scol[y * t->sw + x];
    if (mask) c = (c & ~mask) | (*d & mask);
    // store what VRAM would hold, so blending and readback match 1x
    if (t->fb_fmt != 3) c = fb_quantize(c, t->fb_fmt);
    *d = c;
    t->cmark[mark_index(t, x, y)] = 1;
}
static inline __attribute__((always_inline)) int z_read(const Target *t, uint32_t za, int x, int y) {
    return t->sz ? t->sz[y * t->sw + x] : mem_r16(za);
}
static inline __attribute__((always_inline)) void z_write(const Target *t, uint32_t za, int x, int y, int z) {
    if (t->sz) {
        t->sz[y * t->sw + x] = (uint16_t)z;
        t->zmark[mark_index(t, x, y)] = 1;
    } else if (!t->scol) mem_w16(za, (uint16_t)z);
}

// Shade one pixel. col: interpolated vertex color; uv in texels.
static inline __attribute__((always_inline)) void shade(const PixState *p, int x, int y, float z, const float *col, float u, float v, int z_passed) {
    const Target *t = &p->tg;
    if (x < t->sx1 || x > t->sx2 || y < t->sy1 || y > t->sy2 || x < 0 || y < 0) return;
    if (!t->scol && (x >= 1024 || y >= 1024)) return;
    uint32_t za = t->zb + (uint32_t)(y * (int)t->zb_stride + x) * 2;
    int zi = (int)(z < 0.f ? 0.f : z > 65535.f ? 65535.f : z);

    if (p->clear) {
        uint32_t c = (uint32_t)clamp255(col[0]) | (uint32_t)clamp255(col[1]) << 8 |
                     (uint32_t)clamp255(col[2]) << 16 | (uint32_t)clamp255(col[3]) << 24;
        uint32_t keep = (p->clear_color ? 0 : 0xFFFFFFu) | (p->clear_alpha ? 0 : 0xFF000000u);
        if (keep != 0xFFFFFFFFu) px_write(t, x, y, c, keep);
        if (p->clear_depth) z_write(t, za, x, y, zi);
        return;
    }

    // early depth test: skip texturing hidden pixels (alpha test must come first otherwise)
    int z_done = z_passed;
    if (p->z_test && !p->alpha_test && !z_done) {
        if (!cmp(p->z_func, zi, z_read(t, za, x, y))) return;
        z_done = 1;
    }

    float c[4] = {col[0], col[1], col[2], col[3]};
    if (p->tex.enabled) {
        float tc[4];
        sample(&p->tex, u, v, tc);
        const TexState *tx = &p->tex;
        switch (tx->func) {
        case 0:  // modulate
            for (int i = 0; i < 3; i++) c[i] = c[i] * tc[i] / 255.f;
            c[3] = tx->rgba ? c[3] * tc[3] / 255.f : c[3];
            break;
        case 1:  // decal
            if (tx->rgba) for (int i = 0; i < 3; i++) c[i] = (tc[i] * tc[3] + c[i] * (255.f - tc[3])) / 255.f;
            else for (int i = 0; i < 3; i++) c[i] = tc[i];
            break;
        case 2:  // blend with env color
            for (int i = 0; i < 3; i++) c[i] = (c[i] * (255.f - tc[i]) + tx->env[i] * tc[i]) / 255.f;
            c[3] = tx->rgba ? c[3] * tc[3] / 255.f : c[3];
            break;
        case 3:  // replace
            for (int i = 0; i < 3; i++) c[i] = tc[i];
            if (tx->rgba) c[3] = tc[3];
            break;
        default:  // add
            for (int i = 0; i < 3; i++) c[i] = clamp255(c[i] + tc[i]);
            c[3] = tx->rgba ? c[3] * tc[3] / 255.f : c[3];
            break;
        }
        if (tx->dbl) for (int i = 0; i < 3; i++) c[i] = clamp255(c[i] * 2.f);
    }

    if (p->alpha_test) {
        int a = (int)clamp255(c[3]) & p->at_mask, ref = p->at_ref & p->at_mask;
        if (!cmp(p->at_func, a, ref)) return;
    }
    if (p->z_test && !z_done) {
        if (!cmp(p->z_func, zi, z_read(t, za, x, y))) return;
    }
    if (p->blend) {
        uint32_t dv = px_read(t, x, y);
        float d[4] = {(float)(dv & 0xFF), (float)(dv >> 8 & 0xFF), (float)(dv >> 16 & 0xFF), (float)(dv >> 24)};
        float out[3], fa[3], fb[3];
        if (p->bl_eq < 3) {
            blend_factors(p->bl_src, 1, c, d, p->fix_a, fa);
            blend_factors(p->bl_dst, 0, c, d, p->fix_b, fb);
        }
        switch (p->bl_eq) {
        case 0: for (int i = 0; i < 3; i++) out[i] = c[i] * fa[i] + d[i] * fb[i]; break;
        case 1: for (int i = 0; i < 3; i++) out[i] = c[i] * fa[i] - d[i] * fb[i]; break;
        case 2: for (int i = 0; i < 3; i++) out[i] = d[i] * fb[i] - c[i] * fa[i]; break;
        case 3: for (int i = 0; i < 3; i++) out[i] = c[i] < d[i] ? c[i] : d[i]; break;
        case 4: for (int i = 0; i < 3; i++) out[i] = c[i] > d[i] ? c[i] : d[i]; break;
        default: for (int i = 0; i < 3; i++) out[i] = fabsf(c[i] - d[i]); break;
        }
        c[0] = out[0]; c[1] = out[1]; c[2] = out[2];
        c[3] = d[3];  // alpha holds stencil; blending never changes it
    }
    uint32_t px = (uint32_t)clamp255(c[0]) | (uint32_t)clamp255(c[1]) << 8 | (uint32_t)clamp255(c[2]) << 16 |
                  (uint32_t)clamp255(c[3]) << 24;
    uint32_t mask = p->write_mask | (p->blend ? 0xFF000000u : 0);
    px_write(t, x, y, px, mask);
    if (p->z_write && p->z_test) z_write(t, za, x, y, zi);
}

// ---------------------------------------------------------------- primitives

static inline float edge(const SVtx *a, const SVtx *b, float x, float y) {
    return (b->x - a->x) * (y - a->y) - (b->y - a->y) * (x - a->x);
}

static void draw_triangle(const PixState *p, const SVtx *v0, const SVtx *v1, const SVtx *v2, int flat) {
    const Target *t = &p->tg;
    float miny = fminf(v0->y, fminf(v1->y, v2->y)), maxy = fmaxf(v0->y, fmaxf(v1->y, v2->y));
    int y0 = (int)fmaxf(floorf(miny), (float)t->sy1), y1 = (int)fminf(ceilf(maxy), (float)t->sy2);
    if (y1 < y0 || !owns_any_row(y0, y1, tl_band)) return;
    float area = edge(v0, v1, v2->x, v2->y);
    if (area == 0.f || !isfinite(area)) return;
    float minx = fminf(v0->x, fminf(v1->x, v2->x)), maxx = fmaxf(v0->x, fmaxf(v1->x, v2->x));
    int x0 = (int)fmaxf(floorf(minx), (float)t->sx1), x1 = (int)fminf(ceilf(maxx), (float)t->sx2);
    if (x1 < x0 || x1 - x0 > 2048 * t->scale || y1 - y0 > 2048 * t->scale) return;
    float inv = 1.f / area;
    // barycentric weights are affine in screen space: w(x,y) = w0 + dx*x + dy*y
    float e0x = -(v2->y - v1->y) * inv, e0y = (v2->x - v1->x) * inv;
    float e1x = -(v0->y - v2->y) * inv, e1y = (v0->x - v2->x) * inv;
    float e2x = -(v1->y - v0->y) * inv, e2y = (v1->x - v0->x) * inv;
    float px0 = (float)x0 + 0.5f, py0 = (float)y0 + 0.5f;
    float r0 = edge(v1, v2, px0, py0) * inv, r1 = edge(v2, v0, px0, py0) * inv, r2 = edge(v0, v1, px0, py0) * inv;
    float tw = p->through ? 1.f : (float)p->tex.w, th = p->through ? 1.f : (float)p->tex.h;
    int persp = !p->through;
    float flat_col[4];
    for (int i = 0; i < 4; i++) flat_col[i] = v2->c[i] / v2->iw;
    int band = tl_band;
    // the depth test can run before anything else (the alpha test would have to come first)
    int early_z = p->z_test && !p->alpha_test && !p->clear && (t->scol || (x1 < 1024 && y1 < 1024));
    for (int y = y0; y <= y1; y++, r0 += e0y, r1 += e1y, r2 += e2y) {
        if (!owns_row(y, band)) continue;
        // span of this row where all three weights are >= 0 (w = r + e*(x - x0))
        float lo = 0.f, hi = (float)(x1 - x0);
        const float rr[3] = {r0, r1, r2}, ee[3] = {e0x, e1x, e2x};
        for (int i = 0; i < 3; i++) {
            if (ee[i] > 0.f) lo = fmaxf(lo, -rr[i] / ee[i]);
            else if (ee[i] < 0.f) hi = fminf(hi, rr[i] / -ee[i]);
            else if (rr[i] < 0.f) hi = -1.f;
        }
        if (hi < lo) continue;
        int xs = x0 + (int)ceilf(lo - 0.001f), xe = x0 + (int)floorf(hi + 0.001f);
        if (xs < x0) xs = x0;
        if (xe > x1) xe = x1;
        if (xe >= xs) g_worker_px[band] += (uint64_t)(xe - xs + 1);
        float dx = (float)(xs - x0);
        float w0 = r0 + e0x * dx, w1 = r1 + e1x * dx, w2 = r2 + e2x * dx;
        for (int x = xs; x <= xe; x++, w0 += e0x, w1 += e1x, w2 += e2x) {
            if (w0 < 0.f || w1 < 0.f || w2 < 0.f) continue;
            float z = w0 * v0->z + w1 * v1->z + w2 * v2->z;
            if (early_z) {  // depth first: hidden pixels skip all the interpolation below
                int zi = (int)(z < 0.f ? 0.f : z > 65535.f ? 65535.f : z);
                uint32_t za = t->zb + (uint32_t)(y * (int)t->zb_stride + x) * 2;
                if (!cmp(p->z_func, zi, z_read(t, za, x, y))) continue;
            }
            float k = persp ? 1.f / (w0 * v0->iw + w1 * v1->iw + w2 * v2->iw) : 1.f;
            float col[4];
            if (flat) memcpy(col, flat_col, sizeof col);
            else
                for (int i = 0; i < 4; i++) col[i] = (w0 * v0->c[i] + w1 * v1->c[i] + w2 * v2->c[i]) * k;
            float u = (w0 * v0->u + w1 * v1->u + w2 * v2->u) * k * tw;
            float v = (w0 * v0->v + w1 * v1->v + w2 * v2->v) * k * th;
            shade(p, x, y, z, col, u, v, early_z);
        }
    }
}

// RECTANGLES: two corner vertices; color/z from the second one.
static void draw_rect(const PixState *p, const SVtx *a, const SVtx *b) {
    float x0 = fminf(a->x, b->x), x1 = fmaxf(a->x, b->x), y0 = fminf(a->y, b->y), y1 = fmaxf(a->y, b->y);
    int ix0 = (int)ceilf(x0 - 0.5f), ix1 = (int)ceilf(x1 - 0.5f), iy0 = (int)ceilf(y0 - 0.5f), iy1 = (int)ceilf(y1 - 0.5f);
    float col[4];
    for (int i = 0; i < 4; i++) col[i] = b->c[i] / b->iw;
    float du = (b->u - a->u) / (b->x - a->x ? b->x - a->x : 1.f);
    float dv = (b->v - a->v) / (b->y - a->y ? b->y - a->y : 1.f);
    float tw = (float)p->tex.w, th = (float)p->tex.h;
    int band = tl_band;
    for (int y = iy0; y < iy1; y++) {
        if (!owns_row(y, band)) continue;
        for (int x = ix0; x < ix1; x++) {
            float u = a->u + ((float)x + 0.5f - a->x) * du, v = a->v + ((float)y + 0.5f - a->y) * dv;
            if (!p->through) {
                u *= tw;
                v *= th;
            }
            shade(p, x, y, b->z, col, u, v, 0);
        }
    }
}

static void draw_line(const PixState *p, const SVtx *a, const SVtx *b) {
    float dx = b->x - a->x, dy = b->y - a->y;
    int n = (int)fmaxf(fabsf(dx), fabsf(dy)), S = p->tg.scale;
    for (int i = 0; i <= n; i++) {
        float t = n ? (float)i / (float)n : 0.f, col[4];
        for (int k = 0; k < 4; k++) col[k] = (a->c[k] / a->iw) * (1 - t) + (b->c[k] / b->iw) * t;
        int px = (int)(a->x + dx * t), py = (int)(a->y + dy * t);
        for (int j = 0; j < S; j++)  // keep the 1-PSP-pixel thickness
            if (owns_row(py + j, tl_band))
                for (int k = 0; k < S; k++) shade(p, px + k, py + j, a->z + (b->z - a->z) * t, col, a->u, a->v, 0);
    }
}

static void draw_point(const PixState *p, const SVtx *a) {
    float col[4];
    for (int k = 0; k < 4; k++) col[k] = a->c[k] / a->iw;
    int S = p->tg.scale, x = (int)a->x, y = (int)a->y;
    for (int j = 0; j < S; j++)
        if (owns_row(y + j, tl_band))
            for (int i = 0; i < S; i++) shade(p, x + i, y + j, a->z, col, a->u, a->v, 0);
}

// ---------------------------------------------------------------- job queue

enum { JOB_TRI, JOB_RECT, JOB_LINE, JOB_POINT };
typedef struct {
    uint8_t kind, flat;
    uint16_t state;
    SVtx v[3];
} Job;

#define NJOBS 65536
#define NSTATES 8192
#define MAX_WORKERS 16
static Job g_jobs[NJOBS];
static PixState g_states[NSTATES];
static int g_state_next;
static uint64_t g_job_w, g_band_r[NBANDS];  // published end; per band: drawn up to
static uint8_t g_band_busy[NBANDS];
static uint64_t g_job_pending, g_job_r_min_cache;  // producer side (GPU thread only)
static int g_nworkers;
static pthread_mutex_t g_q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_q_work = PTHREAD_COND_INITIALIZER, g_q_done = PTHREAD_COND_INITIALIZER;
static int g_cur_state = -1;
static const PixState *g_cur_ps;

static void run_job(const Job *j) {
    const PixState *p = &g_states[j->state];
    switch (j->kind) {
    case JOB_TRI: draw_triangle(p, &j->v[0], &j->v[1], &j->v[2], j->flat); break;
    case JOB_RECT: draw_rect(p, &j->v[0], &j->v[1]); break;
    case JOB_LINE: draw_line(p, &j->v[0], &j->v[1]); break;
    default: draw_point(p, &j->v[0]); break;
    }
}

static void *raster_worker(void *arg) {
    int me = (int)(intptr_t)arg;
    {
        void hle_thread_name(const char *name);
        hle_thread_name("rw");
    }
    pthread_mutex_lock(&g_q_lock);
    for (;;) {
        // take the free band that is furthest behind
        int b = -1;
        for (int k = 0; k < NBANDS; k++)
            if (!g_band_busy[k] && g_band_r[k] < g_job_w && (b < 0 || g_band_r[k] < g_band_r[b])) b = k;
        if (b < 0) {
            pthread_cond_wait(&g_q_work, &g_q_lock);
            continue;
        }
        g_band_busy[b] = 1;
        uint64_t start = g_band_r[b], end = g_job_w;
        pthread_mutex_unlock(&g_q_lock);
        tl_band = b;
        uint64_t t0 = hle_time_us();
        for (uint64_t i = start; i < end; i++) run_job(&g_jobs[i % NJOBS]);
        g_worker_busy_us[me] += hle_time_us() - t0;
        pthread_mutex_lock(&g_q_lock);
        g_band_r[b] = end;
        g_band_busy[b] = 0;
        pthread_cond_broadcast(&g_q_done);
    }
    return NULL;
}

static uint64_t min_read(void) {
    uint64_t m = g_job_w;
    for (int k = 0; k < NBANDS; k++)
        if (g_band_r[k] < m) m = g_band_r[k];
    return m;
}

static void kick(void);

// Wait until every queued primitive has been drawn.
uint64_t g_flush_wait_us, g_prim_us;  // stats
uint64_t hle_time_us(void);

void raster_flush(void) {
    if (!g_nworkers) {  // everything was drawn inline already
        tex_free_retired();
        return;
    }
    kick();
    uint64_t t0 = hle_time_us();
    pthread_mutex_lock(&g_q_lock);
    while (min_read() != g_job_w) pthread_cond_wait(&g_q_done, &g_q_lock);
    pthread_mutex_unlock(&g_q_lock);
    g_n_pending_targets = 0;
    tex_free_retired();
    g_flush_wait_us += hle_time_us() - t0;
}

static void raster_init(void) {
    static int done;
    if (done) return;
    done = 1;
    const char *e = getenv("RASTER_THREADS");
#ifdef __SWITCH__
    long n = e ? atol(e) : 0;
#else
    long n = e ? atol(e) : sysconf(_SC_NPROCESSORS_ONLN) - 2;
#endif
    if (n < 0) n = 0;
    if (n > MAX_WORKERS) n = MAX_WORKERS;
    if (n == 1) n = 0;  // one worker buys nothing over drawing inline
    g_nworkers = (int)n;
    g_nbands = n ? NBANDS : 1;
    for (int k = 0; k < g_nworkers; k++) {
        pthread_t t;
        pthread_create(&t, NULL, raster_worker, (void *)(intptr_t)k);
        pthread_detach(t);
    }
    fprintf(stderr, "raster: %d worker threads\n", g_nworkers);
}

// ---------------------------------------------------------------- GPU renderer (glr.h)

static GlrState g_glr_last;
static int g_glr_have_last;
static uint32_t g_glr_fbs[16];  // framebuffers whose FBO was started from VRAM
static uint32_t g_glr_fb_fmt[16], g_glr_fb_stride[16];  // F2.9: their pixel format and row length
static int g_glr_nfbs;

// F2.9: a texture inside a framebuffer that the GPU renderer keeps in an FBO (render to texture: the game
// draws the scene, then samples it for a full-screen effect). VRAM never sees what the GPU drew, so
// decoding VRAM gave black (Industrial Complex: stage and fighters black, HUD fine). Sample the FBO instead
// when the texture reads the framebuffer as it is (same direct-colour format and row length, unswizzled).
static int glr_fb_texture(TexState *t) {
    uint32_t a = t->addr & 0x0FFFFFFFu;
    int best = -1;  // the framebuffer that starts closest below the texture (framebuffers are 272 rows apart)
    for (int k = 0; k < g_glr_nfbs; k++) {
        uint32_t fb = g_glr_fbs[k], bpp = g_glr_fb_fmt[k] == 3 ? 4u : 2u;
        if (a < fb || a >= fb + g_glr_fb_stride[k] * 512u * bpp) continue;
        if (best < 0 || fb > g_glr_fbs[best]) best = k;
    }
    for (int k = best; k >= 0; k = -1) {
        uint32_t fb = g_glr_fbs[k], fmt = g_glr_fb_fmt[k], stride = g_glr_fb_stride[k];
        uint32_t bpp = fmt == 3 ? 4u : 2u;
        int ok = !t->swizzle && (uint32_t)t->fmt == fmt && (uint32_t)t->stride == stride;
        static uint32_t seen[32];
        static int nseen;
        uint32_t key = a ^ (uint32_t)t->fmt << 28 ^ (uint32_t)t->w << 12 ^ (uint32_t)t->h;
        int i = 0;
        while (i < nseen && seen[i] != key) i++;
        if (i == nseen && nseen < 32) {
            seen[nseen++] = key;
            fprintf(stderr, "glr: textura en framebuffer %08x (fmt fb %u stride %u): tex %08x fmt %d %dx%d stride %d swz %d -> %s\n",
                    fb, fmt, stride, a, t->fmt, t->w, t->h, t->stride, t->swizzle,
                    ok ? "se muestrea el FBO" : "formato distinto: se decodifica la VRAM (puede salir mal)");
        }
        if (!ok) return 0;
        uint32_t off = (a - fb) / bpp;
        float x0 = (float)(off % stride), y0 = (float)(off / stride);
        t->fbo_fb = fb;
        t->fbo_rect[0] = (float)t->w / 512.f;
        t->fbo_rect[1] = (float)t->h / 512.f;
        t->fbo_rect[2] = x0 / 512.f;
        t->fbo_rect[3] = y0 / 512.f;
        t->pix = NULL;
        t->serial = 0;
        return 1;
    }
    return 0;
}

// The GPU renderer keeps framebuffers in FBOs: VRAM does not see what it
// draws. Report (once per address) when the game reads a framebuffer region.
static void glr_note_fb_access(const char *what, uint32_t lo, uint32_t hi) {
    lo &= 0x0FFFFFFFu;
    hi &= 0x0FFFFFFFu;
    for (int k = 0; k < g_glr_nfbs; k++) {
        uint32_t f = g_glr_fbs[k];
        if (lo < f + 512 * 272 * 2 && f < hi) {
            static uint32_t seen[64];
            static int nseen;
            uint32_t key = lo ^ (uint32_t)(uintptr_t)what;
            for (int i = 0; i < nseen; i++)
                if (seen[i] == key) return;
            if (nseen < 64) seen[nseen++] = key;
            fprintf(stderr, "glr: %s reads framebuffer %08x (range %08x-%08x): not drawn by the GPU renderer yet\n",
                    what, f, lo, hi);
            return;
        }
    }
}

static void glr_switched(void) {
    g_glr_have_last = 0;
    g_glr_nfbs = 0;  // FBOs restart from VRAM
    g_ge.dirty = GE_DIRTY_ALL;
}

// The FBO of a framebuffer drawn for the first time starts with what VRAM holds.
static void glr_fb_first_use(const Target *t) {
    uint32_t fb = t->fb & 0x0FFFFFF0u;
    for (int k = 0; k < g_glr_nfbs; k++)
        if (g_glr_fbs[k] == fb) return;
    if (g_glr_nfbs < 16) {
        g_glr_fb_fmt[g_glr_nfbs] = t->fb_fmt;
        g_glr_fb_stride[g_glr_nfbs] = t->fb_stride;
        g_glr_fbs[g_glr_nfbs++] = fb;
    }
    static uint32_t px[480 * 272];
    for (int y = 0; y < 272; y++)
        for (int x = 0; x < 480; x++) px[y * 480 + x] = fb_read(t, x, y);
    glr_fb_init(fb, 480, 272, px);
}

int texrep_is_video(uint32_t addr, int fmt);
static int video_stable_on(void);

static void glr_begin(const PixState *ps, int cull_en, int cull_cw) {
    const Target *t = &ps->tg;
    const TexState *x = &ps->tex;
    glr_fb_first_use(t);
    GlrState g;
    memset(&g, 0, sizeof g);
    g.fb = t->fb;
    g.fb_stride = t->fb_stride;
    g.fb_fmt = t->fb_fmt;
    g.sx1 = (int16_t)t->sx1; g.sy1 = (int16_t)t->sy1; g.sx2 = (int16_t)t->sx2; g.sy2 = (int16_t)t->sy2;
    if (x->enabled && (x->pix || x->fbo_fb) && !ps->clear) {
        if (x->fbo_fb) {  // F2.9: the GL side samples that framebuffer's FBO
            g.tex_fb = x->fbo_fb;
            memcpy(g.tex_rect, x->fbo_rect, sizeof g.tex_rect);
            static int trace = -1, ntrace;
            if (trace < 0) trace = getenv("GLR_TRACE_FBTEX") != NULL;
            if (trace && ntrace < 400) {
                ntrace++;
                fprintf(stderr, "fbtex: destino %08x <- fb %08x rect %.3f %.3f %.3f %.3f | blend %d src %d dst %d eq %d fixa %06x fixb %06x | func %d rgba %d | ztest %d zw %d | wmask %08x\n",
                        t->fb & 0x0FFFFFF0u, x->fbo_fb, x->fbo_rect[0], x->fbo_rect[1], x->fbo_rect[2], x->fbo_rect[3],
                        ps->blend, ps->bl_src, ps->bl_dst, ps->bl_eq, ps->fix_a & 0xFFFFFF, ps->fix_b & 0xFFFFFF, x->func,
                        x->rgba, ps->z_test, ps->z_write, ps->write_mask);
            }
        } else if (x->rep && (glr_has_texture(x->rep_serial) || texrep_glr_upload(x->rep, x->rep_serial))) {
            g.tex_serial = x->rep_serial;  // A4b: the HD replacement, uploaded once
        } else {
            if (!glr_has_texture(x->serial)) {
                glr_texture(x->serial, x->pw, x->ph, x->pix);
                if (x->rep) {  // G27 [PICO]: the HD one exists but was deferred (or is not in memory yet)
                    extern uint64_t g_glr_orig_dup;
                    __atomic_fetch_add(&g_glr_orig_dup, 1, __ATOMIC_RELAXED);
                }
            }
            g.tex_serial = x->serial;
        }
        g.tex_linear = (uint8_t)x->linear;
        int vid_clamp = video_stable_on() && texrep_is_video(x->addr, x->fmt);
        g.tex_clamp_u = vid_clamp ? 1 : (uint8_t)x->clamp_u;
        g.tex_clamp_v = vid_clamp ? 1 : (uint8_t)x->clamp_v;
        g.tex_func = (uint8_t)x->func;
        g.tex_rgba = (uint8_t)x->rgba;
        g.tex_dbl = (uint8_t)x->dbl;
        g.env = (uint32_t)x->env[0] | (uint32_t)x->env[1] << 8 | (uint32_t)x->env[2] << 16;
    }
    g.alpha_test = (uint8_t)ps->alpha_test; g.at_func = (uint8_t)ps->at_func;
    g.at_ref = (uint8_t)ps->at_ref; g.at_mask = (uint8_t)ps->at_mask;
    g.z_test = (uint8_t)ps->z_test; g.z_func = (uint8_t)ps->z_func; g.z_write = (uint8_t)ps->z_write;
    g.blend = (uint8_t)ps->blend; g.bl_src = (uint8_t)ps->bl_src; g.bl_dst = (uint8_t)ps->bl_dst;
    g.bl_eq = (uint8_t)ps->bl_eq;
    g.clear = (uint8_t)ps->clear; g.clear_color = (uint8_t)ps->clear_color;
    g.clear_alpha = (uint8_t)ps->clear_alpha; g.clear_depth = (uint8_t)ps->clear_depth;
    g.cull_en = (uint8_t)(!ps->clear && cull_en);
    g.cull_cw = (uint8_t)cull_cw;
    g.fix_a = ps->fix_a; g.fix_b = ps->fix_b; g.write_mask = ps->write_mask;
    if (g_glr_have_last && !memcmp(&g, &g_glr_last, sizeof g)) return;
    g_glr_last = g;
    g_glr_have_last = 1;
    glr_state(&g);
}

static inline uint8_t col8(float v) { return (uint8_t)(v < 0.f ? 0.f : v > 255.f ? 255.f : v); }

// screen-space vertex -> clip space (FBOs cover 512 x 512 PSP pixels; depth 0..65535)
static void glr_vtx(GlrVtx *o, float x, float y, float z, float w, float u, float v, const float *col) {
    if (z < 0.f) z = 0.f;
    if (z > 65535.f) z = 65535.f;
    o->x = (x / 256.f - 1.f) * w;
    o->y = (y / 256.f - 1.f) * w;
    o->z = (z / 32767.5f - 1.f) * w;
    o->w = w;
    o->u = u;
    o->v = v;
    for (int k = 0; k < 4; k++) o->c[k] = col8(col[k]);
}

static void glr_submit(int kind, const SVtx *a, const SVtx *b, const SVtx *c, int flat) {
    const PixState *p = g_cur_ps;
    // texture coordinates: texels in through mode, else already normalized
    float su = p->through && p->tex.w ? 1.f / (float)p->tex.w : 1.f;
    float sv = p->through && p->tex.h ? 1.f / (float)p->tex.h : 1.f;
    switch (kind) {
    case JOB_TRI: {
        GlrVtx *o = glr_vertices(GLR_TRIANGLES, 3);
        const SVtx *v[3] = {a, b, c};
        float fc[4];
        for (int k = 0; k < 4; k++) fc[k] = c->c[k] / c->iw;
        for (int i = 0; i < 3; i++) {
            float w = 1.f / v[i]->iw, col[4];
            for (int k = 0; k < 4; k++) col[k] = flat ? fc[k] : v[i]->c[k] * w;
            glr_vtx(&o[i], v[i]->x, v[i]->y, v[i]->z, w, v[i]->u * w * su, v[i]->v * w * sv, col);
        }
        break;
    }
    case JOB_RECT: {  // corners a, b; colour and depth from b
        GlrVtx *o = glr_vertices(GLR_TRIANGLES, 6);
        float col[4], ua = a->u / a->iw * su, va = a->v / a->iw * sv, ub = b->u / b->iw * su, vb = b->v / b->iw * sv;
        for (int k = 0; k < 4; k++) col[k] = b->c[k] / b->iw;
        glr_vtx(&o[0], a->x, a->y, b->z, 1.f, ua, va, col);
        glr_vtx(&o[1], b->x, a->y, b->z, 1.f, ub, va, col);
        glr_vtx(&o[2], a->x, b->y, b->z, 1.f, ua, vb, col);
        o[3] = o[1];
        glr_vtx(&o[4], b->x, b->y, b->z, 1.f, ub, vb, col);
        o[5] = o[2];
        break;
    }
    case JOB_LINE: {
        GlrVtx *o = glr_vertices(GLR_LINES, 2);
        const SVtx *v[2] = {a, b};
        for (int i = 0; i < 2; i++) {
            float col[4];
            for (int k = 0; k < 4; k++) col[k] = v[i]->c[k] / v[i]->iw;
            glr_vtx(&o[i], v[i]->x + .5f, v[i]->y + .5f, v[i]->z, 1.f, v[i]->u / v[i]->iw * su,
                    v[i]->v / v[i]->iw * sv, col);
        }
        break;
    }
    default: {  // point: a one-pixel quad
        GlrVtx *o = glr_vertices(GLR_TRIANGLES, 6);
        float col[4], u = a->u / a->iw * su, v = a->v / a->iw * sv, x = floorf(a->x), y = floorf(a->y);
        for (int k = 0; k < 4; k++) col[k] = a->c[k] / a->iw;
        glr_vtx(&o[0], x, y, a->z, 1.f, u, v, col);
        glr_vtx(&o[1], x + 1, y, a->z, 1.f, u, v, col);
        glr_vtx(&o[2], x, y + 1, a->z, 1.f, u, v, col);
        o[3] = o[1];
        glr_vtx(&o[4], x + 1, y + 1, a->z, 1.f, u, v, col);
        o[5] = o[2];
    }
    }
}

// Snapshot the pixel state for the primitives that follow.
static void begin_state(const PixState *ps, int cull_en, int cull_cw) {
    g_cur_ps = ps;
    if (g_glr_active) {
        if (ps->clear && ps->clear_color && ps->clear_depth && ps->tg.fb_stride == 512) {
            g_t5_last_fb = 0xFFFFFFFFu;
            g_3d_note_fb = 0xFFFFFFFFu;
        }
        // G21: mark active 3D frame BEFORE glr_begin() -> texrep_glr_upload() so even the very first
        // 3D frame of a fight (and subsequent fights starting on the same par/impar FB) paces fighter
        // HD texture uploads instead of dumping 47-70 textures in one frame (95-212 ms spike).
        if (!ps->clear && ps->z_test && ps->tg.fb_stride == 512 && ps->tg.fb != g_3d_note_fb) {
            g_3d_note_fb = ps->tg.fb;
            texrep_note_3d_frame();
        }
        glr_begin(ps, cull_en, cull_cw);
        return;
    }
    if (!g_nworkers) return;
    {
        const Target *t = &ps->tg;
        uint32_t bpp = t->fb_fmt == 3 ? 4 : 2, rows = (uint32_t)(t->sy2 / t->scale) + 1;
        note_target(t->fb, t->fb + t->fb_stride * rows * bpp);
        if (ps->z_test || ps->clear_depth) note_target(t->zb, t->zb + t->zb_stride * rows * 2);
    }
    // consecutive primitives usually share their state: reuse the last snapshot
    if (g_cur_state >= 0 && !memcmp(&g_states[g_cur_state], ps, sizeof *ps)) return;
    if (g_state_next == NSTATES) {  // wrapping: states still referenced must be done
        g_flush_reason[4]++;
        raster_flush();
        g_state_next = 0;
    }
    g_states[g_state_next] = *ps;
    g_cur_state = g_state_next++;
}

static void submit(int kind, const SVtx *a, const SVtx *b, const SVtx *c, int flat) {
    if (g_glr_active) {
        glr_submit(kind, a, b, c, flat);
        return;
    }
    if (!g_nworkers) {
        Job j = {.kind = (uint8_t)kind, .flat = (uint8_t)flat};
        j.v[0] = *a;
        if (b) j.v[1] = *b;
        if (c) j.v[2] = *c;
        switch (kind) {  // draw inline with the live state
        case JOB_TRI: draw_triangle(g_cur_ps, a, b, c, flat); break;
        case JOB_RECT: draw_rect(g_cur_ps, a, b); break;
        case JOB_LINE: draw_line(g_cur_ps, a, b); break;
        default: draw_point(g_cur_ps, a); break;
        }
        return;
    }
    // Jobs are written past the published end without the lock and made
    // visible in batches by kick(); only a full ring makes us wait.
    if (g_job_pending - g_job_r_min_cache >= NJOBS) {
        pthread_mutex_lock(&g_q_lock);
        g_job_w = g_job_pending;  // publish what we have so workers can drain
        pthread_cond_broadcast(&g_q_work);
        while (g_job_pending - min_read() >= NJOBS) pthread_cond_wait(&g_q_done, &g_q_lock);
        g_job_r_min_cache = min_read();
        pthread_mutex_unlock(&g_q_lock);
    }
    Job *j = &g_jobs[g_job_pending % NJOBS];
    j->kind = (uint8_t)kind;
    j->flat = (uint8_t)flat;
    j->state = (uint16_t)g_cur_state;
    j->v[0] = *a;
    if (b) j->v[1] = *b;
    if (c) j->v[2] = *c;
    g_job_pending++;
}

// Make queued work visible to the workers (end of a primitive batch).
static void kick(void) {
    if (!g_nworkers || g_job_pending == g_job_w) return;
    pthread_mutex_lock(&g_q_lock);
    g_job_w = g_job_pending;
    g_job_r_min_cache = min_read();
    pthread_cond_broadcast(&g_q_work);
    pthread_mutex_unlock(&g_q_lock);
}

// Clip a triangle against the near plane (z > -w) in clip space.
static int clip_near(const Vtx *in, int n, Vtx *out) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        const Vtx *a = &in[i], *b = &in[(i + 1) % n];
        float da = a->z + a->w, db = b->z + b->w;
        if (da >= 0.f) out[m++] = *a;
        if ((da >= 0.f) != (db >= 0.f)) {
            float t = da / (da - db);
            Vtx *o = &out[m++];
            o->x = a->x + (b->x - a->x) * t; o->y = a->y + (b->y - a->y) * t;
            o->z = a->z + (b->z - a->z) * t; o->w = a->w + (b->w - a->w) * t;
            o->u = a->u + (b->u - a->u) * t; o->v = a->v + (b->v - a->v) * t;
            for (int k = 0; k < 4; k++) o->c[k] = a->c[k] + (b->c[k] - a->c[k]) * t;
        }
    }
    return m;
}

static int cull_reject(const SVtx *a, const SVtx *b, const SVtx *c, int odd) {
    if (!(R(GE_CULLFACEENABLE) & 1)) return 0;
    float area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    int ccw = area > 0.f;
    if (odd) ccw = !ccw;
    int cull_cw = R(GE_CULL) & 1;
    return cull_cw ? !ccw : ccw;
}

static void emit_triangle(const PixState *p, const Vtx *a, const Vtx *b, const Vtx *c, int odd, int flat) {
    Vtx in[3] = {*a, *b, *c}, clipped[8];
    int n = 3;
    const Vtx *poly = in;
    if (!p->through) {
        n = clip_near(in, 3, clipped);
        poly = clipped;
        if (n < 3) return;
    }
    SVtx s[8];
    for (int i = 0; i < n; i++) to_screen(&poly[i], &s[i], p->through, p->tg.scale);
    if (!p->through && cull_reject(&s[0], &s[1], &s[2], odd)) return;
    for (int i = 1; i + 1 < n; i++) submit(JOB_TRI, &s[0], &s[i], &s[i + 1], flat);
}

// Precomputed per-draw clip->GL transform so glr triangles skip to_screen (/w) -> glr_vtx (*w).
typedef struct {
    float ax, bx, ay, by, az, bz, vzs, vzc;
    float su, sv;
    int through, flat, cull_en, cull_cw, vxy_flip, vxy_zero;
} GlrXform;

int texrep_is_video(uint32_t addr, int fmt);
static int video_stable_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_VIDEO_STABLE");
        on = !(e && e[0] == '0');
    }
    return on;
}

static int stable_3d_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_STABLE_3D");
        on = !(e && e[0] == '0');
    }
    return on;
}

static void glr_xform_init(GlrXform *x, const PixState *ps, int flat) {
    x->through = ps->through;
    x->flat = flat;
    x->su = ps->through && ps->tex.w ? 1.f / (float)ps->tex.w : 1.f;
    x->sv = ps->through && ps->tex.h ? 1.f / (float)ps->tex.h : 1.f;
    if (ps->through) {
        x->cull_en = 0;
        return;
    }
    float vxs = ge_float(R(GE_VIEWPORTXSCALE)), vxc = ge_float(R(GE_VIEWPORTXCENTER));
    float vys = ge_float(R(GE_VIEWPORTYSCALE)), vyc = ge_float(R(GE_VIEWPORTYCENTER));
    float vzs = ge_float(R(GE_VIEWPORTZSCALE)), vzc = ge_float(R(GE_VIEWPORTZCENTER));
    float ox = (float)(R(GE_OFFSETX) & 0xFFFF) / 16.f;
    float oy = (float)(R(GE_OFFSETY) & 0xFFFF) / 16.f;
    int is_vid = ps->tex.enabled && texrep_is_video(ps->tex.addr, ps->tex.fmt);
    if ((is_vid && video_stable_on()) || (!is_vid && stable_3d_on())) {
        if (!is_vid && (ox != floorf(ox) || oy != floorf(oy))) {
            static int logged_3d;
            if (!logged_3d++) fprintf(stderr, "glr: 3D offset subpixel detectado (ox=%.2f oy=%.2f) -> estabilizado\n", ox, oy);
        }
        ox = floorf(ox);
        oy = floorf(oy);
    }
    x->ax = vxs * (1.f / 256.f);
    x->bx = (vxc - ox) * (1.f / 256.f) - 1.f;
    x->ay = vys * (1.f / 256.f);
    x->by = (vyc - oy) * (1.f / 256.f) - 1.f;
    x->az = vzs * (1.f / 32767.5f);
    x->bz = vzc * (1.f / 32767.5f) - 1.f;
    x->vzs = vzs;
    x->vzc = vzc;
    x->cull_en = R(GE_CULLFACEENABLE) & 1;
    x->cull_cw = R(GE_CULL) & 1;
    x->vxy_zero = (vxs == 0.f || vys == 0.f);
    x->vxy_flip = (vxs * vys) < 0.f;
}

static inline int glr_cull_reject(const GlrXform *x, const Vtx *a, const Vtx *b, const Vtx *c, int odd) {
    float det = a->w * (b->x * c->y - b->y * c->x) -
                b->w * (a->x * c->y - a->y * c->x) +
                c->w * (a->x * b->y - a->y * b->x);
    int ccw;
    if (det == 0.f || x->vxy_zero || a->w == 0.f || b->w == 0.f || c->w == 0.f) {
        ccw = 0;
    } else {
        int neg = (det < 0.f) ^ x->vxy_flip ^ (a->w < 0.f) ^ (b->w < 0.f) ^ (c->w < 0.f);
        ccw = !neg;
    }
    if (odd) ccw = !ccw;
    return x->cull_cw ? !ccw : ccw;
}

static inline void glr_put_vtx(GlrVtx *o, const GlrXform *x, const Vtx *v, const uint8_t *flat_c) {
    if (x->through) {
        float z = v->z < 0.f ? 0.f : v->z > 65535.f ? 65535.f : v->z;
        o->x = v->x * (1.f / 256.f) - 1.f;
        o->y = v->y * (1.f / 256.f) - 1.f;
        o->z = z * (1.f / 32767.5f) - 1.f;
        o->w = 1.f;
        o->u = v->u * x->su;
        o->v = v->v * x->sv;
    } else {
        float w = v->w, cz;
        o->x = v->x * x->ax + w * x->bx;
        o->y = v->y * x->ay + w * x->by;
        if (w > 0.f) {
            cz = v->z * x->az + w * x->bz;
            if (cz < -w) cz = -w;
            else if (cz > w) cz = w;
        } else {
            float sz = v->z / w * x->vzs + x->vzc;
            if (sz < 0.f) sz = 0.f;
            else if (sz > 65535.f) sz = 65535.f;
            cz = (sz * (1.f / 32767.5f) - 1.f) * w;
        }
        o->z = cz;
        o->w = w;
        o->u = v->u;
        o->v = v->v;
    }
    if (flat_c) {
        memcpy(o->c, flat_c, 4);
    } else {
        o->c[0] = col8(v->c[0]);
        o->c[1] = col8(v->c[1]);
        o->c[2] = col8(v->c[2]);
        o->c[3] = col8(v->c[3]);
    }
}

static inline void glr_emit_tri3(GlrVtx *o, const GlrXform *x, const Vtx *a, const Vtx *b, const Vtx *c) {
    if (x->flat) {
        uint8_t fc[4] = {col8(c->c[0]), col8(c->c[1]), col8(c->c[2]), col8(c->c[3])};
        glr_put_vtx(&o[0], x, a, fc);
        glr_put_vtx(&o[1], x, b, fc);
        glr_put_vtx(&o[2], x, c, fc);
    } else {
        glr_put_vtx(&o[0], x, a, NULL);
        glr_put_vtx(&o[1], x, b, NULL);
        glr_put_vtx(&o[2], x, c, NULL);
    }
}

static void emit_triangle_glr(const GlrXform *x, const Vtx *a, const Vtx *b, const Vtx *c, int odd) {
    if (x->through) {
        GlrVtx *o = glr_vertices(GLR_TRIANGLES, 3);
        glr_emit_tri3(o, x, a, b, c);
        return;
    }
    float da = a->z + a->w, db = b->z + b->w, dc = c->z + c->w;
    if (da >= 0.f && db >= 0.f && dc >= 0.f) {
        if (x->cull_en && glr_cull_reject(x, a, b, c, odd)) return;
        GlrVtx *o = glr_vertices(GLR_TRIANGLES, 3);
        glr_emit_tri3(o, x, a, b, c);
        return;
    }
    if (da < 0.f && db < 0.f && dc < 0.f) return;
    Vtx in[3] = {*a, *b, *c}, clipped[8];
    int n = clip_near(in, 3, clipped);
    if (n < 3) return;
    if (x->cull_en && glr_cull_reject(x, &clipped[0], &clipped[1], &clipped[2], odd)) return;
    GlrVtx *o = glr_vertices(GLR_TRIANGLES, (n - 2) * 3);
    for (int i = 1; i + 1 < n; i++, o += 3) glr_emit_tri3(o, x, &clipped[0], &clipped[i], &clipped[i + 1]);
}

#define MAX_VERTS 65536
static Vtx g_verts[MAX_VERTS];

static void draw_prim(int prim, int count);
void gpu_draw_prim(int prim, int count) {
    uint64_t t0 = hle_time_us();
    draw_prim(prim, count);
    g_prim_us += hle_time_us() - t0;
}

static int ge_dirty_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_GE_DIRTY");
        on = !(e && e[0] == '0');
    }
    return on;
}

static void glr_fill_tnl_state(GlrTnlState *ts, GlrTnlXform *xf, const VFormat *f, int flat, int snap_off) {
    memset(ts, 0, sizeof *ts);
    memset(xf, 0, sizeof *xf);
    const float inv255 = 1.f / 255.f;
    static const float k_sscale[4] = {1.f, 1.f / 128.f, 1.f / 32768.f, 1.f};
    const int use_dirty = ge_dirty_enabled();
    const uint32_t dirty = use_dirty ? g_ge.dirty : GE_DIRTY_ALL;

    // S2.33: cache VP matrix, world rows, MVP product and LightDraw across draws while GE registers stay unchanged
    static float s_vp[16], s_zmap[2], s_world_r[12], s_mvp[16];
    static int s_vp_valid, s_snap_off = -1, s_world_valid, s_mvp_valid;
    static LightDraw s_ld;
    static int s_ld_valid, s_ld_has_col = -1;

    int vp_changed = !s_vp_valid || (dirty & GE_DIRTY_VP) || s_snap_off != snap_off;
    if (vp_changed) {
        float vxs = ge_float(R(GE_VIEWPORTXSCALE)), vxc = ge_float(R(GE_VIEWPORTXCENTER));
        float vys = ge_float(R(GE_VIEWPORTYSCALE)), vyc = ge_float(R(GE_VIEWPORTYCENTER));
        float vzs = ge_float(R(GE_VIEWPORTZSCALE)), vzc = ge_float(R(GE_VIEWPORTZCENTER));
        float ox = (float)(R(GE_OFFSETX) & 0xFFFF) / 16.f;
        float oy = (float)(R(GE_OFFSETY) & 0xFFFF) / 16.f;
        if (snap_off) {
            ox = floorf(ox);
            oy = floorf(oy);
        }
        float ax = vxs * (1.f / 256.f), bx = (vxc - ox) * (1.f / 256.f) - 1.f;
        float ay = vys * (1.f / 256.f), by = (vyc - oy) * (1.f / 256.f) - 1.f;
        float az = vzs * (1.f / 32767.5f), bz = vzc * (1.f / 32767.5f) - 1.f;

        float pgl[16];
        for (int c = 0; c < 4; c++) {
            const float *sc = g_ge.proj + c * 4;
            float *dc = pgl + c * 4;
            dc[0] = ax * sc[0] + bx * sc[3];
            dc[1] = ay * sc[1] + by * sc[3];
            dc[2] = sc[2];
            dc[3] = sc[3];
        }
        mul44_43(pgl, g_ge.view, s_vp);
        memcpy(g_t5_vp, s_vp, sizeof g_t5_vp);
        s_zmap[0] = az;
        s_zmap[1] = bz;
        s_snap_off = snap_off;
        s_vp_valid = 1;
        s_mvp_valid = 0;
        if (use_dirty) g_ge.dirty &= ~GE_DIRTY_VP;
    }
    ts->zmap[0] = s_zmap[0];
    ts->zmap[1] = s_zmap[1];

    if (!s_world_valid || (dirty & GE_DIRTY_WORLD)) {
        for (int r = 0; r < 3; r++) {  // g_ge.world is column-major 4x3; the record holds rows
            s_world_r[r * 4 + 0] = g_ge.world[0 * 3 + r];
            s_world_r[r * 4 + 1] = g_ge.world[1 * 3 + r];
            s_world_r[r * 4 + 2] = g_ge.world[2 * 3 + r];
            s_world_r[r * 4 + 3] = g_ge.world[9 + r];
        }
        s_world_valid = 1;
        s_mvp_valid = 0;
        if (use_dirty) g_ge.dirty &= ~GE_DIRTY_WORLD;
    }
    memcpy(xf->world_r, s_world_r, sizeof xf->world_r);

    float us = ge_float(R(GE_TEXSCALEU)), uo = ge_float(R(GE_TEXOFFSETU));
    float vs = ge_float(R(GE_TEXSCALEV)), vo = ge_float(R(GE_TEXOFFSETV));
    xf->uv[0] = k_sscale[f->tc] * us;
    xf->uv[1] = k_sscale[f->tc] * vs;
    xf->uv[2] = uo;
    xf->uv[3] = vo;

    ts->col_fmt = (uint8_t)f->col;
    if (f->col == 0) {
        float mc[4];
        material_color(mc);
        for (int i = 0; i < 4; i++) xf->mat_col[i] = mc[i] * inv255;
    }
    ts->tc_on = (uint8_t)(f->tc != 0);
    ts->nw = (uint8_t)(f->wt ? f->nw : 0);
    ts->pos_scale = k_sscale[f->pos];
    ts->nrm_scale = k_sscale[f->nrm];
    ts->wt_scale = k_sscale[f->wt];
    ts->flat = (uint8_t)(flat != 0);
    ts->lit = (uint8_t)((R(GE_LIGHTINGENABLE) & 1) != 0);

    if (ts->lit) {
        int has_col = f->col != 0;
        if (!s_ld_valid || (dirty & GE_DIRTY_LIGHTS) || s_ld_has_col != has_col) {
            light_draw_init(&s_ld, has_col);
            s_ld_has_col = has_col;
            s_ld_valid = 1;
            if (use_dirty) g_ge.dirty &= ~GE_DIRTY_LIGHTS;
        }
        const LightDraw *ld = &s_ld;
        for (int i = 0; i < 4; i++) ts->ga[i] = ld->ga[i];
        for (int i = 0; i < 3; i++) ts->base_out[i] = ld->base_out[i] * inv255;
        ts->base_alpha = ld->base_alpha * inv255;
        ts->spec_exp = ld->spec_exp;
        ts->need_wp = (uint8_t)ld->need_wp;
        ts->rev_norm = (uint8_t)ld->rev_norm;
        ts->mu = (uint8_t)ld->mu;
        ts->nlights = (uint8_t)ld->nlights;
        for (int l = 0; l < ld->nlights; l++) {
            const LightOne *s = &ld->lights[l];
            GlrTnlLight *d = &ts->lights[l];
            memcpy(d->L, s->L, 12);
            memcpy(d->H, s->H, 12);
            memcpy(d->D, s->D, 12);
            d->ka = s->ka; d->kb = s->kb; d->kc = s->kc;
            d->cutoff = s->cutoff; d->ex = s->ex;
            memcpy(d->la, s->la, 12);
            memcpy(d->ld, s->ld, 12);
            memcpy(d->ls, s->ls, 12);
            for (int i = 0; i < 3; i++) {
                d->la_ma[i] = s->la_ma[i] * inv255;
                d->ld_md[i] = s->ld_md[i] * inv255;
                d->ls_ms[i] = s->ls_ms[i] * inv255;
            }
            d->kind = s->kind;
            d->comp = s->comp;
        }
    }

    if (!ts->nw && !ts->need_wp) {
        if (!s_mvp_valid) {
            mul44_43(s_vp, g_ge.world, s_mvp);
            s_mvp_valid = 1;
        }
        memcpy(xf->mat, s_mvp, sizeof xf->mat);
    } else {
        memcpy(xf->mat, s_vp, sizeof xf->mat);
    }
}

static void draw_prim(int prim, int count) {
    g_prims++;
    if (count <= 0) return;
    if (count > MAX_VERTS) count = MAX_VERTS;
    VFormat f;
    vformat(&f, R(GE_VERTEXTYPE));
    raster_init();

    int is_clear = R(GE_CLEARMODE) & 1;
    int use_tnl = g_glr_active && !f.through && !is_clear && (prim >= 3 && prim <= 5) &&
                  f.nmorph == 1 && f.pos != 0 && f.idx <= 2;
    uint32_t min_idx = 0, max_idx = (uint32_t)(count - 1);
    if (use_tnl && f.idx != 0) {
        const uint8_t *ip = host(g_ge.iaddr);
        min_idx = 0xFFFFFFFFu;
        max_idx = 0u;
        if (f.idx == 1) {
            for (int i = 0; i < count; i++) {
                uint32_t idx = ip[i];
                if (idx < min_idx) min_idx = idx;
                if (idx > max_idx) max_idx = idx;
            }
        } else {
            for (int i = 0; i < count; i++) {
                uint16_t idx;
                memcpy(&idx, ip + (size_t)i * 2, 2);
                if (idx < min_idx) min_idx = idx;
                if (idx > max_idx) max_idx = idx;
            }
        }
        uint32_t span = max_idx - min_idx + 1u;
        if (span > 4096u && span > (uint32_t)count * 16u) use_tnl = 0;
    }

    int cull_en = use_tnl ? (int)(R(GE_CULLFACEENABLE) & 1) : 0;
    int cull_cw = use_tnl ? (int)(R(GE_CULL) & 1) : 0;
    static PixState s_ps;
    static int s_ps_valid, s_ps_through, s_ps_cull_en, s_ps_cull_cw, s_ps_epoch, s_ps_pending;
    int cur_epoch = g_glr_active ? texrep_epoch() : 0;
    if (g_glr_active && ge_dirty_enabled() && s_ps_valid && !(g_ge.dirty & GE_DIRTY_PIX) && !s_ps_pending &&
        g_glr_have_last && s_ps_through == f.through && s_ps_cull_en == cull_en && s_ps_cull_cw == cull_cw &&
        s_ps_epoch == cur_epoch) {
        g_cur_ps = &s_ps;
    } else {
        pix_state(&s_ps, f.through);
        begin_state(&s_ps, cull_en, cull_cw);
        if (g_glr_active) {
            s_ps_valid = 1;
            s_ps_through = f.through;
            s_ps_cull_en = cull_en;
            s_ps_cull_cw = cull_cw;
            s_ps_epoch = cur_epoch;
            s_ps_pending = s_ps.tex.enabled && s_ps.tex.rep && !glr_has_texture(s_ps.tex.rep_serial);
            g_ge.dirty &= ~GE_DIRTY_PIX;
        } else {
            s_ps_valid = 0;
        }
    }
    const PixState *ps_ptr = &s_ps;
    #define ps (*ps_ptr)
    // claude-s2 E25b: debug, the PSP draws that follow the T5 stage in the same framebuffer. TKDR_T5_PSPLOG=1 logs them
    // ("t5psp:") once every 600 stage frames; TKDR_T5_PSPSKIP=a-b skips draws a..b (0 = the first one after the stage).
    int psp_skip = 0;
    {
        static int s_plog = -1, s_sa = -1, s_sb = -1;
        static uint32_t s_n;
        if (s_plog < 0) {
            const char *e = getenv("TKDR_T5_PSPLOG");
            s_plog = e && e[0] == '1';
            e = getenv("TKDR_T5_PSPSKIP");
            if (e && e[0]) {
                s_sa = atoi(e);
                const char *d = strchr(e, '-');
                s_sb = d ? atoi(d + 1) : s_sa;
            }
        }
        if ((s_plog || s_sa >= 0) && g_t5_last_fb != 0xFFFFFFFFu && ps.tg.fb == g_t5_last_fb && !ps.clear) {
            if (g_t5_draw_new) {
                g_t5_draw_new = 0;
                s_n = 0;
            }
            if (s_plog && (g_t5_draw_count % 600u) == 300u)
                fprintf(stderr, "t5psp: %u prim %d n %d tnl %d thr %d wt %d tex %d %08X %dx%d fmt %d bl %d %d/%d eq %d "
                                "fix %06X/%06X z %d/%d at %d mask %08X\n",
                        s_n, prim, count, use_tnl, f.through, f.wt, ps.tex.enabled, ps.tex.addr, ps.tex.w, ps.tex.h,
                        ps.tex.fmt, ps.blend, ps.bl_src, ps.bl_dst, ps.bl_eq, ps.fix_a & 0xFFFFFFu,
                        ps.fix_b & 0xFFFFFFu, ps.z_test, ps.z_write, ps.alpha_test, ps.write_mask);
            psp_skip = s_sa >= 0 && (int)s_n >= s_sa && (int)s_n <= s_sb;
            s_n++;
        }
    }

    int flat = !(R(GE_SHADEMODE) & 1);
    if (use_tnl) {
        uint32_t vbase = g_ge.vaddr, ibase = g_ge.iaddr;
        if (f.idx) g_ge.iaddr += (uint32_t)count * (f.idx == 1 ? 1u : 2u);
        else g_ge.vaddr += (uint32_t)count * (uint32_t)f.size;
        if (count >= 3) {
            static const uint8_t k_glr_prim[6] = {0, 0, 0, GLR_TRIANGLES, GLR_TRIANGLE_STRIP, GLR_TRIANGLE_FAN};
            GlrTnlState ts;
            GlrTnlXform xf;
            int is_vid = ps.tex.enabled && texrep_is_video(ps.tex.addr, ps.tex.fmt);
            int snap_off = (is_vid && video_stable_on()) || (!is_vid && stable_3d_on());
            if (!is_vid && snap_off) {
                float ox_chk = (float)(R(GE_OFFSETX) & 0xFFFF) / 16.f;
                float oy_chk = (float)(R(GE_OFFSETY) & 0xFFFF) / 16.f;
                if (ox_chk != floorf(ox_chk) || oy_chk != floorf(oy_chk)) {
                    static int logged_tnl;
                    if (!logged_tnl++) fprintf(stderr, "glr: TNL 3D offset subpixel detectado (ox=%.2f oy=%.2f) -> estabilizado\n", ox_chk, oy_chk);
                }
            }
            glr_fill_tnl_state(&ts, &xf, &f, flat, snap_off);
            GlrTnlDraw td = {
                .prim = k_glr_prim[prim],
                .pos_fmt = (uint8_t)f.pos,
                .tc_fmt = (uint8_t)f.tc,
                .col_fmt = (uint8_t)f.col,
                .nrm_fmt = (uint8_t)f.nrm,
                .wt_fmt = (uint8_t)f.wt,
                .nw = ts.nw,
                .idx_fmt = (uint8_t)f.idx,
                .vstride = (uint16_t)f.size,
                .off_pos = (uint16_t)f.off_pos,
                .off_tc = (uint16_t)f.off_tc,
                .off_col = (uint16_t)f.off_col,
                .off_nrm = (uint16_t)f.off_nrm,
                .off_wt = (uint16_t)f.off_wt,
                .nverts = f.idx ? (max_idx - min_idx + 1u) : (uint32_t)count,
                .nidx = f.idx ? (uint32_t)count : 0u,
            };
            const void *vdata = host(vbase + (f.idx ? min_idx * (uint32_t)f.size : 0u));
            const void *idata = f.idx ? host(ibase) : NULL;
            {
                int t5_sid = t5stage_active();
                if (t5_sid >= 0 && !ps.clear && ps.z_test && ps.tg.fb_stride == 512 && ts.nw > 0 &&
                    ps.tg.fb != g_t5_last_fb) {
                    // claude-s2 E8d: f_089422AC folds a floating origin (0x08B64090, negated) into the view. In open
                    // stages it holds the camera X/Z (Ryujinx, TDR 34: origin == LookAt camera, vp eye at x = z = 0), so
                    // the frame is drawn in (world - origin) and the absolute T5 stage is shifted by -origin; in walled
                    // stages it is 0. TKDR_T5_ORIGIN: -1 = -origin (default, measured), 1 = +origin, 0 = off (debug).
                    static int s_org_sign = 2;
                    if (s_org_sign == 2) {
                        const char *e = getenv("TKDR_T5_ORIGIN");
                        s_org_sign = !e || !*e ? -1 : atoi(e) < 0 ? -1 : atoi(e) > 0 ? 1 : 0;
                    }
                    float org[3] = {0.f, 0.f, 0.f};
                    if (s_org_sign) {
                        float off[3];
                        memcpy(off, host(0x08B64090u), sizeof off);
                        for (int k = 0; k < 3; k++) org[k] = (off[k] == off[k]) ? (float)s_org_sign * off[k] : 0.f;
                    }
                    // E8d: once per TDR stage, the vp camera, the floating origin, the LookAt camera (0x09B0FFB0 + 488,
                    // f_089422AC) and the TDR stage id
                    static uint32_t s_org_sid = 0xFFFFFFFFu;
                    if (mem_r32(0x08B756D4u) != s_org_sid) {
                        s_org_sid = mem_r32(0x08B756D4u);
                        float eye[3] = {0.f, 0.f, 0.f}, off[3], cam[3];
                        t5stage_eye_from_vp(g_t5_vp, eye);
                        memcpy(off, host(0x08B64090u), sizeof off);
                        memcpy(cam, host(0x09B10198u), sizeof cam);
                        float tgt0[3];
                        memcpy(tgt0, host(0x09B101B0u), sizeof tgt0);
                        uint32_t sid;
                        memcpy(&sid, host(0x08B756D4u), sizeof sid);
                        fprintf(stderr, "t5origen: TDR %u ojo_vp (%.0f, %.0f, %.0f) origen (%.0f, %.0f, %.0f) "
                                        "camara (%.0f, %.0f, %.0f) objetivo (%.0f, %.0f, %.0f)\n", sid, eye[0], eye[1], eye[2],
                                off[0], off[1], off[2], cam[0], cam[1], cam[2], tgt0[0], tgt0[1], tgt0[2]);
                    }
                    // claude-s2 E8e: LookAt target (0x09B0FFB0 + 512, f_089422AC), absolute like the camera
                    float tgt[3], focus[2];
                    memcpy(tgt, host(0x09B101B0u), sizeof tgt);
                    focus[0] = tgt[0] == tgt[0] ? tgt[0] : 0.f;
                    focus[1] = tgt[2] == tgt[2] ? tgt[2] : 0.f;
                    // claude-s2 E20a: camera vector of TDR's OROT view-angle fade (f_089A37F0 reads it at 0x09B785B0;
                    // only X/Z count). TKDR_T5_OROT_V=l uses LookAt target - camera instead (also the fallback when the
                    // global is not finite or has no horizontal part). Logged every 600 stage frames with the LookAt pair.
                    float camdir[3], cdg[3], ccam[3];
                    memcpy(cdg, host(0x09B785B0u), sizeof cdg);
                    memcpy(ccam, host(0x09B10198u), sizeof ccam);
                    float cdl[3] = {tgt[0] - ccam[0], tgt[1] - ccam[1], tgt[2] - ccam[2]};
                    static int s_cd_src = -1;
                    if (s_cd_src < 0) {
                        const char *e = getenv("TKDR_T5_OROT_V");
                        s_cd_src = (e && e[0] == 'l') ? 1 : 0;
                    }
                    int g_ok = cdg[0] == cdg[0] && cdg[1] == cdg[1] && cdg[2] == cdg[2] &&
                               fabsf(cdg[0]) + fabsf(cdg[2]) > 1e-6f && fabsf(cdg[0]) + fabsf(cdg[2]) < 1e12f;
                    memcpy(camdir, (s_cd_src == 0 && g_ok) ? cdg : cdl, sizeof camdir);
                    static uint32_t s_cd_n;
                    if ((s_cd_n++ % 600u) == 300u) {
                        float lg = sqrtf(cdg[0] * cdg[0] + cdg[2] * cdg[2]), ll = sqrtf(cdl[0] * cdl[0] + cdl[2] * cdl[2]);
                        fprintf(stderr, "t5oro: V global (%.3f, %.3f, %.3f)%s, objetivo-camara (%.0f, %.0f, %.0f), "
                                        "coseno horizontal %.3f\n", cdg[0], cdg[1], cdg[2], g_ok ? "" : " (no valido)",
                                cdl[0], cdl[1], cdl[2],
                                (lg > 0.f && ll > 0.f) ? (cdg[0] * cdl[0] + cdg[2] * cdl[2]) / (lg * ll) : 0.f);
                    }
                    glr_t5stage_draw(t5_sid, g_t5_vp, ts.zmap, org, focus, camdir);
                    g_t5_last_fb = ps.tg.fb;
                    g_t5_draw_new = 1;
                    g_t5_draw_count++;
                    psp_skip = 0;
                }
                if ((t5char_side_on(0) || t5char_side_on(1)) && !ps.clear && ps.z_test && ps.tg.fb_stride == 512 &&
                    ps.tg.fb != g_t5char_last_fb) {
                    int drawn = 0;
                    for (int side = 0; side < 2; side++) {
                        float body[T5CHAR_BODY_BONES * 12], head[T5CHAR_HEAD_BONES * 12];
                        int hb = 0, hh = 0;
                        if (t5char_take_pending(side, body, &hb, head, &hh)) {
                            glr_t5char_draw(g_t5_vp, ts.zmap, body, hb, head, hh);
                            drawn = 1;
                        }
                    }
                    if (drawn) g_t5char_last_fb = ps.tg.fb;
                }
            }
            if (!psp_skip) glr_tnl_draw(&ts, &xf, ts.nw ? g_ge.bone[0] : NULL, &td, vdata, idata, f.idx ? min_idx : 0u);
        }
        return;
    }

    // gather vertices (indexed or sequential)
    GeomDraw gd;
    geom_draw_init(&gd, &f);
    uint32_t vbase = g_ge.vaddr;
    int max_index = 0;
    for (int i = 0; i < count; i++) {
        int idx = i;
        if (f.idx == 1) idx = mem_r8(g_ge.iaddr + (uint32_t)i);
        else if (f.idx == 2) idx = mem_r16(g_ge.iaddr + (uint32_t)i * 2);
        else if (f.idx == 3) idx = (int)(mem_r32(g_ge.iaddr + (uint32_t)i * 4) & 0xFFFF);
        if (idx > max_index) max_index = idx;
        decode_vertex(&f, &gd, vbase + (uint32_t)idx * (uint32_t)(f.size * f.nmorph), &g_verts[i]);
    }
    // the vertex/index pointers advance past what was consumed
    if (f.idx) g_ge.iaddr += (uint32_t)count * (f.idx == 1 ? 1u : f.idx == 2 ? 2u : 4u);
    else g_ge.vaddr += (uint32_t)count * (uint32_t)(f.size * f.nmorph);

    Vtx *v = g_verts;
    if (g_glr_active && psp_skip) return;  // claude-s2 E25b
    if (g_glr_active && (prim >= 3 && prim <= 5)) {
        GlrXform gx;
        glr_xform_init(&gx, &ps, flat);
        switch (prim) {
        case 3:
            for (int i = 0; i + 2 < count; i += 3) emit_triangle_glr(&gx, &v[i], &v[i + 1], &v[i + 2], 0);
            break;
        case 4:
            for (int i = 0; i + 2 < count; i++) emit_triangle_glr(&gx, &v[i], &v[i + 1], &v[i + 2], i & 1);
            break;
        case 5:
            for (int i = 1; i + 1 < count; i++) emit_triangle_glr(&gx, &v[0], &v[i], &v[i + 1], 0);
            break;
        }
        (void)max_index;
        return;
    }
    switch (prim) {
    case 0:  // points
        for (int i = 0; i < count; i++) {
            SVtx s;
            to_screen(&v[i], &s, f.through, ps.tg.scale);
            submit(JOB_POINT, &s, NULL, NULL, 0);
        }
        break;
    case 1: case 2:  // lines, line strip
        for (int i = 0; i + 1 < count; i += prim == 1 ? 2 : 1) {
            SVtx a, b;
            to_screen(&v[i], &a, f.through, ps.tg.scale);
            to_screen(&v[i + 1], &b, f.through, ps.tg.scale);
            submit(JOB_LINE, &a, &b, NULL, 0);
        }
        break;
    case 3:  // triangles
        for (int i = 0; i + 2 < count; i += 3) emit_triangle(&ps, &v[i], &v[i + 1], &v[i + 2], 0, flat);
        break;
    case 4:  // strip
        for (int i = 0; i + 2 < count; i++) emit_triangle(&ps, &v[i], &v[i + 1], &v[i + 2], i & 1, flat);
        break;
    case 5:  // fan
        for (int i = 1; i + 1 < count; i++) emit_triangle(&ps, &v[0], &v[i], &v[i + 1], 0, flat);
        break;
    case 6:  // rectangles
        for (int i = 0; i + 1 < count; i += 2) {
            SVtx a, b;
            to_screen(&v[i], &a, f.through, ps.tg.scale);
            to_screen(&v[i + 1], &b, f.through, ps.tg.scale);
            submit(JOB_RECT, &a, &b, NULL, 0);
        }
        break;
    }
    (void)max_index;
    kick();
    #undef ps
}

// ---------------------------------------------------------------- transfers

// Copy a rectangle between two VRAM/RAM surfaces (GE_TRANSFERSTART).
void gpu_block_transfer(void) {
    g_flush_reason[2]++;
    raster_flush();
    const uint32_t *r = g_ge.cmd;
    if (g_glr_active) {
        uint32_t s0 = (r[GE_TRANSFERSRC] & 0xFFFFF0u) | ((r[GE_TRANSFERSRCW] & 0xFF0000u) << 8);
        uint32_t d0 = (r[GE_TRANSFERDST] & 0xFFFFF0u) | ((r[GE_TRANSFERDSTW] & 0xFF0000u) << 8);
        glr_note_fb_access("block transfer (source)", s0, s0 + 1);
        glr_note_fb_access("block transfer (destination)", d0, d0 + 1);
    }
    uint32_t src = (r[GE_TRANSFERSRC] & 0xFFFFF0u) | ((r[GE_TRANSFERSRCW] & 0xFF0000u) << 8);
    uint32_t dst = (r[GE_TRANSFERDST] & 0xFFFFF0u) | ((r[GE_TRANSFERDSTW] & 0xFF0000u) << 8);
    uint32_t sstride = r[GE_TRANSFERSRCW] & 0x7F8u, dstride = r[GE_TRANSFERDSTW] & 0x7F8u;
    uint32_t sx = r[GE_TRANSFERSRCPOS] & 0x3FF, sy = (r[GE_TRANSFERSRCPOS] >> 10) & 0x3FF;
    uint32_t dx = r[GE_TRANSFERDSTPOS] & 0x3FF, dy = (r[GE_TRANSFERDSTPOS] >> 10) & 0x3FF;
    uint32_t w = (r[GE_TRANSFERSIZE] & 0x3FF) + 1, h = ((r[GE_TRANSFERSIZE] >> 10) & 0x3FF) + 1;
    uint32_t bpp = (r[GE_TRANSFERSTART] & 1) ? 4 : 2;
    surf_resolve_range(src + (sy * sstride + sx) * bpp, src + ((sy + h) * sstride) * bpp);
    surf_resolve_range(dst + (dy * dstride + dx) * bpp, dst + ((dy + h) * dstride) * bpp);
    for (uint32_t y = 0; y < h; y++)
        memmove(host(dst + ((dy + y) * dstride + dx) * bpp), host(src + ((sy + y) * sstride + sx) * bpp),
                w * bpp);
    surf_transfer(src, sstride, sx, sy, dst, dstride, dx, dy, w, h, bpp);
    surf_vram_written(dst + (dy * dstride + dx) * bpp, dst + ((dy + h) * dstride) * bpp, g_transfer_target);
}

// LOADCLUT: copy n*32 bytes of palette into the GE's internal palette.
void gpu_load_clut(void) {
    uint32_t addr = (R(GE_CLUTADDR) & 0xFFFFF0u) | ((R(GE_CLUTADDRUPPER) << 8) & 0x0F000000u);
    uint32_t bytes = (R(GE_LOADCLUT) & 0x3F) * 32;
    if (bytes > sizeof g_ge.clut) bytes = sizeof g_ge.clut;
    memcpy(g_ge.clut, host(addr), bytes);
    g_clut_dirty = 1;
    texrep_clut_loaded(bytes);
}
