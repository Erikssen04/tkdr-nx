// claude-s2 E11d: animated crowd ("mob") of the classic Tekken 5 stages. See t5mob.h and mob_anim.py (T5MB v1).
// Per frame (CPU): for every instance, forward kinematics of its precomputed local pose (root position + one
// quaternion per bone slot) and S = inst * world_b * invbind_b (3x4), written as 3 RGBA32F texels per matrix.
// Vertex shader: linear blend skinning with 4 global matrix indices per vertex, then the same clip/depth mapping
// as k_t5_vs (no wrap: crowd stages have no wrapped floors).
#include "t5mob.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef GL_RGBA32F
#define GL_RGBA32F 0x8814
#endif

#define MOB_BONES 18
#define MOB_POSE_FLOATS (3 + 4 * MOB_BONES)

typedef struct {
    char magic[4];
    uint32_t version, stage_id, n_models, n_motions, n_insts, n_verts, n_idx, n_draws, n_pose;
} MobHdr;

typedef struct {
    uint32_t n_bones;
    int32_t parent[MOB_BONES];
    uint8_t slot[MOB_BONES];
    uint8_t pad[2];
    float t[MOB_BONES][3];
    float inv[MOB_BONES][12];
} MobModel;  // 1176 bytes

typedef struct {
    uint32_t n_frames, pose_off;
} MobMotion;

typedef struct {
    uint32_t model, motion, frame_ofs, mat_base;
    float m[12];
} MobInst;  // 64 bytes

typedef struct {
    uint32_t first_index, index_count;
    int16_t tex;
    uint8_t wrap_s, wrap_t, cull, aref;
    uint16_t pad;
} MobDraw;  // 16 bytes

typedef struct {
    float pos[3];
    float uv[2];
    int16_t nrm[4];
    uint16_t mat[4];
    uint8_t w[4];
} MobVert;  // 40 bytes

_Static_assert(sizeof(MobHdr) == 40, "T5MB hdr");
_Static_assert(sizeof(MobModel) == 1176, "T5MB model");
_Static_assert(sizeof(MobInst) == 64, "T5MB inst");
_Static_assert(sizeof(MobDraw) == 16, "T5MB draw");
_Static_assert(sizeof(MobVert) == 40, "T5MB vert");

static int g_ready, g_earlyz;
static GLuint g_prog;
static GLint u_vp, u_zmap, u_scale, u_origin, u_tex, u_bones, u_aref;

static uint8_t *g_buf;  // whole file (models, motions, insts, draws, pose stay here)
static const MobHdr *g_h;
static const MobModel *g_models;
static const MobMotion *g_motions;
static const MobInst *g_insts;
static const MobDraw *g_draws;
static const float *g_pose;
static uint32_t g_n_mats;
static float *g_mats;  // n_mats * 12
static GLuint g_vao, g_vbo, g_ibo, g_bone_tex;
static uint64_t g_upd_us, g_upd_n;  // CPU cost of the per-frame pose update (logged)

static const char *k_vs =
    "layout(location = 0) in vec3 a_pos;\n"
    "layout(location = 1) in vec2 a_uv;\n"
    "layout(location = 2) in vec4 a_nrm;\n"
    "layout(location = 3) in uvec4 a_mat;\n"
    "layout(location = 4) in vec4 a_w;\n"
    "uniform highp sampler2D u_bones;\n"
    "uniform mat4 u_vp;\n"
    "uniform vec2 u_zmap;\n"
    "uniform vec3 u_scale;\n"
    "uniform vec3 u_origin;\n"
    "out vec2 v_uv;\n"
    "out float v_light;\n"
    "#ifndef T5_EARLYZ\n"
    "out vec2 v_zw;\n"
    "#endif\n"
    "void skin1(uint m, float w, vec4 p, vec3 n, inout vec3 op, inout vec3 on) {\n"
    "  if (w <= 0.0) return;\n"
    "  int r = int(m);\n"
    "  vec4 r0 = texelFetch(u_bones, ivec2(0, r), 0);\n"
    "  vec4 r1 = texelFetch(u_bones, ivec2(1, r), 0);\n"
    "  vec4 r2 = texelFetch(u_bones, ivec2(2, r), 0);\n"
    "  op += w * vec3(dot(r0, p), dot(r1, p), dot(r2, p));\n"
    "  on += w * vec3(dot(r0.xyz, n), dot(r1.xyz, n), dot(r2.xyz, n));\n"
    "}\n"
    "void main() {\n"
    "  vec4 p = vec4(a_pos, 1.0);\n"
    "  vec3 n = a_nrm.xyz;\n"
    "  vec3 lp = vec3(0.0);\n"
    "  vec3 ln = vec3(0.0);\n"
    "  skin1(a_mat.x, a_w.x, p, n, lp, ln);\n"
    "  skin1(a_mat.y, a_w.y, p, n, lp, ln);\n"
    "  skin1(a_mat.z, a_w.z, p, n, lp, ln);\n"
    "  skin1(a_mat.w, a_w.w, p, n, lp, ln);\n"
    "  vec3 L = vec3(0.2949, 0.7865, 0.4916);\n"
    "  float nl = dot(ln, ln) > 0.0 ? dot(normalize(ln), L) : 0.0;\n"
    "  v_light = 0.55 + 0.45 * clamp(nl, 0.0, 1.0);\n"
    "  vec3 wp = lp * u_scale + u_origin;\n"
    "  vec4 cp = u_vp * vec4(wp, 1.0);\n"
    "  float z_psp = cp.z;\n"
    "  float z_gl = z_psp * u_zmap.x + cp.w * u_zmap.y;\n"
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
    "  v_uv = a_uv;\n"
    "}\n";

static const char *k_fs =
    "uniform sampler2D u_tex;\n"
    "uniform float u_aref;\n"
    "in vec2 v_uv;\n"
    "in float v_light;\n"
    "#ifndef T5_EARLYZ\n"
    "in vec2 v_zw;\n"
    "#endif\n"
    "out vec4 o_col;\n"
    "void main() {\n"
    "  vec4 c = texture(u_tex, v_uv);\n"
    "  if (c.a < u_aref) discard;\n"
    "  o_col = vec4(c.rgb * v_light, c.a);\n"
    "#ifndef T5_EARLYZ\n"
    "  gl_FragDepth = clamp((v_zw.x / v_zw.y) * 0.5 + 0.5, 0.0, 1.0);\n"
    "#endif\n"
    "}\n";

static GLuint compile(GLenum type, const char *hdr, const char *body) {
    GLuint s = glCreateShader(type);
    const char *src[2] = {hdr, body};
    glShaderSource(s, 2, src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "t5mob: shader error: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

void t5mob_gl_init(int gles, int earlyz) {
    g_earlyz = earlyz;
    char vhdr[256], fhdr[256];
    // #extension must precede any non-preprocessor line (precision) in GLSL ES
    snprintf(vhdr, sizeof vhdr, "%s%s%s%s", gles ? "#version 300 es\n" : "#version 330 core\n",
             (gles && earlyz) ? "#extension GL_EXT_clip_cull_distance : require\n" : "",
             earlyz ? "#define T5_EARLYZ 1\n" : "", gles ? "precision highp float;\nprecision highp int;\n" : "");
    snprintf(fhdr, sizeof fhdr, "%s%s", gles ? "#version 300 es\nprecision highp float;\n" : "#version 330 core\n",
             earlyz ? "#define T5_EARLYZ 1\n" : "");
    GLuint vs = compile(GL_VERTEX_SHADER, vhdr, k_vs);
    GLuint fs = compile(GL_FRAGMENT_SHADER, fhdr, k_fs);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return;
    }
    g_prog = glCreateProgram();
    glAttachShader(g_prog, vs);
    glAttachShader(g_prog, fs);
    glLinkProgram(g_prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(g_prog, sizeof log, NULL, log);
        fprintf(stderr, "t5mob: link error: %s\n", log);
        glDeleteProgram(g_prog);
        g_prog = 0;
        return;
    }
    u_vp = glGetUniformLocation(g_prog, "u_vp");
    u_zmap = glGetUniformLocation(g_prog, "u_zmap");
    u_scale = glGetUniformLocation(g_prog, "u_scale");
    u_origin = glGetUniformLocation(g_prog, "u_origin");
    u_tex = glGetUniformLocation(g_prog, "u_tex");
    u_bones = glGetUniformLocation(g_prog, "u_bones");
    u_aref = glGetUniformLocation(g_prog, "u_aref");
    g_ready = 1;
    fprintf(stderr, "t5mob: GL listo\n");
}

void t5mob_unload(void) {
    if (g_vao) { glDeleteVertexArrays(1, &g_vao); g_vao = 0; }
    if (g_vbo) { glDeleteBuffers(1, &g_vbo); g_vbo = 0; }
    if (g_ibo) { glDeleteBuffers(1, &g_ibo); g_ibo = 0; }
    if (g_bone_tex) { glDeleteTextures(1, &g_bone_tex); g_bone_tex = 0; }
    free(g_buf);
    g_buf = NULL;
    free(g_mats);
    g_mats = NULL;
    g_h = NULL;
    g_n_mats = 0;
    g_upd_us = g_upd_n = 0;
}

int t5mob_load_mem(int stage_id, uint8_t *buf, size_t fsz, const char *label) {
    t5mob_unload();
    if (!buf || !g_ready) { free(buf); return 0; }
    const char *env = getenv("TKDR_T5_MOB");
    if (env && env[0] == '0') { free(buf); return 0; }
    const char *path = label ? label : "(mem)";
    if (fsz <= sizeof(MobHdr)) { free(buf); return 0; }
    g_buf = buf;
    const MobHdr *h = (const MobHdr *)g_buf;
    if (memcmp(h->magic, "T5MB", 4) != 0 || h->version != 1 || (int)h->stage_id != stage_id) {
        fprintf(stderr, "t5mob: %s invalido (hace falta T5MB v1 del escenario %d)\n", path, stage_id);
        t5mob_unload();
        return 0;
    }
    size_t o = sizeof(MobHdr);
    size_t o_mod = o;      o += (size_t)h->n_models * sizeof(MobModel);
    size_t o_mot = o;      o += (size_t)h->n_motions * sizeof(MobMotion);
    size_t o_ins = o;      o += (size_t)h->n_insts * sizeof(MobInst);
    size_t o_drw = o;      o += (size_t)h->n_draws * sizeof(MobDraw);
    size_t o_vtx = o;      o += (size_t)h->n_verts * sizeof(MobVert);
    size_t o_idx = o;      o += (size_t)h->n_idx * sizeof(uint32_t);
    size_t o_pose = o;     o += (size_t)h->n_pose * sizeof(float);
    if (o != fsz) {
        fprintf(stderr, "t5mob: %s tamano %zu != %zu\n", path, fsz, o);
        t5mob_unload();
        return 0;
    }
    g_h = h;
    g_models = (const MobModel *)(g_buf + o_mod);
    g_motions = (const MobMotion *)(g_buf + o_mot);
    g_insts = (const MobInst *)(g_buf + o_ins);
    g_draws = (const MobDraw *)(g_buf + o_drw);
    g_pose = (const float *)(g_buf + o_pose);
    // validate indices so the per-frame loop needs no checks
    g_n_mats = 0;
    for (uint32_t i = 0; i < h->n_insts; i++) {
        const MobInst *in = &g_insts[i];
        if (in->model >= h->n_models || in->motion >= h->n_motions) { t5mob_unload(); return 0; }
        const MobModel *md = &g_models[in->model];
        const MobMotion *mo = &g_motions[in->motion];
        if (md->n_bones == 0 || md->n_bones > MOB_BONES || mo->n_frames == 0 ||
            (size_t)mo->pose_off + (size_t)mo->n_frames * MOB_POSE_FLOATS > h->n_pose) { t5mob_unload(); return 0; }
        for (uint32_t b = 0; b < md->n_bones; b++)
            if (md->parent[b] >= (int32_t)b || md->slot[b] >= MOB_BONES) { t5mob_unload(); return 0; }
        if (in->mat_base + md->n_bones > g_n_mats) g_n_mats = in->mat_base + md->n_bones;
    }
    g_mats = (float *)calloc((size_t)(g_n_mats ? g_n_mats : 1) * 12, sizeof(float));

    glGenVertexArrays(1, &g_vao);
    glBindVertexArray(g_vao);
    glGenBuffers(1, &g_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)h->n_verts * sizeof(MobVert)), g_buf + o_vtx, GL_STATIC_DRAW);
    glGenBuffers(1, &g_ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)((size_t)h->n_idx * sizeof(uint32_t)), g_buf + o_idx,
                 GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(MobVert), (void *)offsetof(MobVert, pos));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(MobVert), (void *)offsetof(MobVert, uv));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_SHORT, GL_TRUE, sizeof(MobVert), (void *)offsetof(MobVert, nrm));
    glEnableVertexAttribArray(3);
    glVertexAttribIPointer(3, 4, GL_UNSIGNED_SHORT, sizeof(MobVert), (void *)offsetof(MobVert, mat));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(MobVert), (void *)offsetof(MobVert, w));
    glBindVertexArray(0);

    glGenTextures(1, &g_bone_tex);
    glBindTexture(GL_TEXTURE_2D, g_bone_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 3, (GLsizei)g_n_mats, 0, GL_RGBA, GL_FLOAT, NULL);
    glBindTexture(GL_TEXTURE_2D, 0);

    fprintf(stderr, "t5mob: cargado %s (%u modelos, %u movimientos, %u personas, %u verts, %u tris, %u lotes, "
            "%u matrices)\n", path, h->n_models, h->n_motions, h->n_insts, h->n_verts, h->n_idx / 3, h->n_draws,
            g_n_mats);
    return 1;
}

int t5mob_load(int stage_id, const char *bin_path) {
    t5mob_unload();
    if (!g_ready) return 0;
    const char *env = getenv("TKDR_T5_MOB");
    if (env && env[0] == '0') return 0;
    char path[512];
    size_t n = strlen(bin_path);
    if (n < 4 || n + 1 > sizeof path) return 0;
    memcpy(path, bin_path, n - 4);
    memcpy(path + n - 4, ".mob", 5);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (fsz > (long)sizeof(MobHdr)) ? (uint8_t *)malloc((size_t)fsz) : NULL;
    if (!buf || fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) {
        fclose(f);
        free(buf);
        return 0;
    }
    fclose(f);
    return t5mob_load_mem(stage_id, buf, (size_t)fsz, path);
}

// out = a * b for 3x4 row-major affine matrices
static void mul34(float *out, const float *a, const float *b) {
    for (int r = 0; r < 3; r++) {
        const float *ar = a + 4 * r;
        for (int c = 0; c < 4; c++) {
            float v = ar[0] * b[c] + ar[1] * b[4 + c] + ar[2] * b[8 + c];
            if (c == 3) v += ar[3];
            out[4 * r + c] = v;
        }
    }
}

static uint32_t g_hid_max;  // claude-s2 E29b: most people hidden in one frame since the last log line

// claude-s2 E29b: hide[i] = person i is nearer the camera than the fighters (horizontal distance to the eye below the
// LookAt target's minus 0.5 m): when the camera goes into the crowd (Urban Jungle) those people covered the fighters.
// Hidden = zero matrices, so its triangles collapse to one point and are not rasterised.
static void update_poses(uint32_t tick, const float *eye, const float *focus, const float scale[3],
                         const float origin[3]) {
    float world[MOB_BONES][12], loc[12], tmp[12];
    float dmax2 = -1.0f;
    if (eye && focus) {
        const float fx = focus[0] - eye[0], fz = focus[1] - eye[2];
        const float d = sqrtf(fx * fx + fz * fz) - 500.0f * fabsf(scale[0]);
        if (d > 0.0f) dmax2 = d * d;
    }
    uint32_t n_hid = 0;
    for (uint32_t i = 0; i < g_h->n_insts; i++) {
        const MobInst *in = &g_insts[i];
        const MobModel *md = &g_models[in->model];
        if (dmax2 > 0.0f) {
            const float px = in->m[3] * scale[0] + origin[0] - eye[0];
            const float pz = in->m[11] * scale[2] + origin[2] - eye[2];
            if (px * px + pz * pz < dmax2) {
                memset(g_mats + (size_t)in->mat_base * 12, 0, sizeof(float) * 12 * md->n_bones);
                n_hid++;
                continue;
            }
        }
        const MobMotion *mo = &g_motions[in->motion];
        const float *p = g_pose + mo->pose_off + (size_t)((in->frame_ofs + tick) % mo->n_frames) * MOB_POSE_FLOATS;
        for (uint32_t b = 0; b < md->n_bones; b++) {
            const float *q = p + 3 + 4 * md->slot[b];
            float x = q[0], y = q[1], z = q[2], w = q[3];
            loc[0] = 1 - 2 * (y * y + z * z); loc[1] = 2 * (x * y - z * w);     loc[2] = 2 * (x * z + y * w);
            loc[4] = 2 * (x * y + z * w);     loc[5] = 1 - 2 * (x * x + z * z); loc[6] = 2 * (y * z - x * w);
            loc[8] = 2 * (x * z - y * w);     loc[9] = 2 * (y * z + x * w);     loc[10] = 1 - 2 * (x * x + y * y);
            const float *t = md->parent[b] < 0 ? p : md->t[b];
            loc[3] = t[0]; loc[7] = t[1]; loc[11] = t[2];
            if (md->parent[b] < 0) memcpy(world[b], loc, sizeof loc);
            else mul34(world[b], world[md->parent[b]], loc);
            mul34(tmp, world[b], md->inv[b]);
            mul34(g_mats + (size_t)(in->mat_base + b) * 12, in->m, tmp);
        }
    }
    if (n_hid > g_hid_max) g_hid_max = n_hid;
}

void t5mob_draw(const float vp[16], const float zmap[2], const float scale[3], const float origin[3],
                const GLuint *texs, uint32_t ntex, GLuint white_tex, double t_s, const float eye[3],
                const float focus[2]) {
    if (!g_ready || !g_h || !g_vao) return;
    extern uint64_t hle_time_us(void);
    uint64_t t0 = hle_time_us();
    static int s_hide = -1;
    if (s_hide < 0) {
        const char *e = getenv("TKDR_T5_MOB_HIDE");
        s_hide = !(e && e[0] == '0');
    }
    update_poses((uint32_t)(t_s * 60.0), s_hide ? eye : NULL, focus, scale, origin);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, g_bone_tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 3, (GLsizei)g_n_mats, GL_RGBA, GL_FLOAT, g_mats);
    glActiveTexture(GL_TEXTURE0);
    uint64_t t1 = hle_time_us();
    g_upd_us += t1 - t0;
    if (++g_upd_n == 600) {
        fprintf(stderr, "t5mob: poses %u personas: %.1f us/fotograma (CPU, media de 600); E29b ocultas (max) %u%s\n",
                g_h->n_insts, (double)g_upd_us / 600.0, g_hid_max, s_hide ? "" : " (TKDR_T5_MOB_HIDE=0)");
        g_upd_us = g_upd_n = 0;
        g_hid_max = 0;
    }

    glUseProgram(g_prog);
    glUniformMatrix4fv(u_vp, 1, GL_FALSE, vp);
    glUniform2fv(u_zmap, 1, zmap);
    glUniform3fv(u_scale, 1, scale);
    glUniform3fv(u_origin, 1, origin);
    glUniform1i(u_tex, 0);
    glUniform1i(u_bones, 3);
    glBindVertexArray(g_vao);
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    int cur_cull = -1, cur_aref = -1;
    for (uint32_t i = 0; i < g_h->n_draws; i++) {
        const MobDraw *d = &g_draws[i];
        if (d->first_index + (uint64_t)d->index_count > g_h->n_idx) continue;
        if ((int)d->cull != cur_cull) {
            cur_cull = d->cull;
            if (cur_cull) glEnable(GL_CULL_FACE);
            else glDisable(GL_CULL_FACE);
        }
        if ((int)d->aref != cur_aref) {
            cur_aref = d->aref;
            glUniform1f(u_aref, cur_aref ? (float)cur_aref / 255.0f : -1.0f);
        }
        GLuint tex = (d->tex >= 0 && (uint32_t)d->tex < ntex) ? texs[d->tex] : white_tex;
        glBindTexture(GL_TEXTURE_2D, tex);
        // same rule as t5stage.c wrap_mode(): 1 = REPEAT, 3 (and 2) = CLAMP_TO_EDGE
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
                        (d->wrap_s == 3 || d->wrap_s == 2) ? GL_CLAMP_TO_EDGE : GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
                        (d->wrap_t == 3 || d->wrap_t == 2) ? GL_CLAMP_TO_EDGE : GL_REPEAT);
        glDrawElements(GL_TRIANGLES, (GLsizei)d->index_count, GL_UNSIGNED_INT,
                       (void *)(uintptr_t)((size_t)d->first_index * sizeof(uint32_t)));
    }
    glBindVertexArray(0);
}
