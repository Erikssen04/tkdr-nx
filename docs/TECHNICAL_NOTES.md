# Technical Notes & Fixes

Summary of the main technical improvements and fixes implemented during the `tkdr-nx` Nintendo Switch homebrew port.

---

## 1. FMV Sub-Pixel Jitter Elimination

- **Issue:** In-game FMVs (PMF/H.264) are drawn as 3D tiled meshes (`through=0`, `glr_tnl_draw`) while alternating `GE_OFFSETX` and `GE_OFFSETY` between `.0` and `.5` PSP pixels. At `2×` or `3×` internal scaling, this introduced a constant 1–1.5 px vertical/horizontal shimmer across video frames.
- **Fix:** Added `texrep_is_video(addr, fmt)` in `runtime/gpu/texreplace.c` and applied `floorf(ox)` / `floorf(oy)` in `glr_fill_tnl_state` and `glr_xform_init` (`runtime/gpu/raster.c`) strictly when the bound texture is a decoded video frame (controllable via `TKDR_VIDEO_STABLE`). Standard 3D rendering is untouched.

---

## 2. Offline BC7 Texture Pipeline & Async Loading

- **Design:** Real-time PNG decoding and synchronous GPU upload on Switch cause severe hitches during character/stage loads.
- **Implementation:** Added `nx/tools/texpack/png2dds.c` using `third_party/bc7enc` to pre-convert PPSSPP PNG texture packs into BC7 `.dds` files offline during the builder step, paired with asynchronous background loading and a 512 MB LRU cache in `runtime/gpu/texreplace.c`.

---

## 3. Non-Blocking SD I/O (`OPT_IO_UNBLOCK`)

- **Issue:** Because the PSP HLE scheduler is cooperative, synchronous `sceIoRead` calls on Switch's microSD card held the global HLE execution baton, starving the guest audio and rendering threads during loading bursts.
- **Fix:** Added a dedicated `io_worker` thread and `W_IO` wait state (`runtime/hle/io.c`, `runtime/hle/thread.c`) that offloads reads `>= 1 KB` and releases the cooperative baton while the SD read completes.

---

## 4. Audio Pacing & Zero-Drift Closed-Loop Control

- **Issue:** Two subtle issues affected audio latency on Switch:
  1. `output()` in `runtime/hle/audio.c` computed per-buffer duration with integer truncation (`256 * 1000000 / 44100 = 5804 µs` instead of `5804.99 µs`), causing the producer to run ~170 ppm faster than 44.1 kHz and slowly grow ring-buffer latency (~+5–6 ms/min) during long fights.
  2. Queue lead used outside 3D combat (`AUDIO_LEAD_MS=32`) to absorb loading bursts could leave excess samples parked in the ring when entering a match.
- **Fix:** Kept `AUDIO_LEAD_MS` active only outside 3D combat (`0 ms` in combat), switched `output()` to exact 44.1 kHz remainder arithmetic (`dur_rem`), and added closed-loop pacing against the real consumer chunk size (`audio_pull`) so combat queue depth stays flat (~34–35 ms with SDL2's 1024-sample buffer, zero drift, and zero combat underruns).

---

## 5. Stage Material & Depth-Buffer Fixes (`T5ST v4`)

- **Issue:** Classic stage containers (`NDP3`) follow Namco `NUD` material layout rather than raw PSP GE flags, which initially caused inverted culling, broken alpha-cutout passes, and missing multi-UV/envmap/UV-scroll effects. Flat floor meshes at `Y = 0` also occluded PSP ground-crack decals in depth tests.
- **Fix:**
  - Updated `nx/tools/t5stages/extract.py` and `runtime/gpu/t5stage.c` (`T5ST v4`) to parse NUD material fields (texture count, `dstFactor`, alpha-test function, culling mode), visibility/occlusion metadata (`OROT`/`ODIST`), and `NU_*` shader properties (`NU_vUVofs`, `NU_mEnvMap`, `NU_vUVset`).
  - Added `FLOOR_Y_OFS` / `FLOOR_DECAL_OFS` adjustments in `extract.py` and `mho_pack.py` to separate floor planes from ground-crack geometry and clean up mismatched weather/zone flags.

---

## 6. Audio Extraction & Conversion Pipeline

- **Design:** Optional soundtrack replacement converts user-supplied ATRAC3plus streams into loop-preserving `.npsf` files (`nx/tools/t5music/`).
- **Implementation:** `extract_at3.py` locates unencrypted RIFF ATRAC3plus streams directly from `T55DATA1.BIN` (`0x0AAC5000`+), `ffmpeg` decodes them inside the tools container (`builder/Dockerfile.tools`), and `npsf_enc.c` encodes the final `.npsf` tracks with loop points intact.

---

## 7. Cross-Platform Local Builder Hardening

- **Pinned Toolchain:** `builder/build.ps1` and `builder/build.sh` pin `devkitpro/devkita64` by SHA-256 digest so builds remain reproducible across Windows, Linux, and macOS without requiring a local `devkitPro` or Python installation.
- **Linux Container Permissions:** `build.sh` and `add_t5.sh` pass `-u "$(id -u):$(id -g)"` on Linux so generated cache, build, and SD output directories are owned by the host user rather than `root`.
- **Failure Cleanup:** Temporary extraction directories use `finally` / `trap EXIT` cleanup, and failed Docker compile runs automatically remove partial `build/` cache artifacts so subsequent runs do not reuse broken state.
