// tkdr-nx D1: audio and I/O diagnostic counters, printed as [HB-AUD]
// (Switch heartbeat every 5 s; PC with FPS=1 every second).
#include "hle_diag.h"

#include <stdio.h>

HleDiag g_hle_diag;

void hle_diag_aud_line(char *out, size_t cap, double dt) {
    static HleDiag last;
    HleDiag cur = g_hle_diag;  // racy snapshot (see hle_diag.h)
    if (dt <= 0.0) dt = 1.0;
    size_t pos = 0;
#define APP(...)                                                              \
    do {                                                                      \
        if (pos < cap) {                                                      \
            int n_ = snprintf(out + pos, cap - pos, __VA_ARGS__);             \
            if (n_ > 0) pos = (size_t)n_ < cap - pos ? pos + (size_t)n_ : cap; \
        }                                                                     \
    } while (0)
#define D(f) ((unsigned long long)(cur.f - last.f))
#define R(f) ((double)(cur.f - last.f) / dt)
    APP("[HB-AUD] dt=%.1fs | out/s:", dt);
    int any = 0;
    for (int k = 0; k < HLE_DIAG_NCH; k++)
        if (cur.q[k] != last.q[k]) {
            APP(" c%d=%.0f", k, R(q[k]));
            any = 1;
        }
    if (!any) APP(" -");
    APP(" nz=%.0f drop=%.0f | pull/s=%.0f nz=%.0f vacio=%.0f", R(q_nz), R(drop), R(pull), R(pull_nz),
        R(pull_empty));
    APP(" | atrac n=%llu err=%llu", D(at_calls), D(at_errs));
    if (cur.at_errs != last.at_errs) APP("(ult %08X %s)", cur.at_last_err, cur.at_last_err_fn ? cur.at_last_err_fn : "?");
    APP(" nuevos=%llu add=%.1fKB/s sindatos=%llu", D(at_new), R(at_add_bytes) / 1024.0, D(at_nodata));
    APP(" | mpeg n=%llu err=%llu", D(mp_calls), D(mp_errs));
    if (cur.mp_errs != last.mp_errs) APP("(ult %08X %s)", cur.mp_last_err, cur.mp_last_err_fn ? cur.mp_last_err_fn : "?");
    APP(" | sas n=%llu err=%llu", D(sas_calls), D(sas_errs));
    if (cur.sas_errs != last.sas_errs) APP("(ult %08X %s)", cur.sas_last_err, cur.sas_last_err_fn ? cur.sas_last_err_fn : "?");
    APP(" keyon=%llu", D(sas_keyon));
    APP(" | ioread n=%llu err=%llu", D(rd_calls), D(rd_errs));
    if (cur.rd_errs != last.rd_errs) APP("(ult %08X)", cur.rd_last_err);
    APP(" %.0fKB/s", R(rd_bytes) / 1024.0);
    {  // G25: measured audio queue depth (audio.c)
        extern void audio_depth_line(char *out, size_t cap);
        if (pos < cap) {
            audio_depth_line(out + pos, cap - pos);
            while (pos < cap && out[pos]) pos++;
        }
    }
#undef R
#undef D
#undef APP
    last = cur;
}
