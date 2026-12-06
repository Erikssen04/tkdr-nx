# tkdr-nx Architecture

`tkdr-nx` is a Nintendo Switch homebrew port (running under Atmosphère / hbmenu on Horizon OS) of a static MIPS-to-C recompilation of *Tekken: Dark Resurrection* (PSP, `ULUS-10139` v1.00). Instead of interpreting or JIT-compiling MIPS instructions at runtime, the PSP executable is translated ahead of time into C source files and compiled natively for AArch64 with `devkitA64`.

---

## 1. High-Level Pipeline

```text
  ULUS-10139 EBOOT (decrypted ELF)
         │
         ▼
  recomp/ (Python) ──► Generated C functions (13,800+ functions) + func_table.h
         │
         ▼
  runtime/ + nx/switch/ + nx/game/ (C / C++) ──► CMake + devkitA64 ──► tkdr-nx.nro
```

- **Static Recompiler (`recomp/`)**: `elf.py`, `analyze.py`, `mips.py`, and `emit.py` decode the decrypted PSP ELF, resolve relocations and `.eh_frame` metadata, map system calls via `nids.json`, apply game-specific hooks from `hooks.json`, and emit C code.
- **Recompiled Runtime (`runtime/`)**: Executes the generated C against a contiguous guest memory model, provides PSP High-Level Emulation (`runtime/hle/`), translates PSP GE display lists to **OpenGL ES 3.2** (`runtime/gpu/`), and manages the SDL2 frontend (`runtime/frontend.c`).
- **Switch Homebrew Layer (`nx/switch/` & `nx/game/`)**: Bridges `libnx` services for docked/handheld detection, thread core pinning, clock telemetry, multi-controller input (including native `ZL`/`ZR`), diagnostics, crash logging, and Switch-specific runtime extensions.

---

## 2. Memory, CPU, and Core Affinity Model

- **Contiguous Guest Memory (`runtime/recomp.h`, `runtime/main.c`)**: The runtime allocates a single 160 MB global block (`g_mem`, `GUEST_MEM_SIZE = 0x0A000000`). Generated C accesses guest addresses directly through this buffer.
- **Endianness**: Both PSP (Allegrex MIPS) and Nintendo Switch (ARMv8 AArch64) are little-endian, so guest memory reads and writes require no byte-swapping.
- **Cooperative Thread Scheduler (`runtime/hle/thread.c`)**: Each PSP thread maps to a host `pthread`, with a single execution token enforcing the PSP's single-core priority scheduling without preemptive time-slicing. Guest vblank timing is tied to the host swap rhythm with a `CLOCK_MONOTONIC` fallback (`VBLANK_US = 16683`).
- **Switch 3-Core Pinning (`nx/switch/switch_diag.c`)**: Horizon OS exposes 3 application CPU cores (`0`, `1`, `2`), pinned explicitly to prevent scheduler contention:
  - **Core 0 (`prio 0x2C`):** Recompiled guest CPU threads.
  - **Core 1 (`prio 0x2C`):** PSP GE display-list thread.
  - **Core 2 (`prio 0x2C` / `0x2B`):** OpenGL ES 3.2 / SDL2 main thread (`0x2C`) and SDL2 audio callback (`0x2B`, higher priority to prevent underruns).

---

## 3. Three-Thread Rendering Pipeline (OpenGL ES 3.2)

To avoid serializing game logic, display-list decoding, and GPU submission, `tkdr-nx` overlaps the three workloads across Switch's 3 cores:

1. **Game CPU Thread (Core 0)**: Runs recompiled game logic and submits PSP GE display lists. It only stalls on the GE when the game explicitly calls `sceGeDrawSync` or `sceGeListSync`.
2. **GE Thread (Core 1 — `runtime/gpu/ge.c`, `runtime/gpu/raster.c`)**: Decodes PSP GE commands, packs skinning/transform/lighting state into UBO windows, and records batched draw commands into `glr` buffers.
3. **GL / Main Thread (Core 2 — `runtime/frontend.c`, `runtime/gpu/glr.c`)**: Replays recorded `glr` batches through **Mesa OpenGL ES 3.2 / EGL** with **GPU TnL** (vertex-shader skinning and lighting), `BaseVertex` batching, early-Z optimization, opaque/alpha-test fragment shader splitting, and asynchronous BC7 `.dds` texture replacement (`runtime/gpu/texreplace.c`), then presents via `SDL_GL_SwapWindow` (`SwapInterval(1)`).

Because these three stages overlap, frame time is bounded approximately by `max(Game, GE, GL)` rather than their sum.

---

## 4. Audio, Storage, and Homebrew Integration

- **Audio (`runtime/hle/audio.c`, `atrac.c`, `atrac_glue.cpp`, `sas.c`)**: Decodes ATRAC3/ATRAC3+ streams using `third_party/at3_standalone`, mixes 32 SAS voices and BGM channels, and paces blocking channel output with exact 44.1 kHz arithmetic and closed-loop ring-depth control feeding SDL2 audio (`1024` samples per callback).
- **Virtual Filesystem & Async I/O (`runtime/hle/io.c`)**: Maps PSP `disc0:` and `ms0:` calls to `sdmc:/switch/tkdr-nx/game.iso` and `sdmc:/switch/tkdr-nx/ms0/PSP/SAVEDATA/`. Blocking ISO/SD reads `>= 1 KB` offload to a dedicated `io_worker` thread (`W_IO`), releasing the cooperative HLE baton so audio and rendering threads do not stall during file I/O.
- **Switch Services (`nx/switch/`)**:
  - `switch_platform.c`: Title-override vs. applet check, `config.txt` loader, docked/handheld detection, and resolution scaling (`RENDER_SCALE_DOCKED` / `RENDER_SCALE_HANDHELD`).
  - `switch_pad.c`: Native `libnx` multi-controller input (Handheld, Pro Controller, Joy-Con pair, detached single Joy-Con) including native `ZL`/`ZR` and `SL`/`SR`.
  - `switch_diag.c` / `switch_prof.c` / `switch_crash.c`: Heartbeat telemetry (`[HB]`), optional 500 Hz sampling profiler (`TKDR_PROF=1`), and exception crash logging to `sdmc:/switch/tkdr-nx/logs/tkdr-nx.log`.
