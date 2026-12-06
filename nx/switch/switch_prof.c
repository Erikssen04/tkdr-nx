// Sampling profiler for tkdr-nx (F2.2; F2.5a: target chosen by role).
// TKDR_PROF_ROLE=gl (default since F2.5a: the GL thread, core 2, is the bottleneck) or ge.
// The sampler runs at prio 0x2A on a core OTHER than its target's, so it does not steal CPU from the
// thread it measures: gl (core 2) -> sampler on core 1 (GE, ~70% idle with F2.4); ge (core 1) -> core 0.
// TKDR_PROF_CORE=0..2 overrides the sampler's core.
// Writes 32-bit LE word pairs to sdmc:/switch/tkdr-nx/logs/profile.bin and flushes every 1 s.
#ifdef __SWITCH__

#include "switch_prof.h"
#include "switch_diag.h"

#include <switch.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define PROF_PATH        "sdmc:/switch/tkdr-nx/logs/profile.bin"
#define PROF_PERIOD_NS   2000000ULL   // 500 samples/s
#define PROF_BUF_WORDS   4096u        // 16 KiB (~4 s max; flushed every 1 s)
#define PROF_STACK       0x4000u
#define PROF_PRIO        0x2A         // above GE/GL/Guest (0x2C)
#define PROF_MARK        0xFFFFFFFFu
#define PROF_OUTSIDE     0x7FFFFFFFu

static Thread s_thread;
static int s_role = NX_ROLE_GL;
static int s_core = 1;
static int s_running = 0;
static volatile int s_stop = 0;
static FILE *s_file = NULL;
static uintptr_t s_text_start = 0;
static uintptr_t s_text_end = 0;

static uint32_t s_words[PROF_BUF_WORDS];
static uint32_t s_count = 0;
static uint64_t s_samples = 0;
static uint64_t s_failed = 0;
static Result s_first_fail_rc = 0;
static const char *s_first_fail_op = NULL;

static uint32_t to_text_off(uint64_t addr) {
    if (s_text_start && addr >= (uint64_t)s_text_start && addr < (uint64_t)s_text_end) {
        return (uint32_t)(addr - (uint64_t)s_text_start);
    }
    return PROF_OUTSIDE;
}

static void prof_flush(void) {
    if (!s_count || !s_file) return;
    fwrite(s_words, sizeof(s_words[0]), s_count, s_file);
    fflush(s_file);
    s_count = 0;
}

static void push_pair(uint32_t w0, uint32_t w1) {
    if (s_count + 2u > PROF_BUF_WORDS) prof_flush();
    if (s_count + 2u <= PROF_BUF_WORDS) {
        s_words[s_count++] = w0;
        s_words[s_count++] = w1;
    }
}

// While target is paused, do NOT touch locks, malloc, or stdio — only SVCs and the static buffer.
static void prof_sample(Handle h) {
    if (!h) return;
    Result rc = svcSetThreadActivity(h, ThreadActivity_Paused);
    if (R_FAILED(rc)) {
        if (!s_first_fail_op) {
            s_first_fail_op = "svcSetThreadActivity(Paused)";
            s_first_fail_rc = rc;
        }
        s_failed++;
        return;
    }
    ThreadContext ctx;
    rc = svcGetThreadContext3(&ctx, h);
    Result rc_resume = svcSetThreadActivity(h, ThreadActivity_Runnable);
    if (R_FAILED(rc)) {
        if (!s_first_fail_op) {
            s_first_fail_op = "svcGetThreadContext3";
            s_first_fail_rc = rc;
        }
        s_failed++;
        return;
    }
    (void)rc_resume;
    push_pair(to_text_off(ctx.pc.x), to_text_off(ctx.lr));
    s_samples++;
}

static void prof_main(void *arg) {
    (void)arg;
    const uint64_t freq = armGetSystemTickFreq();
    const uint64_t t0 = armGetSystemTick();
    uint64_t next_mark = t0;
    uint32_t secs = 0;
    int fail_warned = 0;

    while (!__atomic_load_n(&s_stop, __ATOMIC_ACQUIRE)) {
        svcSleepThread(PROF_PERIOD_NS);
        uint64_t now = armGetSystemTick();
        if (now >= next_mark) {
            prof_flush();
            push_pair(PROF_MARK, secs++);
            next_mark += freq;
        }
        Handle h = (Handle)tkdr_switch_diag_role_handle(s_role, 0);
        prof_sample(h);

        if (!fail_warned && s_samples == 0 && s_failed >= 50) {
            fail_warned = 1;
            fprintf(stderr, "[PROF] aviso: %s fallo (%llu veces, primer rc=0x%X); muestreo sin datos\n",
                    s_first_fail_op ? s_first_fail_op : "SVC",
                    (unsigned long long)s_failed, (unsigned)s_first_fail_rc);
            fflush(stderr);
            break;
        }
    }
    prof_flush();
}

void tkdr_switch_prof_start(void) {
    if (s_running) return;
    // Release 1.0 (G30): off unless TKDR_PROF=1 in config.txt (it writes profile.bin to the SD
    // and costs CPU on the GL core). The old noprofile.txt switch is gone: off is the default.
    const char *env = getenv("TKDR_PROF");
    if (!env || env[0] != '1') {
        fprintf(stderr, "[PROF] apagado (TKDR_PROF=1 en config.txt lo enciende)\n");
        return;
    }

    const char *role = getenv("TKDR_PROF_ROLE");
    // G34: TKDR_PROF_ROLE=guest samples the game's thread (core 0) from core 1: where a guest hang spins
    s_role = (role && role[0] == 'g' && role[1] == 'e') ? NX_ROLE_GE
             : (role && role[0] == 'g' && role[1] == 'u') ? NX_ROLE_GUEST
                                                          : NX_ROLE_GL;
    s_core = s_role == NX_ROLE_GE ? 0 : 1;
    const char *core = getenv("TKDR_PROF_CORE");
    if (core && core[0] >= '0' && core[0] <= '2' && !core[1]) s_core = core[0] - '0';

    MemoryInfo mi;
    u32 pi = 0;
    if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&tkdr_switch_prof_start))) {
        s_text_start = (uintptr_t)mi.addr;
        s_text_end = (uintptr_t)(mi.addr + mi.size);
    }

    s_file = fopen(PROF_PATH, "wb");
    if (!s_file) {
        fprintf(stderr, "[PROF] error abriendo %s\n", PROF_PATH);
        return;
    }

    __atomic_store_n(&s_stop, 0, __ATOMIC_RELEASE);
    s_count = 0;
    s_samples = 0;
    s_failed = 0;
    s_first_fail_rc = 0;
    s_first_fail_op = NULL;

    Result rc = threadCreate(&s_thread, prof_main, NULL, NULL, PROF_STACK, PROF_PRIO, s_core);
    if (R_SUCCEEDED(rc)) rc = threadStart(&s_thread);
    if (R_FAILED(rc)) {
        fprintf(stderr, "[PROF] threadCreate/Start fallo rc=0x%X\n", (unsigned)rc);
        fclose(s_file);
        s_file = NULL;
        return;
    }

    s_running = 1;
    fprintf(stderr,
            "[PROF] muestreo %llu Hz sobre %s (h=0x%X core=%d prio=0x%X base=0x%llX t_hb=%.1fs) -> logs/profile.bin\n",
            (unsigned long long)(1000000000ULL / PROF_PERIOD_NS),
            s_role == NX_ROLE_GE ? "ge" : s_role == NX_ROLE_GUEST ? "guest" : "gl",
            (unsigned)tkdr_switch_diag_role_handle(s_role, 0),
            s_core, PROF_PRIO, (unsigned long long)s_text_start,
            tkdr_switch_diag_elapsed_s());
    fflush(stderr);
}

void tkdr_switch_prof_stop(void) {
    if (!s_running) return;
    __atomic_store_n(&s_stop, 1, __ATOMIC_RELEASE);
    threadWaitForExit(&s_thread);
    threadClose(&s_thread);
    if (s_file) {
        prof_flush();
        fclose(s_file);
        s_file = NULL;
    }
    s_running = 0;
    fprintf(stderr, "[PROF] fin: %llu muestras, %llu fallidas\n",
            (unsigned long long)s_samples, (unsigned long long)s_failed);
    fflush(stderr);
}

#endif
