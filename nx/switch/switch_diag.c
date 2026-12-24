// Switch heartbeat [HB] and per-role CPU/clock diagnostics for tkdr-nx (F1.2, D1).
// Prints every 5s to stderr (logs/tkdr-nx.log):
//   [HB] t=... mode=Handheld|Docked | vb=.../s pres=.../s swap=.../s | gl=...ms/s draws=.../f verts=.../f tex=.../f | ge=...ms/s (prims=... wait=...) miss(s=... c=... d=...)
//   [HB-CPU] cpu(ms/s): guest=...(..%) ge=...(..%) gl=...(..%) aud=...(..%) | nucleos(guest=.. ge=.. gl=.. aud=..) | clk(cpu=... gpu=... emc=... MHz)
//   [HB-GL] us/draw=... gl/f=...ms | tnl=.../f batch=.../f | sube/f ... | cortes/f=... [causa presente/unica] | exec pass1 upload pass2 (F2.5a)
//   [HB-RITMO] swaps rep skip tarde hueco_max espera_swap | pres igual atras (F2.6a)
//   [HB-AUD] ... (runtime/hle/hle_diag.c) | nz%/1s=[...] q/1s=[...]
// And once per registered thread: [nx] hilo rol=... ideal=... mask=... prio=... nucleo=...
//
// D1: CPU per role counts only the ticks since each thread was registered (the
// first interval used to include everything the thread did before, e.g. gl=144%).

#ifdef __SWITCH__

#include "switch_diag.h"
#include "switch_prof.h"

#include <switch.h>
#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu/glr.h"
#include "perf_opts.h"
void hle_vblank_stats(uint64_t *by_host, uint64_t *by_timer);  // runtime/hle/thread.c (F2.3)
#include "hle/hle_diag.h"

// Runtime counters from tkdr-recomp:
extern uint32_t g_frames_presented;
extern uint64_t g_glr_draws, g_glr_verts, g_glr_tex_uploads, g_glr_exec_us;
extern uint64_t g_gpu_busy_us, g_prim_us, g_flush_wait_us;
extern uint64_t g_tex_miss_slot, g_tex_miss_clut, g_tex_miss_data;
extern volatile uint64_t g_nx_vblanks;

#define NX_MAX_ROLE_HANDLES 32
#define NX_SEC_SLOTS 8

static const char *const k_role_names[NX_ROLE_COUNT] = {"gl", "ge", "guest", "aud"};
// F2.1a: solo afinidad (guest -> c0, ge -> c1, gl + audio -> c2).
static const s32 k_role_core[NX_ROLE_COUNT] = {
    [NX_ROLE_GL] = 2,
    [NX_ROLE_GE] = 1,
    [NX_ROLE_GUEST] = 0,
    [NX_ROLE_AUDIO] = 2,
};
// F2.1b: solo prioridades (0x2C para gl, ge y guest).
// claude-s2 E17a: audio 0x2B (antes se quedaba en 0x3B). Comparte el nucleo 2 con el hilo GL (0x2C, hasta 905 ms/s en
// Waterfall): sin CPU mas de ~23 ms la voz de audren se vacia y se para, y el backend de SDL 2.28.5 (SWITCHAUDIO_PlayDevice)
// encola un bufer y espera para siempre a que pase a Playing: audio muerto hasta reiniciar (consola E16, dos veces).
// Usa ~6 ms/s. TKDR_AUDIO_PRIO=0 = como antes.
static const s32 k_role_prio[NX_ROLE_COUNT] = {
    [NX_ROLE_GL] = 0x2C,
    [NX_ROLE_GE] = 0x2C,
    [NX_ROLE_GUEST] = 0x2C,
    [NX_ROLE_AUDIO] = 0x2B,
};

static pthread_mutex_t s_diag_lock = PTHREAD_MUTEX_INITIALIZER;
static Handle s_role_handles[NX_ROLE_COUNT][NX_MAX_ROLE_HANDLES];
static uint64_t s_role_base[NX_ROLE_COUNT][NX_MAX_ROLE_HANDLES];  // thread ticks when registered
static uint64_t s_retired_ticks[NX_ROLE_COUNT];
static uint64_t s_last_role_ticks[NX_ROLE_COUNT];
static unsigned s_role_logged[NX_ROLE_COUNT];
static uint32_t s_core_seen[NX_ROLE_COUNT];  // bit c: the role was seen running on core c

static uint64_t s_t_start, s_t_last;
static uint64_t s_swaps;
static uint32_t s_last_pres, s_last_swaps;
static uint64_t s_last_vb, s_last_draws, s_last_verts, s_last_tex, s_last_gl_us;
static uint64_t s_last_ge_us, s_last_prim_us, s_last_wait_us;
static uint64_t s_last_ms, s_last_mc, s_last_md;

// one-second audio samples inside each 5 s heartbeat
static uint64_t s_sec_t_last, s_sec_pull, s_sec_nz, s_sec_q;
static int s_sec_n;
static int s_sec_pct[NX_SEC_SLOTS];       // non-silent % of the frames pulled, -1 = nothing pulled
static uint32_t s_sec_qk[NX_SEC_SLOTS];  // frames queued by the game (all channels), in hundreds

static int s_clk_tried, s_clk_cpu_ok, s_clk_gpu_ok, s_clk_emc_ok;
static ClkrstSession s_clk;

// S2.35: system telemetry (GPU load via nvhost-ctrl-gpu PMU, SoC/PCB temperatures via ts, RAM via mallinfo + svcGetInfo)
#define TKDR_NVGPU_IOCTL_PMU_GET_GPU_LOAD 0x80044715u
static int s_sys_tried;
static int s_nv_gpu_ok;
static u32 s_nv_gpu_fd;
static int s_ts_ok, s_ts_soc_sess_ok, s_ts_pcb_sess_ok;
static TsSession s_ts_soc_sess, s_ts_pcb_sess;
static uint64_t s_gpu_load_sum;
static uint32_t s_gpu_load_max, s_gpu_load_n;

static void sys_telemetry_init(void) {
    if (s_sys_tried) return;
    s_sys_tried = 1;
    // claude-s2 E0: TKDR_GPU_LOAD=0 (config.txt) skips the PMU load ioctl, which Ryujinx 1.3.3 does not
    // implement (NvHostCtrlGpu 0x15 -> unhandled exception, the emulator closes at boot)
    const char *gl = getenv("TKDR_GPU_LOAD");
    if (gl && gl[0] == '0') {
        fprintf(stderr, "[nx] TKDR_GPU_LOAD=0: sin carga de GPU en [HB-SYS]\n");
    } else if (R_SUCCEEDED(nvInitialize())) {
        if (R_SUCCEEDED(nvOpen(&s_nv_gpu_fd, "/dev/nvhost-ctrl-gpu"))) {
            u32 dummy = 0;
            if (R_SUCCEEDED(nvIoctl(s_nv_gpu_fd, TKDR_NVGPU_IOCTL_PMU_GET_GPU_LOAD, &dummy))) {
                s_nv_gpu_ok = 1;
            } else {
                nvClose(s_nv_gpu_fd);
                s_nv_gpu_fd = 0;
            }
        }
    }
    if (R_SUCCEEDED(tsInitialize())) {
        s_ts_ok = 1;
        s_ts_soc_sess_ok = R_SUCCEEDED(tsOpenSession(&s_ts_sess, TsDeviceCode_LocationExternal));
        if (s_ts_soc_sess_ok) tsCloseSession(&s_ts_sess);
        s_ts_pcb_sess_ok = R_SUCCEEDED(tsOpenSession(&s_ts_sess, TsDeviceCode_LocationInternal));
        if (s_ts_pcb_sess_ok) tsCloseSession(&s_ts_sess);
    }
}

static void sys_gpu_sample(void) {
    if (!s_nv_gpu_ok) return;
    u32 load = 0;  // 0..1000 (permille)
    if (R_SUCCEEDED(nvIoctl(s_nv_gpu_fd, TKDR_NVGPU_IOCTL_PMU_GET_GPU_LOAD, &load))) {
        if (load > 1000u) load = 1000u;
        s_gpu_load_sum += load;
        if (load > s_gpu_load_max) s_gpu_load_max = load;
        s_gpu_load_n++;
    }
}

static int sys_read_temp(int is_soc, float *out_c) {
    if (!s_ts_ok) return 0;
    if (is_soc ? s_ts_soc_sess_ok : s_ts_pcb_sess_ok) {
        float t = 0.0f;
        if (R_SUCCEEDED(tsOpenSession(&s_ts_sess, is_soc ? TsDeviceCode_LocationExternal : TsDeviceCode_LocationInternal))) {
            if (R_SUCCEEDED(tsSessionGetTemperature(&s_ts_sess, &t))) {
                tsCloseSession(&s_ts_sess);
                *out_c = t;
                return 1;
            }
            tsCloseSession(&s_ts_sess);
        }
    }
    s32 ti = 0;
    if (R_SUCCEEDED(tsGetTemperature(is_soc ? TsLocation_External : TsLocation_Internal, &ti))) {
        *out_c = (float)ti;
        return 1;
    }
    return 0;
}

static uint64_t thread_ticks(Handle h) {
    u64 t = 0;
    if (R_FAILED(svcGetInfo(&t, InfoType_ThreadTickCount, h, UINT64_MAX))) return 0;
    return t;
}

static uint64_t read_role_ticks_locked(int role) {
    uint64_t total = s_retired_ticks[role];
    for (int i = 0; i < NX_MAX_ROLE_HANDLES; i++) {
        Handle h = s_role_handles[role][i];
        if (!h) continue;
        uint64_t t = thread_ticks(h);
        if (t > s_role_base[role][i]) total += t - s_role_base[role][i];
    }
    return total;
}

static uint64_t audio_q_total(void) {
    uint64_t q = 0;
    for (int k = 0; k < HLE_DIAG_NCH; k++) q += g_hle_diag.q[k];
    return q;
}

void tkdr_switch_diag_init(void) {
    uint64_t now = armGetSystemTick();
    pthread_mutex_lock(&s_diag_lock);
    s_t_start = now;
    s_t_last = now;
    s_sec_t_last = now;
    memset(s_role_handles, 0, sizeof s_role_handles);
    memset(s_role_base, 0, sizeof s_role_base);
    memset(s_retired_ticks, 0, sizeof s_retired_ticks);
    memset(s_last_role_ticks, 0, sizeof s_last_role_ticks);
    pthread_mutex_unlock(&s_diag_lock);
}

void tkdr_switch_diag_note_core(int role) {
    if (role < 0 || role >= NX_ROLE_COUNT) return;
    u32 core = svcGetCurrentProcessorNumber();
    if (core < 32) __atomic_fetch_or(&s_core_seen[role], 1u << core, __ATOMIC_RELAXED);
}

uint32_t tkdr_switch_diag_role_handle(int role, int idx) {
    if (role < 0 || role >= NX_ROLE_COUNT || idx < 0 || idx >= NX_MAX_ROLE_HANDLES) return 0;
    return (uint32_t)__atomic_load_n(&s_role_handles[role][idx], __ATOMIC_ACQUIRE);
}

double tkdr_switch_diag_elapsed_s(void) {
    if (!s_t_start) return 0.0;
    uint64_t freq = armGetSystemTickFreq();
    return freq ? (double)(armGetSystemTick() - s_t_start) / (double)freq : 0.0;
}

void tkdr_switch_diag_register_thread(int role) {
    if (role < 0 || role >= NX_ROLE_COUNT) return;
    Handle cur = threadGetCurHandle();
    if (!cur) return;
    s32 target_core = k_role_core[role];
    Result rc_pin = svcSetThreadCoreMask(cur, target_core, 1u << target_core);
    s32 target_prio = k_role_prio[role];
    if (role == NX_ROLE_AUDIO) {
        const char *ap = getenv("TKDR_AUDIO_PRIO");
        if (ap && ap[0] == '0') target_prio = -1;
    }
    Result rc_setp = (target_prio >= 0) ? svcSetThreadPriority(cur, (u32)target_prio) : 0;
    uint64_t base = thread_ticks(cur);
    pthread_mutex_lock(&s_diag_lock);
    int free_slot = -1;
    int already = 0;
    for (int i = 0; i < NX_MAX_ROLE_HANDLES; i++) {
        if (s_role_handles[role][i] == cur) {
            already = 1;
            break;
        }
        if (!s_role_handles[role][i] && free_slot < 0) free_slot = i;
    }
    int added = 0;
    if (!already && free_slot >= 0) {
        __atomic_store_n(&s_role_handles[role][free_slot], cur, __ATOMIC_RELEASE);
        s_role_base[role][free_slot] = base;
        added = 1;
    }
    unsigned nlog = added ? s_role_logged[role]++ : 0;
    pthread_mutex_unlock(&s_diag_lock);
    if (added && nlog < 64) {
        s32 ideal = -9;
        u64 mask = 0;
        s32 prio = -1;
        Result rc_m = svcGetThreadCoreMask(&ideal, &mask, cur);
        Result rc_p = svcGetThreadPriority(&prio, cur);
        fprintf(stderr, "[nx] hilo rol=%s h=0x%X ideal=%d mask=0x%llX prio=0x%X nucleo=%u%s%s%s%s\n",
                k_role_names[role], (unsigned)cur, (int)ideal, (unsigned long long)mask, (unsigned)prio,
                (unsigned)svcGetCurrentProcessorNumber(), R_FAILED(rc_pin) ? " (pin_err)" : "",
                R_FAILED(rc_setp) ? " (setp_err)" : "",
                R_FAILED(rc_m) ? " (mask?)" : "", R_FAILED(rc_p) ? " (prio?)" : "");
        if (R_FAILED(rc_pin)) {
            fprintf(stderr, "[nx] svcSetThreadCoreMask(rol=%s, core=%d) fallo rc=0x%X\n",
                    k_role_names[role], (int)target_core, (unsigned)rc_pin);
        }
        if (R_FAILED(rc_setp)) {
            fprintf(stderr, "[nx] svcSetThreadPriority(rol=%s, prio=0x%X) fallo rc=0x%X\n",
                    k_role_names[role], (unsigned)target_prio, (unsigned)rc_setp);
        }
    }
    if (!added && !already) {
        fprintf(stderr, "[nx] hilo rol=%s sin hueco (%d), su CPU no se cuenta\n", k_role_names[role],
                NX_MAX_ROLE_HANDLES);
    }
    tkdr_switch_diag_note_core(role);
    if (role == NX_ROLE_GE && added) {
        tkdr_switch_prof_start();
    }
}

void tkdr_switch_diag_unregister_thread(int role) {
    if (role < 0 || role >= NX_ROLE_COUNT) return;
    Handle cur = threadGetCurHandle();
    if (!cur) return;
    pthread_mutex_lock(&s_diag_lock);
    for (int i = 0; i < NX_MAX_ROLE_HANDLES; i++) {
        if (s_role_handles[role][i] == cur) {
            uint64_t t = thread_ticks(cur);
            if (t > s_role_base[role][i]) s_retired_ticks[role] += t - s_role_base[role][i];
            __atomic_store_n(&s_role_handles[role][i], 0, __ATOMIC_RELEASE);
            s_role_base[role][i] = 0;
            break;
        }
    }
    pthread_mutex_unlock(&s_diag_lock);
}

static void fmt_cores(char *out, size_t cap, uint32_t mask) {
    size_t p = 0;
    for (int c = 0; c < 4 && p + 1 < cap; c++)
        if (mask & (1u << c)) out[p++] = (char)('0' + c);
    if (!p && cap > 1) out[p++] = '-';
    out[p] = '\0';
}

static void audio_second_sample(uint64_t now, uint64_t freq) {
    if (now - s_sec_t_last < freq) return;
    s_sec_t_last = now;
    uint64_t pull = g_hle_diag.pull, nz = g_hle_diag.pull_nz, q = audio_q_total();
    uint64_t dp = pull - s_sec_pull;
    if (s_sec_n < NX_SEC_SLOTS) {
        s_sec_pct[s_sec_n] = dp ? (int)((nz - s_sec_nz) * 100u / dp) : -1;
        s_sec_qk[s_sec_n] = (uint32_t)((q - s_sec_q) / 100u);
        s_sec_n++;
    }
    s_sec_pull = pull;
    s_sec_nz = nz;
    s_sec_q = q;
}

static void heartbeat_report(uint64_t now, uint64_t freq);

// F2.6d: the heartbeat used to run on the GL thread, and every 5 s its clkrst/applet IPC, the per-thread
// tick reads and the fprintf+fflush to the SD cost that thread one frame (console logs of 25f6cbc:
// tarde=1 and hueco_max 28-40 ms in nearly every 5 s window). Now a low-priority thread does it.
#define DIAG_PRIO 0x3B  // as low as this process may use (0x3F gave KernelError_InvalidPriority 0xE001); audio uses it too
#define DIAG_CORE 0     // guest core; below the guest (0x2C) it only runs when the guest does not need it
static Thread s_diag_thread;
static int s_diag_started;

static void diag_main(void *arg) {
    (void)arg;
    const uint64_t freq = armGetSystemTickFreq();
    sys_telemetry_init();
    for (;;) {
        svcSleepThread(250000000ULL);
        uint64_t now = armGetSystemTick();
        sys_gpu_sample();
        audio_second_sample(now, freq);
        uint64_t hb_ticks = (freq * (uint64_t)perf_hb_ms_get()) / 1000ULL;
        if (now - s_t_last >= hb_ticks) heartbeat_report(now, freq);
    }
}

void tkdr_switch_diag_tick(uint32_t swaps_inc) {  // GL thread, every frame: keep it trivial
    __atomic_fetch_add(&s_swaps, swaps_inc, __ATOMIC_RELAXED);
    tkdr_switch_diag_note_core(NX_ROLE_GL);
    if (s_diag_started == 1) return;
    if (s_diag_started == 2) {  // fallback: no thread, report from here (costs this thread a frame every HB)
        uint64_t now = armGetSystemTick(), freq = armGetSystemTickFreq();
        audio_second_sample(now, freq);
        uint64_t hb_ticks = (freq * (uint64_t)perf_hb_ms_get()) / 1000ULL;
        if (now - s_t_last >= hb_ticks) heartbeat_report(now, freq);
        return;
    }
    uint64_t now = armGetSystemTick();
    if (!s_t_start) s_t_start = now;
    s_t_last = s_sec_t_last = now;
    Result rc = threadCreate(&s_diag_thread, diag_main, NULL, NULL, 0x4000, DIAG_PRIO, DIAG_CORE);
    if (R_SUCCEEDED(rc)) rc = threadStart(&s_diag_thread);
    s_diag_started = R_SUCCEEDED(rc) ? 1 : 2;
    fprintf(stderr, "[nx] latido en hilo propio (prio=0x%X nucleo=%d) rc=0x%X%s\n", DIAG_PRIO, DIAG_CORE, (unsigned)rc,
            R_SUCCEEDED(rc) ? "" : " -> FALLO: el latido sigue en el hilo gl");
}

static void heartbeat_report(uint64_t now, uint64_t freq) {
    double dt = (double)(now - s_t_last) / (double)freq;
    if (dt <= 0.0) return;

    uint64_t vb = __atomic_load_n(&g_nx_vblanks, __ATOMIC_RELAXED);
    uint32_t pres = g_frames_presented;
    uint32_t swaps = (uint32_t)__atomic_load_n(&s_swaps, __ATOMIC_RELAXED);
    uint64_t draws = g_glr_draws;
    uint64_t verts = g_glr_verts;
    uint64_t tex = g_glr_tex_uploads;
    uint64_t gl_us = g_glr_exec_us;
    uint64_t ge_us = g_gpu_busy_us;
    uint64_t prim_us = g_prim_us;
    uint64_t wait_us = g_flush_wait_us;
    uint64_t ms = g_tex_miss_slot;
    uint64_t mc = g_tex_miss_clut;
    uint64_t md = g_tex_miss_data;

    uint64_t role_ms_ticks[NX_ROLE_COUNT];
    pthread_mutex_lock(&s_diag_lock);
    for (int r = 0; r < NX_ROLE_COUNT; r++) {
        uint64_t cur = read_role_ticks_locked(r);
        role_ms_ticks[r] = (cur >= s_last_role_ticks[r]) ? (cur - s_last_role_ticks[r]) : 0;
        s_last_role_ticks[r] = cur;
    }
    pthread_mutex_unlock(&s_diag_lock);
    char cores[NX_ROLE_COUNT][8];
    for (int r = 0; r < NX_ROLE_COUNT; r++)
        fmt_cores(cores[r], sizeof cores[r], __atomic_exchange_n(&s_core_seen[r], 0u, __ATOMIC_RELAXED));

    if (!s_clk_tried) {
        s_clk_tried = 1;
        if (R_SUCCEEDED(clkrstInitialize())) {
            s_clk_cpu_ok = R_SUCCEEDED(clkrstOpenSession(&s_clk, PcvModuleId_CpuBus, 3));
            if (s_clk_cpu_ok) clkrstCloseSession(&s_clk);
            s_clk_gpu_ok = R_SUCCEEDED(clkrstOpenSession(&s_clk, PcvModuleId_GPU, 3));
            if (s_clk_gpu_ok) clkrstCloseSession(&s_clk);
            s_clk_emc_ok = R_SUCCEEDED(clkrstOpenSession(&s_clk, PcvModuleId_EMC, 3));
            if (s_clk_emc_ok) clkrstCloseSession(&s_clk);
        }
    }
    u32 cpu_hz = 0, gpu_hz = 0, emc_hz = 0;
    if (s_clk_cpu_ok && R_SUCCEEDED(clkrstOpenSession(&s_clk, PcvModuleId_CpuBus, 3))) {
        clkrstGetClockRate(&s_clk, &cpu_hz);
        clkrstCloseSession(&s_clk);
    }
    if (s_clk_gpu_ok && R_SUCCEEDED(clkrstOpenSession(&s_clk, PcvModuleId_GPU, 3))) {
        clkrstGetClockRate(&s_clk, &gpu_hz);
        clkrstCloseSession(&s_clk);
    }
    if (s_clk_emc_ok && R_SUCCEEDED(clkrstOpenSession(&s_clk, PcvModuleId_EMC, 3))) {
        clkrstGetClockRate(&s_clk, &emc_hz);
        clkrstCloseSession(&s_clk);
    }

    uint32_t d_pres = pres - s_last_pres;
    uint32_t d_swaps = swaps - s_last_swaps;
    uint64_t d_vb = vb - s_last_vb;
    uint64_t d_draws = draws - s_last_draws;
    uint64_t d_verts = verts - s_last_verts;
    uint64_t d_tex = tex - s_last_tex;
    double gl_ms_s = (double)(gl_us - s_last_gl_us) / (1000.0 * dt);
    double ge_ms_s = (double)(ge_us - s_last_ge_us) / (1000.0 * dt);
    double prim_ms_s = (double)(prim_us - s_last_prim_us) / (1000.0 * dt);
    double wait_ms_s = (double)(wait_us - s_last_wait_us) / (1000.0 * dt);
    double denom_f = d_pres ? (double)d_pres : (d_swaps ? (double)d_swaps : 1.0);

    double role_ms_s[NX_ROLE_COUNT], role_pct[NX_ROLE_COUNT];
    for (int r = 0; r < NX_ROLE_COUNT; r++) {
        double sec = (double)role_ms_ticks[r] / (double)freq;
        role_ms_s[r] = (sec * 1000.0) / dt;
        role_pct[r] = (sec * 100.0) / dt;
    }

    const char *mode = (appletGetOperationMode() == AppletOperationMode_Console) ? "Docked" : "Handheld";
    char obits[16];
    perf_opts_bits(obits, sizeof obits);
    fprintf(stderr,
            "[HB] t=%.1fs mode=%s opts=%s | vb=%.1f/s pres=%.1f/s swap=%.1f/s | "
            "gl=%.1fms/s draws=%llu/f verts=%llu/f tex=%.1f/f | "
            "ge=%.1fms/s (prims=%.1f wait=%.1f) miss(s=%llu c=%llu d=%llu)\n",
            (double)(now - s_t_start) / (double)freq, mode, obits,
            (double)d_vb / dt, (double)d_pres / dt, (double)d_swaps / dt,
            gl_ms_s, (unsigned long long)(d_draws / (uint64_t)denom_f),
            (unsigned long long)(d_verts / (uint64_t)denom_f), (double)d_tex / denom_f,
            ge_ms_s, prim_ms_s, wait_ms_s,
            (unsigned long long)(ms - s_last_ms),
            (unsigned long long)(mc - s_last_mc),
            (unsigned long long)(md - s_last_md));
    fprintf(stderr,
            "[HB-CPU] cpu(ms/s): guest=%.1f(%.0f%%) ge=%.1f(%.0f%%) gl=%.1f(%.0f%%) aud=%.1f(%.0f%%) | "
            "nucleos(guest=%s ge=%s gl=%s aud=%s) | clk(cpu=%u gpu=%u emc=%u MHz)\n",
            role_ms_s[NX_ROLE_GUEST], role_pct[NX_ROLE_GUEST],
            role_ms_s[NX_ROLE_GE], role_pct[NX_ROLE_GE],
            role_ms_s[NX_ROLE_GL], role_pct[NX_ROLE_GL],
            role_ms_s[NX_ROLE_AUDIO], role_pct[NX_ROLE_AUDIO],
            cores[NX_ROLE_GUEST], cores[NX_ROLE_GE], cores[NX_ROLE_GL], cores[NX_ROLE_AUDIO],
            cpu_hz / 1000000u, gpu_hz / 1000000u, emc_hz / 1000000u);
    {  // S2.35: system telemetry (CPU total, GPU load avg/max, heap/proc RAM, SoC/PCB temperatures)
        sys_telemetry_init();
        double cpu_tot = role_pct[NX_ROLE_GUEST] + role_pct[NX_ROLE_GE] + role_pct[NX_ROLE_GL] + role_pct[NX_ROLE_AUDIO];
        char gpu_s[48];
        if (s_gpu_load_n > 0) {
            double gpu_avg = (double)s_gpu_load_sum / ((double)s_gpu_load_n * 10.0);
            double gpu_max = (double)s_gpu_load_max / 10.0;
            snprintf(gpu_s, sizeof gpu_s, "%.1f%%(max %.1f%%)", gpu_avg, gpu_max);
        } else if (s_nv_gpu_ok) {
            snprintf(gpu_s, sizeof gpu_s, "0.0%%");
        } else {
            snprintf(gpu_s, sizeof gpu_s, "N/A");
        }
        s_gpu_load_sum = 0;
        s_gpu_load_max = 0;
        s_gpu_load_n = 0;

        struct mallinfo mi = mallinfo();
        u64 mem_total = 0, mem_used = 0;
        svcGetInfo(&mem_total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        double heap_used_mb = (double)(unsigned)mi.uordblks / (1024.0 * 1024.0);
        double heap_arena_mb = (double)(unsigned)mi.arena / (1024.0 * 1024.0);
        double proc_used_mb = (double)mem_used / (1024.0 * 1024.0);
        double proc_tot_mb = (double)mem_total / (1024.0 * 1024.0);

        float soc_c = 0.0f, pcb_c = 0.0f;
        int has_soc = sys_read_temp(1, &soc_c);
        int has_pcb = sys_read_temp(0, &pcb_c);
        char temp_s[64];
        if (has_soc && has_pcb) snprintf(temp_s, sizeof temp_s, "soc=%.1fC pcb=%.1fC", soc_c, pcb_c);
        else if (has_soc) snprintf(temp_s, sizeof temp_s, "soc=%.1fC", soc_c);
        else if (has_pcb) snprintf(temp_s, sizeof temp_s, "pcb=%.1fC", pcb_c);
        else snprintf(temp_s, sizeof temp_s, "N/A");

        fprintf(stderr,
                "[HB-SYS] cpu_tot=%.0f%%/300%% (avg %.0f%%/core) | gpu=%s | "
                "ram(heap=%.0f/%.0fMB proc=%.0f/%.0fMB) | temp(%s)\n",
                cpu_tot, cpu_tot / 3.0, gpu_s, heap_used_mb, heap_arena_mb, proc_used_mb, proc_tot_mb, temp_s);
    }
    {  // F2.5a: cost per draw, GL ms per game frame, why TnL batches are cut, phases of glr_execute
        static GlrStats gs_prev;
        char gl2[768];
        double draws_s = (double)d_draws / dt;
        glr_stats_line(gl2, sizeof gl2, &gs_prev, (double)d_pres, dt);
        fprintf(stderr, "[HB-GL] us/draw=%.2f gl/f=%.2fms | %s\n", draws_s > 0.0 ? gl_ms_s * 1000.0 / draws_s : 0.0,
                d_pres ? gl_ms_s * dt / (double)d_pres : 0.0, gl2);
        static GlrStats gp_prev;  // F2.6a: frame pacing
        glr_pacing_line(gl2, sizeof gl2, &gp_prev);
        uint64_t vbh, vbt;  // F2.3: guest vblanks fired by the host swap / by the fallback timer
        static uint64_t lvbh, lvbt;
        hle_vblank_stats(&vbh, &vbt);
        fprintf(stderr, "[HB-RITMO] %s | vblank swap=%llu temporizador=%llu\n", gl2, (unsigned long long)(vbh - lvbh),
                (unsigned long long)(vbt - lvbt));
        lvbh = vbh;
        lvbt = vbt;
    }
    {  // claude-s2 E9a: which T5 stage was drawn in this window and in how many frames (per-stage console FPS)
        extern int t5stage_active(void);
        extern uint32_t t5stage_frames(void);
        static uint32_t t5_prev;
        uint32_t t5f = t5stage_frames();
        int t5id = t5stage_active();
        if (t5f != t5_prev || t5id >= 0)
            fprintf(stderr, "[HB-T5] escenario=%d fotogramas=%u de pres=%u\n", t5id, t5f - t5_prev, d_pres);
        t5_prev = t5f;
    }
    {  // A4: HD texture loader (only with a pack)
        extern void texrep_stats(char *out, size_t n);
        extern void texrep_status(int *replacements, int *dumping, const char **dir);
        int nrep = 0, dumping = 0;
        const char *tdir = "";
        texrep_status(&nrep, &dumping, &tdir);
        if (nrep) {
            char tx[256];
            texrep_stats(tx, sizeof tx);
            fprintf(stderr, "[HB-TEX] %s\n", tx);
        }
    }

    char aud[640];
    hle_diag_aud_line(aud, sizeof aud, dt);
    char secs[160];
    size_t sp = 0;
    secs[0] = '\0';
    for (int i = 0; i < s_sec_n && sp < sizeof secs; i++) {
        int n = s_sec_pct[i] < 0 ? snprintf(secs + sp, sizeof secs - sp, "%s-", i ? " " : "")
                                 : snprintf(secs + sp, sizeof secs - sp, "%s%d", i ? " " : "", s_sec_pct[i]);
        if (n > 0) sp += (size_t)n;
    }
    char qs[160];
    size_t qp = 0;
    qs[0] = '\0';
    for (int i = 0; i < s_sec_n && qp < sizeof qs; i++) {
        int n = snprintf(qs + qp, sizeof qs - qp, "%s%.1f", i ? " " : "", (double)s_sec_qk[i] / 10.0);
        if (n > 0) qp += (size_t)n;
    }
    s_sec_n = 0;
    fprintf(stderr, "%s | nz%%/1s=[%s] qk/1s=[%s]\n", aud, secs, qs);
    fflush(stderr);

    s_t_last = now;
    s_last_pres = pres;
    s_last_swaps = swaps;
    s_last_vb = vb;
    s_last_draws = draws;
    s_last_verts = verts;
    s_last_tex = tex;
    s_last_gl_us = gl_us;
    s_last_ge_us = ge_us;
    s_last_prim_us = prim_us;
    s_last_wait_us = wait_us;
    s_last_ms = ms;
    s_last_mc = mc;
    s_last_md = md;
}

#endif
