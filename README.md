# tkdr-nx

*Tekken: Dark Resurrection* (PSP, `ULUS-10139` USA v1.00) on the Nintendo Switch, as native homebrew. Built on [tkdr-recomp](https://github.com/gasparegas/tkdr-recomp) by gasparegas.

This is not an emulator. The PSP MIPS executable is statically recompiled to C ahead of time, linked against a native PSP HLE runtime and SDL2 / OpenGL ES 3.2 (Mesa), and compiled directly as a Switch `.nro`.

## Features

- Runs at a locked 60 fps on stock clocks at 2× internal resolution in handheld (`960×544`) and 3× docked (`1440×816`). 4× docked (`1920×1088`) is also supported with `sys-clk`, though it may dip on the heaviest Tekken 5 stages depending on your overclock.
- Local 2-player multiplayer across VS Battle, VS Team Battle, Tekken Bowl, and Practice mode (Player 2 dummy).
- Native `ZL` / `ZR` support (and `SL` / `SR` on a single detached Joy-Con) directly inside the game's `OPTIONS → CONTROL SETTINGS` menu, with separate profiles per player and controller type saved in `controles.txt`.
- Playable Jinpachi Mishima in both human and demon forms, with *Tekken 5: Dark Resurrection* (PS3) balance and his Command List.
- Optional local helpers to add 15 classic *Tekken 5* stages, 20 *Tekken 5* stage music tracks, and PPSSPP HD texture packs (`.zip`, `.7z`, or folder) pre-converted offline to BC7 `.dds`.

## Building

This repository holds no game data, no assets, and no pre-built `.nro`. Everything derived from the game is built locally on your PC from your own legal copy:

- An uncompressed ISO of *Tekken: Dark Resurrection* **ULUS-10139 (USA) v1.00** (SHA-1 `8193a65dee49685db49284408c89bdb35324bc32`). Other regions (`ULES`/`ULJS`) are not supported; `.cso` images must be decompressed first (e.g. with `tools/cso2iso.py`).
- A decrypted `EBOOT.BIN` (SHA-1 `b9a0e3292738a833f4f8077e3959c3a0652c42cd`), dumped from your own copy using [PPSSPP](https://www.ppsspp.org) (*Settings → Tools → Developer tools → Dump decrypted EBOOT.BIN on game boot*, then look in `PSP/SYSTEM/DUMP/`).

Building requires **Docker Desktop** (Windows, macOS, Linux) or **Docker Engine** (Linux) and ~2.5 GB of free disk space. The builder pulls a pinned `devkitpro/devkita64` image automatically, so you don't need to install any toolchain or Python yourself.

On **Windows**, double-click `tkdr-nx Builder.bat` to open the GUI builder, or run from PowerShell:

```powershell
.\builder\build.ps1 -Iso "path\to\game.iso" -Eboot "path\to\ULUS10139_EBOOT.BIN"
```

On **Linux / macOS / WSL**:

```sh
./builder/build.sh --iso path/to/game.iso --eboot path/to/ULUS10139_EBOOT.BIN
```

The builder checks both SHA-1 hashes, recompiles the EBOOT, compiles `tkdr-nx.nro`, and outputs a ready-to-copy `build/sd/switch/tkdr-nx/` folder. You can pass a custom `.png` or `.jpg` icon with `-Icon` / `--icon` (or place it at `local/icon.jpg`). See [builder/README.md](builder/README.md) for all options and the optional Tekken 5 stage, music, and HD texture helpers.

## Installing on Switch

Requires a Switch running **Atmosphère** and **hbmenu**. Copy `switch/tkdr-nx/` to the root of your microSD card (`sdmc:/switch/tkdr-nx/`):

```text
sdmc:/switch/tkdr-nx/
├── tkdr-nx.nro          # Locally compiled homebrew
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

Launch `tkdr-nx.nro` from **hbmenu in title override mode** (hold `R` while opening any installed game). If the homebrew closes immediately on launch, you are in applet mode, which does not have enough memory. Always exit using the **HOME** button so save data and logs flush cleanly.

## Settings & Known Issues

- Controls (including `ZL`/`ZR` and `SL`/`SR`) are edited in-game under `OPTIONS → CONTROL SETTINGS`. Player 2 can edit their own profile from their pause menu in VS.
- `config.txt` ships with only the essentials (`RENDER_SCALE_DOCKED=3`, `RENDER_SCALE_HANDHELD=2`, `TKDR_JIN_SANJIVA=0`, `TKDR_JIN_INNER=0`, `TKDR_OVERLAY=0`). Set `TKDR_OVERLAY=1` to open the in-game overlay with `R3`, or delete `config.txt` to restore defaults. All options and log fields are documented in [NOTES.md](NOTES.md).
- Jinpachi's *Sanjiva Naga* and *Inner Torment* are approximations of their PS3 counterparts rather than exact recreations, and are disabled by default (`TKDR_JIN_SANJIVA=0`, `TKDR_JIN_INNER=0`).
- If you run into a bug, open an issue and attach `sdmc:/switch/tkdr-nx/logs/tkdr-nx.log` (and `config.txt` if modified). Session logs contain only diagnostics and crash info, never game files.

## Documentation

- [NOTES.md](NOTES.md) — `config.txt` options, controller profiles, and reading `tkdr-nx.log`
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — recompilation pipeline, memory model, three-thread Switch renderer, and platform layer
- [docs/PORTING_PLAN.md](docs/PORTING_PLAN.md) — phased porting plan from PC baseline to Switch
- [docs/TECHNICAL_NOTES.md](docs/TECHNICAL_NOTES.md) — key technical fixes and optimizations
- [builder/README.md](builder/README.md) — full builder options and optional content helpers

## Credits

Special thanks to **gasparegas** for creating [tkdr-recomp](https://github.com/gasparegas/tkdr-recomp), the static MIPS-to-C recompiler and PSP HLE runtime this port is built on.

- **Erikssen04** — Nintendo Switch homebrew port, GPU TnL / OpenGL ES 3.2 optimizations, local 2-player VS, native `ZL`/`ZR` and per-player controller profiles, playable Jinpachi, Tekken 5 stage/music integration, BC7 texture pipeline, and cross-platform local builder.
- **devkitPro** — `devkitA64`, `libnx`, and Switch portlibs (`SDL2`, Mesa `GLESv2`/`EGL`, `FFmpeg`).
- **PPSSPP & RPCS3** — PSP system call NID documentation (`recomp/nids.json`), standalone ATRAC3/ATRAC3+ decoder origin, and community tools used by players to dump/decrypt their own legal PSP and PS3 copies.
- **Third-party libraries** — ImGui (Omar Cornut), `stb` (Sean Barrett), `bcdec` (Sergii Kudlai), `bc7enc` (Richard Geldreich, Jr.).
- **Bandai Namco Entertainment** — Developers of *Tekken: Dark Resurrection* and *Tekken 5: Dark Resurrection*.

## Legal

Unofficial fan homebrew project, with no affiliation with Bandai Namco Entertainment, Sony Interactive Entertainment, or Nintendo. You must provide your own legally obtained copy of the game. Running homebrew requires custom firmware, which violates Nintendo's terms of service. This project is free and open-source; if you paid for it, you were scammed.

Project source code is licensed under the MIT License ([LICENSE](LICENSE)). Third-party libraries keep their own licenses ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).
