// GPU renderer: the GE thread (raster.c) records what to draw; the thread that
// owns the GL context (the frontend's main loop) executes it with OpenGL 3.3 /
// OpenGL ES 3.0 (WebGL 2). Non-through 3D triangles/strips/fans go raw to the GPU
// (glr_tnl_draw: k_tnl_vs transforms, skins and lights them); the rest (through,
// lines, rects, points, clears, morphing) is still transformed, lit and clipped on
// the CPU as for the software renderer (glr_vertices). The GPU rasterizes,
// textures, tests and blends. Every PSP framebuffer is an FBO at the internal
// resolution.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
  float x, y, z, w; // clip space
  float u, v;       // normalized texture coordinates
  uint8_t c[4];     // RGBA
} GlrVtx;

typedef struct {
  uint32_t fb, fb_stride, fb_fmt;
  int16_t sx1, sy1, sx2, sy2; // scissor, PSP pixels, inclusive
  uint32_t tex_serial;        // 0: untextured
  uint8_t tex_linear, tex_clamp_u, tex_clamp_v, tex_func, tex_rgba, tex_dbl;
  uint8_t alpha_test, at_func, at_ref, at_mask;
  uint8_t z_test, z_func, z_write;
  uint8_t blend, bl_src, bl_dst, bl_eq;
  uint8_t clear, clear_color, clear_alpha, clear_depth;
  uint8_t cull_en, cull_cw;
  uint32_t env, fix_a, fix_b, write_mask;
  uint32_t tex_fb;    // F2.9: nonzero = sample this framebuffer's FBO (render to texture), not tex_serial
  float tex_rect[4];  // texture window inside that FBO (normalized): scale u, v, offset u, v
} GlrState;

enum { GLR_TRIANGLES, GLR_LINES, GLR_TRIANGLE_STRIP, GLR_TRIANGLE_FAN };

typedef struct {
  float L[3], H[3], D[3];
  float ka, kb, kc, cutoff, ex;
  float la[3], ld[3], ls[3];
  float la_ma[3], ld_md[3], ls_ms[3];
  uint8_t kind, comp, pad[2];
} GlrTnlLight;

// F2.6b: what changes from object to object. The GL thread puts it in a uniform
// buffer (one record per change, indexed per vertex), so it does not cut batches.
// Layout = the shader's record: 10 vec4.
typedef struct {
  float mat[16];      // column-major: viewport * proj * view * world (if !nw && !need_wp),
                      // else viewport * proj * view
  float world_r[12];  // world matrix, 3 rows of (x, y, z, translation)
  float uv[4];        // scale u, v, offset u, v
  float mat_col[4];   // 0..1 (vertex formats without colour)
  float bone_base[4]; // .x: filled by the GL thread
} GlrTnlXform;

// What stays the same over many objects (uniforms; a change cuts the batch).
typedef struct {
  float zmap[2];
  float pos_scale, nrm_scale, wt_scale, spec_exp;
  float ga[4], base_out[3], base_alpha; // 0..1
  uint8_t col_fmt, tc_on, nw, lit, need_wp, rev_norm, mu, nlights, flat, pad[3];
  GlrTnlLight lights[4];
} GlrTnlState;

typedef struct {
  uint8_t prim, pos_fmt, tc_fmt, col_fmt, nrm_fmt, wt_fmt, nw, idx_fmt;
  uint16_t vstride;
  uint16_t off_pos, off_tc, off_col, off_nrm, off_wt;
  uint32_t nverts, nidx;
} GlrTnlDraw;

// ---- GE thread
extern int
    g_glr_active; // the GE thread records for the GPU instead of rasterizing
void glr_state(const GlrState *s);
// texture `serial` (RGBA8888, w x h): sent once, kept by the GPU side until
// evicted
int glr_has_texture(uint32_t serial);
void glr_texture(uint32_t serial, int w, int h, const uint32_t *pixels);
int glr_bc7(void);  // A4b: the GPU takes BC7 blocks (glr_texture_bc7)
void glr_texture_bc7(uint32_t serial, int w, int h, const void *blocks);
GlrVtx *glr_vertices(int prim,
                     int n); // room for n vertices of the current draw
// bones12: d->nw PSP bone matrices (12 floats each, column-major 4x3)
void glr_tnl_draw(const GlrTnlState *ts, const GlrTnlXform *xf, const float *bones12,
                  const GlrTnlDraw *d, const void *vdata, const void *idata,
                  uint32_t idx_bias);
void glr_t5stage_draw(int stage_id, const float vp[16], const float zmap[2],
                      const float origin[3],
                      const float focus[2],
                      const float camdir[3]);
void glr_t5char_draw(const float vp[16], const float zmap[2],
                     const float *body_mats, int has_body,
                     const float *head_mats, int has_head);  // claude-s2 E20a
void glr_list_end(
    void); // a display list finished: may wait for the GPU side to catch up
// first time a framebuffer is drawn: start its FBO from VRAM (w x h pixels,
// RGBA)
void glr_fb_init(uint32_t fb, int w, int h, const uint32_t *pixels);

// ---- GL thread
int glr_init(int gles); // 0 if the GL context cannot run the renderer
void glr_execute(void); // run everything recorded so far
// draw framebuffer `fb` (480x272 PSP pixels) into the current GL viewport; 0 if
// no FBO for it
int glr_present(uint32_t fb, int x, int y, int w, int h);
// draw an RGBA image (software renderer output) into the viewport
void glr_present_pixels(const uint32_t *px, int w, int h, int x, int y, int vw,
                        int vh);
void glr_set_scale(int scale); // FBO resolution multiplier
int glr_read_fb(uint32_t fb, uint32_t *out, int *scale); // debugging: GL_SHOTS

// ---- F2.5a: GL thread measurement (counters only; nothing drawn changes)
// Why a TnL batch was cut before the next TnL draw. A cut can have several causes
// (e.g. new state and new bones between the same two draws).
// F2.6b: with TKDR_TNL_MERGE=1 (default) BONES and XF no longer cut; RANGE = the
// uniform-buffer window of the batch is full.
enum {
  GLR_BRK_BONES, GLR_BRK_TNL_STATE, GLR_BRK_STATE, GLR_BRK_LAYOUT, GLR_BRK_DRAW,
  GLR_BRK_TEX, GLR_BRK_FB, GLR_BRK_64K, GLR_BRK_XF, GLR_BRK_RANGE, GLR_BRK_N
};
// Which part of GlrTnlState changed when the GE thread sent a new one (CMD_TNL_STATE).
// LIST: same content, re-sent only because a display list started.
enum {
  GLR_TSD_XF,    // mat / world (object or camera moved)
  GLR_TSD_UV,    // uv_scale / uv_off
  GLR_TSD_ZMAP,  // zmap (viewport Z)
  GLR_TSD_MAT,   // material: mat_col, ga, base_out/alpha, spec_exp, mu, lights[].la_ma/ld_md/ls_ms
  GLR_TSD_LGEO,  // light geometry: nlights, need_wp, rev_norm, lights[].L/H/D/ka..ex/kind/comp
  GLR_TSD_LCOL,  // light colours: lights[].la/ld/ls
  GLR_TSD_FMT,   // col_fmt, tc_on, nw, lit, flat, pos/nrm/wt scales
  GLR_TSD_LIST,
  GLR_TSD_N
};
typedef struct {
  uint64_t ts_sent;             // GE thread: CMD_TNL_STATE recorded
  uint64_t ts_any[GLR_TSD_N];   // GE thread: ... where that part changed
  uint64_t ts_only[GLR_TSD_N];  // GE thread: ... where only that part changed
  uint64_t tnl_in;              // TnL draws received (>= 3 vertices)
  uint64_t batches;             // TnL batches drawn (glDrawElements)
  uint64_t brk;                 // TnL batches started after another one in the same execute
  uint64_t brk_any[GLR_BRK_N];  // cuts where the cause was present
  uint64_t brk_only[GLR_BRK_N]; // cuts where it was the only cause
  uint64_t ts_up, bones_up, attr_bind; // tnl_upload_state, bone matrices, tnl_bind_attribs
  uint64_t recs, ubo_bytes, ubo_binds; // F2.6b: per-object records written, uniform-buffer bytes; F2.6e: range binds
  // F2.6a: frame pacing. glr_present: the displayed FBO holds the same image as the
  // previous present (same) or an older one (back: a frame shown out of order).
  uint64_t presents, present_same, present_back;
  // glr_note_swap (frontend, after each swap): guest frames finished since the
  // previous swap = 0 (rep) or >= 2 (skip counts the extra ones); swaps more than
  // 20 ms after the previous one (late); time blocked in the swap; largest gap.
  uint64_t swaps, guest_rep, guest_skip, swap_late, swap_wait_us;
  uint64_t swap_gap_max_us; // since the last glr_stats_line (reset there)
  uint64_t execs;               // glr_execute calls with work
  uint64_t exec_lists;          // claude-s2 E22b: GE lists drawn by those calls (guest frames ahead)
  uint64_t ahead_waits;         // claude-s2 E22b: times glr_list_end blocked on TKDR_GL_AHEAD
  uint64_t pass1_us, upload_us, pass2_us; // inside glr_execute
  uint64_t fbo_snap_copies, fbo_snap_hits; // G18 (OPT_FBO_SNAP_CACHE): self-sampling FBO copies vs cache hits
} GlrStats;
extern GlrStats g_glr_stats; // GL thread writes; readers may see a torn value (stats only)
// Format the difference with *prev ("frames" = game frames in the interval, "dt" =
// seconds) into buf and update *prev.
void glr_stats_line(char *buf, size_t n, GlrStats *prev, double frames, double dt);
// F2.6a: frontend, right after each buffer swap.
void glr_note_swap(uint64_t wait_us, uint64_t gap_us, uint32_t new_guest_frames);
// Same pacing counters, formatted ("swaps" = swaps in the interval).
void glr_pacing_line(char *buf, size_t n, GlrStats *prev);
