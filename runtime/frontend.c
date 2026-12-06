// SDL2 frontend: shows the PSP framebuffer, routes input through the
// configurable mapping (runtime/ui), and draws the settings overlay (F1).
// With an OpenGL (ES 3 / WebGL 2) context it also runs the GPU renderer
// (gpu/glr.c); without one (offscreen previews) it falls back to SDL_Renderer.
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "gpu/glr.h"
#include "gpu/gpu.h"
#include "hle/hle.h"
#include "hle/hle_diag.h"

#if defined(__EMSCRIPTEN__) || defined(__SWITCH__)
#include <GLES3/gl3.h>
#elif defined(__APPLE__)
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#else
#include <GL/gl.h>
#endif
#ifdef __SWITCH__
#include "switch_platform.h"
#include "switch_crash.h"
#include "switch_diag.h"
#include "switch_pad.h"
#endif
#include "p2.h"

extern uint32_t g_buttons;
extern uint8_t g_analog_x, g_analog_y;

void ui_init(SDL_Window *win, SDL_Renderer *ren, int gles);
int ui_event(SDL_Event *e);
int ui_menu_open(void);
void ui_set_open(int open);
uint32_t ui_input_mask(void);
void ui_draw(void);

// Convert the displayed framebuffer to ABGR8888 (byte order R,G,B,A).
void frontend_scanout(uint32_t *out) {
    uint32_t base = g_display.fb_addr, stride = g_display.stride;
    for (int y = 0; y < 272; y++)
        for (int x = 0; x < 480; x++) {
            uint32_t p;
            if (g_display.format == 3) {
                p = mem_r32(base + (uint32_t)(y * stride + x) * 4) | 0xFF000000u;
            } else {
                uint32_t v = mem_r16(base + (uint32_t)(y * stride + x) * 2), r, g, b;
                if (g_display.format == 0) {
                    r = (v & 31) << 3; g = ((v >> 5) & 63) << 2; b = ((v >> 11) & 31) << 3;
                } else if (g_display.format == 1) {
                    r = (v & 31) << 3; g = ((v >> 5) & 31) << 3; b = ((v >> 10) & 31) << 3;
                } else {
                    r = (v & 15) << 4; g = ((v >> 4) & 15) << 4; b = ((v >> 8) & 15) << 4;
                }
                p = r | (g << 8) | (b << 16) | 0xFF000000u;
            }
            out[y * 480 + x] = p;
        }
}

void audio_pull(int16_t *out, int frames);

static void audio_cb(void *ud, Uint8 *stream, int len) {
    (void)ud;
#ifdef __SWITCH__
    static __thread int registered;
    if (!registered) {
        registered = 1;
        tkdr_switch_diag_register_thread(NX_ROLE_AUDIO);
    }
    tkdr_switch_diag_note_core(NX_ROLE_AUDIO);
#endif
    audio_pull((int16_t *)stream, len / 4);
}

static SDL_Window *win;
static SDL_GLContext glc;  // GPU path
static SDL_Renderer *ren;  // fallback path
static SDL_Texture *tex;
static int tex_scale;  // size of `tex`: 480x272 times this
static uint32_t frames, last;
static uint64_t g_swap_end_us;   // F2.3/F2.6a: end of the last buffer swap (hle_time_us)
static uint32_t g_pres_at_swap;  // g_frames_presented at that moment

void script_tick(void);

int g_fps_game, g_fps_display;  // last second, for the F2 overlay

#if !defined(__EMSCRIPTEN__) && !defined(__SWITCH__)
// GL_RECORD_MP4=start:seconds:file.mp4: the whole window (game and overlays) as shown, encoded by ffmpeg
// with the hardware encoder. Read back through a ring of pixel buffers, a few frames late, so the game
// keeps its speed while recording.
static void record_mp4(int ww, int wh) {
    enum { RING = 4 };
    static double vs = -1, vd;
    static char vfile[256];
    static FILE *vp;
    static int vw, vh, n, done;
    static GLuint pbo[RING];
    const char *rec = getenv("GL_RECORD_MP4");
    if (!rec || done) return;
    if (vs < 0 && sscanf(rec, "%lf:%lf:%255s", &vs, &vd, vfile) != 3) vs = 1e30;
    double tnow = (double)hle_time_us() / 1e6;
    if (tnow < vs) return;
    size_t bytes = (size_t)vw * vh * 4;
    if (!vp) {
        char cmd[512];
        vw = ww, vh = wh, bytes = (size_t)vw * vh * 4;
        snprintf(cmd, sizeof cmd, "ffmpeg -loglevel error -y -f rawvideo -pix_fmt rgba -s %dx%d -r 60 -i - "
                 "-vf vflip -c:v h264_videotoolbox -b:v 30M -pix_fmt yuv420p '%s'", vw, vh, vfile);
        vp = popen(cmd, "w");
        if (!vp) { done = 1; return; }
        glGenBuffers(RING, pbo);
        for (int i = 0; i < RING; i++) {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[i]);
            glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)bytes, NULL, GL_STREAM_READ);
        }
    }
    int recording = tnow < vs + vd && ww == vw && wh == vh;
    if (recording) {  // this frame into the ring
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[n % RING]);
        glReadPixels(0, 0, vw, vh, GL_RGBA, GL_UNSIGNED_BYTE, 0);
        n++;
    }
    // hand ffmpeg the frames old enough to be ready (all of them once the window is over)
    static int sent;
    while (sent < n && (n - sent >= RING || !recording)) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[sent % RING]);
        void *px = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)bytes, GL_MAP_READ_BIT);
        if (px) fwrite(px, 1, bytes, vp);
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        sent++;
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (!recording) {
        pclose(vp);
        glDeleteBuffers(RING, pbo);
        done = 1;
        fprintf(stderr, "recorded %s (%d frames)\n", vfile, n);
    }
}
#endif

#ifdef __SWITCH__
// G31: input latency. The game refreshes its pad once per frame (f_08A1EC60, nx/game/p2.c); until G30 it got
// what the GL thread had read at the start of its own frame. TKDR_PAD_FRESH (default 1; 0 = G30) reads the pads
// right there. [HB-INPUT] measures, either way: how old the GL thread's reading was when the game refreshed
// (what G30 used), and from that refresh to the end of the swap of the first flip after it.
static uint64_t s_pad_gl_us;
static uint32_t s_fp_snap;  // guest flips counted when the GL thread picked the image it draws
static int s_lat_pend;
static uint64_t s_lat_t;
static uint32_t s_lat_cnt;
static uint64_t s_in_n, s_age_sum, s_age_max, s_lat_n, s_lat_sum, s_lat_max;
static int pad_fresh_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_PAD_FRESH");
        on = !(e && e[0] == '0');
        fprintf(stderr, "[nx] TKDR_PAD_FRESH=%d (mando leido cuando el juego refresca su pad)\n", on);
    }
    return on;
}
void tkdr_input_game_refresh(void) {
    extern uint32_t g_frames_presented;
    uint64_t now = hle_time_us(), gl = __atomic_load_n(&s_pad_gl_us, __ATOMIC_ACQUIRE);
    uint64_t age = gl && now > gl ? now - gl : 0;
    s_in_n++;
    s_age_sum += age;
    if (age > s_age_max) s_age_max = age;
    if (!__atomic_load_n(&s_lat_pend, __ATOMIC_ACQUIRE)) {
        s_lat_t = now;
        s_lat_cnt = __atomic_load_n(&g_frames_presented, __ATOMIC_ACQUIRE);
        __atomic_store_n(&s_lat_pend, 1, __ATOMIC_RELEASE);
    }
    if (!pad_fresh_on() || ui_menu_open()) return;
    uint8_t ax, ay;
    uint32_t b2, b1 = tkdr_switch_pad_poll_game(&ax, &ay, &b2);
    if (!getenv("INPUT")) {
        g_buttons = b1 | ui_input_mask();
        g_analog_x = ax;
        g_analog_y = ay;
    }
    if (!getenv("INPUT2")) g_buttons2 = b2;
}
#endif

static void frame(void) {
    static uint32_t pixels[480 * 4 * 272 * 4];
#ifdef __SWITCH__
    if (!tkdr_switch_pump()) {
        fprintf(stderr, "[nx] salida limpia (Home/Applet)\n");
        exit(0);
    }
#endif
    script_tick();
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) {
#ifdef __SWITCH__
            fprintf(stderr, "[nx] salida limpia (SDL_QUIT)\n");
#endif
            exit(0);
        }
        if (ui_event(&e)) continue;
#if !defined(__EMSCRIPTEN__) && !defined(__SWITCH__)
        if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE) exit(0);
#endif
    }
#ifdef __SWITCH__
    {
        uint8_t ax = 128, ay = 128;
        uint32_t pad_btns = tkdr_switch_pad_poll(&ax, &ay);
        __atomic_store_n(&s_pad_gl_us, hle_time_us(), __ATOMIC_RELEASE);
        static int s_overlay_en = -1;
        if (s_overlay_en < 0) {
            const char *e = getenv("TKDR_OVERLAY");
            s_overlay_en = (e && e[0] == '1') ? 1 : 0;
        }
        if (s_overlay_en && tkdr_switch_menu_toggle()) ui_set_open(!ui_menu_open());  // A5: settings overlay (right stick click, TKDR_OVERLAY=1)
        if (tkdr_switch_pad_exit_requested()) {
            fprintf(stderr, "[nx] salida limpia solicitada (Plus+Minus)\n");
            exit(0);
        }
        if (!getenv("INPUT")) {
            g_buttons = ui_menu_open() ? 0 : (pad_btns | ui_input_mask());
            g_analog_x = ui_menu_open() ? 128 : ax;
            g_analog_y = ui_menu_open() ? 128 : ay;
        }
        if (!getenv("INPUT2")) {  // F3.2: player 2 pad (read even before P2 joins: START joins, F3.3)
            uint32_t b2 = tkdr_switch_pad_poll2();
            g_buttons2 = ui_menu_open() ? 0 : b2;
        }
    }
#else
    if (!getenv("INPUT")) g_buttons = ui_input_mask();
#endif

    // letterbox the 480x272 picture into the window
    int ww, wh;
    if (glc) SDL_GL_GetDrawableSize(win, &ww, &wh);
    else SDL_GetRendererOutputSize(ren, &ww, &wh);
#ifdef __SWITCH__
    if (ww <= 0 || wh <= 0) {
        ww = 1280;
        wh = 720;
    }
#endif
    SDL_Rect dst = {0, 0, ww, ww * 272 / 480};
    if (dst.h > wh) dst = (SDL_Rect){0, 0, wh * 480 / 272, wh};
    dst.x = (ww - dst.w) / 2;
    dst.y = (wh - dst.h) / 2;
    int touch_visible(void);
    if (touch_visible() && wh > ww) dst.y = 0;  // portrait phone: game on top, controls below

    if (glc) {
        glr_set_scale(gpu_render_scale());
        if (hle_vblank_locked() && g_swap_end_us) {
            // F2.3: the guest vblank fired at the end of our swap and the game flips right after it. Give it
            // up to 4 ms to do so before we read g_display, or we show the previous image again (measured on
            // PC: 8-15 repeated images per second without this wait).
            // F2.3b: a condition variable instead of SDL_Delay(1) polling, which cost the GL thread ~20 % of
            // its time asleep in console profiles (1 ms steps up to the 4 ms cap)
            hle_wait_flip(g_pres_at_swap, g_swap_end_us + 4000);
        }
        // B11: read which buffer to show BEFORE running the draws. The game waits for its list and then flips;
        // if the flip landed while glr_execute ran (the 4 ms above ran out: the intro video does this on most
        // frames, decoding takes the time), the new buffer was shown without its draws, i.e. the image of two
        // frames ago, and the picture shook (atras= in [HB-RITMO]). Read first, every list finished before that
        // flip is already in the queue glr_execute runs. TKDR_FLIP_SNAP=0 reads it after, as before.
        static int snap = -1;
        if (snap < 0) {
            const char *e = getenv("TKDR_FLIP_SNAP");
            snap = !(e && e[0] == '0');
        }
        uint32_t pres_fb = __atomic_load_n(&g_display.fb_addr, __ATOMIC_ACQUIRE);
#ifdef __SWITCH__
        {
            extern uint32_t g_frames_presented;
            s_fp_snap = __atomic_load_n(&g_frames_presented, __ATOMIC_ACQUIRE);
        }
#endif
        glr_execute();
        if (!snap) pres_fb = g_display.fb_addr;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, ww, wh);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        // S2.31g: keep the screen black for the first 1500 ms so the brief
        // "Loading game data..." notice is hidden cleanly before the HD autosave screen.
        static uint32_t s_boot_black_t0;
        static int s_boot_black_done;
        if (!s_boot_black_done) {
            uint32_t now = SDL_GetTicks();
            if (!s_boot_black_t0) s_boot_black_t0 = now ? now : 1;
            if ((now - s_boot_black_t0) >= 1500u)
                s_boot_black_done = 1;
        }
        int gy = wh - dst.y - dst.h;  // GL counts rows from the bottom
        if (s_boot_black_done && !(g_glr_active && glr_present(pres_fb, dst.x, gy, dst.w, dst.h))) {
            int scale = gpu_scanout_scaled(g_display.fb_addr, g_display.stride, (uint32_t)g_display.format, pixels, 4);
            if (!scale) {
                frontend_scanout(pixels);
                scale = 1;
            }
            glr_present_pixels(pixels, 480 * scale, 272 * scale, dst.x, gy, dst.w, dst.h);
        }
        glViewport(0, 0, ww, wh);
        ui_draw();
#if !defined(__EMSCRIPTEN__) && !defined(__SWITCH__)
        record_mp4(ww, wh);
#endif
        {  // F2.6a: frame pacing (time blocked in the swap, gap between swaps, guest frames per swap)
            extern uint32_t g_frames_presented;
            uint64_t last_swap_end = g_swap_end_us;
            uint32_t last_pres = g_pres_at_swap;
            uint64_t t0 = hle_time_us();
            SDL_GL_SwapWindow(win);
#ifndef __SWITCH__
            static int vsim = -1;  // VSYNC_SIM=1 (PC test only): block like a 60 Hz vsync would
            if (vsim < 0) vsim = getenv("VSYNC_SIM") != NULL;
            if (vsim) {
                uint64_t now = hle_time_us(), next = (now / 16667u + 1u) * 16667u;
                SDL_Delay((Uint32)((next - now) / 1000u));
                while (hle_time_us() < next) {}
            }
#endif
            uint64_t t1 = hle_time_us();
            uint32_t pres = g_frames_presented;
            if (last_swap_end) glr_note_swap(t1 - t0, t1 - last_swap_end, pres - last_pres);
            g_swap_end_us = t1;
            g_pres_at_swap = pres;
#ifdef __SWITCH__
            if (__atomic_load_n(&s_lat_pend, __ATOMIC_ACQUIRE) && (int32_t)(s_fp_snap - s_lat_cnt) > 0) {
                uint64_t l = t1 - s_lat_t;
                s_lat_n++;
                s_lat_sum += l;
                if (l > s_lat_max) s_lat_max = l;
                __atomic_store_n(&s_lat_pend, 0, __ATOMIC_RELEASE);
            }
            static uint64_t s_in_last;
            if (t1 - s_in_last >= 2000000u) {
                if (s_in_last && s_in_n && s_lat_n)
                    fprintf(stderr,
                            "[HB-INPUT] fresco=%d lecturas=%llu | edad_mando_gl(ms) media=%.1f max=%.1f | "
                            "lectura->swap(ms) media=%.1f max=%.1f n=%llu\n",
                            pad_fresh_on(), (unsigned long long)s_in_n, s_age_sum / 1000.0 / s_in_n,
                            s_age_max / 1000.0, s_lat_sum / 1000.0 / s_lat_n, s_lat_max / 1000.0,
                            (unsigned long long)s_lat_n);
                s_in_last = t1;
                s_in_n = s_age_sum = s_age_max = s_lat_n = s_lat_sum = s_lat_max = 0;
            }
#endif
            hle_host_vsync(t1);  // F2.3: the guest vblank follows the host swap when it is regular
        }
        // GL_SHOTS=dir: save what the GPU renderer drew for the displayed framebuffer every guest second
        const char *shots = getenv("GL_SHOTS");
        static int last_shot = -1;
        int now = (int)(hle_time_us() / 1000000);
        if (shots && now != last_shot && g_glr_active) {
            last_shot = now;
            static uint32_t rb[480 * 4 * 272 * 4];
            int s;
            if (glr_read_fb(g_display.fb_addr, rb, &s)) {
                char path[512];
                snprintf(path, sizeof path, "%s/gl_%03d.ppm", shots, now);
                FILE *f = fopen(path, "wb");
                if (f) {
                    fprintf(f, "P6\n%d %d\n255\n", 480 * s, 272 * s);
                    for (int i = 0; i < 480 * s * 272 * s; i++) fwrite(&rb[i], 1, 3, f);
                    fclose(f);
                }
            }
        }
        // GL_RECORD=start:seconds:dir: every presented frame in that guest time window (PPM), for videos/GIFs
        const char *rec = getenv("GL_RECORD");
        if (rec && g_glr_active) {
            static double rs = -1, rd;
            static char rdir[256];
            static int rn;
            if (rs < 0 && sscanf(rec, "%lf:%lf:%255s", &rs, &rd, rdir) != 3) rs = 1e30;
            double tnow = (double)hle_time_us() / 1e6;
            if (tnow >= rs && tnow < rs + rd) {
                static uint32_t rb2[480 * 4 * 272 * 4];
                int s2;
                if (glr_read_fb(g_display.fb_addr, rb2, &s2)) {
                    char path[512];
                    snprintf(path, sizeof path, "%s/f_%05d.ppm", rdir, rn++);
                    FILE *f = fopen(path, "wb");
                    if (f) {
                        static uint8_t rgb[480 * 4 * 272 * 4 * 3];
                        int np = 480 * s2 * 272 * s2;
                        for (int i = 0; i < np; i++) {
                            rgb[i * 3] = (uint8_t)rb2[i];
                            rgb[i * 3 + 1] = (uint8_t)(rb2[i] >> 8);
                            rgb[i * 3 + 2] = (uint8_t)(rb2[i] >> 16);
                        }
                        fprintf(f, "P6\n%d %d\n255\n", 480 * s2, 272 * s2);
                        fwrite(rgb, 3, (size_t)np, f);
                        fclose(f);
                    }
                }
            }
        }
        goto stats;
    }
    int scale = gpu_scanout_scaled(g_display.fb_addr, g_display.stride, (uint32_t)g_display.format, pixels, 4);
    if (!scale) {
        frontend_scanout(pixels);
        scale = 1;
    }
    if (scale != tex_scale) {
        if (tex) SDL_DestroyTexture(tex);
        tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, 480 * scale, 272 * scale);
        SDL_SetTextureScaleMode(tex, scale > 1 ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
        tex_scale = scale;
    }
    SDL_UpdateTexture(tex, NULL, pixels, 480 * scale * 4);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, tex, NULL, &dst);
    ui_draw();
    SDL_RenderPresent(ren);

stats:
#ifdef __SWITCH__
    {  // F2.8: per-mode scale (docking or undocking switches it within the session)
        static int scale_frames;
        extern int g_nx_last_mode_scale;
        if (++scale_frames >= 30) {
            scale_frames = 0;
            // claude-s2 E22c: capped per T5 stage (switch_platform.c); the stage turns active during the load
            int t5stage_active(void);
            int t5 = t5stage_active();
            int s = tkdr_switch_stage_scale(t5);
            if (s && s != g_nx_last_mode_scale) {
                void gpu_set_render_scale(int n);
                gpu_set_render_scale(s);
                fprintf(stderr, "[nx] escala por modo: %dx (escenario T5 %d)\n", s, t5);
                g_nx_last_mode_scale = s;
            }
        }
    }
    tkdr_switch_diag_tick(1);
#endif
    frames++;
    if (SDL_GetTicks() - last >= 1000) {
        extern uint32_t g_frames_presented;
        static uint32_t last_presented;
        char title[96];
        snprintf(title, sizeof title, "tkdr - game %u fps (display %u) - F1 settings", g_frames_presented - last_presented,
                 frames);
        g_fps_game = (int)(g_frames_presented - last_presented);
        g_fps_display = (int)frames;
        last_presented = g_frames_presented;
        SDL_SetWindowTitle(win, title);
        if (getenv("FPS")) {
            fprintf(stderr, "t=%d %s\n", (int)(hle_time_us() / 1000000), title);
            // per second: GL thread (draws, vertices, texture uploads, ms in glr_execute) and GE thread
            // (ms executing lists, of which ms in primitives = vertex decode/transform/clip)
            extern uint64_t g_glr_draws, g_glr_verts, g_glr_tex_uploads, g_glr_exec_us, g_gpu_busy_us, g_prim_us;
            static uint64_t ld, lv, lt, le, lg, lp;
            fprintf(stderr, "  glr: draws %llu verts %llu tex %llu exec %llums | ge: busy %llums prims %llums\n",
                    (unsigned long long)(g_glr_draws - ld), (unsigned long long)(g_glr_verts - lv),
                    (unsigned long long)(g_glr_tex_uploads - lt), (unsigned long long)(g_glr_exec_us - le) / 1000,
                    (unsigned long long)(g_gpu_busy_us - lg) / 1000, (unsigned long long)(g_prim_us - lp) / 1000);
            {  // F2.5a: why TnL batches are cut and where glr_execute spends its time (per game frame)
                static GlrStats gs_prev;
                char gl2[768];
                glr_stats_line(gl2, sizeof gl2, &gs_prev, (double)g_fps_game, 1.0);
                fprintf(stderr, "  glr2: %s\n", gl2);
                static GlrStats gp_prev;  // F2.6a: frame pacing
                glr_pacing_line(gl2, sizeof gl2, &gp_prev);
                uint64_t vbh, vbt;
                static uint64_t lvbh, lvbt;
                hle_vblank_stats(&vbh, &vbt);
                fprintf(stderr, "  ritmo: %s | vblank swap=%llu temporizador=%llu\n", gl2,
                        (unsigned long long)(vbh - lvbh), (unsigned long long)(vbt - lvbt));
                lvbh = vbh;
                lvbt = vbt;
            }
            extern uint64_t g_tex_miss_slot, g_tex_miss_clut, g_tex_miss_data, g_tex_miss_empty, g_tex_hashed_bytes;
            static uint64_t ms, mc, md, me, hb;
            fprintf(stderr, "  tex redecode: slot %llu clut %llu data %llu empty %llu | hashed %llu KB\n",
                    (unsigned long long)(g_tex_miss_slot - ms), (unsigned long long)(g_tex_miss_clut - mc),
                    (unsigned long long)(g_tex_miss_data - md), (unsigned long long)(g_tex_miss_empty - me),
                    (unsigned long long)(g_tex_hashed_bytes - hb) / 1024);
            ms = g_tex_miss_slot; mc = g_tex_miss_clut; md = g_tex_miss_data; me = g_tex_miss_empty;
            hb = g_tex_hashed_bytes;
            ld = g_glr_draws; lv = g_glr_verts; lt = g_glr_tex_uploads; le = g_glr_exec_us;
            lg = g_gpu_busy_us; lp = g_prim_us;
            static Uint32 aud_last;  // D1: audio/IO counters (on Switch they go in the heartbeat)
            Uint32 aud_now = SDL_GetTicks();
            char aud[640];
            hle_diag_aud_line(aud, sizeof aud, aud_last ? (double)(aud_now - aud_last) / 1000.0 : 1.0);
            aud_last = aud_now;
            fprintf(stderr, "  %s\n", aud);
        }
        frames = 0;
        last = SDL_GetTicks();
    }
}

#ifdef __EMSCRIPTEN__
// Debug hooks callable from the page: present a frame now (works even when
// requestAnimationFrame is paused) and read the guest frame counter.
EMSCRIPTEN_KEEPALIVE void web_present(void) { frame(); }
// The page resized the canvas (full-screen play on phones): follow it, in CSS pixels.
EMSCRIPTEN_KEEPALIVE void web_resize(int w, int h) {
    if (win && w > 0 && h > 0) SDL_SetWindowSize(win, w, h);
}
EMSCRIPTEN_KEEPALIVE double web_time(void) { return (double)hle_time_us() / 1e6; }
EMSCRIPTEN_KEEPALIVE uint32_t web_frames(void) {
    extern uint32_t g_frames_presented;
    return g_frames_presented;
}
#endif

static void (*g_on_ready)(void);
#ifdef __SWITCH__
int g_nx_last_mode_scale;
#endif
void frontend_set_on_ready(void (*fn)(void)) { g_on_ready = fn; }

void frontend_run(void) {
#ifdef __SWITCH__
    tkdr_switch_diag_register_thread(NX_ROLE_GL);
    tkdr_switch_crash_stage("frontend_init");
#endif
#ifdef __SWITCH__
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return;
    }
    tkdr_switch_pad_init();
    {  // F3.2: TKDR_VS=1 (always-on VS): pick the two controllers with the system applet
        const char *vs = getenv("TKDR_VS");
        if (vs && vs[0] == '1') tkdr_switch_pad_assign2();
    }
#else
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return;
    }
#endif
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (getenv("UI_PREVIEW")) SDL_SetHint(SDL_HINT_VIDEODRIVER, "offscreen");
    int gles = 0;
    if (!getenv("UI_PREVIEW") && !getenv("NO_GL")) {  // OpenGL ES 3 (WebGL 2) on the web, GL 3.3 core natively
#if defined(__EMSCRIPTEN__) || defined(__SWITCH__)
        gles = 1;
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
#else
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
#endif
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
#ifdef __SWITCH__
        fprintf(stderr, "[nx] SDL_CreateWindow (1280x720 GL)...\n");
        win = SDL_CreateWindow("tkdr", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 720,
                               SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
        fprintf(stderr, "[nx] win=%p (%s) creating GLES3 context...\n", (void *)win, win ? "ok" : SDL_GetError());
#else
        // HIDDEN_WINDOW=1: GPU renderer without showing a window (tests with GL_SHOTS)
        win = SDL_CreateWindow("tkdr", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 960, 544,
                               SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_OPENGL |
                                   (getenv("HIDDEN_WINDOW") ? SDL_WINDOW_HIDDEN : 0));
#endif
        if (win) glc = SDL_GL_CreateContext(win);
#ifdef __SWITCH__
        fprintf(stderr, "[nx] glc=%p (%s)\n", (void *)glc, glc ? "ok" : SDL_GetError());
#endif
        if (glc) {
            SDL_GL_MakeCurrent(win, glc);
            SDL_GL_SetSwapInterval(1);
            if (!glr_init(gles)) {
                SDL_GL_DeleteContext(glc);
                glc = NULL;
            }
        }
        if (!glc) {
            fprintf(stderr, "no OpenGL (%s): software path\n", SDL_GetError());
            if (win) SDL_DestroyWindow(win);
            win = NULL;
        }
    }
    if (!glc) {
#ifdef __SWITCH__
        win = SDL_CreateWindow("tkdr", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 720,
                               SDL_WINDOW_FULLSCREEN);
#else
        win = SDL_CreateWindow("tkdr", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 960, 544,
                               SDL_WINDOW_RESIZABLE | (getenv("UI_PREVIEW") ? 0 : SDL_WINDOW_ALLOW_HIGHDPI));
#endif
        ren = SDL_CreateRenderer(win, -1, getenv("UI_PREVIEW") ? SDL_RENDERER_SOFTWARE : SDL_RENDERER_PRESENTVSYNC);
    }
    ui_init(win, ren, gles);
    gpu_glr_available(glc != NULL);
#ifdef __SWITCH__
    {  // S2.31e: apply Docked/Handheld scale before starting the guest so "Loading game data..." renders at full GPU scale
        int s = tkdr_switch_mode_scale();
        if (s) {
            void gpu_set_render_scale(int n);
            gpu_set_render_scale(s);
            fprintf(stderr, "[nx] escala inicial por modo: %dx\n", s);
            g_nx_last_mode_scale = s;
        }
    }
#endif
    // claude-s3 G26: AUDIO_SDL_SAMPLES (default 1024 = 23.2 ms, as always) is the device buffer, the other half of
    // the audio latency besides the game's queue (cola_*(ms) in [HB-AUD]); 512 would take 11.6 ms off if the device
    // keeps up (watch vacio=). The log says what the device really granted.
    int sdl_samples = 1024;
    {
        const char *e = getenv("AUDIO_SDL_SAMPLES");
        int v = e ? atoi(e) : 0;
        if (v == 256 || v == 512 || v == 1024 || v == 2048) sdl_samples = v;
    }
    SDL_AudioSpec want = {.freq = 44100, .format = AUDIO_S16SYS, .channels = 2, .samples = (Uint16)sdl_samples,
                          .callback = audio_cb};
    SDL_AudioSpec have;
    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (dev) {
        fprintf(stderr, "audio: dispositivo %d Hz, %u muestras por buffer (%.1f ms; pedido %d)\n", have.freq,
                (unsigned)have.samples, have.samples * 1000.0 / (have.freq ? have.freq : 44100), sdl_samples);
        SDL_PauseAudioDevice(dev, 0);
    }
    if (g_on_ready) g_on_ready();
#ifdef __SWITCH__
    fprintf(stderr, "[nx] ui_init + audio dev=%u done, entering main loop\n", (unsigned)dev);
    tkdr_switch_crash_stage("main_loop");
#endif
    last = SDL_GetTicks();
#if !defined(__EMSCRIPTEN__) && !defined(__SWITCH__)
    // UI_PREVIEW=file.bmp: render game + settings overlay offscreen after a few seconds
    const char *preview = getenv("UI_PREVIEW");
    if (preview) {
        void ui_set_open(int open);
        // keep running frames meanwhile: they also apply INPUT scripts
        Uint32 until = SDL_GetTicks() + 1000 * (getenv("UI_PREVIEW_DELAY") ? (Uint32)atoi(getenv("UI_PREVIEW_DELAY")) : 5);
        while (SDL_GetTicks() < until) {
            frame();
            SDL_Delay(16);
        }
        if (!getenv("UI_PREVIEW_NOMENU")) ui_set_open(1);
        int pw, ph;  // UI_PREVIEW_SIZE=WxH: e.g. a phone held upright
        if (getenv("UI_PREVIEW_SIZE") && sscanf(getenv("UI_PREVIEW_SIZE"), "%dx%d", &pw, &ph) == 2)
            SDL_SetWindowSize(win, pw, ph);
        for (int i = 0; i < 4; i++) frame();
        int w, h;
        SDL_GetRendererOutputSize(ren, &w, &h);
        SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
        SDL_RenderReadPixels(ren, NULL, SDL_PIXELFORMAT_ARGB8888, s->pixels, s->pitch);
        SDL_SaveBMP(s, preview);
        exit(0);
    }
#endif
#ifdef __EMSCRIPTEN__
    emscripten_set_main_loop(frame, 0, 1);
#else
    for (;;) frame();
#endif
}
