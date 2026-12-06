// Switch heartbeat [HB] and per-role CPU/clock diagnostics for tkdr-nx (F1.2, D1, F2.2).
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    NX_ROLE_GL = 0,
    NX_ROLE_GE = 1,
    NX_ROLE_GUEST = 2,
    NX_ROLE_AUDIO = 3,
    NX_ROLE_COUNT = 4
};

void tkdr_switch_diag_init(void);
void tkdr_switch_diag_register_thread(int role);
void tkdr_switch_diag_unregister_thread(int role);
void tkdr_switch_diag_tick(uint32_t swaps_inc);
// D1: record the core the calling thread runs on (printed per role in [HB-CPU]).
void tkdr_switch_diag_note_core(int role);
// F2.2: lock-free role handle lookup and heartbeat-aligned elapsed seconds.
uint32_t tkdr_switch_diag_role_handle(int role, int idx);
double tkdr_switch_diag_elapsed_s(void);

#ifdef __cplusplus
}
#endif
