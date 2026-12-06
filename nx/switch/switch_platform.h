// Nintendo Switch platform setup for tkdr-nx (F1.1: SD layout, logging, clean exit).
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void tkdr_switch_init(const char **out_image, const char **out_iso);
int tkdr_switch_pump(void);
void tkdr_switch_exit(int code) __attribute__((noreturn));
// F2.8: RENDER_SCALE_DOCKED / RENDER_SCALE_HANDHELD (config.txt): the scale for the current mode, 0 if unset.
int tkdr_switch_mode_scale(void);
// claude-s2 E22c: the mode scale, capped for the active T5 stage (RENDER_SCALE_DOCKED_T5 / _HANDHELD_T5 = "NN:S,..."),
// t5_stage = -1 when no T5 stage is active. 0 if no mode scale is set.
int tkdr_switch_stage_scale(int t5_stage);

#ifdef __cplusplus
}
#endif
