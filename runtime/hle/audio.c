// sceAudio output channels. Blocking output paces the calling thread at
// 44.1 kHz; every channel has its own ring buffer and the consumer (the
// frontend's audio callback, or the dump clock in headless mode) mixes them.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "hle.h"
#include "hle_diag.h"

#define NCH 8
#define RING 16384  // stereo frames per channel

typedef struct {
    int reserved;
    uint32_t samples, format;  // format 0x00 stereo, 0x10 mono
    uint32_t lvol, rvol;
    uint64_t busy_until;  // when the hardware will have played what we queued
    uint32_t dur_rem;     // exact 44100 Hz remainder (avoids integer-us drift)
    int16_t ring[RING][2];
    uint32_t w, r;
} Channel;

static Channel g_ch[NCH];
static pthread_mutex_t g_ring_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_last_pull_frames;  // consumer chunk size (SDL device buffer)

static int16_t clamp_s16(int32_t v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

// claude-s3 G25: measured queue depth (frames already mixed by the game and not yet handed to the device) at each
// pull, split by "3D combat in the last 500 ms" or not. That depth is the only part of the audio latency this file
// controls; the device buffer (SDL 1024 frames = 23.2 ms) and the system mixer after it are unchanged since G22.
extern int texrep_3d_recent(void);
static uint64_t g_dq_n[2], g_dq_sum[2];
static uint32_t g_dq_min[2] = {~0u, ~0u}, g_dq_max[2];

void audio_depth_line(char *out, size_t cap) {  // [HB-AUD] tail; resets the window
    pthread_mutex_lock(&g_ring_lock);
    int n = 0;
    for (int k = 0; k < 2; k++) {
        const char *name = k ? "combate3D" : "fuera3D";
        int w;
        if (g_dq_n[k])
            w = snprintf(out + n, cap - (size_t)n, " | cola_%s(ms) min=%.1f med=%.1f max=%.1f", name,
                         g_dq_min[k] * 1000.0 / 44100.0, (double)g_dq_sum[k] / (double)g_dq_n[k] * 1000.0 / 44100.0,
                         g_dq_max[k] * 1000.0 / 44100.0);
        else
            w = snprintf(out + n, cap - (size_t)n, " | cola_%s -", name);
        if (w > 0 && (size_t)(n + w) < cap) n += w;
        g_dq_n[k] = g_dq_sum[k] = g_dq_max[k] = 0;
        g_dq_min[k] = ~0u;
    }
    pthread_mutex_unlock(&g_ring_lock);
}

// Mix all channels into interleaved stereo s16.
void audio_pull(int16_t *out, int frames) {
    uint64_t nz = 0, empty = 0;  // D1 diagnostics
    int in3d = texrep_3d_recent() ? 1 : 0;
    pthread_mutex_lock(&g_ring_lock);
    if (frames > 0) g_last_pull_frames = (uint32_t)frames;
    uint32_t depth = 0;  // the deepest channel = the latency of the newest sample the game wrote
    for (int k = 0; k < NCH; k++)
        if (g_ch[k].reserved && g_ch[k].w - g_ch[k].r > depth) depth = g_ch[k].w - g_ch[k].r;
    g_dq_n[in3d]++;
    g_dq_sum[in3d] += depth;
    if (depth < g_dq_min[in3d]) g_dq_min[in3d] = depth;
    if (depth > g_dq_max[in3d]) g_dq_max[in3d] = depth;
    for (int i = 0; i < frames; i++) {
        int32_t l = 0, r = 0;
        int fed = 0;
        for (int k = 0; k < NCH; k++) {
            Channel *ch = &g_ch[k];
            if (ch->r == ch->w) continue;
            l += ch->ring[ch->r % RING][0];
            r += ch->ring[ch->r % RING][1];
            ch->r++;
            fed = 1;
        }
        out[i * 2] = clamp_s16(l);
        out[i * 2 + 1] = clamp_s16(r);
        nz += (out[i * 2] | out[i * 2 + 1]) != 0;
        empty += !fed;
    }
    g_hle_diag.pull += (uint64_t)frames;
    g_hle_diag.pull_nz += nz;
    g_hle_diag.pull_empty += empty;
    pthread_mutex_unlock(&g_ring_lock);
}

// AUDIO_DUMP=file.raw (headless): consume audio at the guest clock's pace and
// write it out as raw s16 stereo 44.1 kHz.
static void *dump_clock(void *arg) {
    FILE *f = arg;
    uint64_t pulled = 0;
    int16_t buf[4096 * 2];
    for (;;) {
        usleep(5000);
        uint64_t target = hle_time_us() * 44100u / 1000000u;
        while (pulled < target) {
            int n = target - pulled > 4096 ? 4096 : (int)(target - pulled);
            audio_pull(buf, n);
            fwrite(buf, 4, (size_t)n, f);
            pulled += (uint64_t)n;
        }
        fflush(f);
    }
    return NULL;
}

void audio_start_dump(void) {
    const char *path = getenv("AUDIO_DUMP");
    FILE *f = path ? fopen(path, "wb") : NULL;
    if (!f) return;
    pthread_t t;
    pthread_create(&t, NULL, dump_clock, f);
    pthread_detach(t);
}

static uint32_t mix_into_ring(Channel *ch, uint32_t buf, uint32_t lvol, uint32_t rvol, uint32_t *out_pull_frames) {
    uint64_t nz = 0;  // D1 diagnostics
    pthread_mutex_lock(&g_ring_lock);
    // drop old audio if the consumer fell behind (or there is none)
    if (ch->w - ch->r > RING - ch->samples) {
        g_hle_diag.drop += (ch->w - ch->r) - (RING - ch->samples);
        ch->r = ch->w - (RING - ch->samples);
    }
    int mono = ch->format == 0x10;
    for (uint32_t i = 0; i < ch->samples; i++) {
        int32_t l, r;
        if (mono) l = r = (int16_t)mem_r16(buf + i * 2);
        else {
            l = (int16_t)mem_r16(buf + i * 4);
            r = (int16_t)mem_r16(buf + i * 4 + 2);
        }
        int16_t *slot = ch->ring[(ch->w + i) % RING];
        slot[0] = clamp_s16(l * (int32_t)lvol / 0x8000);
        slot[1] = clamp_s16(r * (int32_t)rvol / 0x8000);
        nz += (slot[0] | slot[1]) != 0;
    }
    ch->w += ch->samples;
    uint32_t queued = ch->w - ch->r;
    if (out_pull_frames) *out_pull_frames = g_last_pull_frames;
    g_hle_diag.q[ch - g_ch] += ch->samples;
    g_hle_diag.q_nz += nz;
    pthread_mutex_unlock(&g_ring_lock);
    return queued;
}

// claude-s3 G24: AUDIO_LEAD_MS (default 48, config.txt) lets the guest's audio threads run that far ahead of the
// hardware clock. With one buffer of slack (~45 ms queued) any longer stall of the cooperative guest (loads between
// fights, BGM switch, Character Select) emptied the ring: G23 log vacio=600..2659 frames per 2 s right on the
// ioread bursts. The ring (RING = 370 ms) already had room; the cost is that much extra output latency.
// claude-s3 G25: the lead only applies OUTSIDE 3D combat (no 3D frame in the last 500 ms: menus, Character
// Select, Get Ready, loads), where every G23/G24 gap was. During combat it is 0, so output() is exactly the G22
// code (busy_until > now, wait start - now): same queue, same latency. When combat starts with the lead queued, the
// game's audio thread simply waits up to `lead` once and the queue is back to the G22 depth (no gap, no drop).
// The user felt the +48 ms of G24 everywhere; AUDIO_LEAD_MS=32 removed the gaps in their test, so 32 is the default.
static int64_t g_lead_menu = -1;
static uint64_t audio_lead_us(void) {
    if (g_lead_menu < 0) {
        const char *e = getenv("AUDIO_LEAD_MS");
        int ms = e ? atoi(e) : 32;
        if (ms < 0) ms = 0;
        if (ms > 200) ms = 200;
        g_lead_menu = (int64_t)ms * 1000;
        fprintf(stderr, "audio: adelanto de salida %d ms solo fuera del combate 3D, 0 ms en combate (AUDIO_LEAD_MS)\n",
                ms);
    }
    return texrep_3d_recent() ? 0u : (uint64_t)g_lead_menu;
}

// Queue a buffer, then block until the previous one has "played" (minus the lead).
static void output(Ctx *c, int ch_id, uint32_t lvol, uint32_t rvol, uint32_t buf, int blocking) {
    if (ch_id < 0 || ch_id >= NCH || !g_ch[ch_id].reserved) { RET(0x80260002u); return; }
    Channel *ch = &g_ch[ch_id];
    uint64_t now = hle_time_us(), lead = audio_lead_us();
    if (!blocking && ch->busy_until > now + lead) { RET(0x80260009u); return; }  // busy
    uint32_t queued = 0, pull_frames = 0;
    if (buf) queued = mix_into_ring(ch, buf, lvol, rvol, &pull_frames);
    uint64_t num = (uint64_t)ch->samples * 1000000u + ch->dur_rem;
    uint64_t dur = num / 44100u;
    ch->dur_rem = (uint32_t)(num % 44100u);
    uint64_t start = ch->busy_until > now ? ch->busy_until : now;
    ch->busy_until = start + dur;
    RET(ch->samples);
    // the hardware keeps one buffer queued: wait until there is room again
    if (blocking) {
        uint64_t wait_us = start > now + lead ? start - lead - now : 0;
        // Closed-loop cap against the real consumer (audio_pull) so clock drift or
        // menu->combat transitions cannot leave excess latency parked in the ring.
        if (pull_frames > 0 && queued > 0) {
            uint32_t lead_frames = (uint32_t)(lead * 44100u / 1000000u);
            uint32_t target = pull_frames + ch->samples * 2u + lead_frames;
            if (queued > target) {
                uint64_t excess_us = (uint64_t)(queued - target) * 1000000u / 44100u;
                if (excess_us > wait_us) {
                    wait_us = excess_us;
                    ch->busy_until = now + lead + wait_us + dur;
                }
            }
        }
        if (wait_us > 0) {
            uint32_t ret = c->r[2];
            thread_delay(c, wait_us, 0);
            RET(ret);
        }
    }
}

void sceAudioChReserve(Ctx *c) {
    int ch = (int)ARG(0);
    if (ch < 0)
        for (int k = NCH - 1; k >= 0; k--)
            if (!g_ch[k].reserved) { ch = k; break; }
    if (ch < 0 || ch >= NCH || g_ch[ch].reserved) { RET(0x80260002u); return; }
    memset(&g_ch[ch], 0, sizeof g_ch[ch]);
    g_ch[ch].reserved = 1;
    g_ch[ch].samples = ARG(1);
    g_ch[ch].format = ARG(2);
    fprintf(stderr, "audio: canal %d reservado: %u muestras por buffer (%.1f ms)\n", ch, g_ch[ch].samples,
            g_ch[ch].samples * 1000.0 / 44100.0);  // G25: the per-buffer queue step, to read cola_*(ms)
    RET(ch);
}
void sceAudioChRelease(Ctx *c) {
    if (ARG(0) < NCH) g_ch[ARG(0)].reserved = 0;
    RET(0);
}
void sceAudioSetChannelDataLen(Ctx *c) {
    if (ARG(0) < NCH) g_ch[ARG(0)].samples = ARG(1);
    RET(0);
}
void sceAudioChangeChannelConfig(Ctx *c) {
    if (ARG(0) < NCH) g_ch[ARG(0)].format = ARG(1);
    RET(0);
}
void sceAudioChangeChannelVolume(Ctx *c) {
    if (ARG(0) < NCH) { g_ch[ARG(0)].lvol = ARG(1); g_ch[ARG(0)].rvol = ARG(2); }
    RET(0);
}
void sceAudioGetChannelRestLength(Ctx *c) {
    if (ARG(0) >= NCH) { RET(0x80260002u); return; }
    Channel *ch = &g_ch[ARG(0)];
    uint64_t now = hle_time_us();
    RET(ch->busy_until > now ? (uint32_t)((ch->busy_until - now) * 44100u / 1000000u) : 0);
}
void sceAudioOutputBlocking(Ctx *c) { output(c, (int)ARG(0), ARG(1), ARG(1), ARG(2), 1); }
void sceAudioOutputPannedBlocking(Ctx *c) { output(c, (int)ARG(0), ARG(1), ARG(2), ARG(3), 1); }
void sceAudioOutputPanned(Ctx *c) { output(c, (int)ARG(0), ARG(1), ARG(2), ARG(3), 0); }
