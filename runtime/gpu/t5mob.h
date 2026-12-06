// claude-s2 E11d: animated crowd ("mob") of the classic Tekken 5 stages (stage_SS.mob, T5MB v1, written by
// nx/tools/t5stages/mob_anim.py). GPU skinning with one bone-matrix texture rebuilt every frame.
#pragma once
#include <stddef.h>
#include <stdint.h>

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

void t5mob_gl_init(int gles, int earlyz);
// Loads stage_SS.mob next to stage_SS.bin (same directories). Returns 1 if the animated crowd is active
// (then the static crowd baked in layer 6 of the .bin must be skipped). TKDR_T5_MOB=0 disables it.
int t5mob_load(int stage_id, const char *bin_path);
// G17: same, using a pre-read buffer (takes ownership of buf; frees on unload or error).
int t5mob_load_mem(int stage_id, uint8_t *buf, size_t fsz, const char *label);
void t5mob_unload(void);
// Draws the crowd with the stage's current depth/cull conventions (opaque world pass). Leaves texture unit 0 active;
// the caller must rebind its VAO, program and texture caches afterwards.
// claude-s2 E29b: eye (absolute; NULL = unknown) and focus (LookAt target X/Z, absolute) hide the people nearer the
// camera than the fighters. TKDR_T5_MOB_HIDE=0 = before.
void t5mob_draw(const float vp[16], const float zmap[2], const float scale[3], const float origin[3],
                const GLuint *texs, uint32_t ntex, GLuint white_tex, double t_s, const float eye[3],
                const float focus[2]);
