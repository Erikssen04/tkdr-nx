# tkdr-nx Configuration & Diagnostics Notes

Reference for runtime configuration (`config.txt`), controller profiles (`controles.txt`), and session logs (`tkdr-nx.log`) on Nintendo Switch.

---

## 1. Configuration (`sdmc:/switch/tkdr-nx/config.txt`)

`config.txt` is read once at startup (one `KEY=VALUE` per line; `#` starts a comment). Deleting the file restores all built-in defaults.

### Essential options (included in `nx/release/config.txt`)

| Key | Default | Description |
| :--- | :--- | :--- |
| `RENDER_SCALE_DOCKED` | `3` | Internal 3D resolution multiplier in Docked mode (`1` = 480×272 .. `4` = 1920×1088). `3` holds 60 fps at stock clocks; `4` requires `sys-clk`. |
| `RENDER_SCALE_HANDHELD` | `2` | Internal 3D resolution multiplier in Handheld mode (`2` = 960×544 holds 60 fps at stock clocks). |
| `TKDR_JIN_SANJIVA` | `0` | Set to `1` to enable Jinpachi's approximated *Sanjiva Naga* move. |
| `TKDR_JIN_INNER` | `0` | Set to `1` to enable Jinpachi's approximated *Inner Torment* move. |
| `TKDR_OVERLAY` | `0` | Set to `1` to enable the in-game settings overlay (toggled with `R3`). |

### Advanced / optional keys

| Key | Default | Description |
| :--- | :--- | :--- |
| `RENDER_SCALE` | *(unset)* | Forces a fixed internal scale in both Docked and Handheld modes (overrides the per-mode keys). |
| `TKDR_JINPACHI` | `1` | Set to `0` to keep the original PSP character select grid without Jinpachi. |
| `TKDR_JIN_NO_MIRROR` | `1` | Keeps human and demon forms distinct in Jinpachi mirror matches. Set to `0` to allow identical forms on both sides. |
| `TKDR_PROFILES` | `1` | Set to `0` to disable per-player / per-controller profiles (`controles.txt`). |
| `TKDR_STAGE_BGM` | `redesigned` | Initial stage soundtrack mode when optional T5 music is installed: `redesigned` (TDR), `original` (T5), or `random`. Also changeable in-game under `SOUND OPTIONS`. |
| `AUDIO_LEAD_MS` | `32` | Audio queue lead in ms used **outside** 3D combat (menus/loading) to prevent SD-burst underruns. Always `0` during 3D combat. |
| `TEX_CACHE_MB` | `512` | Memory budget (MB) for the BC7 HD texture replacement cache. |
| `TKDR_GPU_LOAD` | `1` | Set to `0` when testing on Ryujinx (skips Switch PMU GPU load ioctl). |
| `TKDR_PROF` | `0` | Set to `1` to enable the 500 Hz sampling profiler (`logs/profile.bin`). |

---

## 2. Controller Profiles (`sdmc:/switch/tkdr-nx/controles.txt`)

`tkdr-nx` extends the game's `OPTIONS → CONTROL SETTINGS` screen with native **`ZL`** and **`ZR`** bindings (or **`SL`** / **`SR`** when playing with a detached single Joy-Con).

- Profiles are stored **per player (P1 / P2) and per controller type** (`MANDO_PRO`, `JOYCON_DOBLE`, `JOYCON_SUELTO`).
- Player 2 can configure their own profile from their pause menu in VS.
- Deleting `controles.txt` restores the default button layout.

---

## 3. Logs & Diagnostics (`sdmc:/switch/tkdr-nx/logs/tkdr-nx.log`)

Every session appends to `sdmc:/switch/tkdr-nx/logs/tkdr-nx.log` (flushed cleanly when exiting via the **HOME** button). Always attach this file when reporting a bug.

Key lines in `tkdr-nx.log`:

- **Session header:** Build hash/date, loaded `config.txt` keys, OpenGL ES 3.2 Mesa initialization, optional T5 stages/music and HD texture pack status.
- **`[HB]`:** Frame pacing every ~2 s — guest vblank (`vb`), presented frames (`pres`), swaps (`swap`), GL ms/s, draw calls/frame, and GE time.
- **`[HB-CPU]` / `[HB-SYS]`:** Per-thread CPU time (`guest` on core 0, `ge` on core 1, `gl` and `aud` on core 2), Switch clocks (`cpu`/`gpu`/`emc`), GPU load, heap usage, and SoC temperature.
- **`[HB-AUD]`:** Audio producer/consumer sample rates, underruns (`vacio`), dropped frames (`drop`), and measured queue depth (`cola_combate3D` / `cola_fuera3D`).
- **Crash hooks:** If an unexpected exception occurs, `switch_crash.c` logs the fault address and backtrace offsets relative to the `.nro` text base.
