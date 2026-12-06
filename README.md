# tkdr-nx

A native Nintendo Switch homebrew port of **Tekken: Dark Resurrection** (PSP, `ULUS-10139` USA v1.00), built on [tkdr-recomp](https://github.com/gasparegas/tkdr-recomp) by gasparegas.

It is not an emulator. The PSP MIPS executable is statically recompiled to C, linked against a native PSP HLE runtime and SDL2 / OpenGL ES 3.2 (Mesa), and compiled directly as a Switch `.nro` homebrew.

## Features

- **60 fps, up to 4× internal resolution:**

  | Mode | Default scale | Internal resolution | Clocks | Target |
  | :--- | :--- | :--- | :--- | :--- |
  | **Handheld** | `2×` | `960×544` | Stock | Locked 60 fps |
  | **Docked** | `3×` | `1440×816` | Stock | Locked 60 fps |
  | **Docked (4×)** | `4×` (opt-in) | `1920×1088` | Overclock (`sys-clk`) | 60 fps (may dip on the heaviest T5 stages depending on your settings) |

- **Local 2-player multiplayer:** VS Battle, VS Team Battle, Tekken Bowl 2P, and Practice mode Player 2 dummy.
- **Native `ZL` / `ZR` support & per-player controller profiles:** Native `ZL` and `ZR` bindings (and `SL`/`SR` on detached single Joy-Con) configurable directly in `OPTIONS → CONTROL SETTINGS`, with independent profiles per player and controller type (Pro Controller, Joy-Con pair, single Joy-Con) saved in `controles.txt`.
- **Playable Jinpachi Mishima:** Human (`✕`/`○`) and demon (`△`) forms, *Tekken 5: Dark Resurrection* (PS3) balance, Command List, and distinct-form handling in mirror matches.
- **Optional content:** Local helpers to add 15 classic *Tekken 5* stages, 20 *Tekken 5* stage music tracks, and PPSSPP HD texture packs (`.zip`, `.7z`, or folder) pre-converted offline to BC7 `.dds`.

## Bring Your Own Game

**This repository contains no game data, no executable, no assets, and no pre-built `.nro`.**
Everything derived from the game is built locally on your PC from your own legal copy:

- **Uncompressed ISO** of *Tekken: Dark Resurrection* **ULUS-10139 (USA) v1.00** (SHA-1 `8193a65dee49685db49284408c89bdb35324bc32`). Other regions (`ULES`/`ULJS`) are not supported. If you have a `.cso`, decompress it first (e.g. with `tools/cso2iso.py`).
- **Decrypted EBOOT** (SHA-1 `b9a0e3292738a833f4f8077e3959c3a0652c42cd`). Dump it from your own copy with [PPSSPP](https://www.ppsspp.org): *Settings → Tools → Developer tools → Dump decrypted EBOOT.BIN on game boot*, boot the game once, and look in `PSP/SYSTEM/DUMP/`.

## Building

Requires **Docker Desktop** (Windows, macOS, Linux) or **Docker Engine** (Linux) and ~2.5 GB of free disk space. The builder automatically pulls the pinned **devkitPro** `devkitpro/devkita64` image (`devkitA64`, `libnx`, Switch portlibs, and Python 3), so no manual toolchain or Python setup is needed.

**Windows:** double-click **`tkdr-nx Builder.bat`** (GUI builder that checks/installs Docker Desktop, validates all inputs before starting, builds `tkdr-nx.nro`, optionally adds Tekken 5 stages/music/textures, and copies everything to your SD card), or run from PowerShell:
```powershell
.\builder\build.ps1 -Iso "path\to\game.iso" -Eboot "path\to\ULUS10139_EBOOT.BIN"
```

**Linux / macOS / WSL:**
```sh
./builder/build.sh --iso path/to/game.iso --eboot path/to/ULUS10139_EBOOT.BIN
```

This verifies both SHA-1 hashes, recompiles the EBOOT, builds `tkdr-nx.nro`, and outputs `build/sd/switch/tkdr-nx/`. To give your `.nro` a custom icon (`.jpg` or `.png`, automatically converted to 256×256 JPEG), pass `-Icon path\to\icon.png` (`--icon` on Linux/macOS) or place it at `local/icon.jpg` (gitignored). See [builder/README.md](builder/README.md) for all options and optional *Tekken 5* / texture pack helpers (`builder/add_t5.ps1` / `add_t5.sh`).

## Installing on Switch

Requires a Nintendo Switch running **Atmosphère** (CFW) and **hbmenu**. Copy the generated `switch/tkdr-nx/` folder to the root of your microSD card (`sdmc:/switch/tkdr-nx/`):

```text
sdmc:/switch/tkdr-nx/
├── tkdr-nx.nro          # Locally compiled homebrew executable
├── image.bin            # Relocated EBOOT image
├── game.iso             # Your USA v1.00 ISO
├── config.txt           # Essential settings (from nx/release/config.txt)
├── controles.txt        # Created when saving bindings in CONTROL SETTINGS
├── ms0/PSP/SAVEDATA/    # Save data (GAMEDATA)
├── logs/                # Session logs (tkdr-nx.log)
├── stages/t5/           # Optional: Tekken 5 stages
├── music/t5/            # Optional: Tekken 5 music
└── textures/ULUS10139/  # Optional: BC7 HD texture pack
```

- **Launch in title override mode:** Open **hbmenu** by holding `R` while launching any installed game, then start `tkdr-nx.nro`. **If the homebrew closes immediately on launch, you are in applet mode** — Switch applet mode does not provide enough memory; use title override (`R` + game) instead.
- **Clean exit:** Always exit via the **HOME** button so save data (`GAMEDATA`) and session logs flush cleanly to the SD card.

## Controls & Settings

- **Pro Controller / Joy-Con pair / Single Joy-Con:** Bindings — including native `ZL` / `ZR` (and `SL` / `SR` on single Joy-Con) — are configured in-game under `OPTIONS → CONTROL SETTINGS`. Player 2 can edit their own profile from their pause menu in VS.
- **Configuration (`config.txt`):** `nx/release/config.txt` keeps only the essentials (`RENDER_SCALE_DOCKED=3`, `RENDER_SCALE_HANDHELD=2`, `TKDR_JIN_SANJIVA=0`, `TKDR_JIN_INNER=0`, and `TKDR_OVERLAY=0`). Deleting `config.txt` restores all defaults. See [NOTES.md](NOTES.md) for all advanced options.
- **In-game overlay:** Disabled by default. Set `TKDR_OVERLAY=1` in `config.txt` to toggle the overlay by clicking the right stick (`R3`).

## Known Issues & Bug Reports

- **Jinpachi's `Sanjiva Naga` and `Inner Torment`:** Both moves are approximations of their *Tekken 5: Dark Resurrection* (PS3) counterparts rather than exact 1:1 recreations, and are disabled by default (`TKDR_JIN_SANJIVA=0`, `TKDR_JIN_INNER=0`). Set either to `1` in `config.txt` if you want to try them.
- **Reporting a bug:** Open an issue using the bug report template and **attach `sdmc:/switch/tkdr-nx/logs/tkdr-nx.log`** (and `config.txt` if modified). Session logs contain only diagnostics and crash data, never game assets.

## Documentation

- [Configuration & Diagnostics](NOTES.md) — `config.txt` reference, controller profiles (`controles.txt`), and reading `tkdr-nx.log`
- [Architecture](docs/ARCHITECTURE.md) — MIPS-to-C recompilation pipeline, memory model, three-thread Switch renderer, and platform layer
- [Porting Plan](docs/PORTING_PLAN.md) — Phased engineering plan from PC baseline to Nintendo Switch homebrew
- [Technical Notes](docs/TECHNICAL_NOTES.md) — Key fixes and optimizations across rendering, textures, audio, I/O, and the local builder
- [Local Builder Guide](builder/README.md) — All CLI options, Tekken 5 stage/music helpers, and HD texture pack conversion

## Credits & Licenses

Special thanks to **gasparegas** for creating [tkdr-recomp](https://github.com/gasparegas/tkdr-recomp) — the static MIPS-to-C recompiler and PSP HLE runtime that made this Switch homebrew possible.

- **gasparegas** — [tkdr-recomp](https://github.com/gasparegas/tkdr-recomp) (upstream static recompiler, PSP HLE runtime, and base renderer)
- **Erikssen** — Nintendo Switch homebrew port, GPU TnL / OpenGL ES 3.2 optimizations, 2-player local VS, native `ZL`/`ZR` & per-player controller profiles, playable Jinpachi, Tekken 5 stage/music integration, BC7 texture pipeline, and cross-platform local builder
- **devkitPro** — `devkitA64`, `libnx`, and Switch portlibs (`SDL2`, Mesa `GLESv2`/`EGL`, `FFmpeg`)
- **PPSSPP & RPCS3** — Public PSP system call NID documentation (`recomp/nids.json`), standalone ATRAC3/ATRAC3+ decoder origin, and community tools used by players to dump/decrypt their own legal PSP and PS3 copies
- **Third-party libraries** — Dear ImGui (Omar Cornut), `stb` (Sean Barrett), `bcdec` (Sergii Kudlai), `bc7enc` (Richard Geldreich, Jr.)
- **Bandai Namco Entertainment** — *Tekken: Dark Resurrection* and *Tekken 5: Dark Resurrection*

Project code is licensed under the **MIT License** ([LICENSE](LICENSE)). Third-party libraries retain their own licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Unofficial fan homebrew project, not affiliated with or endorsed by Bandai Namco Entertainment Inc., Sony Interactive Entertainment, or Nintendo Co., Ltd. This project is free and open-source — if you paid for it, you were scammed.
