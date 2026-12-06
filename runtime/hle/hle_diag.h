// tkdr-nx D1: audio and I/O diagnostic counters (monotonic, no locks of their own).
// Each field has a single writer: guest threads (which run one at a time under the
// scheduler's baton) or the audio ring code (already under its lock). Readers take
// racy snapshots, which is fine for once-a-second statistics.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define HLE_DIAG_NCH 8

typedef struct {
    // sceAudioOutput* (audio.c)
    uint64_t q[HLE_DIAG_NCH];  // frames queued per channel
    uint64_t q_nz;             // queued frames that are not silent (after volume)
    uint64_t drop;             // frames thrown away because a ring was full
    // audio_pull (consumer: SDL callback or AUDIO_DUMP clock)
    uint64_t pull, pull_nz, pull_empty;  // frames mixed / not silent / with every ring empty
    // sceAtrac* (counted in dispatch.c; the rest in atrac.c)
    uint64_t at_calls, at_errs, at_new, at_add_bytes, at_nodata;
    uint32_t at_last_err;
    const char *at_last_err_fn;
    // sceMpeg* (dispatch.c)
    uint64_t mp_calls, mp_errs;
    uint32_t mp_last_err;
    const char *mp_last_err_fn;
    // __sceSas* (dispatch.c; key-ons in sas.c)
    uint64_t sas_calls, sas_errs, sas_keyon;
    uint32_t sas_last_err;
    const char *sas_last_err_fn;
    // sceIoRead / sceIoReadAsync (io.c)
    uint64_t rd_calls, rd_errs, rd_bytes;
    uint32_t rd_last_err;
} HleDiag;

extern HleDiag g_hle_diag;

// Formats one "[HB-AUD] ..." line (no newline) with the changes since the previous
// call; dt = seconds since that call. One caller per platform.
void hle_diag_aud_line(char *out, size_t cap, double dt);
