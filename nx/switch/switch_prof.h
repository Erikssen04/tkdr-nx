// Sampling profiler for tkdr-nx (F2.2), modeled after t5dr-nx/src/debug/switch_prof.cpp.
// Samples one thread (TKDR_PROF_ROLE=gl, the default since F2.5a, or ge) at 500 Hz and writes 32-bit LE word pairs to sdmc:/switch/tkdr-nx/logs/profile.bin:
//   timestamp mark: [0xFFFFFFFF] [seconds since profiler start]
//   sample:         [pc_offset]  [lr_offset]   (relative to ELF .text base; 0x7FFFFFFF = outside .text)
// The file is overwritten at each session start: it only covers the last session.
// Off by default since release 1.0 (G30): TKDR_PROF=1 in config.txt turns it on (and shows the Perf tab).
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void tkdr_switch_prof_start(void);
void tkdr_switch_prof_stop(void);

#ifdef __cplusplus
}
#endif
