// G18: live performance optimization toggles (env-initialized, switchable at runtime
// from the Debug/Perf tab in ImGui, and logged in tkdr-nx.log + [HB] heartbeat).
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OPT_IO_UNBLOCK = 0,        // 1. Release HLE baton (W_IO) during host fread/iso_read
    OPT_T5_BUDGET = 1,         // 2. Time-budgeted T5 tex upload (<=3ms/f) + deferred delete + bg batch prep
    OPT_T5_SAMPLERS = 2,       // 3. GLES3 sampler objects + cached glDepthMask in t5stage_gl_render
    OPT_TEX_UPLOAD_CAP = 3,    // 4. Per-frame HD texture GL upload budget (<=4 tex / 2MB)
    OPT_TEX_PRELOAD_PAUSE = 4, // 5. Pause HD background preload during I/O bursts and 3D combat
    OPT_FBO_SNAP_CACHE = 5,    // 6. Deduplicate self-sampling FBO glCopyTexSubImage2D (blur/hit flash)
    OPT_GLR_FAST_EXEC = 6,     // 7. No pass0, 2 UBOs (no memmove), compact pass2 op list in glr_execute
    OPT_GLR_HEAP_CAP = 7,      // 8. Shrink oversized glr command buffers (>8MB) after drain
    OPT_COUNT = 8
} PerfOpt;

void perf_opts_init(void);
int perf_opt_get(PerfOpt opt);
void perf_opt_set(PerfOpt opt, int on);
void perf_opt_set_all(int on);
const char *perf_opt_key(PerfOpt opt);
const char *perf_opt_short(PerfOpt opt);
const char *perf_opt_label(PerfOpt opt);
void perf_opts_bits(char *out, size_t n);   // e.g. "11111111"
void perf_opts_summary(char *out, size_t n); // e.g. "IO=1 T5B=1 ..."
void perf_opts_log_mark(const char *tag);

// Heartbeat interval in milliseconds (default 2000 ms; configurable via TKDR_HB_MS or Perf tab)
int perf_hb_ms_get(void);
void perf_hb_ms_set(int ms);

#ifdef __cplusplus
}
#endif
