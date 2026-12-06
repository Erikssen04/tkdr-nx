// Switch crash/exception hooks for tkdr-nx (F1.2):
// - Overrides libnx weak __libnx_exception_handler / __nx_exception_stack (32 KiB).
// - Hooks abort(), __assert_func(), __assert(), and POSIX signals.
// - Dumps registers, FAR (+ guest offset in g_mem), last HLE call, stage, and safe FP backtrace
//   to sdmc:/switch/tkdr-nx/logs/tkdr-nx_crash.log and tkdr-nx.log via raw POSIX fd + fsdevCommitDevice.

#ifdef __SWITCH__

#include "switch_crash.h"

#include <switch.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TKDR_CRASH_LOG_PATH "sdmc:/switch/tkdr-nx/logs/tkdr-nx_crash.log"
#define TKDR_MAIN_LOG_PATH  "sdmc:/switch/tkdr-nx/logs/tkdr-nx.log"

extern uint8_t *g_mem;
#define TKDR_GUEST_MEM_SIZE 0x0A000000u

volatile const char *g_nx_last_hle_name = NULL;
volatile uint32_t g_nx_last_hle_ra = 0;
// D1: a0-a3 of the last HLE call (any guest thread; they run one at a time).
volatile uint32_t g_nx_last_hle_args[4];
// D1: the ISO fread in progress (runtime/hle/io.c): host destination and size.
volatile uintptr_t g_nx_io_dst;
volatile uint32_t g_nx_io_len;
volatile int g_nx_io_active;

// Dedicated exception stack overriding libnx weak defaults.
_Alignas(16) unsigned char __nx_exception_stack[0x8000];
size_t __nx_exception_stack_size = sizeof(__nx_exception_stack);

static uintptr_t s_mod_text_start = 0;
static uintptr_t s_mod_text_end = 0;
static volatile const char *s_stage = "pre-init";
static volatile const char *s_build_stamp = "unknown";
static volatile int s_in_crash = 0;

static const char *exc_desc_name(u32 desc) {
    switch (desc) {
    case ThreadExceptionDesc_InstructionAbort: return "InstructionAbort";
    case ThreadExceptionDesc_MisalignedPC:     return "MisalignedPC";
    case ThreadExceptionDesc_MisalignedSP:     return "MisalignedSP";
    case ThreadExceptionDesc_Trap:             return "Trap/Illegal";
    case ThreadExceptionDesc_SError:           return "SError";
    case ThreadExceptionDesc_BadSVC:           return "BadSVC";
    case ThreadExceptionDesc_Other:            return "DataAbort/Other";
    default:                                   return "Unknown";
    }
}

static int ptr_is_readable(uintptr_t addr, size_t len) {
    if (addr < 0x100000ULL || (addr & 0x7ULL) != 0) return 0;
    MemoryInfo mi;
    u32 pi = 0;
    Result rc = svcQueryMemory(&mi, &pi, (u64)addr);
    if (R_FAILED(rc)) return 0;
    if ((mi.perm & Perm_R) == 0) return 0;
    return (u64)addr >= mi.addr && ((u64)addr + len) <= (mi.addr + mi.size);
}

static void fmt_rva(char *out, size_t cap, uintptr_t addr) {
    if (s_mod_text_start && addr >= s_mod_text_start && addr < s_mod_text_end) {
        snprintf(out, cap, "0x%012llX (tkdr-nx+0x%llX)",
                 (unsigned long long)addr,
                 (unsigned long long)(addr - s_mod_text_start));
    } else {
        snprintf(out, cap, "0x%012llX", (unsigned long long)addr);
    }
}

static void buf_append(char *buf, size_t cap, size_t *pos, const char *fmt, ...) {
    if (*pos >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t add = (size_t)n;
        *pos += (add < (cap - *pos)) ? add : (cap - *pos - 1);
    }
}

static void write_crash_file(const char *text, size_t len) {
    int fd = open(TKDR_CRASH_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        (void)write(fd, text, len);
        close(fd);
    }
    int fd_main = open(TKDR_MAIN_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd_main >= 0) {
        (void)write(fd_main, text, len);
        close(fd_main);
    }
    fsdevCommitDevice("sdmc");
}

static const char *in_range(uintptr_t far, uintptr_t lo, uint64_t len) {
    if (!far) return "?";
    return (far >= lo && (uint64_t)(far - lo) < len) ? "SI" : "NO";
}

// D1: last HLE arguments and the read buffers, to check whether FAR falls inside them.
static void dump_io_state(char *buf, size_t cap, size_t *pos, uintptr_t far) {
    const char *hle = (const char *)g_nx_last_hle_name;
    uint32_t a[4] = {g_nx_last_hle_args[0], g_nx_last_hle_args[1], g_nx_last_hle_args[2], g_nx_last_hle_args[3]};
    buf_append(buf, cap, pos, "Last HLE args: a0=%08X a1=%08X a2=%08X a3=%08X\n", a[0], a[1], a[2], a[3]);
    if (hle && g_mem && (!strcmp(hle, "sceIoRead") || !strcmp(hle, "sceIoReadAsync"))) {
        uintptr_t lo = (uintptr_t)g_mem + (a[1] & 0x1FFFFFFFu);
        buf_append(buf, cap, pos, "  %s(fd=%u, buf=%08X [g_mem+0x%08X], size=0x%X) -> FAR dentro del bufer: %s\n",
                   hle, a[0], a[1], a[1] & 0x1FFFFFFFu, a[2], in_range(far, lo, a[2]));
    }
    uintptr_t dst = g_nx_io_dst;
    uint32_t len = g_nx_io_len;
    int active = g_nx_io_active;
    if (dst) {
        uintptr_t base = (uintptr_t)g_mem;
        if (g_mem && dst >= base && dst - base < TKDR_GUEST_MEM_SIZE)
            buf_append(buf, cap, pos, "ISO fread %s: dst=g_mem+0x%08X len=0x%X -> FAR dentro: %s\n",
                       active ? "EN CURSO" : "(ultimo, terminado)", (uint32_t)(dst - base), len,
                       in_range(far, dst, len));
        else
            buf_append(buf, cap, pos, "ISO fread %s: dst=0x%012llX (fuera de g_mem) len=0x%X -> FAR dentro: %s\n",
                       active ? "EN CURSO" : "(ultimo, terminado)", (unsigned long long)dst, len,
                       in_range(far, dst, len));
    }
}

static void dump_context_and_bt(char *buf, size_t cap, size_t *pos, uintptr_t fp_start) {
    const char *hle = (const char *)g_nx_last_hle_name;
    uint32_t hle_ra = g_nx_last_hle_ra;
    buf_append(buf, cap, pos, "Build: %s | Stage: %s | Core: %u\n",
               s_build_stamp ? (const char *)s_build_stamp : "?",
               s_stage ? (const char *)s_stage : "?", (unsigned)svcGetCurrentProcessorNumber());
    buf_append(buf, cap, pos, "ELF Text Base: 0x%012llX - 0x%012llX\n",
               (unsigned long long)s_mod_text_start, (unsigned long long)s_mod_text_end);
    buf_append(buf, cap, pos, "g_mem: %p | Last HLE: %s (ra=%08X)\n",
               (void *)g_mem, hle ? hle : "(none)", hle_ra);

    buf_append(buf, cap, pos, "Frame-Pointer Backtrace:\n");
    uintptr_t fp = fp_start;
    for (int i = 0; i < 24 && fp; i++) {
        if (!ptr_is_readable(fp, 16)) {
            buf_append(buf, cap, pos, "  #%02d FP=0x%llX (unreadable)\n", i, (unsigned long long)fp);
            break;
        }
        uint64_t next_fp = ((const uint64_t *)fp)[0];
        uint64_t ret_lr = ((const uint64_t *)fp)[1];
        char rva[96];
        fmt_rva(rva, sizeof rva, (uintptr_t)ret_lr);
        buf_append(buf, cap, pos, "  #%02d %s\n", i, rva);
        if (next_fp <= fp || next_fp - fp > 0x400000ULL) break;
        fp = (uintptr_t)next_fp;
    }
}

void __libnx_exception_handler(ThreadExceptionDump *ctx) {
    if (__atomic_exchange_n(&s_in_crash, 1, __ATOMIC_ACQ_REL) != 0) return;

    static char s_buf[4096];
    size_t pos = 0;
    char pc_str[96], lr_str[96];
    fmt_rva(pc_str, sizeof pc_str, (uintptr_t)ctx->pc.x);
    fmt_rva(lr_str, sizeof lr_str, (uintptr_t)ctx->lr.x);

    buf_append(s_buf, sizeof s_buf, &pos, "\n==================== HORIZON EXCEPTION REPORT ====================\n");
    buf_append(s_buf, sizeof s_buf, &pos, "error_desc: 0x%X (%s) | ESR: 0x%08X | PSTATE: 0x%08X\n",
               ctx->error_desc, exc_desc_name(ctx->error_desc), ctx->esr, ctx->pstate);
    buf_append(s_buf, sizeof s_buf, &pos, "PC:  %s\n", pc_str);
    buf_append(s_buf, sizeof s_buf, &pos, "LR:  %s\n", lr_str);
    buf_append(s_buf, sizeof s_buf, &pos, "SP:  0x%016llX | FP: 0x%016llX\n",
               (unsigned long long)ctx->sp.x, (unsigned long long)ctx->fp.x);
    buf_append(s_buf, sizeof s_buf, &pos, "FAR: 0x%016llX", (unsigned long long)ctx->far.x);

    if (g_mem) {
        uintptr_t base = (uintptr_t)g_mem;
        uintptr_t far = (uintptr_t)ctx->far.x;
        if (far >= base && far < base + 0x20000000ULL) {
            buf_append(s_buf, sizeof s_buf, &pos, "  [GUEST_OFFSET = 0x%08X]", (uint32_t)(far - base));
        }
    }
    buf_append(s_buf, sizeof s_buf, &pos, "\n");

    for (int i = 0; i < 29; i++) {
        buf_append(s_buf, sizeof s_buf, &pos, "X[%02d]=0x%016llX%s", i, (unsigned long long)ctx->cpu_gprs[i].x,
                   ((i % 3) == 2 || i == 28) ? "\n" : "  ");
    }

    dump_context_and_bt(s_buf, sizeof s_buf, &pos, (uintptr_t)ctx->fp.x);
    dump_io_state(s_buf, sizeof s_buf, &pos, (uintptr_t)ctx->far.x);
    buf_append(s_buf, sizeof s_buf, &pos, "==================================================================\n");
    write_crash_file(s_buf, pos);
}

static void record_software_abort(const char *kind, const char *detail, uintptr_t lr, uintptr_t fp) {
    if (__atomic_exchange_n(&s_in_crash, 1, __ATOMIC_ACQ_REL) != 0) {
        svcBreak(BreakReason_Panic, 0, 0);
    }

    static char s_buf[4096];
    size_t pos = 0;
    char lr_str[96];
    fmt_rva(lr_str, sizeof lr_str, lr);

    buf_append(s_buf, sizeof s_buf, &pos, "\n==================== SOFTWARE ABORT / PANIC ======================\n");
    buf_append(s_buf, sizeof s_buf, &pos, "Kind: %s\n", kind);
    if (detail && detail[0]) buf_append(s_buf, sizeof s_buf, &pos, "Detail: %s\n", detail);
    buf_append(s_buf, sizeof s_buf, &pos, "Caller LR: %s\n", lr_str);
    dump_context_and_bt(s_buf, sizeof s_buf, &pos, fp);
    dump_io_state(s_buf, sizeof s_buf, &pos, 0);
    buf_append(s_buf, sizeof s_buf, &pos, "==================================================================\n");
    write_crash_file(s_buf, pos);
}

void abort(void) {
    record_software_abort("abort()", "Called abort()",
                          (uintptr_t)__builtin_return_address(0),
                          (uintptr_t)__builtin_frame_address(0));
    svcBreak(BreakReason_Assert, 0, 0);
    for (;;) svcSleepThread(1000000000ULL);
}

void __assert_func(const char *file, int line, const char *func, const char *failedexpr) {
    char detail[512];
    snprintf(detail, sizeof detail, "%s:%d (%s): assertion \"%s\" failed",
             file ? file : "?", line, func ? func : "?", failedexpr ? failedexpr : "?");
    record_software_abort("assert()", detail,
                          (uintptr_t)__builtin_return_address(0),
                          (uintptr_t)__builtin_frame_address(0));
    svcBreak(BreakReason_Assert, 0, 0);
    for (;;) svcSleepThread(1000000000ULL);
}

void __assert(const char *file, int line, const char *failedexpr) {
    __assert_func(file, line, "?", failedexpr);
}

static void posix_signal_handler(int sig) {
    char detail[64];
    snprintf(detail, sizeof detail, "Signal %d", sig);
    record_software_abort("POSIX signal", detail,
                          (uintptr_t)__builtin_return_address(0),
                          (uintptr_t)__builtin_frame_address(0));
    svcBreak(BreakReason_Panic, (u64)sig, 0);
}

void tkdr_switch_crash_init(const char *build_stamp) {
    s_build_stamp = build_stamp ? build_stamp : "unknown";
    MemoryInfo mi;
    u32 pi = 0;
    if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&tkdr_switch_crash_init))) {
        s_mod_text_start = (uintptr_t)mi.addr;
        s_mod_text_end = (uintptr_t)(mi.addr + mi.size);
    }

    signal(SIGSEGV, posix_signal_handler);
    signal(SIGABRT, posix_signal_handler);
    signal(SIGILL, posix_signal_handler);
    signal(SIGFPE, posix_signal_handler);

    fprintf(stderr, "[nx] crash hooks activos (ELF text=0x%llX-0x%llX, stack=32KiB)\n",
            (unsigned long long)s_mod_text_start,
            (unsigned long long)s_mod_text_end);
}

void tkdr_switch_crash_stage(const char *stage) {
    s_stage = stage ? stage : "unknown";
}

#endif
