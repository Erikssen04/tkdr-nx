#ifndef TKDR_T5CHAR_H
#define TKDR_T5CHAR_H

#include <stdint.h>

#define T5CHAR_BODY_BONES 156
#define T5CHAR_HEAD_BONES 24

void t5char_gl_init(int gles, int earlyz);
int  t5char_available(void);
void t5char_set_side(int side, int on);
int  t5char_side_on(int side);

// Called from guest thread (f_089A8E80 hook) with exact float32 3x4 row-major skinning matrices (n_bones <= 150)
void t5char_submit_skel(int side, const float *rows3x4, const uint8_t *valid, int n_bones);

// Called from GE thread (raster.c) once per 3D frame/FB to consume pending poses
int  t5char_take_pending(int side, float out_body[T5CHAR_BODY_BONES * 12], int *has_body,
                         float out_head[T5CHAR_HEAD_BONES * 12], int *has_head);

// Called from GL thread (glr.c CMD_T5_CHAR)
void t5char_gl_render(const float vp[16], const float zmap[2],
                      const float *body_mats, int has_body,
                      const float *head_mats, int has_head,
                      uint32_t zfunc);

#endif
