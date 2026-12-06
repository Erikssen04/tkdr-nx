// S2.38: Native GLES3 / OpenGL 3.3 renderer for classic Tekken 5 stages (T5ST v1).
// Draws the PS3 NDP3 geometry + NTP3 DXT5 textures directly into glr.c's active FBO
// and depth buffer using the exact GE viewport*proj*view matrix and zmap.
#include "t5stage.h"
#include "t5mob.h"
#include "../perf_opts.h"  // claude-s2 E11d: animated crowd

#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SWITCH__)
#include <switch.h>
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

#ifndef GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT 0x83F1
#endif
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT5_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#endif

// ---- Binary format T5ST v2 (claude-s2 E1; matches nx/tools/t5stages/extract.py)

typedef struct {
    char magic[4];  // "T5ST"
    uint32_t version;
    uint32_t stage_id;
    uint32_t n_tex;
    uint32_t n_sub;
    uint32_t n_vert;
    uint32_t n_idx;
    uint32_t reserved;
} T5StHdr;

typedef struct {
    uint16_t w, h;
    uint32_t fmt;      // 0 = DXT1, 2 = DXT5
    uint32_t gidx;
    uint32_t data_off;
    uint32_t data_sz;
} T5StTex;

typedef struct {
    int16_t idx;
    uint8_t wrap_s, wrap_t;
    uint8_t uvset, pad;
    uint16_t map_mode;
} T5StTexRef;  // 8 bytes

// NDP3 materials use Namco's NUD layout: raw blend factors, alpha test and cull as stored by the game
typedef struct {
    uint32_t first_index;
    uint32_t index_count;
    uint8_t layer;
    uint8_t tex_count;
    int16_t bone;         // NDP3 singleBind (-1 = static)
    uint16_t src_factor;  // 0 = opaque
    uint16_t dst_factor;  // 1 = 1-srcA, 2 = ONE (additive), others TBD
    uint8_t alpha_test;
    uint8_t alpha_func;
    uint16_t alpha_ref;
    uint16_t cull;        // 0 = two-sided, 0x0405 = cull back
    uint8_t envmap;
    uint8_t n_props;
    uint32_t flags;
    T5StTexRef tex[4];
    uint32_t zforce;      // claude-s2 E17b: layer-0 ZFORCE tag in metres (0 = none; padding in older files)
    float uvofs[8];       // NU_vUVofs
} T5StSub;  // 96 bytes

typedef struct {
    float x, y, z;
    float u0, v0;
    float u1, v1;
    uint8_t r, g, b, a;
    uint32_t layer_bone;
} T5StVert;  // 36 bytes

_Static_assert(sizeof(T5StSub) == 96, "T5StSub v2");
_Static_assert(sizeof(T5StVert) == 36, "T5StVert v2");

// ---- Path resolution & state shared across guest / GE / GL threads

static volatile int g_active_stage = -1;
static int8_t g_has_cache[32];  // 0 unknown, 1 yes, -1 no

static int find_stage_path(int stage_id, char *out, size_t n) {
    const char *env = getenv("TKDR_T5_STAGES_DIR");
    const char *dirs[3] = {env, "stages/t5", "local/stages/t5"};
    for (int i = 0; i < 3; i++) {
        if (!dirs[i] || !dirs[i][0]) continue;
        snprintf(out, n, "%s/stage_%02d.bin", dirs[i], stage_id);
        FILE *f = fopen(out, "rb");
        if (f) {
            fclose(f);
            return 1;
        }
    }
    return 0;
}

int t5stage_has_stage(int stage_id) {
    if (stage_id < 0 || stage_id >= 32) return 0;
    int8_t c = __atomic_load_n(&g_has_cache[stage_id], __ATOMIC_ACQUIRE);
    if (c != 0) return c > 0;
    char path[512];
    int ok = find_stage_path(stage_id, path, sizeof path);
    __atomic_store_n(&g_has_cache[stage_id], ok ? 1 : -1, __ATOMIC_RELEASE);
    fprintf(stderr, "t5stage: stage_%02d.bin %s%s\n", stage_id, ok ? "encontrado en " : "no encontrado",
            ok ? path : "");
    return ok;
}

void t5stage_set_active(int stage_id) {
    __atomic_store_n(&g_active_stage, stage_id, __ATOMIC_RELEASE);
}

int t5stage_active(void) {
    return __atomic_load_n(&g_active_stage, __ATOMIC_ACQUIRE);
}

// claude-s2 E0b: frames in which a T5 stage was actually drawn (TKDR_T5_FORCE=all cycles on this)
static volatile uint32_t g_drawn_frames;
uint32_t t5stage_frames(void) {
    return __atomic_load_n(&g_drawn_frames, __ATOMIC_RELAXED);
}

// ---- Software DXT1/DXT5 fallback (only used if GPU lacks S3TC)

static void decode_dxt_color(const uint8_t *blk, uint8_t c[4][4], int allow_trans) {
    uint16_t c0 = (uint16_t)(blk[0] | (blk[1] << 8));
    uint16_t c1 = (uint16_t)(blk[2] | (blk[3] << 8));
    c[0][0] = (uint8_t)(((c0 >> 11) & 31) * 255 / 31);
    c[0][1] = (uint8_t)(((c0 >> 5) & 63) * 255 / 63);
    c[0][2] = (uint8_t)((c0 & 31) * 255 / 31);
    c[0][3] = 255;
    c[1][0] = (uint8_t)(((c1 >> 11) & 31) * 255 / 31);
    c[1][1] = (uint8_t)(((c1 >> 5) & 63) * 255 / 63);
    c[1][2] = (uint8_t)((c1 & 31) * 255 / 31);
    c[1][3] = 255;
    if (!allow_trans || c0 > c1) {
        for (int k = 0; k < 3; k++) {
            c[2][k] = (uint8_t)((2 * c[0][k] + c[1][k]) / 3);
            c[3][k] = (uint8_t)((c[0][k] + 2 * c[1][k]) / 3);
        }
        c[2][3] = c[3][3] = 255;
    } else {
        for (int k = 0; k < 3; k++) {
            c[2][k] = (uint8_t)((c[0][k] + c[1][k]) / 2);
            c[3][k] = 0;
        }
        c[2][3] = 255;
        c[3][3] = 0;
    }
}

static uint8_t *decode_s3tc_rgba(const uint8_t *src, int w, int h, int is_dxt5) {
    uint8_t *out = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!out) return NULL;
    int bw = (w + 3) / 4, bh = (h + 3) / 4;
    int bpb = is_dxt5 ? 16 : 8;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            const uint8_t *b = src + ((size_t)by * (size_t)bw + (size_t)bx) * (size_t)bpb;
            uint8_t a_lut[8];
            uint64_t a_bits = 0;
            if (is_dxt5) {
                a_lut[0] = b[0];
                a_lut[1] = b[1];
                if (a_lut[0] > a_lut[1]) {
                    for (int k = 1; k <= 6; k++)
                        a_lut[1 + k] = (uint8_t)(((7 - k) * a_lut[0] + k * a_lut[1]) / 7);
                } else {
                    for (int k = 1; k <= 4; k++)
                        a_lut[1 + k] = (uint8_t)(((5 - k) * a_lut[0] + k * a_lut[1]) / 5);
                    a_lut[6] = 0;
                    a_lut[7] = 255;
                }
                for (int k = 0; k < 6; k++) a_bits |= (uint64_t)b[2 + k] << (8 * k);
                b += 8;
            }
            uint8_t col[4][4];
            decode_dxt_color(b, col, !is_dxt5);
            uint32_t cbits = (uint32_t)b[4] | ((uint32_t)b[5] << 8) | ((uint32_t)b[6] << 16) | ((uint32_t)b[7] << 24);
            for (int py = 0; py < 4; py++) {
                int y = by * 4 + py;
                if (y >= h) continue;
                for (int px = 0; px < 4; px++) {
                    int x = bx * 4 + px;
                    if (x >= w) continue;
                    int idx = py * 4 + px;
                    int ci = (int)((cbits >> (2 * idx)) & 3u);
                    uint8_t *dst = out + ((size_t)y * (size_t)w + (size_t)x) * 4u;
                    dst[0] = col[ci][0];
                    dst[1] = col[ci][1];
                    dst[2] = col[ci][2];
                    dst[3] = is_dxt5 ? a_lut[(a_bits >> (3 * idx)) & 7u] : col[ci][3];
                }
            }
        }
    }
    return out;
}

// ---- GL resources (GL thread only)

static int g_gl_ready;
static int g_gl_gles;
static int g_gl_earlyz;
static int g_gl_s3tc;
static GLuint g_prog_opaque;
static GLuint g_prog_atest;
static GLuint g_prog_flare;  // gemini-s3 G5: Poolside (13) screen-space sun lens flare
static GLint g_u_flare;
static GLint g_u_vp[2], g_u_zmap[2], g_u_scale[2], g_u_origin[2], g_u_tex[2];
static GLint g_u_aref;  // claude-s2 E3: alpha test reference (g_prog_atest only)
static GLint g_u_uvofs[2];  // claude-s2 E6a: UV scroll offset (NU_vUVofs[4..5] speed * time, wrapped)
static GLint g_u_tex1[2], g_u_eye[2], g_u_env[2];  // claude-s2 E6b: second texture, camera position, reflection mode
// claude-s2 E10b: cap of the 2x vertex colour. T5ST v4 stores u8 vertex colours halved (u8 255 = 1.0, f16 1.0 = 128),
// so the cap is 2.0: NUD colours above 1.0 tint and brighten (Moonlit's plumes (113, 137, 170) f16 = bluish white;
// its grass, u8 (144, 175, 215) = 0.56/0.69/0.84, dark blue-grey as in the real captures). v2/v3 files keep 1.0.
// TKDR_T5_VCOL=1 forces 1.0 (debug).
static GLint g_u_vcmax[2];
static float g_vcmax = 1.0f;
static GLint g_u_uvofs1[2];                         // claude-s2 E6c: tex1 UV scroll offset (NU_vUVofs[6..7])
static GLint g_u_tex2[2];                           // claude-s2 E6e: third sampler (mode 5)
static GLint g_u_wrap[2], g_u_wrap_phase[2];        // claude-s2 E8e: wrapped floor tiles (tile, period, focus xz)
static float g_wrap_tile, g_wrap_period, g_wrap_phase;  // set by load_stage (0 = no wrap)
static GLint g_u_fade[2];  // claude-s2 E15b: distance fade (near0, near1, far1, far0) in world units, 0 = none
static GLint g_u_dmix[2];  // claude-s2 E15d: 1 = dst 4 decal, texture alpha = shadow strength
static GLint g_u_amax;     // claude-s2 E15c: cutouts also discard a >= u_amax (soft-edge second draw)
static void odi_unload(void);
// claude-s2 E20a: view-angle fades (stage_SS.oro, MIF records with the OROT flag; format and TDR's formula, f_089A37F0:
// nx/tools/t5stages/stage_orot.py). Per class (p, a, b, zx, zz); alpha computed once per frame from the camera vector.
// Alpha 0 = batch not drawn; partial: blended batches multiply their alpha, opaque ones are drawn last as ghosts
// (blended, no depth writes, so the fighters drawn later still show). TKDR_T5_OROT=0 off.
typedef struct {
    float p, a, b, zx, zz;
} T5OroCls;
static T5OroCls *g_oro_cls;
static uint32_t g_noro_cls;
static uint32_t (*g_oro_ent)[2];
static uint32_t g_noro_ent;
static float *g_oro_alpha;    // per class, this frame
static uint32_t *g_oro_ghost; // per frame list of opaque batches drawn as ghosts (g_nbatch entries)
static GLint g_u_idcol[2];    // claude-s2 E25a: debug ID map colour (a > 0.5 = on)
static GLint g_u_oalpha[2];   // (alpha multiplier, 1 = replace the alpha instead)
static void oro_unload(void);
// claude-s2 E13a: object animation (stage_SS.anm, pack item 19): per (layer, bone) a looping list of 3x4 matrices
// applied to the rest-baked position in k_t5_vs (u_bone). TKDR_T5_ANIM=0 off, TKDR_T5_ANIM_HZ = frames per second (60).
typedef struct {
    uint8_t layer;
    uint8_t pad;
    int16_t bone;
    uint32_t nf, first;
} T5AnimTrack;
static T5AnimTrack *g_anim;
static uint32_t g_nanim;
static float *g_anim_mats;
static uint32_t g_nanim_mats;
static float g_anim_hz = 60.0f;
static GLint g_u_bone[2];
static void anim_unload(void);
// claude-s2 E14a: texture animation (stage_SS.txa, 'O_TXA' group tags: Burning Temple fire, Cathedral candles...):
// per submesh a looping run of texture indices; frame = (t * hz / step + phase) % n. TKDR_T5_TXA=0 off,
// TKDR_T5_TXA_HZ = game frames per second the steps count in (60, assumed). Format: nx/tools/t5stages/stage_txa.py
typedef struct {
    uint32_t sub;
    uint16_t first;
    uint8_t n, step, phase, pad[3];
} T5TxaEnt;
static T5TxaEnt *g_txa;
static uint32_t g_ntxa;
static int16_t *g_txa_frames;
static uint32_t g_ntxa_frames;
static float g_txa_hz = 60.0f;
static void txa_unload(void);
static float g_wrap_anchor;  // claude-s2 E8f: 1 = non-tile geometry anchored to the focus (TKDR_T5_ANCHOR=0 off)

typedef struct {
    uint32_t first_index;
    uint32_t index_count;
    int16_t tex_idx;
    uint8_t pass;       // 0 = skybox opaque (depthWrite OFF), 1 = world opaque (depthWrite ON, cull ON), 2 = blended (depthWrite OFF, artist order)
    uint8_t blend_add;  // 0 = alpha (SRC_ALPHA, ONE_MINUS_SRC_ALPHA), 1 = additive (SRC_ALPHA, ONE),
                        // 2 = subtractive (REVERSE_SUBTRACT, SRC_ALPHA, ONE) for NUD dst 7 (claude-s2 E4c)
                        // 3 = 2x modulate (DST_COLOR, SRC_COLOR) for NUD dst 4 shadow decals (claude-s2 E4e)
    uint8_t wrap_s;
    uint8_t wrap_t;
    uint8_t cull;       // claude-s2 E2: pass 1 only; 0 = two-sided (material cull == 0), 1 = cull back faces
    uint8_t mark;       // claude-s2 E4a (debug TKDR_T5_MARK_DST=1): 1 = dst 4 magenta, 2 = dst 7 cyan, 3 = dst 10 yellow
    uint8_t aref;       // claude-s2 E3: pass 2 only; 0 = plain blend, else alpha-tested cutout (discard a < aref/255, depth write ON)
    uint8_t soft;       // claude-s2 E27: cutout whose vertex alpha never exceeds ~0.63 (translucent veil): depth only where a >= 0.5
    float uv_speed[2];  // claude-s2 E6a: tex0 UV scroll speed (NU_vUVofs[4..5], UV units per second, assumed)
    uint8_t env;        // claude-s2 E6b: 0 = single texture, 1 = reflection tex0 + diffuse tex1, 2 = diffuse tex0 + reflection tex1
    uint8_t uvsel1;     // claude-s2 E6b: env 1 only, UV set of the diffuse (tex[1].uvset)
    uint8_t wrap_s1, wrap_t1;
    int16_t tex1_idx;
    uint8_t env_gen;      // claude-s2 E6c: env 3 only, tex0 coordinates generated (NU_mEnvMap) instead of UV0
    float uv_speed1[2];   // claude-s2 E6c: tex1 UV scroll speed (NU_vUVofs[6..7])
    int16_t tex2_idx;     // claude-s2 E6e: env 5 only, third sampler = tex[3] on UV1
    uint8_t wrap_s2, wrap_t2;
    int16_t anim;         // claude-s2 E13a: track index or -1
    int16_t txa;          // claude-s2 E14a: g_txa entry or -1
    int16_t odi;          // claude-s2 E15b: distance fade class or -1 (E21a: int16, one class per object)
    int16_t oro;          // claude-s2 E20a: view-angle fade class or -1
    uint32_t zf;          // claude-s2 E17b: ZFORCE distance (m) of a layer-0 sky card drawn first, 0 = none
} T5Batch;

// claude-s2 E6b: NUD flags 0x4813xxxx with 2 textures carry a reflection map: bit 0x1000 (with NU_mEnvMap) = tex0 is the
// reflection and tex1 the diffuse with a reflectivity alpha (Acid Rain metal floors 279+285, puddles 42+43);
// 0x48130103 = tex0 diffuse, tex1 a light-streak reflection (98, 254). Identified from the textures, not from a spec.
// claude-s2 E6c: dst 10 with 2 textures (only Waterfall) = tex0 * tex1 * 2 (tex1 is a grey-128 detail map): cave paintings
// (41 red paint + 40 grey detail, UV0) and the pond (58 sky fisheye as reflection + 57 ripples on UV1 scrolling with
// NU_vUVofs[7]). Normal alpha blending (a ZERO dst factor would blacken the rock around the paintings).
// claude-s2 E6d: opaque 2-texture materials 0x1011xxxx/0x1013xxxx (Poolside concrete 9/65 + facade atlas 26, pipes 66,
// stripes 74, ceiling light 64; Waterfall far terrain 10 + sky-blue haze 9 with an alpha ramp) = mode 4: each texture
// on its own UV set (tex0 can be on UV1), combination chosen with TKDR_T5_ENV_TRY (see k_t5_fs).
// claude-s2 E6e: 0x4813 with 4 textures (only Polar 4813000f, the 20000x20000 plane at Y = -20: tex 15 ice noise on UV0
// stretched over the whole plane, 16 sky fisheye = reflection, 15 again, 14 white/black mask on UV1 repeating every
// 4000) = mode 5: tex0 on UV0, tex1 as reflection (view-direction coordinates, K0), tex[3] on a third sampler with UV1;
// tex[2] is assumed equal to tex0 (it is in Polar). It is the arena ice, not the sea.
// claude-s2 E10a: default = opaque mix(t0 + refl * t0.a, t3, t3.a) (grey ice plus additive sky reflection, white snow
// from tex14 by its alpha): white ice with grey-blue streaks like polar paradise2/3. E6e's refl * t0 * t3 * 4 with
// a = t0.a * t3.a was too turquoise (it stays turquoise even opaque: the colour came from the formula). TKDR_T5_ENV_TRY:
// 1 = E6e, 2 = mix(t0 * refl * 2, t3, t3.a) (dark blue: the fisheye centre is near black), 3 = tex0 only.
// claude-s2 E7a: 0x1001xxxx with 1 texture and NU_mEnvMap = floor reflection layer: a pre-rendered fisheye of the
// surroundings on a plane at floor height (Final Frontier 10010021 tex 45 additive over the glass floor, Poolside
// 10010023 tex 18 on the central medallion, Pirates Cove tex 60 and City at Sunset tex 91 with dst 7). T5 has no
// mirrored geometry; the stored UV0 runs 0..1 per floor tile, so mode 6 generates tex0 coordinates from the view
// direction (K0, as E6b). TKDR_T5_ENV_TRY: 1 = K0 with v flipped, 2 = stored UV0 (pre-E7), 3 = screen position.
static uint8_t sub_env_mode(const T5StSub *s) {
    if (s->tex_count == 1 && (s->flags >> 16) == 0x1001u && s->envmap) return 6;
    if (s->tex_count == 4 && (s->flags >> 16) == 0x4813u) return 5;
    if (s->tex_count == 2 && s->dst_factor == 10) return 3;
    if (s->tex_count == 2 && (s->flags >> 20) == 0x101u && s->src_factor == 0) return 4;
    if (s->tex_count != 2 || (s->flags >> 16) != 0x4813u) return 0;
    if (s->flags & 0x1000u) return 1;
    if (s->flags == 0x48130103u) return 2;
    return 0;
}

// claude-s2 E6d: u_env.z = UV set of tex1 (modes 1-3) or uvset0 | uvset1 << 1 (mode 4)
static uint8_t sub_uvsel(const T5StSub *s, uint8_t env) {
    if (env == 4) return (uint8_t)((s->tex[0].uvset ? 1 : 0) | (s->tex[1].uvset ? 2 : 0));
    if (env == 5 || env == 6) return 0;
    return env ? s->tex[1].uvset : 0;
}

static int g_loaded_id = -1;

// claude-s2 E30b: the alpha test compared the interpolated float alpha with aref / 255 exactly; with aref 255 (src 513
// materials: Poolside's umbrella 100/171, tex alpha 255) texels whose filtered/interpolated alpha came out 0.99999 were
// discarded at random (speckled canopy). The game's test is on 8-bit values: half a step of tolerance.
// TKDR_T5_ATEST_EPS=0 = before.
static float aref_uniform(uint8_t aref) {
    static int eps_init = 0;
    static float eps = 0.5f;
    if (!eps_init) {
        const char *e = getenv("TKDR_T5_ATEST_EPS");
        if (e && e[0] == '0') eps = 0.0f;
        eps_init = 1;
    }
    return ((float)aref - eps) / 255.0f;
}
static GLuint g_vao, g_vbo, g_ibo;
static GLuint *g_texs;
static uint8_t *g_tex_ws, *g_tex_wt, *g_tex_mip;
static uint32_t g_ntex;
static GLuint g_t5_samplers[8];  // G18 (OPT_T5_SAMPLERS): [has_mip*4 | clamp_t*2 | clamp_s]
static GLuint *g_del_texs;       // G18 (OPT_T5_BUDGET): deferred deletion queue for old stage textures
static uint32_t g_del_cur, g_del_n;
static T5Batch *g_batches;
static uint32_t g_nbatch;

typedef struct {
    float tile, period, phase, anchor;
    int done;
} T5WrapParams;

typedef struct {
    int active;
    int stage_id;
    uint8_t *buf;
    size_t fsz;
    char path[512];
    int mips_mode;
    uint32_t tex_cur;
    uint32_t n_mip_tex, n_mip_lv;
    uint64_t t0_us;
    T5WrapParams wrap;
} T5StagedUpload;
static T5StagedUpload g_up;
// claude-s2 E25a: debug ID map (TKDR_T5_IDMAP=1): every batch drawn in a flat colour that encodes its index
// (R = bits 0-2, G = bits 3-5, B = bits 6-9; see idmap_decode.py); =2 also skips plain blended batches (pass 2 without
// alpha test) to see what is under them. The load logs "t5id:" lines with the subs of each batch.
static int g_idmap = -1;
static GLuint g_white_tex;

static int gl_ext_present(const char *ext) {
    GLint n = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; i++) {
        const char *e = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (e && strcmp(e, ext) == 0) return 1;
    }
    return 0;
}

static GLuint compile_shader(GLenum type, const char *hdr, const char *body) {
    GLuint s = glCreateShader(type);
    const char *srcs[2] = {hdr, body};
    glShaderSource(s, 2, srcs, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "t5stage: shader error: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

// claude-s2 E6b: u_env.x = 0 single texture (tex0, UV0), 1 = reflection in tex0 + diffuse in tex1 (UV set u_env.z),
// 2 = diffuse in tex0 + reflection in tex1 (NUD flags 0x4813xxxx). u_env.y = reflection coordinates: 0 = world view
// direction XZ (NU_mEnvMap maps world Y out of the xy plane), 1 = screen position, 2 = stored UV, 3 = no reflection,
// 9 = flat debug mark.
static const char *k_t5_vs =
    "layout(location = 0) in vec3 a_pos;\n"
    "layout(location = 1) in vec2 a_uv;\n"
    "layout(location = 2) in vec4 a_col;\n"
    "layout(location = 3) in vec2 a_uv1;\n"
    "layout(location = 4) in vec2 a_cell;\n"
    "uniform vec4 u_wrap;\n"
    "uniform vec4 u_bone[3];\n"
    "uniform vec2 u_wrap_phase;\n"
    "uniform mat4 u_vp;\n"
    "uniform vec2 u_zmap;\n"
    "uniform vec3 u_scale;\n"
    "uniform vec3 u_origin;\n"
    "uniform vec2 u_uvofs;\n"
    "uniform vec3 u_eye;\n"
    "uniform highp ivec3 u_env;\n"
    "uniform vec2 u_uvofs1;\n"
    "uniform float u_vcmax;\n"
    "uniform vec4 u_fade;\n"
    "uniform float u_dmix;\n"
    "out vec2 v_uv;\n"
    "out vec2 v_uve;\n"
    "out vec2 v_uv2;\n"
    "out vec4 v_col;\n"
    "#ifndef T5_EARLYZ\n"
    "out vec2 v_zw;\n"
    "#endif\n"
    "void main() {\n"
    "  vec4 p4 = vec4(a_pos, 1.0);\n"
    "  vec3 lp = vec3(dot(u_bone[0], p4), dot(u_bone[1], p4), dot(u_bone[2], p4));  // claude-s2 E13a\n"
    "  // claude-s2 E8e: infinite floors: move the tile cell by whole periods to stay around the focus\n"
    "  if (u_wrap.y > 0.0 && a_cell.x > -30000.0) {\n"
    "    vec2 c = a_cell * u_wrap.x + u_wrap_phase.x;\n"
    "    lp.xz += u_wrap.y * floor((u_wrap.zw - c) / u_wrap.y + 0.5);\n"
    "  } else if (u_wrap.y > 0.0 && u_wrap_phase.y > 0.5) {\n"
    "    // claude-s2 E8f: everything else (sky, terrain, trees, snow banks) travels with the focus: never reached\n"
    "    lp.xz += u_wrap.zw;\n"
    "  }\n"
    "  vec3 wp = lp * u_scale + u_origin;\n"
    "  vec4 cp = u_vp * vec4(wp, 1.0);\n"
    "  float z_psp = cp.z;\n"
    "  float z_gl = z_psp * u_zmap.x + cp.w * u_zmap.y;\n"
    "  // Clamp vertices beyond PSP far plane so the PS3 skybox never clips to black\n"
    "  if (cp.w > 0.0) {\n"
    "    if (u_zmap.x < 0.0) z_gl = max(z_gl, -cp.w * 0.9999);\n"
    "    else z_gl = min(z_gl, cp.w * 0.9999);\n"
    "  }\n"
    "#ifdef T5_EARLYZ\n"
    "  gl_Position = vec4(cp.x, cp.y, z_gl, cp.w);\n"
    "  gl_ClipDistance[0] = z_psp + cp.w;\n"
    "#else\n"
    "  v_zw = vec2(z_gl, cp.w);\n"
    "  gl_Position = vec4(cp.x, cp.y, (z_psp + cp.w) * (1.0 / 256.0) - cp.w, cp.w);\n"
    "#endif\n"
    "  v_uv = a_uv + u_uvofs;\n"
    "  v_uve = vec2(0.0);\n"
    "  v_uv2 = a_uv1;\n"
    "  if (u_env.x == 6) {\n"
    "    if (u_env.y == 0 || u_env.y == 1) {\n"
    "      vec3 d6 = normalize(wp - u_eye);\n"
    "      v_uv = vec2(d6.x, (u_env.y == 1) ? -d6.z : d6.z) * 0.5 + 0.5;\n"
    "    } else if (u_env.y == 3) {\n"
    "      v_uv = (cp.xy / cp.w) * 0.5 + 0.5;\n"
    "    }\n"
    "  } else if (u_env.x == 5) {\n"
    "    vec3 d5 = normalize(wp - u_eye);\n"
    "    v_uve = d5.xz * 0.5 + 0.5;\n"
    "  } else if (u_env.x == 4) {\n"
    "    v_uv = (((u_env.z & 1) != 0) ? a_uv1 : a_uv) + u_uvofs;\n"
    "    v_uve = (((u_env.z & 2) != 0) ? a_uv1 : a_uv) + u_uvofs1;\n"
    "  } else if (u_env.x != 0) {\n"
    "    vec2 st = (u_env.x == 2) ? a_uv1 : a_uv;\n"
    "    if (u_env.x != 2) v_uv = ((u_env.z != 0) ? a_uv1 : a_uv) + u_uvofs1;\n"
    "    if (u_env.y == 0) {\n"
    "      vec3 d = normalize(wp - u_eye);\n"
    "      v_uve = d.xz * 0.5 + 0.5;\n"
    "    } else if (u_env.y == 1) {\n"
    "      v_uve = (cp.xy / cp.w) * 0.5 + 0.5;\n"
    "    } else {\n"
    "      v_uve = st;\n"
    "    }\n"
    "  }\n"
    "  v_col = vec4(clamp(a_col.rgb * 2.0, 0.0, u_vcmax), a_col.a);\n"
    "  // claude-s2 E26b: dst 4 shadow decals (u_dmix 2): grey vertex colour (Waterfall's turquoise tint on the ground)\n"
    "  if (u_dmix > 1.5) v_col.rgb = vec3(dot(v_col.rgb, vec3(0.299, 0.587, 0.114)));\n"
    "  // claude-s2 E15b: O_ODISTA/U distance fades (Moonlit plumes): alpha by distance to the camera\n"
    "  if (u_fade.y > u_fade.x || u_fade.w > u_fade.z) {\n"
    "    float fd = length(wp - u_eye);\n"
    "    if (u_fade.y > u_fade.x) v_col.a *= clamp((fd - u_fade.x) / (u_fade.y - u_fade.x), 0.0, 1.0);\n"
    "    if (u_fade.w > u_fade.z) v_col.a *= clamp((u_fade.w - fd) / (u_fade.w - u_fade.z), 0.0, 1.0);\n"
    "  }\n"
    "}\n";

static const char *k_t5_fs =
    "uniform sampler2D u_tex;\n"
    "uniform sampler2D u_tex1;\n"
    "uniform sampler2D u_tex2;\n"
    "uniform highp ivec3 u_env;\n"
    "#ifdef T5_ATEST\n"
    "uniform float u_aref;\n"
    "uniform float u_amax;\n"
    "#endif\n"
    "uniform float u_dmix;\n"
    "uniform vec2 u_oalpha;\n"
    "uniform vec4 u_idcol;\n"
    "in vec2 v_uv;\n"
    "in vec2 v_uve;\n"
    "in vec2 v_uv2;\n"
    "in vec4 v_col;\n"
    "#ifndef T5_EARLYZ\n"
    "in vec2 v_zw;\n"
    "#endif\n"
    "out vec4 o_col;\n"
    "void main() {\n"
    "  vec4 c;\n"
    "  if (u_env.x == 0) {\n"
    "    c = texture(u_tex, v_uv) * v_col;\n"
    "  } else if (u_env.x == 6) {\n"
    "    c = texture(u_tex, v_uv) * v_col;\n"
    "    if (u_env.y == 9) c = vec4(0.6, 0.0, 0.6, 1.0);\n"
    "  } else if (u_env.x == 5) {\n"
    "    vec4 t0 = texture(u_tex, v_uv);\n"
    "    vec4 e = texture(u_tex1, v_uve);\n"
    "    vec4 t3 = texture(u_tex2, v_uv2);\n"
    "    if (u_env.y == 1) c = vec4(e.rgb * t0.rgb * t3.rgb * 4.0, t0.a * t3.a);\n"
    "    else if (u_env.y == 2) c = vec4(mix(t0.rgb * e.rgb * 2.0, t3.rgb, t3.a), 1.0);\n"
    "    else if (u_env.y == 3) c = t0;\n"
    "    else c = vec4(mix(t0.rgb + e.rgb * t0.a, t3.rgb, t3.a), 1.0);\n"
    "    c *= v_col;\n"
    "    if (u_env.y == 9) c = vec4(0.6, 0.0, 0.6, 1.0);\n"
    "  } else if (u_env.x == 4) {\n"
    "    vec4 t0 = texture(u_tex, v_uv);\n"
    "    vec4 t1 = texture(u_tex1, v_uve);\n"
    "    if (u_env.y == 1) c = vec4(mix(t0.rgb, t1.rgb, t1.a), t0.a);\n"
    "    else if (u_env.y == 2) c = vec4(t0.rgb * t1.rgb, t0.a);\n"
    "    else if (u_env.y == 3) c = t0;\n"
    "    else c = vec4(t0.rgb * t1.rgb * 2.0, t0.a);\n"
    "    c *= v_col;\n"
    "    if (u_env.y == 9) c = vec4(0.6, 0.0, 0.6, 1.0);\n"
    "  } else if (u_env.x == 3) {\n"
    "    vec4 t0 = texture(u_tex, v_uve);\n"
    "    vec4 t1 = texture(u_tex1, v_uv);\n"
    "    c = vec4(t0.rgb * t1.rgb * 2.0, t0.a * t1.a) * v_col;\n"
    "    if (u_env.y == 9) c = vec4(0.6, 0.0, 0.6, 1.0);\n"
    "  } else {\n"
    "    vec4 dif = (u_env.x == 1) ? texture(u_tex1, v_uv) : texture(u_tex, v_uv);\n"
    "    vec4 env = (u_env.x == 1) ? texture(u_tex, v_uve) : texture(u_tex1, v_uve);\n"
    "    c = dif * v_col;\n"
    "    if (u_env.y == 9) c = vec4(0.6, 0.0, 0.6, 1.0);\n"
    "    else if (u_env.y != 3) c.rgb += env.rgb * dif.a;\n"
    "  }\n"
    "  // claude-s2 E15d: dst 4 shadow decals (2x modulate): alpha is the strength (Hell's Gate gate shadow: rgb ~0.1, a ~0.63)\n"
    "  // claude-s2 E20a: OROT view-angle fade (the alpha test keeps using the material alpha)\n"
    "  float a_t = c.a;\n"
    "  c.a = (u_oalpha.y > 0.5) ? u_oalpha.x : c.a * u_oalpha.x;\n"
    "  if (u_dmix > 0.5) c.rgb = mix(vec3(0.5), c.rgb, c.a);\n"
    "#ifdef T5_ATEST\n"
    "  if (a_t < u_aref || a_t >= u_amax) discard;\n"
    "#endif\n"
    "  o_col = (u_idcol.a > 0.5) ? vec4(u_idcol.rgb, 1.0) : c;\n"
    "#ifndef T5_EARLYZ\n"
    "  gl_FragDepth = clamp((v_zw.x / v_zw.y) * 0.5 + 0.5, 0.0, 1.0);\n"
    "#endif\n"
    "}\n";

// gemini-s3 G5: Poolside (13) screen-space sun lens flare (1 quad over the visible 480x272 area of the 512x512 FBO).
static const char *k_flare_vs =
    "out vec2 v_pos;\n"
    "void main() {\n"
    "  float u = ((gl_VertexID & 1) != 0) ? 1.0 : -1.0;\n"
    "  float v = ((gl_VertexID & 2) != 0) ? 1.0 : -1.0;\n"
    "  v_pos = vec2(u, v);\n"
    "  gl_Position = vec4((u + 1.0) * (480.0 / 512.0) - 1.0, (v + 1.0) * (272.0 / 512.0) - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char *k_flare_fs =
    "in vec2 v_pos;\n"
    "uniform vec3 u_flare;\n"
    "out vec4 o_col;\n"
    "float disc(vec2 p, vec2 c, float r, float soft) {\n"
    "  vec2 d = (p - c) * vec2(480.0 / 272.0, 1.0);\n"
    "  return 1.0 - smoothstep(r * (1.0 - soft), r, length(d));\n"
    "}\n"
    "float ring(vec2 p, vec2 c, float r, float w) {\n"
    "  vec2 d = (p - c) * vec2(480.0 / 272.0, 1.0);\n"
    "  return 1.0 - smoothstep(0.0, w, abs(length(d) - r));\n"
    "}\n"
    "void main() {\n"
    "  vec2 s = u_flare.xy;\n"
    "  float k = u_flare.z;\n"
    "  vec3 col = vec3(0.0);\n"
    "  // Sun bloom around the sun disc\n"
    "  col += vec3(1.00, 0.95, 0.84) * (0.24 * disc(v_pos, s, 0.42, 0.95) + 0.20 * disc(v_pos, s, 0.14, 0.85));\n"
    "  // Small bright cyan-white ghost between sun and centre\n"
    "  col += vec3(0.65, 0.86, 1.00) * (0.24 * disc(v_pos, s * 0.42, 0.12, 0.65));\n"
    "  // Main soft central halo + faint ring\n"
    "  col += vec3(0.84, 0.92, 1.00) * (0.14 * disc(v_pos, s * 0.02, 0.32, 0.70) + 0.09 * ring(v_pos, s * 0.02, 0.28, 0.06));\n"
    "  // Secondary ghosts on the opposite side of screen centre\n"
    "  col += vec3(0.76, 0.90, 0.88) * (0.11 * disc(v_pos, s * -0.45, 0.22, 0.65) + 0.07 * ring(v_pos, s * -0.45, 0.20, 0.045));\n"
    "  col += vec3(0.95, 0.88, 0.72) * (0.11 * disc(v_pos, s * -0.80, 0.09, 0.60));\n"
    "  o_col = vec4(col * k, 1.0);\n"
    "}\n";

static GLuint link_src_prog(const char *vhdr, const char *vsrc, const char *fhdr, const char *fsrc) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vhdr, vsrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fhdr, fsrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(prog, sizeof log, NULL, log);
        fprintf(stderr, "t5stage: link error: %s\n", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

static GLuint link_t5_prog(const char *vhdr, const char *fhdr) {
    return link_src_prog(vhdr, k_t5_vs, fhdr, k_t5_fs);
}

void t5stage_gl_init(int gles, int earlyz) {
    g_gl_gles = gles;
    g_gl_earlyz = earlyz;
    g_gl_s3tc = gl_ext_present("GL_EXT_texture_compression_s3tc") ||
                gl_ext_present("GL_NV_texture_compression_s3tc");

    char vhdr[256], fhdr0[256], fhdr1[256];
    snprintf(vhdr, sizeof vhdr, "%s%s%s",
             gles ? "#version 300 es\n" : "#version 330 core\n",
             (gles && earlyz) ? "#extension GL_EXT_clip_cull_distance : require\n" : "",
             earlyz ? "#define T5_EARLYZ 1\n" : "");
    snprintf(fhdr0, sizeof fhdr0, "%s%s",
             gles ? "#version 300 es\nprecision highp float;\n" : "#version 330 core\n",
             earlyz ? "#define T5_EARLYZ 1\n" : "");
    snprintf(fhdr1, sizeof fhdr1, "%s%s#define T5_ATEST 1\n",
             gles ? "#version 300 es\nprecision highp float;\n" : "#version 330 core\n",
             earlyz ? "#define T5_EARLYZ 1\n" : "");

    g_prog_opaque = link_t5_prog(vhdr, fhdr0);
    g_prog_atest  = link_t5_prog(vhdr, fhdr1);
    if (!g_prog_opaque || !g_prog_atest) return;
    g_prog_flare = link_src_prog(gles ? "#version 300 es\n" : "#version 330 core\n", k_flare_vs,
                                 gles ? "#version 300 es\nprecision highp float;\n" : "#version 330 core\n", k_flare_fs);
    g_u_flare = g_prog_flare ? glGetUniformLocation(g_prog_flare, "u_flare") : -1;

    GLuint progs[2] = {g_prog_opaque, g_prog_atest};
    for (int i = 0; i < 2; i++) {
        g_u_vp[i]     = glGetUniformLocation(progs[i], "u_vp");
        g_u_zmap[i]   = glGetUniformLocation(progs[i], "u_zmap");
        g_u_scale[i]  = glGetUniformLocation(progs[i], "u_scale");
        g_u_origin[i] = glGetUniformLocation(progs[i], "u_origin");
        g_u_tex[i]    = glGetUniformLocation(progs[i], "u_tex");
        g_u_uvofs[i]  = glGetUniformLocation(progs[i], "u_uvofs");
        g_u_tex1[i]   = glGetUniformLocation(progs[i], "u_tex1");
        g_u_eye[i]    = glGetUniformLocation(progs[i], "u_eye");
        g_u_vcmax[i]  = glGetUniformLocation(progs[i], "u_vcmax");
        g_u_env[i]    = glGetUniformLocation(progs[i], "u_env");
        g_u_uvofs1[i] = glGetUniformLocation(progs[i], "u_uvofs1");
        g_u_tex2[i]   = glGetUniformLocation(progs[i], "u_tex2");
        g_u_wrap[i]   = glGetUniformLocation(progs[i], "u_wrap");
        g_u_wrap_phase[i] = glGetUniformLocation(progs[i], "u_wrap_phase");
        g_u_bone[i] = glGetUniformLocation(progs[i], "u_bone");
        g_u_fade[i] = glGetUniformLocation(progs[i], "u_fade");
        g_u_dmix[i] = glGetUniformLocation(progs[i], "u_dmix");
        g_u_oalpha[i] = glGetUniformLocation(progs[i], "u_oalpha");
        g_u_idcol[i] = glGetUniformLocation(progs[i], "u_idcol");
        static const float k_ident[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        glUseProgram(progs[i]);
        glUniform4fv(g_u_bone[i], 3, k_ident);
        glUniform4f(g_u_fade[i], 0.0f, 0.0f, 0.0f, 0.0f);
        glUniform1f(g_u_dmix[i], 0.0f);
        glUniform2f(g_u_oalpha[i], 1.0f, 0.0f);
        glUniform4f(g_u_idcol[i], 0.0f, 0.0f, 0.0f, 0.0f);
    }
    g_u_aref = glGetUniformLocation(g_prog_atest, "u_aref");
    g_u_amax = glGetUniformLocation(g_prog_atest, "u_amax");
    glUseProgram(g_prog_atest);
    glUniform1f(g_u_amax, 2.0f);
    glUseProgram(0);

    static const uint32_t white = 0xFFFFFFFFu;
    glGenTextures(1, &g_white_tex);
    glBindTexture(GL_TEXTURE_2D, g_white_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);

    // G18 (OPT_T5_SAMPLERS): prebuilt GLES3 sampler objects so t5stage_gl_render never calls glTexParameteri
    {
        const char *mips_env = getenv("TKDR_T5_MIPS");
        GLint mip_min = (mips_env && mips_env[0] == '0') ? GL_LINEAR
                        : (mips_env && mips_env[0] == 'n') ? GL_LINEAR_MIPMAP_NEAREST
                                                           : GL_LINEAR_MIPMAP_LINEAR;
        glGenSamplers(8, g_t5_samplers);
        for (int m = 0; m < 2; m++) {
            for (int wt = 0; wt < 2; wt++) {
                for (int ws = 0; ws < 2; ws++) {
                    GLuint sm = g_t5_samplers[m * 4 + wt * 2 + ws];
                    glSamplerParameteri(sm, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glSamplerParameteri(sm, GL_TEXTURE_MIN_FILTER, m ? mip_min : GL_LINEAR);
                    glSamplerParameteri(sm, GL_TEXTURE_WRAP_S, ws ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                    glSamplerParameteri(sm, GL_TEXTURE_WRAP_T, wt ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                }
            }
        }
    }

    g_gl_ready = 1;
    fprintf(stderr, "t5stage: GL listo (earlyz=%d, s3tc=%d)\n", earlyz, g_gl_s3tc);
    t5mob_gl_init(gles, earlyz);
    // claude-s2 E24b: STAGE SELECT asks for the 15 stage files the first time it opens (guest thread, an fopen on the SD
    // each; the stall the user sees between character and stage select?). Asked here, at boot, and timed; the answers are
    // cached. TKDR_T5_PROBE_EARLY=0: as before.
    const char *pe = getenv("TKDR_T5_PROBE_EARLY");
    if (!pe || pe[0] != '0') {
        extern uint64_t hle_time_us(void);
        uint64_t t0 = hle_time_us();
        int n = 0;
        for (int id = 0; id <= 15; id++) n += t5stage_has_stage(id);
        fprintf(stderr, "t5stage: %d escenarios T5 comprobados al arrancar en %.1f ms\n", n,
                (double)(hle_time_us() - t0) / 1000.0);
    }
}

static int g_mob_active;  // claude-s2 E11d: stage_SS.mob loaded (skip the static crowd baked in layer 6)

static void drain_del_texs(uint64_t budget_us) {
    if (!g_del_texs) return;
    extern uint64_t hle_time_us(void);
    uint64_t t0 = hle_time_us();
    while (g_del_cur < g_del_n) {
        uint32_t batch = g_del_n - g_del_cur;
        if (budget_us && batch > 4u) batch = 4u;
        glDeleteTextures((GLsizei)batch, g_del_texs + g_del_cur);
        g_del_cur += batch;
        if (budget_us && (hle_time_us() - t0) >= budget_us) return;
    }
    free(g_del_texs);
    g_del_texs = NULL;
    g_del_cur = g_del_n = 0;
}

static void unload_stage(void) {
    if (g_up.active) {
        free(g_up.buf);
        memset(&g_up, 0, sizeof g_up);
    }
    t5mob_unload();
    anim_unload();
    txa_unload();
    odi_unload();
    oro_unload();
    g_mob_active = 0;
    if (g_vao) { glDeleteVertexArrays(1, &g_vao); g_vao = 0; }
    if (g_vbo) { glDeleteBuffers(1, &g_vbo); g_vbo = 0; }
    if (g_ibo) { glDeleteBuffers(1, &g_ibo); g_ibo = 0; }
    if (g_texs) {
        if (perf_opt_get(OPT_T5_BUDGET) && g_ntex > 8u) {
            if (g_del_texs) drain_del_texs(0);  // flush any leftover from a previous rapid switch
            g_del_texs = g_texs;
            g_del_cur = 0;
            g_del_n = g_ntex;
            g_texs = NULL;
        } else {
            glDeleteTextures((GLsizei)g_ntex, g_texs);
            free(g_texs);
            g_texs = NULL;
        }
    }
    free(g_tex_ws); g_tex_ws = NULL;
    free(g_tex_wt); g_tex_wt = NULL;
    free(g_tex_mip); g_tex_mip = NULL;
    free(g_batches);
    g_batches = NULL;
    g_ntex = g_nbatch = 0;
    g_loaded_id = -1;
}

typedef struct {
    const T5StSub *sub;
    uint32_t orig_idx;
    uint8_t pass;
    uint8_t blend_add;
    uint8_t cull;
    uint8_t aref;
    uint8_t soft;  // claude-s2 E27
    uint8_t mark;
    int16_t anim;  // claude-s2 E13a: track index or -1
    int16_t txa;   // claude-s2 E14a: g_txa entry or -1
    int16_t odi;   // claude-s2 E15b: distance fade class or -1 (E21a: int16)
    int16_t oro;   // claude-s2 E20a: view-angle fade class or -1
    uint32_t zf;   // claude-s2 E17b: ZFORCE distance (m), 0 = none
} SubSortItem;

static int cmp_sub_sort(const void *a, const void *b) {
    const SubSortItem *x = (const SubSortItem *)a;
    const SubSortItem *y = (const SubSortItem *)b;
    // claude-s2 E17b: layer-0 ZFORCE sky cards first, far to near, artist order within one distance (zf 0 = the rest, after)
    if (x->zf != y->zf) return x->zf > y->zf ? -1 : 1;
    if (x->zf) return (x->orig_idx < y->orig_idx) ? -1 : (x->orig_idx > y->orig_idx) ? 1 : 0;
    if (x->pass != y->pass) return (int)x->pass - (int)y->pass;
    // For transparent/blended pass, preserve exact artist submesh order to avoid Z/alpha cutout artifacts
    if (x->pass == 2) return (x->orig_idx < y->orig_idx) ? -1 : (x->orig_idx > y->orig_idx) ? 1 : 0;
    if (x->anim != y->anim) return (int)x->anim - (int)y->anim;  // claude-s2 E13a
    if (x->txa != y->txa) return (int)x->txa - (int)y->txa;      // claude-s2 E14a
    if (x->odi != y->odi) return (int)x->odi - (int)y->odi;      // claude-s2 E15b
    if (x->oro != y->oro) return (int)x->oro - (int)y->oro;      // claude-s2 E20a
    if (x->cull != y->cull) return (int)x->cull - (int)y->cull;
    const T5StTexRef *tx = &x->sub->tex[0], *ty = &y->sub->tex[0];
    if (tx->idx != ty->idx) return (int)tx->idx - (int)ty->idx;
    if (tx->wrap_s != ty->wrap_s) return (int)tx->wrap_s - (int)ty->wrap_s;
    if (tx->wrap_t != ty->wrap_t) return (int)tx->wrap_t - (int)ty->wrap_t;
    // claude-s2 E6a: keep equal UV scroll speeds adjacent so they still merge
    for (int k = 4; k < 6; k++)
        if (x->sub->uvofs[k] != y->sub->uvofs[k]) return x->sub->uvofs[k] < y->sub->uvofs[k] ? -1 : 1;
    // claude-s2 E6b: reflection materials grouped by mode and second texture
    int ex = sub_env_mode(x->sub), ey = sub_env_mode(y->sub);
    if (ex != ey) return ex - ey;
    if (ex) {
        const T5StTexRef *ux = &x->sub->tex[1], *uy = &y->sub->tex[1];
        if (ux->idx != uy->idx) return (int)ux->idx - (int)uy->idx;
        if (ux->uvset != uy->uvset) return (int)ux->uvset - (int)uy->uvset;
        if (tx->uvset != ty->uvset) return (int)tx->uvset - (int)ty->uvset;  // E6d: mode 4 uses the tex0 UV set too
        if (ux->wrap_s != uy->wrap_s) return (int)ux->wrap_s - (int)uy->wrap_s;
        if (ux->wrap_t != uy->wrap_t) return (int)ux->wrap_t - (int)uy->wrap_t;
        if (x->sub->envmap != y->sub->envmap) return (int)x->sub->envmap - (int)y->sub->envmap;
        for (int k = 6; k < 8; k++)
            if (x->sub->uvofs[k] != y->sub->uvofs[k]) return x->sub->uvofs[k] < y->sub->uvofs[k] ? -1 : 1;
    }
    return 0;
}

// claude-s2 E8e: infinite floors. In Moonlit (05) and Polar (10) layer 2 is made of boned groups laid on a grid of
// 2000-unit cells (Moonlit 6x6, cell centres at multiples of 2000: ground quad + grass/stone groups; Polar 10x10 ice
// tiles, centres at odd multiples of 1000); the game moves them to keep the floor around the fighters (TDR draws these
// stages camera-relative, see raster.c E8d). Each vertex of those groups gets its cell index (int16 x, z) in
// layer_bone; every other vertex gets -32768 (no wrap). The vertex shader moves a cell by whole periods to stay within
// half a period of the LookAt target. TKDR_T5_WRAP=0 disables it (debug).
// claude-s2 E10d: Final Stage (15) has the same 10x10 grid as Polar in layer 2 (floor tiles) plus 70 boned rocks in
// layer 3 laid over the same area: each rock wraps with the cell of its centre. layers = bit mask of wrapped layers.
typedef struct { int stage; float tile, phase; int n; unsigned layers; } T5Wrap;
static const T5Wrap k_t5_wrap[] = {{5, 2000.0f, 0.0f, 6, 1u << 2}, {10, 2000.0f, 1000.0f, 10, 1u << 2},
                                   {15, 2000.0f, 1000.0f, 10, (1u << 2) | (1u << 3)}};

static void wrap_cells_compute(int stage_id, const T5StHdr *h, const T5StSub *subs, const uint32_t *idx, T5StVert *v,
                               T5WrapParams *out) {
    out->tile = out->period = out->phase = out->anchor = 0.0f;
    out->done = 1;
    for (uint32_t i = 0; i < h->n_vert; i++) v[i].layer_bone = 0x80008000u;
    const T5Wrap *w = NULL;
    for (size_t k = 0; k < sizeof k_t5_wrap / sizeof k_t5_wrap[0]; k++)
        if (k_t5_wrap[k].stage == stage_id) w = &k_t5_wrap[k];
    const char *e = getenv("TKDR_T5_WRAP");
    if (!w || (e && e[0] == '0') || h->version < 3) return;
    enum { MAXB = 1024 };
    float (*lo)[2] = malloc(sizeof *lo * MAXB);
    float (*hi)[2] = malloc(sizeof *hi * MAXB);
    if (!lo || !hi) { free(lo); free(hi); return; }
    uint32_t n_vtx = 0, n_grp = 0;
    for (int layer = 0; layer < 32; layer++) {
    if (!(w->layers & (1u << layer))) continue;
    // group centre per bone (bounding box over all submeshes of that bone in this layer)
    for (int b = 0; b < MAXB; b++) lo[b][0] = lo[b][1] = 1e30f, hi[b][0] = hi[b][1] = -1e30f;
    for (uint32_t i = 0; i < h->n_sub; i++) {
        const T5StSub *s = &subs[i];
        if (s->layer != layer || s->bone < 0 || s->bone >= MAXB) continue;
        if ((uint64_t)s->first_index + s->index_count > h->n_idx) continue;
        for (uint32_t k = 0; k < s->index_count; k++) {
            uint32_t vi = idx[s->first_index + k];
            if (vi >= h->n_vert) continue;
            float p[2] = {v[vi].x, v[vi].z};
            for (int c = 0; c < 2; c++) {
                if (p[c] < lo[s->bone][c]) lo[s->bone][c] = p[c];
                if (p[c] > hi[s->bone][c]) hi[s->bone][c] = p[c];
            }
        }
    }
    for (uint32_t i = 0; i < h->n_sub; i++) {
        const T5StSub *s = &subs[i];
        if (s->layer != layer || s->bone < 0 || s->bone >= MAXB || lo[s->bone][0] > hi[s->bone][0]) continue;
        if ((uint64_t)s->first_index + s->index_count > h->n_idx) continue;
        int cell[2];
        for (int c = 0; c < 2; c++)
            cell[c] = (int)floorf(((lo[s->bone][c] + hi[s->bone][c]) * 0.5f - w->phase) / w->tile + 0.5f);
        uint32_t packed = (uint32_t)(uint16_t)(int16_t)cell[0] | ((uint32_t)(uint16_t)(int16_t)cell[1] << 16);
        n_grp++;
        for (uint32_t k = 0; k < s->index_count; k++) {
            uint32_t vi = idx[s->first_index + k];
            if (vi < h->n_vert && v[vi].layer_bone != packed) { v[vi].layer_bone = packed; n_vtx++; }
        }
    }
    }
    free(lo);
    free(hi);
    out->tile = w->tile;
    out->phase = w->phase;
    out->period = w->tile * (float)w->n;
    const char *an = getenv("TKDR_T5_ANCHOR");
    out->anchor = (an && an[0] == '0') ? 0.0f : 1.0f;
    fprintf(stderr, "t5stage: suelo infinito: %u submallas (capas 0x%x) en celdas de %.0f (periodo %.0f), %u vertices; "
            "resto anclado al objetivo: %s\n", n_grp, w->layers, w->tile, out->period, n_vtx, out->anchor > 0.5f ? "si" : "no");
}

static uint8_t *read_sidecar_mem(const char *bin_path, const char *ext, size_t *out_sz) {
    *out_sz = 0;
    char path[512];
    size_t n = strlen(bin_path);
    if (n < 4 || n + 1 > sizeof path) return NULL;
    memcpy(path, bin_path, n - 4);
    memcpy(path + n - 4, ext, 5);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf || fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_sz = (size_t)fsz;
    return buf;
}

static void anim_unload(void) {
    free(g_anim);
    free(g_anim_mats);
    g_anim = NULL;
    g_anim_mats = NULL;
    g_nanim = g_nanim_mats = 0;
}

// claude-s2 E13a: stage_SS.anm next to stage_SS.bin (format: nx/tools/t5stages/stage_anim.py)
static void anim_load_ex(const char *bin_path, const uint8_t *mem, size_t mem_sz, int allow_io) {
    anim_unload();
    const char *e = getenv("TKDR_T5_ANIM");
    if (e && e[0] == '0') return;
    const char *hz = getenv("TKDR_T5_ANIM_HZ");
    if (hz && atof(hz) > 0.0) g_anim_hz = (float)atof(hz);
    uint8_t *owned = NULL;
    if (!mem) {
        if (!allow_io) return;
        owned = read_sidecar_mem(bin_path, ".anm", &mem_sz);
        mem = owned;
    }
    if (!mem) return;
    if (mem_sz < 20) { free(owned); return; }
    uint32_t h[5];
    memcpy(h, mem, 20);
    if (memcmp(h, "T5AN", 4) != 0 || h[1] != 1 || h[3] == 0 || h[3] > 4096 ||
        h[4] == 0 || h[4] > 4000000u) {
        fprintf(stderr, "t5anim: cabecera no valida en %s (.anm)\n", bin_path);
        free(owned);
        return;
    }
    size_t sz_tr = sizeof(T5AnimTrack) * (size_t)h[3];
    size_t sz_mt = sizeof(float) * 12u * (size_t)h[4];
    int ok = (20u + sz_tr + sz_mt <= mem_sz);
    if (ok) {
        g_anim = (T5AnimTrack *)malloc(sz_tr);
        g_anim_mats = (float *)malloc(sz_mt);
        ok = g_anim && g_anim_mats;
        if (ok) {
            memcpy(g_anim, mem + 20, sz_tr);
            memcpy(g_anim_mats, mem + 20 + sz_tr, sz_mt);
        }
    }
    free(owned);
    for (uint32_t i = 0; ok && i < h[3]; i++)
        if (g_anim[i].nf == 0 || (uint64_t)g_anim[i].first + g_anim[i].nf > h[4]) ok = 0;
    if (!ok) {
        fprintf(stderr, "t5anim: %s (.anm) truncado o incoherente\n", bin_path);
        anim_unload();
        return;
    }
    g_nanim = h[3];
    g_nanim_mats = h[4];
    fprintf(stderr, "t5anim: cargado %s (.anm) (%u pistas, %u matrices, %.0f Hz)\n", bin_path, g_nanim, g_nanim_mats, g_anim_hz);
}

static int16_t anim_find(const T5StSub *s) {
    if (s->bone < 0) return -1;
    for (uint32_t i = 0; i < g_nanim; i++)
        if (g_anim[i].layer == s->layer && g_anim[i].bone == s->bone) {
            // claude-s2 E15a: children that inherit a track share its matrices: use the first track with the same
            // table so their submeshes still merge into one batch
            for (uint32_t j = 0; j < i; j++)
                if (g_anim[j].first == g_anim[i].first && g_anim[j].nf == g_anim[i].nf) return (int16_t)j;
            return (int16_t)i;
        }
    return -1;
}

static void txa_unload(void) {
    free(g_txa);
    free(g_txa_frames);
    g_txa = NULL;
    g_txa_frames = NULL;
    g_ntxa = g_ntxa_frames = 0;
}

static void txa_load_ex(const char *bin_path, uint32_t n_sub, uint32_t n_tex, const uint8_t *mem, size_t mem_sz, int allow_io) {
    txa_unload();
    const char *e = getenv("TKDR_T5_TXA");
    if (e && e[0] == '0') return;
    const char *hz = getenv("TKDR_T5_TXA_HZ");
    if (hz && atof(hz) > 0.0) g_txa_hz = (float)atof(hz);
    uint8_t *owned = NULL;
    if (!mem) {
        if (!allow_io) return;
        owned = read_sidecar_mem(bin_path, ".txa", &mem_sz);
        mem = owned;
    }
    if (!mem) return;
    if (mem_sz < 20) { free(owned); return; }
    uint32_t h[5];
    memcpy(h, mem, 20);
    if (memcmp(h, "T5TX", 4) != 0 || h[1] != 1 || h[3] == 0 || h[3] > 32767 ||
        h[4] == 0 || h[4] > 65535u) {
        fprintf(stderr, "t5txa: cabecera no valida en %s (.txa)\n", bin_path);
        free(owned);
        return;
    }
    size_t sz_e = sizeof(T5TxaEnt) * (size_t)h[3];
    size_t sz_f = sizeof(int16_t) * (size_t)h[4];
    int ok = (20u + sz_e + sz_f <= mem_sz);
    if (ok) {
        g_txa = (T5TxaEnt *)malloc(sz_e);
        g_txa_frames = (int16_t *)malloc(sz_f);
        ok = g_txa && g_txa_frames;
        if (ok) {
            memcpy(g_txa, mem + 20, sz_e);
            memcpy(g_txa_frames, mem + 20 + sz_e, sz_f);
        }
    }
    free(owned);
    for (uint32_t i = 0; ok && i < h[3]; i++) {
        const T5TxaEnt *t = &g_txa[i];
        if (t->sub >= n_sub || t->n < 2 || t->step == 0 || t->phase >= t->n || (uint32_t)t->first + t->n > h[4]) ok = 0;
        for (uint32_t k = 0; ok && k < t->n; k++)
            if (g_txa_frames[t->first + k] < 0 || (uint32_t)g_txa_frames[t->first + k] >= n_tex) ok = 0;
    }
    if (!ok) {
        fprintf(stderr, "t5txa: %s (.txa) truncado o incoherente\n", bin_path);
        txa_unload();
        return;
    }
    g_ntxa = h[3];
    g_ntxa_frames = h[4];
    fprintf(stderr, "t5txa: cargado %s (.txa) (%u submallas, %u fotogramas, %.0f Hz)\n", bin_path, g_ntxa, g_ntxa_frames, g_txa_hz);
}

static int16_t txa_find(uint32_t sub) {
    for (uint32_t i = 0; i < g_ntxa; i++)
        if (g_txa[i].sub == sub) return (int16_t)i;
    return -1;
}

// claude-s2 E15b: distance fades (stage_SS.odi, 'O_ODISTA/U' group tags; format: nx/tools/t5stages/stage_odist.py):
// per submesh a class (near0, near1, far1, far0) in metres = 1000 T5 units. TKDR_T5_ODI=0 off.
// claude-s2 E21a: version 2 (fades from the MIF records, every stage): class + (cx, cy, cz, per_object). Per-object
// classes (TDR f_089A5E70: distance from the camera to the group origin) get their alpha once per frame (odi_update) and
// go through the E20a batch alpha (0 = not drawn, partial = blended multiply / opaque ghost); per-vertex ones (Moonlit)
// keep the u_fade vertex fade. TKDR_T5_ODI=v: every class per vertex (A/B).
static float (*g_odi_cls)[8];
static uint32_t g_nodi_cls;
static uint32_t (*g_odi_ent)[2];
static uint32_t g_nodi_ent;
static float *g_odi_alpha;  // per class, this frame (1 for per-vertex classes)
static uint32_t g_nodi_obj; // per-object classes

static void odi_unload(void) {
    free(g_odi_cls);
    free(g_odi_ent);
    free(g_odi_alpha);
    g_odi_cls = NULL;
    g_odi_ent = NULL;
    g_odi_alpha = NULL;
    g_nodi_cls = g_nodi_ent = g_nodi_obj = 0;
}

static void odi_load_ex(const char *bin_path, uint32_t n_sub, const uint8_t *mem, size_t mem_sz, int allow_io) {
    odi_unload();
    const char *e = getenv("TKDR_T5_ODI");
    if (e && e[0] == '0') return;
    uint8_t *owned = NULL;
    if (!mem) {
        if (!allow_io) return;
        owned = read_sidecar_mem(bin_path, ".odi", &mem_sz);
        mem = owned;
    }
    if (!mem) return;
    if (mem_sz < 20) { free(owned); return; }
    uint32_t h[5];
    memcpy(h, mem, 20);
    if (memcmp(h, "T5OD", 4) != 0 || (h[1] != 1 && h[1] != 2) || h[3] == 0 ||
        h[3] > 32767 || h[4] == 0 || h[4] > n_sub) {
        fprintf(stderr, "t5odi: cabecera no valida en %s (.odi)\n", bin_path);
        free(owned);
        return;
    }
    const uint32_t nf = (h[1] == 1) ? 4u : 8u;
    size_t sz_cls = (size_t)h[3] * nf * 4u;
    size_t sz_ent = sizeof *g_odi_ent * (size_t)h[4];
    int ok = (20u + sz_cls + sz_ent <= mem_sz);
    if (ok) {
        g_odi_cls = calloc(h[3], sizeof *g_odi_cls);
        g_odi_ent = malloc(sz_ent);
        g_odi_alpha = malloc(sizeof *g_odi_alpha * h[3]);
        ok = g_odi_cls && g_odi_ent && g_odi_alpha;
        if (ok) {
            const uint8_t *p = mem + 20;
            for (uint32_t i = 0; i < h[3]; i++, p += nf * 4u) memcpy(g_odi_cls[i], p, nf * 4u);
            memcpy(g_odi_ent, p, sz_ent);
        }
    }
    free(owned);
    for (uint32_t i = 0; ok && i < h[4]; i++)
        if (g_odi_ent[i][0] >= n_sub || g_odi_ent[i][1] >= h[3]) ok = 0;
    if (!ok) {
        fprintf(stderr, "t5odi: %s (.odi) truncado o incoherente\n", bin_path);
        odi_unload();
        return;
    }
    g_nodi_cls = h[3];
    g_nodi_ent = h[4];
    const int all_vertex = (e && e[0] == 'v');
    for (uint32_t i = 0; i < g_nodi_cls; i++) {
        if (all_vertex) g_odi_cls[i][7] = 0.0f;
        g_odi_alpha[i] = 1.0f;
        g_nodi_obj += g_odi_cls[i][7] > 0.5f;
    }
    fprintf(stderr, "t5odi: cargado %s (.odi) (v%u, %u submallas, %u clases, %u por objeto)\n", bin_path, h[1], g_nodi_ent,
            g_nodi_cls, g_nodi_obj);
}

static int16_t odi_find(uint32_t sub) {
    for (uint32_t i = 0; i < g_nodi_ent; i++)
        if (g_odi_ent[i][0] == sub) return (int16_t)g_odi_ent[i][1];
    return -1;
}

// claude-s2 E21a: TDR f_089A5E70 per object: d = |origin of the group - camera| in metres; appear from near0 to near1,
// vanish from far1 to far0 (each ramp only if its end is above its start).
static void odi_update(const float eye[3], const float origin[3], const float scale[3], float units_per_m,
                       uint32_t *n_hidden, uint32_t *n_partial) {
    *n_hidden = *n_partial = 0;
    for (uint32_t i = 0; i < g_nodi_cls; i++) {
        const float *k = g_odi_cls[i];
        if (k[7] < 0.5f) continue;
        float dx = k[4] * scale[0] + origin[0] - eye[0];
        float dy = k[5] * scale[1] + origin[1] - eye[1];
        float dz = k[6] * scale[2] + origin[2] - eye[2];
        float d = sqrtf(dx * dx + dy * dy + dz * dz) / units_per_m, al = 1.0f;
        if (k[1] > k[0]) {
            float t = (d - k[0]) / (k[1] - k[0]);
            al *= t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
        }
        if (k[3] > k[2]) {
            float t = (k[3] - d) / (k[3] - k[2]);
            al *= t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
        }
        g_odi_alpha[i] = al;
        if (al < 1.0f / 255.0f) (*n_hidden)++;
        else if (al <= 0.999f) (*n_partial)++;
    }
}

// claude-s2 E20a: see g_oro_cls
static void oro_unload(void) {
    free(g_oro_cls);
    free(g_oro_ent);
    free(g_oro_alpha);
    free(g_oro_ghost);
    g_oro_cls = NULL;
    g_oro_ent = NULL;
    g_oro_alpha = NULL;
    g_oro_ghost = NULL;
    g_noro_cls = g_noro_ent = 0;
}

static void oro_load_ex(const char *bin_path, uint32_t n_sub, const uint8_t *mem, size_t mem_sz, int allow_io) {
    oro_unload();
    const char *e = getenv("TKDR_T5_OROT");
    if (e && e[0] == '0') return;
    uint8_t *owned = NULL;
    if (!mem) {
        if (!allow_io) return;
        owned = read_sidecar_mem(bin_path, ".oro", &mem_sz);
        mem = owned;
    }
    if (!mem) return;
    if (mem_sz < 20) { free(owned); return; }
    uint32_t h[5];
    memcpy(h, mem, 20);
    if (memcmp(h, "T5OR", 4) != 0 || h[1] != 1 || h[3] == 0 || h[3] > 32767 || h[4] > n_sub) {
        fprintf(stderr, "t5oro: cabecera no valida en %s (.oro)\n", bin_path);
        free(owned);
        return;
    }
    size_t sz_cls = sizeof *g_oro_cls * (size_t)h[3];
    size_t sz_ent = sizeof *g_oro_ent * (size_t)h[4];
    int ok = (20u + sz_cls + sz_ent <= mem_sz);
    if (ok) {
        g_oro_cls = malloc(sz_cls);
        g_oro_ent = malloc(sizeof *g_oro_ent * (h[4] ? h[4] : 1));
        g_oro_alpha = malloc(sizeof *g_oro_alpha * h[3]);
        ok = g_oro_cls && g_oro_ent && g_oro_alpha;
        if (ok) {
            memcpy(g_oro_cls, mem + 20, sz_cls);
            if (sz_ent) memcpy(g_oro_ent, mem + 20 + sz_cls, sz_ent);
        }
    }
    free(owned);
    for (uint32_t i = 0; ok && i < h[4]; i++)
        if (g_oro_ent[i][0] >= n_sub || g_oro_ent[i][1] >= h[3]) ok = 0;
    if (!ok) {
        fprintf(stderr, "t5oro: %s (.oro) truncado o incoherente\n", bin_path);
        oro_unload();
        return;
    }
    g_noro_cls = h[3];
    g_noro_ent = h[4];
    for (uint32_t i = 0; i < g_noro_cls; i++) g_oro_alpha[i] = 1.0f;
    fprintf(stderr, "t5oro: cargado %s (.oro) (%u submallas, %u clases)\n", bin_path, g_noro_ent, g_noro_cls);
}

static int16_t oro_find(uint32_t sub) {
    for (uint32_t i = 0; i < g_noro_ent; i++)
        if (g_oro_ent[i][0] == sub) return (int16_t)g_oro_ent[i][1];
    return -1;
}

static float oro_pmax(void) {
    static float pmax = -1.0f;
    if (pmax < 0.0f) {
        const char *e = getenv("TKDR_T5_OROT_MIN");
        pmax = e && e[0] ? (float)atof(e) : 0.0f;
        if (pmax < 0.0f) pmax = 0.0f;
        fprintf(stderr, "t5oro: alfa minimo por angulo de camara limitado a %.2f (TKDR_T5_OROT_MIN)\n", pmax);
    }
    return pmax;
}

static float oro_eval_vec(const T5OroCls *k, float zx, float zz, float vx, float vz, float vl, float pmax) {
    const float p = k->p < pmax ? k->p : pmax;
    float c = (vl > 1e-6f) ? (vx * zx + vz * zz) / vl : 0.0f;
    float t = 90.0f * (1.0f + c), al;
    if (t <= k->a) al = 1.0f;
    else if (t >= k->b) al = p;
    else al = p + (1.0f - p) * (t - k->b) / (k->a - k->b);
    return al < 0.0f ? 0.0f : al > 1.0f ? 1.0f : al;
}

// TDR f_089A37F0: c = cos between the camera vector (y dropped) and the object's Z (zx, zz already divided by |Z| in
// 3D; 0 if degenerate), t = 90 (1 + c), alpha 1 up to t = a, p from t = b, linear in between.
static void oro_update(const float camdir[3], uint32_t *n_hidden, uint32_t *n_partial) {
    float vx = camdir[0], vz = camdir[2];
    float vl = sqrtf(vx * vx + vz * vz);
    // claude-s2 E24c: console (Secret Garden): the residual alpha p (0.1-0.5) leaves the near wall as a ghost over the
    // fighters' legs, which reads as "the fighter is transparent". TKDR_T5_OROT_MIN caps p (default 0 = the object goes
    // away completely; 1 = TDR's p, as before).
    const float pmax = oro_pmax();
    *n_hidden = *n_partial = 0;
    for (uint32_t i = 0; i < g_noro_cls; i++) {
        const T5OroCls *k = &g_oro_cls[i];
        float al = oro_eval_vec(k, k->zx, k->zz, vx, vz, vl, pmax);
        g_oro_alpha[i] = al;
        if (al < 1.0f / 255.0f) (*n_hidden)++;
        else if (al <= 0.999f) (*n_partial)++;
    }
}

// gemini-s3 G8/G17: async background SD reader for stage_SS.bin + sidecars (.mob/.anm/.txa/.odi/.oro)
// and CPU wrap_cells preprocessing so STAGE SELECT -> "Get Ready" does zero SD I/O on the GL thread.
// TKDR_T5_ASYNC_IO=0 disables it (synchronous fopen on the GL thread as before).
enum { SIDE_MOB = 0, SIDE_ANM = 1, SIDE_TXA = 2, SIDE_ODI = 3, SIDE_ORO = 4, SIDE_COUNT = 5 };
static const char *const k_side_ext[SIDE_COUNT] = {".mob", ".anm", ".txa", ".odi", ".oro"};

typedef struct {
    uint8_t *buf;
    size_t sz;
    uint8_t *side[SIDE_COUNT];
    size_t side_sz[SIDE_COUNT];
    T5WrapParams wrap;
    double sd_ms;
    int from_pref;
} T5PrefPack;

static void pref_pack_free(T5PrefPack *p) {
    free(p->buf);
    for (int i = 0; i < SIDE_COUNT; i++) free(p->side[i]);
    memset(p, 0, sizeof *p);
}

static pthread_mutex_t g_pref_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pref_cond = PTHREAD_COND_INITIALIZER;
static int g_pref_started;
static int g_pref_req = -1;
static int g_pref_busy;
static int g_pref_ready_id = -1;
static T5PrefPack g_pref_pack;

static int async_io_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_T5_ASYNC_IO");
        on = !(e && e[0] == '0');
    }
    return on;
}

static void *pref_worker(void *arg) {
    (void)arg;
#ifdef __SWITCH__
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1u << 2);
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x38);  // below GL (0x2C), above texreplace preload (0x3D)
#endif
    extern uint64_t hle_time_us(void);
    pthread_mutex_lock(&g_pref_lock);
    for (;;) {
        while (g_pref_req < 0) pthread_cond_wait(&g_pref_cond, &g_pref_lock);
        int id = g_pref_req;
        g_pref_req = -1;
        g_pref_busy = 1;
        if (g_pref_ready_id == id && g_pref_pack.buf) {
            g_pref_busy = 0;
            pthread_cond_broadcast(&g_pref_cond);
            continue;
        }
        pref_pack_free(&g_pref_pack);
        g_pref_ready_id = -1;
        pthread_mutex_unlock(&g_pref_lock);

        uint64_t t0 = hle_time_us();
        extern void texrep_note_io_busy(uint32_t ms);
        texrep_note_io_busy(1000u);
        T5PrefPack pk;
        memset(&pk, 0, sizeof pk);
        char path[512];
        if (find_stage_path(id, path, sizeof path)) {
            FILE *f = fopen(path, "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long fsz = ftell(f);
                fseek(f, 0, SEEK_SET);
                if (fsz >= (long)sizeof(T5StHdr)) {
                    pk.buf = (uint8_t *)malloc((size_t)fsz);
                    if (pk.buf && fread(pk.buf, 1, (size_t)fsz, f) == (size_t)fsz) {
                        pk.sz = (size_t)fsz;
                    } else {
                        free(pk.buf);
                        pk.buf = NULL;
                    }
                }
                fclose(f);
            }
            if (pk.buf) {
                texrep_note_io_busy(1000u);
                for (int s = 0; s < SIDE_COUNT; s++)
                    pk.side[s] = read_sidecar_mem(path, k_side_ext[s], &pk.side_sz[s]);
                // Pre-run wrap_cells in background so GL thread skips vertex/index scan
                const T5StHdr *h = (const T5StHdr *)pk.buf;
                if (memcmp(h->magic, "T5ST", 4) == 0 && h->version >= 2 && h->version <= 4) {
                    size_t off_tex = sizeof(T5StHdr);
                    size_t off_sub = off_tex + (size_t)h->n_tex * sizeof(T5StTex);
                    size_t off_vtx = off_sub + (size_t)h->n_sub * sizeof(T5StSub);
                    size_t off_idx = off_vtx + (size_t)h->n_vert * sizeof(T5StVert);
                    size_t end_idx = off_idx + (size_t)h->n_idx * sizeof(uint32_t);
                    if (end_idx <= pk.sz) {
                        wrap_cells_compute(id, h, (const T5StSub *)(pk.buf + off_sub),
                                           (const uint32_t *)(pk.buf + off_idx),
                                           (T5StVert *)(pk.buf + off_vtx), &pk.wrap);
                    }
                }
                pk.from_pref = 1;
            }
        }
        pk.sd_ms = (double)(hle_time_us() - t0) / 1000.0;

        pthread_mutex_lock(&g_pref_lock);
        g_pref_pack = pk;
        g_pref_ready_id = id;
        g_pref_busy = 0;
        pthread_cond_broadcast(&g_pref_cond);
    }
    return NULL;
}

static void pref_request(int id) {
    if (!async_io_on() || id < 0) return;
    pthread_mutex_lock(&g_pref_lock);
    if (!g_pref_started) {
        pthread_t th;
        if (pthread_create(&th, NULL, pref_worker, NULL) == 0) {
            pthread_detach(th);
            g_pref_started = 1;
        }
    }
    if (g_pref_started && g_pref_ready_id != id) {
        g_pref_req = id;
        pthread_cond_signal(&g_pref_cond);
    }
    pthread_mutex_unlock(&g_pref_lock);
}

static int pref_take(int id, T5PrefPack *out) {
    memset(out, 0, sizeof *out);
    if (!async_io_on()) return 0;
    pthread_mutex_lock(&g_pref_lock);
    while (g_pref_busy || g_pref_req == id) pthread_cond_wait(&g_pref_cond, &g_pref_lock);
    int ok = 0;
    if (g_pref_ready_id == id && g_pref_pack.buf) {
        *out = g_pref_pack;
        memset(&g_pref_pack, 0, sizeof g_pref_pack);
        g_pref_ready_id = -1;
        ok = 1;
    }
    pthread_mutex_unlock(&g_pref_lock);
    return ok;
}

static int begin_stage_upload(int stage_id, T5PrefPack *pk_in) {
    unload_stage();
    T5PrefPack pk;
    if (pk_in) { pk = *pk_in; memset(pk_in, 0, sizeof *pk_in); }
    else memset(&pk, 0, sizeof pk);

    char path[512];
    if (!find_stage_path(stage_id, path, sizeof path)) { pref_pack_free(&pk); return 0; }
    uint8_t *buf = pk.buf;
    size_t fsz = pk.sz;
    int allow_io = !pk.from_pref;
    if (!buf) {
        FILE *f = fopen(path, "rb");
        if (!f) { pref_pack_free(&pk); return 0; }
        fseek(f, 0, SEEK_END);
        long lsz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (lsz < (long)sizeof(T5StHdr)) { fclose(f); pref_pack_free(&pk); return 0; }
        buf = (uint8_t *)malloc((size_t)lsz);
        if (!buf) { fclose(f); pref_pack_free(&pk); return 0; }
        if (fread(buf, 1, (size_t)lsz, f) != (size_t)lsz) { free(buf); fclose(f); pref_pack_free(&pk); return 0; }
        fclose(f);
        fsz = (size_t)lsz;
        pk.buf = buf;
        pk.sz = fsz;
    } else {
        fprintf(stderr, "t5stage: stage_%02d.bin + sidecars leidos en segundo plano en %.1f ms\n", stage_id, pk.sd_ms);
    }

    if (pk.from_pref) {
        g_mob_active = pk.side[SIDE_MOB] ? t5mob_load_mem(stage_id, pk.side[SIDE_MOB], pk.side_sz[SIDE_MOB], path) : 0;
        pk.side[SIDE_MOB] = NULL;  // ownership transferred to t5mob_load_mem
    } else {
        g_mob_active = t5mob_load(stage_id, path);
    }
    anim_load_ex(path, pk.side[SIDE_ANM], pk.side_sz[SIDE_ANM], allow_io);

    const T5StHdr *h = (const T5StHdr *)buf;
    if (memcmp(h->magic, "T5ST", 4) != 0 || (h->version < 2 || h->version > 4)) {
        fprintf(stderr, "t5stage: cabecera invalida en %s (hace falta T5ST v2..v4: regenerar con extract.py)\n", path);
        pref_pack_free(&pk);
        return 0;
    }
    {
        const char *vc = getenv("TKDR_T5_VCOL");
        g_vcmax = (h->version >= 4 && !(vc && vc[0] == '1')) ? 2.0f : 1.0f;
    }

    size_t off_tex = sizeof(T5StHdr);
    size_t off_sub = off_tex + (size_t)h->n_tex * sizeof(T5StTex);
    size_t off_vtx = off_sub + (size_t)h->n_sub * sizeof(T5StSub);
    size_t off_idx = off_vtx + (size_t)h->n_vert * sizeof(T5StVert);
    size_t end_idx = off_idx + (size_t)h->n_idx * sizeof(uint32_t);
    if (end_idx > fsz) { pref_pack_free(&pk); return 0; }
    txa_load_ex(path, h->n_sub, h->n_tex, pk.side[SIDE_TXA], pk.side_sz[SIDE_TXA], allow_io);
    odi_load_ex(path, h->n_sub, pk.side[SIDE_ODI], pk.side_sz[SIDE_ODI], allow_io);
    oro_load_ex(path, h->n_sub, pk.side[SIDE_ORO], pk.side_sz[SIDE_ORO], allow_io);
    for (int s = 0; s < SIDE_COUNT; s++) { free(pk.side[s]); pk.side[s] = NULL; }

    g_ntex = h->n_tex;
    g_texs = (GLuint *)calloc(g_ntex ? g_ntex : 1, sizeof(GLuint));
    g_tex_ws = (uint8_t *)malloc(g_ntex ? g_ntex : 1);
    g_tex_wt = (uint8_t *)malloc(g_ntex ? g_ntex : 1);
    g_tex_mip = (uint8_t *)calloc(g_ntex ? g_ntex : 1, 1);
    if (g_tex_ws) memset(g_tex_ws, 0xFF, g_ntex ? g_ntex : 1);
    if (g_tex_wt) memset(g_tex_wt, 0xFF, g_ntex ? g_ntex : 1);
    glGenTextures((GLsizei)g_ntex, g_texs);
    const char *mips_env = getenv("TKDR_T5_MIPS");
    int mips_mode = (mips_env && mips_env[0] == '0') ? 0 : (mips_env && mips_env[0] == 'n') ? 1 : 2;

    extern uint64_t hle_time_us(void);
    memset(&g_up, 0, sizeof g_up);
    g_up.active = 1;
    g_up.stage_id = stage_id;
    g_up.buf = buf;
    g_up.fsz = fsz;
    snprintf(g_up.path, sizeof g_up.path, "%s", path);
    g_up.mips_mode = mips_mode;
    g_up.t0_us = hle_time_us();
    g_up.wrap = pk.wrap;
    return 1;
}

static void step_stage_textures(uint32_t max_tex) {
    if (!g_up.active) return;
    const uint8_t *buf = g_up.buf;
    const size_t fsz = g_up.fsz;
    const T5StTex *tx = (const T5StTex *)(buf + sizeof(T5StHdr));
    const int mips_mode = g_up.mips_mode;
    uint32_t end = g_up.tex_cur + max_tex;
    if (end > g_ntex || end < g_up.tex_cur) end = g_ntex;
    for (uint32_t i = g_up.tex_cur; i < end; i++) {
        glBindTexture(GL_TEXTURE_2D, g_texs[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        int levels = 1;
        if ((size_t)tx[i].data_off + (size_t)tx[i].data_sz <= fsz) {
            const uint8_t *pix = buf + tx[i].data_off;
            if (g_gl_s3tc && (tx[i].fmt == 0 || tx[i].fmt == 2)) {
                GLenum ifmt = (tx[i].fmt == 0) ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
                                               : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
                const uint32_t bpb = (tx[i].fmt == 0) ? 8u : 16u;
                uint32_t lw = tx[i].w, lh = tx[i].h, used = 0;
                int n_lv = 0;
                for (;;) {
                    uint32_t sz = ((lw + 3u) / 4u) * ((lh + 3u) / 4u) * bpb;
                    if (used + sz > tx[i].data_sz) break;
                    used += sz;
                    n_lv++;
                    if (mips_mode == 0 || (lw == 1 && lh == 1)) break;
                    lw = lw > 1 ? lw / 2 : 1;
                    lh = lh > 1 ? lh / 2 : 1;
                }
                if (n_lv > 1 && !(lw == 1 && lh == 1)) n_lv = 1;
                if (n_lv > 0) {
                    lw = tx[i].w;
                    lh = tx[i].h;
                    used = 0;
#if !defined(__APPLE__)
                    // G21: allocate full immutable miptree once (1 driver ioctl instead of 8 per-level reallocs
                    // in Mesa/nouveau, cutting nvIoctl/free stalls during 352-tex Acid Rain preload).
                    // Probe glGetError() on the first texture and fall back to glCompressedTexImage2D if unsupported.
                    static int s_use_storage = -1;
                    if (s_use_storage < 0) {
                        while (glGetError() != GL_NO_ERROR) {}
                        glTexStorage2D(GL_TEXTURE_2D, n_lv, ifmt, (GLsizei)lw, (GLsizei)lh);
                        if (glGetError() == GL_NO_ERROR) {
                            s_use_storage = 1;
                            fprintf(stderr, "t5stage: glTexStorage2D S3TC activo\n");
                        } else {
                            s_use_storage = 0;
                            fprintf(stderr, "t5stage: glTexStorage2D S3TC no soportado, usando glCompressedTexImage2D\n");
                        }
                    } else if (s_use_storage) {
                        glTexStorage2D(GL_TEXTURE_2D, n_lv, ifmt, (GLsizei)lw, (GLsizei)lh);
                    }
                    if (s_use_storage) {
                        for (int lv = 0; lv < n_lv; lv++) {
                            uint32_t sz = ((lw + 3u) / 4u) * ((lh + 3u) / 4u) * bpb;
                            glCompressedTexSubImage2D(GL_TEXTURE_2D, lv, 0, 0, (GLsizei)lw, (GLsizei)lh, ifmt,
                                                      (GLsizei)sz, pix + used);
                            used += sz;
                            lw = lw > 1 ? lw / 2 : 1;
                            lh = lh > 1 ? lh / 2 : 1;
                        }
                    } else {
                        for (int lv = 0; lv < n_lv; lv++) {
                            uint32_t sz = ((lw + 3u) / 4u) * ((lh + 3u) / 4u) * bpb;
                            glCompressedTexImage2D(GL_TEXTURE_2D, lv, ifmt, (GLsizei)lw, (GLsizei)lh, 0,
                                                   (GLsizei)sz, pix + used);
                            used += sz;
                            lw = lw > 1 ? lw / 2 : 1;
                            lh = lh > 1 ? lh / 2 : 1;
                        }
                    }
#else
                    for (int lv = 0; lv < n_lv; lv++) {
                        uint32_t sz = ((lw + 3u) / 4u) * ((lh + 3u) / 4u) * bpb;
                        glCompressedTexImage2D(GL_TEXTURE_2D, lv, ifmt, (GLsizei)lw, (GLsizei)lh, 0,
                                               (GLsizei)sz, pix + used);
                        used += sz;
                        lw = lw > 1 ? lw / 2 : 1;
                        lh = lh > 1 ? lh / 2 : 1;
                    }
#endif
                    levels = n_lv;
                } else {
                    levels = 1;
                }
            } else {
                uint8_t *rgba = decode_s3tc_rgba(pix, tx[i].w, tx[i].h, tx[i].fmt != 0);
                if (rgba) {
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tx[i].w, tx[i].h, 0,
                                 GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                    free(rgba);
                }
            }
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, levels - 1);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                        levels <= 1 ? GL_LINEAR : (mips_mode == 1 ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR));
        if (g_tex_mip) g_tex_mip[i] = (levels > 1) ? 1u : 0u;
        if (levels > 1) { g_up.n_mip_tex++; g_up.n_mip_lv += (uint32_t)levels; }
    }
    g_up.tex_cur = end;
}

static void step_stage_textures_budget(uint64_t budget_us) {
    if (!g_up.active) return;
    extern uint64_t hle_time_us(void);
    uint64_t t0 = hle_time_us();
    while (g_up.tex_cur < g_ntex) {
        step_stage_textures(1u);
        if ((hle_time_us() - t0) >= budget_us) break;
    }
}

static int finish_stage_upload(void) {
    if (!g_up.active) return 0;
    uint8_t *buf = g_up.buf;
    const size_t fsz = g_up.fsz;
    const int stage_id = g_up.stage_id;
    const int mips_mode = g_up.mips_mode;
    const T5StHdr *h = (const T5StHdr *)buf;
    size_t off_tex = sizeof(T5StHdr);
    size_t off_sub = off_tex + (size_t)h->n_tex * sizeof(T5StTex);
    size_t off_vtx = off_sub + (size_t)h->n_sub * sizeof(T5StSub);
    size_t off_idx = off_vtx + (size_t)h->n_vert * sizeof(T5StVert);
    (void)fsz;
    fprintf(stderr, "t5mips: %u de %u texturas con mipmaps (%u niveles), modo %s\n", g_up.n_mip_tex, g_ntex, g_up.n_mip_lv,
            mips_mode == 0 ? "sin mipmaps (TKDR_T5_MIPS=0)" : mips_mode == 1 ? "mip cercano" : "trilineal");

    // Sort & merge static submeshes into minimal GPU batches (skip layer 5 shadow quad and unskinned boned parts)
    const T5StSub *raw_subs = (const T5StSub *)(buf + off_sub);
    const uint32_t *raw_idx = (const uint32_t *)(buf + off_idx);
    SubSortItem *items = (SubSortItem *)malloc((size_t)(h->n_sub ? h->n_sub : 1) * sizeof(SubSortItem));
    uint32_t n_items = 0;
    uint32_t n_twosided = 0;
    uint32_t n_cutout = 0;
    uint32_t n_soft = 0, n_veil = 0;
    const char *veil_env = getenv("TKDR_T5_VEIL");
    const int veil_on = !(veil_env && veil_env[0] == '0');
    const char *edge_env = getenv("TKDR_T5_EDGEFADE");
    const int edge_on = !(edge_env && edge_env[0] == '0');
    uint32_t n_edge = 0;
    // claude-s2 E30a: Moonlit's grass and ears (cutouts with a per-vertex distance fade, E15b) cut the fighters' legs and
    // a fighter lying down; the real one (capture) shows the fighter over the grass. TKDR_T5_GRASS=0 = before.
    const char *grass_env = getenv("TKDR_T5_GRASS");
    const int grass_on = !(grass_env && grass_env[0] == '0');
    uint32_t n_grass = 0;
    // claude-s2 E30c: Pirates Cove's light haze (additive cards with vertex alpha <= 128, the PS2 range where 0x80 = 1.0)
    // shows faint; the real one is a bright column over the gate. Drawn twice (2x) there. TKDR_T5_GLOW2=0 = before.
    const char *glow_env = getenv("TKDR_T5_GLOW2");
    const int glow_on = !(glow_env && glow_env[0] == '0') && h->stage_id == 6;
    uint32_t n_glow = 0;
    const char *sc_env = getenv("TKDR_T5_SOFTCUT");
    const int softcut_on = !(sc_env && sc_env[0] == '0');
    uint32_t n_zf = 0;
    const char *zf_env = getenv("TKDR_T5_ZFORCE");
    int zforce_on = !(zf_env && zf_env[0] == '0');
    uint32_t n_mark = 0;
    const char *mark_env = getenv("TKDR_T5_MARK_DST");
    const char *try_env = getenv("TKDR_T5_BLEND_TRY");
    int mark_dst = (mark_env && mark_env[0] == '1') || (try_env && try_env[0] == '1');
    // claude-s2 E5: boned parts are drawn only from v3 files (rest pose baked); TKDR_T5_BONES=0 skips them (debug)
    const char *bones_env = getenv("TKDR_T5_BONES");
    int draw_bones = h->version >= 3 && !(bones_env && bones_env[0] == '0');
    uint32_t n_boned = 0;
    uint32_t n_animsub = 0;
    for (uint32_t i = 0; i < h->n_sub; i++) {
        const T5StSub *s = &raw_subs[i];
        if (s->layer == 5 || s->index_count == 0) continue;
        if (s->layer == 6 && g_mob_active) continue;  // claude-s2 E11d: static crowd replaced by the animated one
        if (s->bone >= 0) {
            if (!draw_bones) continue;
            n_boned++;
        }
        // pass 0: skybox opaque (layer 0, depthWrite OFF so distant mountains at R>80000 never Z-fight the clamped sky)
        // pass 1: world opaque (layers 1..3, depthWrite ON, backface culling ON)
        // pass 2: all alpha-blended (depthWrite OFF, artist order)
        uint8_t pass = (s->src_factor != 0) ? 2 : (s->layer == 0) ? 0 : 1;
        // claude-s2 E4c: dst 7 = subtractive (dark tornado columns of Final Stage; chosen against the real
        // captures with TKDR_T5_BLEND_TRY, empirical). dst 10 still drawn as plain alpha.
        // claude-s2 E4e: dst 4 = baked shadow decals (grey-128 textures: fence/tree shadows) -> 2x modulate
        uint8_t badd = (pass != 2) ? 0 : (s->dst_factor == 2) ? 1 : (s->dst_factor == 7) ? 2 : (s->dst_factor == 4) ? 3 : 0;
        if (glow_on && badd == 1 && s->index_count) {  // claude-s2 E30c: 4 = additive drawn twice
            const T5StVert *vv = (const T5StVert *)(buf + off_vtx);
            uint8_t amax = 0;
            for (uint32_t q = 0; q < s->index_count; q++) {
                uint32_t vi = raw_idx[s->first_index + q];
                if (vi < h->n_vert && vv[vi].a > amax) amax = vv[vi].a;
            }
            if (amax <= 128) {
                badd = 4;
                n_glow++;
            }
        }
        items[n_items].sub = s;
        items[n_items].orig_idx = i;
        items[n_items].pass = pass;
        items[n_items].blend_add = badd;
        items[n_items].anim = anim_find(s);
        if (items[n_items].anim >= 0) n_animsub++;
        items[n_items].txa = txa_find(i);
        items[n_items].odi = odi_find(i);
        items[n_items].oro = oro_find(i);  // claude-s2 E20a
        // claude-s2 E17b: ZFORCE<n> = drawn as if n m away (Secret Garden's cloud cards, big planes that reach 6 m from the
        // centre): first, so the rest of layer 0 (the mansion, pass 0 without depth) covers them. TKDR_T5_ZFORCE=0 = before.
        items[n_items].zf = (zforce_on && s->layer == 0) ? s->zforce : 0;
        if (items[n_items].zf) n_zf++;
        // claude-s2 E2: NUD material cull (+0x12): 0 = two-sided, 0x0405 = cull back; only pass 1 culls
        items[n_items].cull = (pass == 1 && s->cull != 0) ? 1 : 0;
        if (pass == 1 && !items[n_items].cull) n_twosided++;
        // claude-s2 E3: alpha-tested normal-blend materials (alpha_test 2, dst 1 = 1-srcA) outside the skybox are
        // cutouts (fences, foliage): keep artist order but discard below alphaRef and write depth.
        // alpha_func 6 = GEQUAL ref, 5 = GREATER ref, others treated as GEQUAL; ref 0 -> 1 so a == 0 never writes depth
        items[n_items].aref = 0;
        items[n_items].soft = 0;
        if (pass == 2 && s->layer != 0 && s->alpha_test == 2 && s->dst_factor == 1) {
            uint32_t r = s->alpha_ref > 255 ? 255u : s->alpha_ref;
            if (s->alpha_func == 5 && r < 255) r++;
            items[n_items].aref = (uint8_t)(r ? r : 1);
            n_cutout++;
            // claude-s2 E27: translucent veils (Secret Garden's sub 240, Dragons Nest's mist cards: vertex alpha <= 0.4..0.5)
            // passed the low alpha reference almost everywhere, wrote depth and cut the fighters (drawn later) while barely
            // showing. TKDR_T5_SOFTCUT=0 = before.
            items[n_items].soft = 0;
            if (softcut_on && items[n_items].aref < 128) {
                uint8_t amax = 0;
                const T5StVert *vv = (const T5StVert *)(buf + off_vtx);
                for (uint32_t q = 0; q < s->index_count; q++) {
                    uint32_t vi = raw_idx[s->first_index + q];
                    if (vi < h->n_vert && vv[vi].a > amax) amax = vv[vi].a;
                }
                if (amax <= 160) {
                    items[n_items].soft = 1;
                    n_soft++;
                }
            }
            // claude-s2 E30a: per-vertex distance-fade cutouts (only Moonlit has them: grass tex 76/78/79, ears 80/81)
            if (grass_on && items[n_items].odi >= 0 && (uint32_t)items[n_items].odi < g_nodi_cls &&
                g_odi_cls[items[n_items].odi][7] < 0.5f) {
                items[n_items].soft = 2;
                n_grass++;
            }
            // claude-s2 E28: OROT veils. In the game's own MIF records some cutouts on the arena edge have their Z axis
            // pointing OUT of the arena (walls point it in): they show up only when the camera is behind that wall
            // (Secret Garden 238/239/240, Dragons Nest 240/241/250/251/259/260, Burning Temple 54/84/112/135, City 299,
            // Hell's Gate 50, Urban Jungle 158...). The game draws them over the fighters; drawn before them here, their
            // depth cut the fighters. soft = 2: never write depth. TKDR_T5_VEIL=0 = before.
            if (veil_on && items[n_items].oro >= 0 && (uint32_t)items[n_items].oro < g_noro_cls && s->index_count) {
                const T5OroCls *k = &g_oro_cls[items[n_items].oro];
                const T5StVert *vv = (const T5StVert *)(buf + off_vtx);
                double cx = 0.0, cz = 0.0;
                uint32_t nv = 0;
                for (uint32_t q = 0; q < s->index_count; q++) {
                    uint32_t vi = raw_idx[s->first_index + q];
                    if (vi >= h->n_vert) continue;
                    cx += vv[vi].x;
                    cz += vv[vi].z;
                    nv++;
                }
                if (nv) {
                    cx /= nv;
                    cz /= nv;
                    const double r = sqrt(cx * cx + cz * cz);
                    // inward = Z . (centre - sub) / |sub| > 0 for an arena wall; < -0.5 = veil
                    if (r > 2000.0 && -(cx * k->zx + cz * k->zz) / r < -0.5) {
                        items[n_items].soft = 2;
                        n_veil++;
                    }
                }
            }
            // claude-s2 E29a: edge fades. Cutouts with src 257 on the arena ring (7000 < r < 13000) whose vertex alpha
            // reaches 0 (Poolside's green pool-edge walls 72/73/106/121/159/164/181, without OROT; Pirates Cove's lower
            // concrete band 340..357, va 0..128, which E27 left writing depth where va = 128) cut the fighters when the
            // camera is outside that wall. soft = 2: never write depth. TKDR_T5_EDGEFADE=0 = before.
            if (edge_on && items[n_items].soft != 2 && s->src_factor == 257 && s->index_count) {
                const T5StVert *vv = (const T5StVert *)(buf + off_vtx);
                double cx = 0.0, cz = 0.0;
                uint32_t nv = 0;
                uint8_t amin = 255;
                for (uint32_t q = 0; q < s->index_count; q++) {
                    uint32_t vi = raw_idx[s->first_index + q];
                    if (vi >= h->n_vert) continue;
                    cx += vv[vi].x;
                    cz += vv[vi].z;
                    if (vv[vi].a < amin) amin = vv[vi].a;
                    nv++;
                }
                if (nv && amin == 0) {
                    const double r = sqrt((cx / nv) * (cx / nv) + (cz / nv) * (cz / nv));
                    if (r > 7000.0 && r < 13000.0) {
                        items[n_items].soft = 2;
                        n_edge++;
                    }
                }
            }
        }
        // claude-s2 E4a: debug, paint the unidentified blend modes (dst 4/7/10) in flat colours
        items[n_items].mark = 0;
        if (mark_dst && pass == 2) {
            uint16_t d = s->dst_factor;
            items[n_items].mark = d == 4 ? 1 : d == 7 ? 2 : d == 10 ? 3 : 0;
            if (items[n_items].mark) n_mark++;
        }
        n_items++;
    }
    qsort(items, n_items, sizeof(SubSortItem), cmp_sub_sort);

    uint32_t *packed_idx = (uint32_t *)malloc((size_t)(h->n_idx ? h->n_idx : 1) * sizeof(uint32_t));
    g_batches = (T5Batch *)malloc((size_t)(n_items ? n_items : 1) * sizeof(T5Batch));
    g_nbatch = 0;
    uint32_t idx_cur = 0;
    uint32_t cnt_pass[3] = {0, 0, 0};
    uint32_t n_scroll = 0;
    uint32_t n_env = 0;
    if (g_idmap < 0) {
        const char *e = getenv("TKDR_T5_IDMAP");
        g_idmap = e && e[0] ? atoi(e) : 0;
    }
    for (uint32_t i = 0; i < n_items; i++) {
        const T5StSub *s = items[i].sub;
        if ((uint64_t)s->first_index + s->index_count > h->n_idx) continue;
        memcpy(packed_idx + idx_cur, raw_idx + s->first_index, (size_t)s->index_count * sizeof(uint32_t));
        uint8_t env = sub_env_mode(s);
        if (g_nbatch > 0) {
            T5Batch *prev = &g_batches[g_nbatch - 1];
            int same_env = prev->env == env &&
                           (!env || (prev->tex1_idx == s->tex[1].idx && prev->uvsel1 == sub_uvsel(s, env) &&
                                     prev->wrap_s1 == s->tex[1].wrap_s && prev->wrap_t1 == s->tex[1].wrap_t &&
                                     prev->env_gen == (s->envmap ? 1 : 0) &&
                                     prev->uv_speed1[0] == s->uvofs[6] && prev->uv_speed1[1] == s->uvofs[7] &&
                                     (env != 5 || (prev->tex2_idx == s->tex[3].idx && prev->wrap_s2 == s->tex[3].wrap_s &&
                                                   prev->wrap_t2 == s->tex[3].wrap_t))));
            if (same_env && prev->pass == items[i].pass && prev->blend_add == items[i].blend_add && prev->cull == items[i].cull &&
                prev->aref == items[i].aref && prev->soft == items[i].soft && prev->mark == items[i].mark &&
                prev->anim == items[i].anim &&
                prev->txa == items[i].txa && prev->odi == items[i].odi && prev->oro == items[i].oro &&
                prev->zf == items[i].zf &&
                prev->uv_speed[0] == s->uvofs[4] && prev->uv_speed[1] == s->uvofs[5] &&
                prev->tex_idx == s->tex[0].idx && prev->wrap_s == s->tex[0].wrap_s &&
                prev->wrap_t == s->tex[0].wrap_t) {
                if (g_idmap) fprintf(stderr, "t5id: lote %u + sub %u (%u idx)\n", g_nbatch - 1, items[i].orig_idx, s->index_count);
                prev->index_count += s->index_count;
                idx_cur += s->index_count;
                continue;
            }
        }
        if (g_idmap)
            fprintf(stderr, "t5id: lote %u = sub %u (%u idx) capa %u pasada %u tex %d/%d/%d src %u dst %u aref %u oro %d odi %d\n",
                    g_nbatch, items[i].orig_idx, s->index_count, s->layer, items[i].pass, s->tex[0].idx, s->tex[1].idx,
                    s->tex[3].idx, s->src_factor, s->dst_factor, items[i].aref, items[i].oro, items[i].odi);
        T5Batch *b = &g_batches[g_nbatch++];
        b->first_index = idx_cur;
        b->index_count = s->index_count;
        b->tex_idx = s->tex[0].idx;
        b->pass = items[i].pass;
        b->blend_add = items[i].blend_add;
        b->wrap_s = s->tex[0].wrap_s;
        b->wrap_t = s->tex[0].wrap_t;
        b->cull = items[i].cull;
        b->aref = items[i].aref;
        b->soft = items[i].soft;
        b->mark = items[i].mark;
        b->anim = items[i].anim;
        b->txa = items[i].txa;
        b->odi = items[i].odi;
        b->oro = items[i].oro;
        b->zf = items[i].zf;
        b->uv_speed[0] = s->uvofs[4];
        b->uv_speed[1] = s->uvofs[5];
        if (b->uv_speed[0] != 0.0f || b->uv_speed[1] != 0.0f) n_scroll++;
        b->env = env;
        b->tex1_idx = env ? s->tex[1].idx : -1;
        b->uvsel1 = sub_uvsel(s, env);
        b->wrap_s1 = env ? s->tex[1].wrap_s : 1;
        b->wrap_t1 = env ? s->tex[1].wrap_t : 1;
        b->env_gen = (env && s->envmap) ? 1 : 0;
        b->uv_speed1[0] = env ? s->uvofs[6] : 0.0f;
        b->uv_speed1[1] = env ? s->uvofs[7] : 0.0f;
        b->tex2_idx = (env == 5) ? s->tex[3].idx : -1;
        b->wrap_s2 = (env == 5) ? s->tex[3].wrap_s : 1;
        b->wrap_t2 = (env == 5) ? s->tex[3].wrap_t : 1;
        if (env) n_env++;
        cnt_pass[b->pass]++;
        idx_cur += s->index_count;
    }
    free(items);

    if (g_up.wrap.done) {
        g_wrap_tile = g_up.wrap.tile;
        g_wrap_phase = g_up.wrap.phase;
        g_wrap_period = g_up.wrap.period;
        g_wrap_anchor = g_up.wrap.anchor;
    } else {
        T5WrapParams wp;
        wrap_cells_compute(stage_id, h, raw_subs, raw_idx, (T5StVert *)(buf + off_vtx), &wp);
        g_wrap_tile = wp.tile;
        g_wrap_phase = wp.phase;
        g_wrap_period = wp.period;
        g_wrap_anchor = wp.anchor;
    }

    // Upload static VBO + batched IBO
    glGenVertexArrays(1, &g_vao);
    glBindVertexArray(g_vao);
    glGenBuffers(1, &g_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)h->n_vert * sizeof(T5StVert)),
                 buf + off_vtx, GL_STATIC_DRAW);
    glGenBuffers(1, &g_ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)((size_t)idx_cur * sizeof(uint32_t)),
                 packed_idx, GL_STATIC_DRAW);
    free(packed_idx);

    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(T5StVert), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(T5StVert), (void *)12);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(T5StVert), (void *)offsetof(T5StVert, r));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, sizeof(T5StVert), (void *)offsetof(T5StVert, u1));
    glEnableVertexAttribArray(4);  // claude-s2 E8e: cell index (int16 x, z) written over layer_bone by wrap_cells
    glVertexAttribPointer(4, 2, GL_SHORT, GL_FALSE, sizeof(T5StVert), (void *)offsetof(T5StVert, layer_bone));
    glBindVertexArray(0);

    g_loaded_id = stage_id;
    fprintf(stderr, "t5stage: cargado stage_%02d v%u (%u tex, %u->%u batches [op=%u cut=%u bld=%u], %u verts, %u tris, %u subs 2 caras, %u recortes, %u con hueso, %u lotes con scroll UV, %u lotes con reflejo)\n",
            stage_id, h->version, g_ntex, h->n_sub, g_nbatch, cnt_pass[0], cnt_pass[1], cnt_pass[2], h->n_vert,
            idx_cur / 3u, n_twosided, n_cutout, n_boned, n_scroll, n_env);
    if (n_soft) fprintf(stderr, "t5stage: E27 %u recortes translucidos (alfa de vertice <= 160): profundidad solo con alfa >= 0.5\n", n_soft);
    fprintf(stderr, "t5stage: E28 %u velos OROT (Z hacia fuera del recinto): sin profundidad%s\n", n_veil,
            veil_on ? "" : " (TKDR_T5_VEIL=0)");
    fprintf(stderr, "t5stage: E29a %u bordes que se desvanecen (src 257, alfa de vertice 0, r 7000..13000): sin profundidad%s\n",
            n_edge, edge_on ? "" : " (TKDR_T5_EDGEFADE=0)");
    if (n_grass || (grass_env && grass_env[0] == '0'))
        fprintf(stderr, "t5stage: E30a %u recortes con desvanecido por vertice (hierba): sin profundidad%s\n", n_grass,
                grass_on ? "" : " (TKDR_T5_GRASS=0)");
    if (h->stage_id == 6)
        fprintf(stderr, "t5stage: E30c %u aditivos con alfa de vertice <= 128 dibujados 2 veces%s\n", n_glow,
                glow_on ? "" : " (TKDR_T5_GLOW2=0)");
    free(buf);  // claude-s2 E5b: after the log line (h points into buf)
    if (g_nanim) fprintf(stderr, "t5anim: %u submallas animadas\n", n_animsub);
    if (n_zf) {
        uint32_t nb = 0;
        for (uint32_t i = 0; i < g_nbatch; i++) nb += g_batches[i].zf != 0;
        fprintf(stderr, "t5stage: ZFORCE: %u submallas de la capa 0 en %u lotes, dibujadas primero\n", n_zf, nb);
    }
    if (g_ntxa) {
        uint32_t nb = 0;
        for (uint32_t i = 0; i < g_nbatch; i++) nb += g_batches[i].txa >= 0;
        fprintf(stderr, "t5txa: %u lotes con textura animada\n", nb);
    }
    if (g_nodi_ent) {
        uint32_t nb = 0;
        for (uint32_t i = 0; i < g_nbatch; i++) nb += g_batches[i].odi >= 0;
        fprintf(stderr, "t5odi: %u lotes con desvanecido por distancia\n", nb);
    }
    if (g_noro_ent || g_nodi_obj) {  // claude-s2 E20a (E21a: also per-object distance fades)
        uint32_t nb = 0;
        for (uint32_t i = 0; i < g_nbatch; i++) nb += g_batches[i].oro >= 0;
        g_oro_ghost = malloc(sizeof *g_oro_ghost * (g_nbatch ? g_nbatch : 1));
        if (!g_oro_ghost) {
            oro_unload();
            odi_unload();
        }
        if (g_noro_ent) fprintf(stderr, "t5oro: %u lotes con desvanecido por angulo de camara\n", nb);
    }
    if (mark_dst) fprintf(stderr, "t5stage: TKDR_T5_MARK_DST/BLEND_TRY: %u subs marcadas (dst 4 magenta, 7 cian, 10 amarillo)\n", n_mark);
    g_up.active = 0;
    g_up.buf = NULL;
    return 1;
}

static int load_stage(int stage_id) {
    T5PrefPack pk;
    pref_take(stage_id, &pk);
    if (!begin_stage_upload(stage_id, &pk)) return 0;
    step_stage_textures(g_ntex);
    return finish_stage_upload();
}

static GLint wrap_mode(uint8_t w) {
    // PS3 RSX / NDP3: 1 = REPEAT, 3 (and 2) = CLAMP_TO_EDGE
    return (w == 3 || w == 2) ? GL_CLAMP_TO_EDGE : GL_REPEAT;
}

// claude-s2 E6b: camera position in the same space as u_vp's input: the eye maps to clip x = y = w = 0 (the viewport
// transform folded into vp keeps that), so solve rows 0, 1 and 3 of vp * (e, 1) = 0 (column-major vp).
int t5stage_eye_from_vp(const float vp[16], float eye[3]) {
    static const int rows[3] = {0, 1, 3};
    double a[3][4];
    for (int i = 0; i < 3; i++) {
        for (int c = 0; c < 3; c++) a[i][c] = vp[c * 4 + rows[i]];
        a[i][3] = -(double)vp[12 + rows[i]];
    }
    for (int c = 0; c < 3; c++) {
        int piv = c;
        for (int r = c + 1; r < 3; r++)
            if (fabs(a[r][c]) > fabs(a[piv][c])) piv = r;
        if (fabs(a[piv][c]) < 1e-12) return 0;
        if (piv != c)
            for (int k = 0; k < 4; k++) { double t = a[c][k]; a[c][k] = a[piv][k]; a[piv][k] = t; }
        for (int r = 0; r < 3; r++) {
            if (r == c) continue;
            double f = a[r][c] / a[c][c];
            for (int k = c; k < 4; k++) a[r][k] -= f * a[c][k];
        }
    }
    for (int c = 0; c < 3; c++) eye[c] = (float)(a[c][3] / a[c][c]);
    return 1;
}

// claude-s2 E22c: the load runs on the GL thread (texture/buffer uploads); console E22c: 667 ms for stage_02 and 637 ms
// for stage_07, most of the 0.7-0.8 s gap between swaps (hueco_max) when it ran inside the first frame of the fight.
static int timed_load(int stage_id, const char *when) {
    extern uint64_t hle_time_us(void);
    uint64_t t0 = hle_time_us();
    int ok = load_stage(stage_id);
    if (ok) fprintf(stderr, "t5stage: carga de stage_%02d en el hilo GL (%s): %.1f ms\n", stage_id, when,
                    (double)(hle_time_us() - t0) / 1000.0);
    return ok;
}

// claude-s2 E22d: load as soon as the stage turns active (picked in STAGE SELECT, before the loading screen), so the
// pause falls on the menu -> loading transition instead of the first frame of the fight. One try per activation.
void t5stage_gl_preload(void) {
    static int s_tried = -1;
    if (!g_gl_ready) return;
    if (g_del_texs) drain_del_texs(1500u);  // G18: delete old stage textures gradually (<= 1.5 ms/frame)
    int id = t5stage_active();
    if (id < 0) { s_tried = -1; return; }
    if (id == g_loaded_id || id == s_tried) return;
    if (getenv("TKDR_T5_PRELOAD") && getenv("TKDR_T5_PRELOAD")[0] == '0') return;
    if (!g_up.active || g_up.stage_id != id) {
        T5PrefPack pk;
        memset(&pk, 0, sizeof pk);
        if (async_io_on()) {
            pref_request(id);
            pthread_mutex_lock(&g_pref_lock);
            int ready = (g_pref_ready_id == id && !g_pref_busy);
            pthread_mutex_unlock(&g_pref_lock);
            if (!ready) return;
            pref_take(id, &pk);
        }
        extern uint64_t hle_time_us(void);
        uint64_t t_beg = hle_time_us();
        if (!begin_stage_upload(id, &pk)) {
            s_tried = id;
            return;
        }
        fprintf(stderr, "t5stage: begin_stage_upload stage_%02d en hilo GL: %.1f ms\n",
                id, (double)(hle_time_us() - t_beg) / 1000.0);
        if (perf_opt_get(OPT_T5_BUDGET)) return;  // give the rest of this frame back after setup
    }
    // G18/G21/G22 (OPT_T5_BUDGET): time-budgeted upload (<= 2.2 ms/frame) keeps Get Ready smooth while
    // finishing 352-tex stages (Acid Rain) before the first 3D combat frame. When OFF: fixed 4 tex/frame.
    if (g_up.tex_cur < g_ntex) {
        if (perf_opt_get(OPT_T5_BUDGET)) {
            step_stage_textures_budget(2200u);
            return;  // G20: run finish_stage_upload on the next frame so it doesn't stack on top of tex uploads
        }
        step_stage_textures(4u);
    }
    if (g_up.tex_cur >= g_ntex) {
        extern uint64_t hle_time_us(void);
        uint64_t t_fin = hle_time_us();
        if (finish_stage_upload()) {
            fprintf(stderr, "t5stage: carga de stage_%02d en el hilo GL (precarga incremental): %.1f ms (ultimo paso)\n",
                    id, (double)(hle_time_us() - t_fin) / 1000.0);
        }
        s_tried = id;
    }
}

void t5stage_gl_render(int stage_id, const float vp[16], const float zmap[2],
                       const float origin[3], const float focus[2], const float camdir[3],
                       uint32_t gl_depth_func) {
    if (!g_gl_ready || stage_id < 0) return;
    if (g_up.active && g_up.stage_id == stage_id) {
        step_stage_textures(g_ntex);
        finish_stage_upload();
    }
    if (g_loaded_id != stage_id && !timed_load(stage_id, "primer fotograma")) return;
    if (!g_vao || !g_nbatch) return;
    __atomic_fetch_add(&g_drawn_frames, 1u, __ATOMIC_RELAXED);

    // claude-s2 E8d: floating origin (see raster.c) logged with the deduced camera below, once per stage

    static float s_scale[3] = {1.0f, 1.0f, 1.0f};
    static int s_scale_init;
    if (!s_scale_init) {
        s_scale_init = 1;
        const char *e = getenv("TKDR_T5_SCALE");
        if (e && *e) {
            float s = (float)atof(e);
            if (s > 0.0f) s_scale[0] = s_scale[1] = s_scale[2] = s;
        }
        const char *fy = getenv("TKDR_T5_FLIP_Y");
        if (fy && fy[0] == '1') s_scale[1] = -s_scale[1];
        const char *fz = getenv("TKDR_T5_FLIP_Z");
        if (fz && fz[0] == '1') s_scale[2] = -s_scale[2];
    }

    glBindVertexArray(g_vao);
    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0, 0);
    glBindSampler(1, 0);
    glBindSampler(2, 0);
    const int use_samplers = perf_opt_get(OPT_T5_SAMPLERS);
    GLuint last_samp[3] = {0, 0, 0};
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(gl_depth_func ? gl_depth_func : GL_GEQUAL);
    // PSP projection flips Y in the FBO (vys < 0), so CCW world front-faces become CW in FBO;
    // culling GL_FRONT hides interior/backfaces (e.g. dragon body when camera is behind it).
    glFrontFace(GL_CCW);
    glCullFace(GL_FRONT);

    glUseProgram(g_prog_opaque);
    glUniformMatrix4fv(g_u_vp[0], 1, GL_FALSE, vp);
    glUniform2fv(g_u_zmap[0], 1, zmap);
    glUniform3fv(g_u_scale[0], 1, s_scale);
    glUniform3fv(g_u_origin[0], 1, origin);
    const float wrap[4] = {g_wrap_tile, g_wrap_period, focus[0], focus[1]};
    glUniform4fv(g_u_wrap[0], 1, wrap);
    glUniform2f(g_u_wrap_phase[0], g_wrap_phase, g_wrap_anchor);
    glUniform1i(g_u_tex[0], 0);
    glUniform1i(g_u_tex1[0], 1);
    glUniform1i(g_u_tex2[0], 2);
    glUniform1f(g_u_vcmax[0], g_vcmax);
    float eye[3] = {0.0f, 0.0f, 0.0f};
    int eye_ok = t5stage_eye_from_vp(vp, eye);
    glUniform3fv(g_u_eye[0], 1, eye);
    static int s_eye_logged = -1;
    if (s_eye_logged != stage_id && (g_drawn_frames % 600u) == 300u) {
        s_eye_logged = stage_id;
        fprintf(stderr, "t5stage: camara deducida de vp = (%.0f, %.0f, %.0f)%s, origen flotante = (%.0f, %.0f, %.0f), "
                "camara en el escenario = (%.0f, %.0f, %.0f)\n", eye[0], eye[1], eye[2], eye_ok ? "" : " (singular)",
                origin[0], origin[1], origin[2], eye[0] - origin[0], eye[1] - origin[1], eye[2] - origin[2]);
    }

    // claude-s2 E6b: reflection coordinates (see k_t5_vs). TKDR_T5_ENV=K fixes the candidate; TKDR_T5_ENV_TRY=1
    // alternates 60-frame slots of the flat mark (logged as 9) and candidates 0..3, with the E4d log line so
    // ryu_trybin.py pairs the shots.
    static int s_env_k = -1, s_env_try = 0, s_env_last = -1;
    if (s_env_k < 0) {
        const char *e = getenv("TKDR_T5_ENV");
        s_env_k = (e && e[0] >= '0' && e[0] <= '3') ? e[0] - '0' : 0;
        const char *t = getenv("TKDR_T5_ENV_TRY");
        s_env_try = (t && t[0] == '1');
    }
    int env_k = s_env_k;
    if (s_env_try) {
        uint32_t slot = (__atomic_load_n(&g_drawn_frames, __ATOMIC_RELAXED) / 60u) % 8u;
        env_k = (slot & 1u) ? (int)(slot >> 1) : 9;
        if (env_k != s_env_last) {
            s_env_last = env_k;
            extern uint64_t hle_time_us(void);
            fprintf(stderr, "t5blend: candidato %d desde t=%.1fs (reflejo E6b)\n", env_k, (double)hle_time_us() / 1e6);
        }
    }

    // claude-s2 E4b (debug): TKDR_T5_BLEND_TRY=1 cycles candidate blend functions over dst 4/7/10 every 120 drawn
    // frames instead of painting them (TKDR_T5_MARK_DST); the log line maps screenshots to candidates.
    static int s_try = -1, s_try_last = -1;
    if (s_try < 0) {
        const char *e = getenv("TKDR_T5_BLEND_TRY");
        s_try = (e && e[0] == '1') ? 1 : 0;
    }
    int try_k = -1;
    if (s_try) {
        // E4d: 60-frame slots alternate the flat magenta mark (logged as 9) and candidate K, so each candidate shot
        // has a neighbouring mark shot from almost the same camera (ryu_trybin.py pairs them)
        uint32_t slot = (__atomic_load_n(&g_drawn_frames, __ATOMIC_RELAXED) / 60u) % 10u;
        try_k = (slot & 1u) ? (int)(slot >> 1) : 9;
        if (try_k != s_try_last) {
            s_try_last = try_k;
            extern uint64_t hle_time_us(void);
            fprintf(stderr, "t5blend: candidato %d desde t=%.1fs\n", try_k, (double)hle_time_us() / 1e6);
        }
    }

    int cur_pass = -1;
    int cur_badd = -1;
    int cur_cull = -1;
    int cur_aref = -1;
    int atest_init = 0;
    float cur_ofs[2][2] = {{2.0f, 2.0f}, {2.0f, 2.0f}};  // 2.0 = never set (fmod results are in (-1, 1))
    extern uint64_t hle_time_us(void);
    const double t_s = (double)hle_time_us() / 1e6;
    GLuint last_tex = 0;
    uint8_t last_ws = 0xFF, last_wt = 0xFF;
    GLuint last_tex1 = 0;
    uint8_t last_ws1 = 0xFF, last_wt1 = 0xFF;
    GLuint last_tex2 = 0;
    uint8_t last_ws2 = 0xFF, last_wt2 = 0xFF;
    int cur_env[2][3] = {{-1, -1, -1}, {-1, -1, -1}};
    float cur_ofs1[2][2] = {{2.0f, 2.0f}, {2.0f, 2.0f}};
    int cur_anim[2] = {-2, -2};  // claude-s2 E13a: unknown at frame start (uniforms persist per program)
    int cur_odi[2] = {-2, -2};   // claude-s2 E15b (E21a: per-vertex classes only)
    int cur_dmix[2] = {-1, -1};  // claude-s2 E15d
    const float odi_k = 1000.0f * fabsf(s_scale[0]);  // claude-s2 E15b: metres -> world units
    // claude-s2 E15c: cutouts with a low alpha reference (foliage aref 7) used to write depth for nearly transparent
    // texels, whose light edge colour then hid what was drawn behind later (Waterfall's trees: a light outline that
    // changes with the camera). Now: texels >= 0.5 write depth, the soft edge below is drawn again without depth.
    // TKDR_T5_CUT2=0 = previous single draw. E15d: TKDR_T5_DECALA=0 = previous dst 4 decals (alpha ignored).
    // claude-s2 E16a: the second draw doubled the foliage fill cost everywhere (console, handheld: Moonlit 59.6 -> 45.8 fps,
    // Secret Garden -> 46.1, GPU 97 %): by default only in Waterfall (02), where the light outline was. TKDR_T5_CUT2=1 = all.
    static int s_cut2 = -1, s_decala = -1, s_dgray = 1, s_ozw = 1;
    if (s_cut2 < 0) {
        const char *c2 = getenv("TKDR_T5_CUT2");
        s_cut2 = (c2 && c2[0] == '0') ? 0 : (c2 && c2[0] == '1') ? 2 : 1;
        const char *da = getenv("TKDR_T5_DECALA");
        s_decala = !(da && da[0] == '0');
        const char *dg = getenv("TKDR_T5_DECAL_GRAY");  // claude-s2 E26b: =0 = decal vertex colour as before
        s_dgray = !(dg && dg[0] == '0');
        const char *oz = getenv("TKDR_T5_OROT_ZW");  // claude-s2 E26a: =0 = fading cutouts write depth as before
        s_ozw = !(oz && oz[0] == '0');
        fprintf(stderr, "t5stage: E26 decal_gray=%d orot_zwrite_off=%d\n", s_dgray, s_ozw);
    }
    // claude-s2 E11d: the animated crowd is opaque world geometry: drawn after pass 1, before the blended pass 2
    int mob_drawn = !g_mob_active;
#define T5_DRAW_MOB()                                                                                     \
    do {                                                                                                  \
        mob_drawn = 1;                                                                                    \
        glFrontFace(GL_CCW);                                                                              \
        glCullFace(GL_FRONT);                                                                             \
        t5mob_draw(vp, zmap, s_scale, origin, g_texs, g_ntex, g_white_tex, t_s, eye_ok ? eye : NULL, focus);                    \
        glBindVertexArray(g_vao);                                                                         \
        glUseProgram(g_prog_opaque);                                                                      \
        glActiveTexture(GL_TEXTURE0);                                                                     \
        last_tex = 0;                                                                                     \
        last_ws = last_wt = last_ws1 = last_wt1 = last_ws2 = last_wt2 = 0xFF;                             \
        last_samp[0] = last_samp[1] = last_samp[2] = 0;                                                   \
        glBindSampler(0, 0);                                                                              \
        cur_cull = -1;                                                                                    \
        cur_aref = -1;                                                                                    \
        cur_zw = -1;                                                                                      \
    } while (0)
    // claude-s2 E20a: OROT alphas for this frame; batches at 0 are skipped, opaque ones in between are deferred as ghosts
    // (pseudo pass 3, after everything else). Logged every 600 stage frames.
    uint32_t n_ghost = 0, oro_hid = 0, oro_part = 0, oro_skip = 0;
    static int idmap_on = 0;  // claude-s2 E25a (static: the uniforms keep their value across frames)
    int cur_zw = -1;  // claude-s2 E26a
    float cur_oa[2][2] = {{-1.0f, -1.0f}, {-1.0f, -1.0f}};
    const float oro_vx = camdir[0], oro_vz = camdir[2];
    const float oro_vl = sqrtf(oro_vx * oro_vx + oro_vz * oro_vz);
    const float oro_pm = g_noro_cls ? oro_pmax() : 0.0f;
    if (g_noro_cls) oro_update(camdir, &oro_hid, &oro_part);
    uint32_t odi_hid = 0, odi_part = 0, odi_skip = 0;  // claude-s2 E21a
    if (g_nodi_obj) odi_update(eye, origin, s_scale, odi_k, &odi_hid, &odi_part);
    for (uint32_t k = 0; k < g_nbatch + n_ghost; k++) {
        const int ghost = k >= g_nbatch;
        const T5Batch *b = &g_batches[ghost ? g_oro_ghost[k - g_nbatch] : k];
        float oa = 1.0f;
        const int odi_obj = b->odi >= 0 && g_nodi_obj && g_odi_cls[b->odi][7] > 0.5f;
        if ((b->oro >= 0 && g_noro_cls) || odi_obj) {
            if (b->oro >= 0 && g_noro_cls) {
                if (b->anim >= 0 && (uint32_t)b->anim < g_nanim) {
                    // G19: rotate OROT Z vector by the batch's live bone animation matrix
                    // (e.g. Dragon's Nest sky lightning bolts, a=0..b=3 deg rotating 360 deg).
                    const T5AnimTrack *tk = &g_anim[b->anim];
                    uint32_t fr = (uint32_t)((uint64_t)(t_s * (double)g_anim_hz) % tk->nf);
                    const float *m = g_anim_mats + 12u * (size_t)(tk->first + fr);
                    const T5OroCls *oc = &g_oro_cls[b->oro];
                    float rzx = m[0] * oc->zx + m[2] * oc->zz;
                    float rzz = m[8] * oc->zx + m[10] * oc->zz;
                    float rl = sqrtf(rzx * rzx + rzz * rzz);
                    if (rl > 1e-6f) { rzx /= rl; rzz /= rl; }
                    oa = oro_eval_vec(oc, rzx, rzz, oro_vx, oro_vz, oro_vl, oro_pm);
                } else {
                    oa = g_oro_alpha[b->oro];
                }
            }
            if (odi_obj) {
                if (g_odi_alpha[b->odi] < 1.0f / 255.0f) {
                    odi_skip++;
                    continue;
                }
                oa *= g_odi_alpha[b->odi];
            }
            if (oa < 1.0f / 255.0f) {
                oro_skip++;
                continue;
            }
            if (oa > 0.999f) oa = 1.0f;
            else if (!ghost && b->pass != 2) {
                g_oro_ghost[n_ghost++] = k;
                continue;
            }
        }
        const int bpass = ghost ? 3 : (int)b->pass;
        if (bpass != cur_pass) {
            if (!mob_drawn && (bpass == 3 || (bpass == 2 && !b->zf))) T5_DRAW_MOB();  // E17b: not before the sky cards
            cur_pass = bpass;
            if (cur_pass == 0) {
                // Skybox opaque: draw behind everything without writing depth
                glDisable(GL_CULL_FACE);
                glDisable(GL_BLEND);
                glDepthMask(GL_FALSE);
            } else if (cur_pass == 1) {
                // World opaque: Early-Z depth write; backface culling per material (E2, below)
                glDisable(GL_BLEND);
                glDepthMask(GL_TRUE);
                cur_cull = -1;
            } else if (cur_pass == 2) {
                // Transparent/blended: artist order, depth write OFF
                glDisable(GL_CULL_FACE);
                glEnable(GL_BLEND);
                glDepthMask(GL_FALSE);
                cur_badd = -1;
                cur_aref = -1;
            } else {
                // claude-s2 E20a: faded opaque objects (OROT ghosts), blended over the rest without writing depth
                glUseProgram(g_prog_opaque);
                glEnable(GL_BLEND);
                glBlendEquation(GL_FUNC_ADD);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glDepthMask(GL_FALSE);
                cur_cull = -1;
                cur_aref = -1;
            }
        }
        if ((cur_pass == 1 || cur_pass == 3) && (int)b->cull != cur_cull) {
            cur_cull = (int)b->cull;
            if (cur_cull) glEnable(GL_CULL_FACE);
            else glDisable(GL_CULL_FACE);
        }
        if (cur_pass == 2 && (int)b->aref != cur_aref) {
            // claude-s2 E3: alpha-tested cutouts use g_prog_atest and write depth
            if (b->aref) {
                glUseProgram(g_prog_atest);
                if (!atest_init) {
                    atest_init = 1;
                    glUniformMatrix4fv(g_u_vp[1], 1, GL_FALSE, vp);
                    glUniform2fv(g_u_zmap[1], 1, zmap);
                    glUniform3fv(g_u_scale[1], 1, s_scale);
                    glUniform3fv(g_u_origin[1], 1, origin);
                    glUniform4fv(g_u_wrap[1], 1, wrap);
                    glUniform2f(g_u_wrap_phase[1], g_wrap_phase, g_wrap_anchor);
                    glUniform1i(g_u_tex[1], 0);
                    glUniform1i(g_u_tex1[1], 1);
                    glUniform1i(g_u_tex2[1], 2);
                    glUniform1f(g_u_vcmax[1], g_vcmax);
                    glUniform3fv(g_u_eye[1], 1, eye);
                }
                glUniform1f(g_u_aref, aref_uniform(b->aref));  // E30b
                glDepthMask(GL_TRUE);
                cur_zw = -1;
            } else {
                glUseProgram(g_prog_opaque);
                glDepthMask(GL_FALSE);
                cur_zw = -1;
            }
            cur_aref = (int)b->aref;
        }
        if (idmap_on && !(g_idmap > 0 && (g_idmap != 3 || ((int64_t)(t_s * 0.5) & 1)))) {
            // glUniform only reaches the bound program: bind each one, then let the loop rebind (cur_aref = -1)
            glUseProgram(g_prog_atest);
            glUniform4f(g_u_idcol[1], 0.0f, 0.0f, 0.0f, 0.0f);
            glUseProgram(g_prog_opaque);
            glUniform4f(g_u_idcol[0], 0.0f, 0.0f, 0.0f, 0.0f);
            cur_aref = -1;
            idmap_on = 0;
        }
        if (g_idmap > 0 && (g_idmap != 3 || ((int64_t)(t_s * 0.5) & 1))) {  // claude-s2 E25a (=3: 2 s on, 2 s off)
            if (g_idmap == 2 && cur_pass == 2 && !b->aref) continue;
            const uint32_t bi = ghost ? g_oro_ghost[k - g_nbatch] : k;
            // the colour comes from the shader (u_idcol): a blend constant would still be multiplied by the texture
            glDisable(GL_BLEND);
            glUniform4f(g_u_idcol[(cur_pass == 2 && b->aref) ? 1 : 0], ((bi & 7u) * 32u + 16u) / 255.0f,
                        (((bi >> 3) & 7u) * 32u + 16u) / 255.0f, (((bi >> 6) & 15u) * 16u + 8u) / 255.0f, 1.0f);
            cur_badd = -1;
            idmap_on = 1;
        } else if (b->mark && try_k >= 0 && try_k < 5) {
            // E4d set: 0 = (sA, sA) (Smash Forge NUD table: dst 4 = SrcAlpha), 1 = current (sA, 1-sA),
            // 2 = (dstC, 1-sA), 3 = (ZERO, 1-sA), 4 = 2x modulate (dstC, srcC)
            static const GLenum k_try[5][3] = {
                {GL_FUNC_ADD, GL_SRC_ALPHA, GL_SRC_ALPHA}, {GL_FUNC_ADD, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA},
                {GL_FUNC_ADD, GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA}, {GL_FUNC_ADD, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA},
                {GL_FUNC_ADD, GL_DST_COLOR, GL_SRC_COLOR}};
            glBlendEquation(k_try[try_k][0]);
            glBlendFunc(k_try[try_k][1], k_try[try_k][2]);
            cur_badd = -1;
        } else if (b->mark) {
            // claude-s2 E4a: flat debug colour through the constant blend colour (no shader change)
            glBlendEquation(GL_FUNC_ADD);
            static const float k_mark[4][3] = {{0, 0, 0}, {1, 0, 1}, {0, 1, 1}, {1, 1, 0}};
            glBlendColor(k_mark[b->mark][0], k_mark[b->mark][1], k_mark[b->mark][2], 1.0f);
            glBlendFunc(GL_CONSTANT_COLOR, GL_ZERO);
            cur_badd = -1;
        } else if (cur_pass == 2 && (int)b->blend_add != cur_badd) {
            cur_badd = (int)b->blend_add;
            glBlendEquation(cur_badd == 2 ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD);
            if (cur_badd == 3) glBlendFunc(GL_DST_COLOR, GL_SRC_COLOR);
            else if (cur_badd) glBlendFunc(GL_SRC_ALPHA, GL_ONE);
            else glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
        {
            // claude-s2 E6a: UV scroll; uniform tracked per program (pass 2 cutouts use g_prog_atest)
            int pi = (cur_pass == 2 && b->aref) ? 1 : 0;
            if (b->anim != cur_anim[pi]) {
                static const float k_id[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
                const float *m = k_id;
                if (b->anim >= 0) {
                    const T5AnimTrack *tk = &g_anim[b->anim];
                    uint32_t fr = (uint32_t)((uint64_t)(t_s * (double)g_anim_hz) % tk->nf);
                    m = g_anim_mats + 12u * (size_t)(tk->first + fr);
                }
                glUniform4fv(g_u_bone[pi], 3, m);
                cur_anim[pi] = b->anim;
            }
            if (b->odi != cur_odi[pi]) {  // claude-s2 E15b
                if (b->odi >= 0 && (uint32_t)b->odi < g_nodi_cls && g_odi_cls[b->odi][7] < 0.5f) {
                    const float *fc = g_odi_cls[b->odi];
                    glUniform4f(g_u_fade[pi], fc[0] * odi_k, fc[1] * odi_k, fc[2] * odi_k, fc[3] * odi_k);
                } else {
                    glUniform4f(g_u_fade[pi], 0.0f, 0.0f, 0.0f, 0.0f);
                }
                cur_odi[pi] = b->odi;
            }
            {  // claude-s2 E20a: (multiplier, replace) of the alpha; ghosts replace it (opaque textures may carry any alpha)
                float oy = (cur_pass == 3) ? 1.0f : 0.0f;
                if (oa != cur_oa[pi][0] || oy != cur_oa[pi][1]) {
                    glUniform2f(g_u_oalpha[pi], oa, oy);
                    cur_oa[pi][0] = oa;
                    cur_oa[pi][1] = oy;
                }
            }
            int dm = (s_decala && cur_pass == 2 && b->blend_add == 3 && !b->mark) ? (s_dgray ? 2 : 1) : 0;  // E15d, E26b
            if (dm != cur_dmix[pi]) {
                glUniform1f(g_u_dmix[pi], (float)dm);
                cur_dmix[pi] = dm;
            }
            if (cur_pass == 2 && b->aref && s_ozw) {
                // claude-s2 E26a: a cutout that is fading out (OROT) must not write depth: its colour is nearly invisible
                // (alpha * oa) but the alpha test uses the material alpha, so it kept cutting the fighters' legs
                const int zw = oa >= 1.0f ? 1 : 0;
                if (zw != cur_zw) {
                    glDepthMask(zw ? GL_TRUE : GL_FALSE);
                    cur_zw = zw;
                }
            }
            float ou = 0.0f, ov = 0.0f;
            if (b->uv_speed[0] != 0.0f) ou = (float)fmod((double)b->uv_speed[0] * t_s, 1.0);
            if (b->uv_speed[1] != 0.0f) ov = (float)fmod((double)b->uv_speed[1] * t_s, 1.0);
            if (ou != cur_ofs[pi][0] || ov != cur_ofs[pi][1]) {
                glUniform2f(g_u_uvofs[pi], ou, ov);
                cur_ofs[pi][0] = ou;
                cur_ofs[pi][1] = ov;
            }
            // claude-s2 E6b: reflection mode, tracked per program like the scroll
            int ex = b->env, ey = b->env ? env_k : 0, ez = b->env ? b->uvsel1 : 0;
            if (ex == 3 && !b->env_gen && ey != 9) ey = 2;  // E6c: cave paintings use their stored UV0
            if (ex) {
                float ou1 = 0.0f, ov1 = 0.0f;
                if (b->uv_speed1[0] != 0.0f) ou1 = (float)fmod((double)b->uv_speed1[0] * t_s, 1.0);
                if (b->uv_speed1[1] != 0.0f) ov1 = (float)fmod((double)b->uv_speed1[1] * t_s, 1.0);
                if (ou1 != cur_ofs1[pi][0] || ov1 != cur_ofs1[pi][1]) {
                    glUniform2f(g_u_uvofs1[pi], ou1, ov1);
                    cur_ofs1[pi][0] = ou1;
                    cur_ofs1[pi][1] = ov1;
                }
            }
            if (ex != cur_env[pi][0] || ey != cur_env[pi][1] || ez != cur_env[pi][2]) {
                glUniform3i(g_u_env[pi], ex, ey, ez);
                cur_env[pi][0] = ex;
                cur_env[pi][1] = ey;
                cur_env[pi][2] = ez;
            }
        }
        if (b->env && b->env != 6) {  // E7a: mode 6 samples tex0 only
            int idx1 = (b->tex1_idx >= 0 && (uint32_t)b->tex1_idx < g_ntex) ? b->tex1_idx : -1;
            GLuint t1 = (idx1 >= 0) ? g_texs[idx1] : g_white_tex;
            if (use_samplers) {
                int m1 = (idx1 >= 0 && g_tex_mip) ? g_tex_mip[idx1] : 0;
                GLuint sm1 = g_t5_samplers[(m1 ? 4 : 0) | ((b->wrap_t1 == 3 || b->wrap_t1 == 2) ? 2 : 0) |
                                           ((b->wrap_s1 == 3 || b->wrap_s1 == 2) ? 1 : 0)];
                if (t1 != last_tex1) {
                    glActiveTexture(GL_TEXTURE1);
                    glBindTexture(GL_TEXTURE_2D, t1);
                    last_tex1 = t1;
                    glActiveTexture(GL_TEXTURE0);
                }
                if (sm1 != last_samp[1]) {
                    glBindSampler(1, sm1);
                    last_samp[1] = sm1;
                }
            } else {
                int need_wrap = (idx1 >= 0 && g_tex_ws && g_tex_wt)
                                    ? (g_tex_ws[idx1] != b->wrap_s1 || g_tex_wt[idx1] != b->wrap_t1)
                                    : (b->wrap_s1 != last_ws1 || b->wrap_t1 != last_wt1);
                if (t1 != last_tex1 || need_wrap) {
                    glActiveTexture(GL_TEXTURE1);
                    if (t1 != last_tex1) {
                        glBindTexture(GL_TEXTURE_2D, t1);
                        last_tex1 = t1;
                    }
                    if (need_wrap) {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_mode(b->wrap_s1));
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_mode(b->wrap_t1));
                        if (idx1 >= 0 && g_tex_ws && g_tex_wt) {
                            g_tex_ws[idx1] = b->wrap_s1;
                            g_tex_wt[idx1] = b->wrap_t1;
                        }
                        last_ws1 = b->wrap_s1;
                        last_wt1 = b->wrap_t1;
                    }
                    glActiveTexture(GL_TEXTURE0);
                }
            }
        }
        if (b->env == 5) {
            int idx2 = (b->tex2_idx >= 0 && (uint32_t)b->tex2_idx < g_ntex) ? b->tex2_idx : -1;
            GLuint t2 = (idx2 >= 0) ? g_texs[idx2] : g_white_tex;
            if (use_samplers) {
                int m2 = (idx2 >= 0 && g_tex_mip) ? g_tex_mip[idx2] : 0;
                GLuint sm2 = g_t5_samplers[(m2 ? 4 : 0) | ((b->wrap_t2 == 3 || b->wrap_t2 == 2) ? 2 : 0) |
                                           ((b->wrap_s2 == 3 || b->wrap_s2 == 2) ? 1 : 0)];
                if (t2 != last_tex2) {
                    glActiveTexture(GL_TEXTURE2);
                    glBindTexture(GL_TEXTURE_2D, t2);
                    last_tex2 = t2;
                    glActiveTexture(GL_TEXTURE0);
                }
                if (sm2 != last_samp[2]) {
                    glBindSampler(2, sm2);
                    last_samp[2] = sm2;
                }
            } else {
                int need_wrap = (idx2 >= 0 && g_tex_ws && g_tex_wt)
                                    ? (g_tex_ws[idx2] != b->wrap_s2 || g_tex_wt[idx2] != b->wrap_t2)
                                    : (b->wrap_s2 != last_ws2 || b->wrap_t2 != last_wt2);
                if (t2 != last_tex2 || need_wrap) {
                    glActiveTexture(GL_TEXTURE2);
                    if (t2 != last_tex2) {
                        glBindTexture(GL_TEXTURE_2D, t2);
                        last_tex2 = t2;
                    }
                    if (need_wrap) {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_mode(b->wrap_s2));
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_mode(b->wrap_t2));
                        if (idx2 >= 0 && g_tex_ws && g_tex_wt) {
                            g_tex_ws[idx2] = b->wrap_s2;
                            g_tex_wt[idx2] = b->wrap_t2;
                        }
                        last_ws2 = b->wrap_s2;
                        last_wt2 = b->wrap_t2;
                    }
                    glActiveTexture(GL_TEXTURE0);
                }
            }
        }
        int16_t ti = b->tex_idx;
        if (b->txa >= 0) {  // claude-s2 E14a: texture animation frame
            const T5TxaEnt *ta = &g_txa[b->txa];
            uint64_t st = (uint64_t)(t_s * (double)g_txa_hz) / ta->step;
            ti = g_txa_frames[ta->first + (uint32_t)((st + ta->phase) % ta->n)];
        }
        int idx0 = (ti >= 0 && (uint32_t)ti < g_ntex) ? ti : -1;
        GLuint tex = (idx0 >= 0) ? g_texs[idx0] : g_white_tex;
        if (use_samplers) {
            if (tex != last_tex) {
                glBindTexture(GL_TEXTURE_2D, tex);
                last_tex = tex;
            }
            int m0 = (idx0 >= 0 && g_tex_mip) ? g_tex_mip[idx0] : 0;
            GLuint sm0 = g_t5_samplers[(m0 ? 4 : 0) | ((b->wrap_t == 3 || b->wrap_t == 2) ? 2 : 0) |
                                       ((b->wrap_s == 3 || b->wrap_s == 2) ? 1 : 0)];
            if (sm0 != last_samp[0]) {
                glBindSampler(0, sm0);
                last_samp[0] = sm0;
            }
        } else {
            int need_wrap0 = (idx0 >= 0 && g_tex_ws && g_tex_wt)
                                 ? (g_tex_ws[idx0] != b->wrap_s || g_tex_wt[idx0] != b->wrap_t)
                                 : (b->wrap_s != last_ws || b->wrap_t != last_wt);
            if (tex != last_tex || need_wrap0) {
                if (tex != last_tex) {
                    glBindTexture(GL_TEXTURE_2D, tex);
                    last_tex = tex;
                }
                if (need_wrap0) {
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_mode(b->wrap_s));
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_mode(b->wrap_t));
                    if (idx0 >= 0 && g_tex_ws && g_tex_wt) {
                        g_tex_ws[idx0] = b->wrap_s;
                        g_tex_wt[idx0] = b->wrap_t;
                    }
                    last_ws = b->wrap_s;
                    last_wt = b->wrap_t;
                }
            }
        }
        if (cur_pass == 2 && b->aref && (oa < 1.0f || b->soft == 2)) {  // E20a; E28 veils
            // claude-s2 E20a: a fading cutout must not hide the fighters drawn after it: no depth writes
            if (!use_samplers || cur_zw != 0) {
                glDepthMask(GL_FALSE);
                cur_zw = 0;
            }
            glDrawElements(GL_TRIANGLES, (GLsizei)b->index_count, GL_UNSIGNED_INT,
                           (void *)(uintptr_t)((size_t)b->first_index * sizeof(uint32_t)));
            if (!use_samplers) {
                glDepthMask(GL_TRUE);
                cur_zw = 1;
            }
        } else if (cur_pass == 2 && b->aref && b->aref < 128 &&
                   (b->soft || s_cut2 == 2 || (s_cut2 == 1 && g_loaded_id == 2))) {
            // claude-s2 E15c: solid part with depth, then the soft edge (aref <= a < 0.5) blended without depth
            if (cur_zw != 1) { glDepthMask(GL_TRUE); cur_zw = 1; }
            glUniform1f(g_u_aref, 0.5f);
            glDrawElements(GL_TRIANGLES, (GLsizei)b->index_count, GL_UNSIGNED_INT,
                           (void *)(uintptr_t)((size_t)b->first_index * sizeof(uint32_t)));
            glUniform1f(g_u_aref, aref_uniform(b->aref));  // E30b
            glUniform1f(g_u_amax, 0.5f);
            glDepthMask(GL_FALSE);
            cur_zw = 0;
            glDrawElements(GL_TRIANGLES, (GLsizei)b->index_count, GL_UNSIGNED_INT,
                           (void *)(uintptr_t)((size_t)b->first_index * sizeof(uint32_t)));
            if (!use_samplers) {
                glDepthMask(GL_TRUE);
                cur_zw = 1;
            }
            glUniform1f(g_u_amax, 2.0f);
        } else {
            if (use_samplers && cur_pass == 2 && b->aref && cur_zw != 1) {
                glDepthMask(GL_TRUE);
                cur_zw = 1;
            }
            glDrawElements(GL_TRIANGLES, (GLsizei)b->index_count, GL_UNSIGNED_INT,
                           (void *)(uintptr_t)((size_t)b->first_index * sizeof(uint32_t)));
            if (cur_pass == 2 && b->blend_add == 4)  // claude-s2 E30c: additive glow, 2x
                glDrawElements(GL_TRIANGLES, (GLsizei)b->index_count, GL_UNSIGNED_INT,
                               (void *)(uintptr_t)((size_t)b->first_index * sizeof(uint32_t)));
        }
    }
    if (!mob_drawn) {  // no blended pass in this stage
        glDisable(GL_BLEND);
        glDepthMask(GL_TRUE);
        T5_DRAW_MOB();
    }
#undef T5_DRAW_MOB
    if (g_noro_cls && (g_drawn_frames % 600u) == 300u) {  // claude-s2 E20a
        fprintf(stderr, "t5oro: V (%.3f, %.3f), clases ocultas %u y a medias %u de %u, lotes saltados %u y fantasma %u\n",
                camdir[0], camdir[2], oro_hid, oro_part, g_noro_cls, oro_skip, n_ghost);
    }
    if (g_nodi_obj && (g_drawn_frames % 600u) == 300u) {  // claude-s2 E21a
        fprintf(stderr, "t5odi: objetos ocultos %u y a medias %u de %u, lotes saltados %u, fantasmas (con OROT) %u\n",
                odi_hid, odi_part, g_nodi_obj, odi_skip, n_ghost);
    }

    // gemini-s3 G5: Poolside (13) screen-space sun lens flare when the camera faces the sun (TKDR_T5_FLARE=0 off).
    if (g_loaded_id == 13 && g_prog_flare && g_u_flare >= 0) {
        static int s_flare_on = -1;
        if (s_flare_on < 0) {
            const char *fe = getenv("TKDR_T5_FLARE");
            s_flare_on = !(fe && fe[0] == '0');
        }
        if (s_flare_on) {
            // Sun world centre from stage_13.bin (sub 1/2, elev 9.0 deg).
            const float wx = -114897.0f * s_scale[0] + origin[0];
            const float wy =   48938.0f * s_scale[1] + origin[1];
            const float wz =  289253.0f * s_scale[2] + origin[2];
            const float cw = vp[3] * wx + vp[7] * wy + vp[11] * wz + vp[15];
            if (cw > 0.0f) {
                const float nx = (vp[0] * wx + vp[4] * wy + vp[8]  * wz + vp[12]) / cw;
                const float ny = (vp[1] * wx + vp[5] * wy + vp[9]  * wz + vp[13]) / cw;
                const float sx = (nx + 1.0f) * (512.0f / 480.0f) - 1.0f;
                const float sy = (ny + 1.0f) * (512.0f / 272.0f) - 1.0f;
                const float edge = fmaxf(fabsf(sx), fabsf(sy));
                float t = (1.55f - edge) / 0.70f;
                if (t > 0.0f) {
                    if (t > 1.0f) t = 1.0f;
                    const float k = t * t * (3.0f - 2.0f * t);
                    if (g_gl_earlyz) glDisable(0x3000);  // GL_CLIP_DISTANCE0
                    glDisable(GL_DEPTH_TEST);
                    glDepthMask(GL_FALSE);
                    glDisable(GL_CULL_FACE);
                    glEnable(GL_BLEND);
                    glBlendEquation(GL_FUNC_ADD);
                    glBlendFunc(GL_ONE, GL_ONE);
                    glUseProgram(g_prog_flare);
                    glUniform3f(g_u_flare, sx, sy, k);
                    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                    glEnable(GL_DEPTH_TEST);
                    if (g_gl_earlyz) glEnable(0x3000);  // GL_CLIP_DISTANCE0
                }
            }
        }
    }

    glBindSampler(0, 0);
    glBindSampler(1, 0);
    glBindSampler(2, 0);
    glDisable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glBlendEquation(GL_FUNC_ADD);
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    glBindVertexArray(0);
    glUseProgram(0);
}
