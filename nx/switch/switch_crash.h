// Switch crash/exception hooks for tkdr-nx (F1.2).
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void tkdr_switch_crash_init(const char *build_stamp);
void tkdr_switch_crash_stage(const char *stage);

#ifdef __cplusplus
}
#endif
