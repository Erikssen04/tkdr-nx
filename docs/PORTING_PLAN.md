# tkdr-nx Porting Plan

This document outlines the phased engineering plan used to port the PC static recompilation (`tkdr-recomp`) to a Nintendo Switch homebrew (`.nro` running under Atmosphère / Horizon OS). Each phase ended with hardware measurements or verification gates before moving forward.

---

## Phase 0 — PC Baseline and Asset Verification

**Goal:** Establish a reproducible PC reference build and baseline performance metrics before targeting Nintendo Switch.

- Verify the base game inputs (`ULUS-10139` USA v1.00 ISO and PPSSPP-dumped decrypted `EBOOT.BIN`) via SHA-1 checks.
- Build and run the PC target inside Docker (`nx/docker/Dockerfile.pc`) using scripted inputs (`nx/tools/inputs/`) to reach in-game combat deterministically.
- Measure baseline CPU cost per thread (Game, GE, GL) and GPU frame times at `1×` and `2×` internal resolution.

---

## Phase 1 — Switch Homebrew Bootstrap

**Goal:** Compile the recompiled runtime with `devkitA64` and run an in-game match on real Nintendo Switch hardware under Atmosphère / hbmenu.

- Set up the Switch CMake/Ninja toolchain inside `devkitpro/devkita64` linking `libnx`, `SDL2`, Mesa (`GLESv2`/`EGL` with OpenGL ES 3.2 context), and `FFmpeg` portlibs.
- Route `disc0:` and `ms0:` file I/O to `sdmc:/switch/tkdr-nx/` and add crash hooks (`switch_crash.c`) plus `[HB]` heartbeat logging (`switch_diag.c`).
- Boot to title, menus, and first combat on Switch hardware, logging frame times, CPU thread utilization, and GPU load at `1×` and `2×` in both docked and handheld modes.

---

## Phase 2 — 60 FPS Stabilization and OpenGL ES 3.2 Tuning

**Goal:** Achieve locked 60 FPS in docked and handheld modes at stock clocks without audio underruns or visual regressions.

- Pin workloads across Switch's 3 application cores (Core 0 = guest, Core 1 = GE, Core 2 = GL + audio at elevated priority `0x2B`).
- Move vertex skinning and lighting to GPU TnL shaders with UBO windows, `BaseVertex` batching, early-Z, and opaque/alpha-test fragment shader splitting.
- Tune per-mode internal resolution defaults (`RENDER_SCALE_DOCKED=3`, `RENDER_SCALE_HANDHELD=2`).
- Address vblank/vsync pacing, FMV sub-pixel jitter, audio queue stability, and non-blocking SD I/O (`OPT_IO_UNBLOCK`).
- Add a Ryujinx compatibility toggle (`TKDR_GPU_LOAD=0`) for automated visual checks across builds.

---

## Phase 3 — Multi-Controller Support and Runtime Extensions

**Goal:** Extend input handling beyond the PSP's single-controller assumption.

- Map multiple Switch controllers natively via `nx/switch/switch_pad.c` (Handheld, Pro Controller, Joy-Con pair, detached single Joy-Con) with native `ZL`/`ZR` (and `SL`/`SR`) bindings.
- Integrate per-player controller profiles (`controles.txt`) and local 2-player runtime hooks (`nx/game/`) while keeping the core single-instance `g_mem` architecture intact.

---

## Phase 4 — HD Textures, Optional Content, and Reproducible Release

**Goal:** Support high-resolution assets on Switch and ship a clean, source-only homebrew builder.

- Convert PPSSPP PNG texture packs offline to Switch-friendly BC7 `.dds` (`nx/tools/texpack/png2dds.c` + `third_party/bc7enc`) with asynchronous background loading (`runtime/gpu/texreplace.c`).
- Support optional user-supplied content packs (classic stages `T5ST v4`, BGM `.npsf` conversion) cleanly without affecting base gameplay when absent.
- Keep default user builds clean (`TKDR_OVERLAY=0`, minimal `nx/release/config.txt`), and package cross-platform local builders (`builder/` for Windows, Linux, and macOS).
