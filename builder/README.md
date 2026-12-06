# tkdr-nx Local Builder

Builds the `tkdr-nx.nro` Nintendo Switch homebrew and packages the `switch/tkdr-nx/` SD card folder locally from your own copy of *Tekken: Dark Resurrection* (PSP).

## Prerequisites

- **Docker Desktop** (Windows, macOS, Linux) or **Docker Engine** (Linux).
  - Uses the pinned **devkitPro** image (`devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282`), downloaded automatically on first run (~1.5 GB).
  - On Windows, `tkdr-nx Builder.bat` can download and launch the Docker Desktop installer if it is not installed yet.
- **At least 2.5 GB of free disk space**.

## Required Game Files

1. **Uncompressed USA ISO (`ULUS-10139` v1.00)** — SHA-1 `8193a65dee49685db49284408c89bdb35324bc32` (`.cso` images must be decompressed to `.iso` first, e.g. with `tools/cso2iso.py`).
2. **Decrypted EBOOT** — SHA-1 `b9a0e3292738a833f4f8077e3959c3a0652c42cd`. Dump it from your own copy with [PPSSPP](https://www.ppsspp.org): *Settings → Tools → Developer tools → Dump decrypted EBOOT.BIN on game boot*, boot once, and grab `PSP/SYSTEM/DUMP/ULUS10139_EBOOT.BIN`.

## Building

### Windows (GUI or PowerShell)

Double-click **`tkdr-nx Builder.bat`** in the repository root, or run from PowerShell:

```powershell
.\builder\build.ps1 -Iso "path\to\game.iso" -Eboot "path\to\ULUS10139_EBOOT.BIN"
```

Options:
- `-Icon <path>`: Optional `.jpg` or `.png` icon for `tkdr-nx.nro` (also picked up from `local\icon.jpg` if present; you can find community icons on [SteamGridDB](https://www.steamgriddb.com/)).
- `-OutDir <path>`: Output root directory (default: `build\sd`).
- `-T5Dir <path>`: Optional `NPUB30009\USRDIR` folder to include Tekken 5 stages & music in the same run.
- `-TexPack <path>`: Optional PPSSPP HD texture pack (`.zip`, `.7z`, or folder) to convert to BC7 `.dds` in the same run.
- `-LinkIso`: Hardlink `game.iso` instead of copying ~1.63 GB (same NTFS volume).
- `-Clean`: Wipe the build cache and rebuild from scratch.

### Linux / macOS / WSL

```sh
./builder/build.sh --iso path/to/game.iso --eboot path/to/ULUS10139_EBOOT.BIN
```

Options:
- `--icon <path>`: Optional `.jpg` or `.png` icon for `tkdr-nx.nro` (you can find community icons on [SteamGridDB](https://www.steamgriddb.com/)).
- `--out <dir>`: Output root directory (default: `build/sd`).
- `--t5-dir <path>`: Optional `NPUB30009/USRDIR` folder to include Tekken 5 stages & music in the same run.
- `--texpack <path>`: Optional PPSSPP HD texture pack (`.zip`, `.7z`, or folder) to convert to BC7 `.dds` in the same run.
- `--link-iso`: Hardlink `game.iso` instead of copying when on the same filesystem.
- `--clean`: Wipe the build cache and rebuild from scratch.

## Optional Content: Tekken 5 Stages & HD Textures

The homebrew runs normally without any optional content. You can add it **in the same run** (with the Windows GUI, or by passing `-T5Dir`/`-TexPack` or `--t5-dir`/`--texpack`), or **later** with `add_t5`:

### Tekken 5 Stages & Music
You need **your own copy of *Tekken 5: Dark Resurrection Online* (`NPUB30009`, PS3)**: point the builder at your `NPUB30009/USRDIR/` folder containing **decrypted** `EBOOT.elf` (or `EBOOT.BIN.elf`) and `T55DATA1.BIN` (SHA-1 `7d2d9314887e794a9dc2c0a21922382dbfbb2f75`). For example, after installing your `.pkg` + `.rap` in **RPCS3** and running *Utilities → Decrypt PS3 Binaries* on `EBOOT.BIN` (obtaining and decrypting PS3 content is strictly the user's responsibility):

**All-in-one — Windows (PowerShell):**
```powershell
.\builder\build.ps1 -Iso "path\to\game.iso" -Eboot "path\to\ULUS10139_EBOOT.BIN" -T5Dir "path\to\NPUB30009\USRDIR" -TexPack "path\to\ULUS10139_pack.7z"
```

**All-in-one — Linux / macOS / WSL:**
```sh
./builder/build.sh --iso path/to/game.iso --eboot path/to/ULUS10139_EBOOT.BIN --t5-dir path/to/NPUB30009/USRDIR --texpack path/to/ULUS10139_pack.7z
```

**Add later — Windows (PowerShell):**
```powershell
.\builder\add_t5.ps1 -T5Dir "path\to\NPUB30009\USRDIR" -Iso "path\to\game.iso" -Eboot "path\to\ULUS10139_EBOOT.BIN"
```

**Add later — Linux / macOS / WSL:**
```sh
./builder/add_t5.sh --t5-dir path/to/NPUB30009/USRDIR --iso path/to/game.iso --eboot path/to/ULUS10139_EBOOT.BIN
```

### HD Texture Pack (PPSSPP `ULUS10139`)
Bring **your own texture pack** (`.zip`, `.7z`, or folder containing `textures.ini` and PNGs):

**Windows (PowerShell):**
```powershell
.\builder\add_t5.ps1 -TexPack "path\to\ULUS10139_pack.7z"
```

**Linux / macOS / WSL:**
```sh
./builder/add_t5.sh --texpack path/to/ULUS10139_pack.7z
```

## Output & Installation

Copy `switch/tkdr-nx/` to the root of your Switch microSD card (`sdmc:/switch/tkdr-nx/`), and launch `tkdr-nx.nro` via **Atmosphère + hbmenu in title override mode** (hold `R` while launching any installed game).

## Troubleshooting

- **`still encrypted (~PSP)`**: Dump the decrypted EBOOT with PPSSPP as described above.
- **`compressed CSO image`**: Decompress the `.cso` to `.iso` before running the builder.
- **`SHA-1 mismatch`**: Only the USA v1.00 release (`ULUS-10139`) is supported.
- **Closes immediately on Switch**: You launched hbmenu in *applet mode*, which does not have enough memory. Launch hbmenu in *title override mode* (hold `R` while starting an installed game).
