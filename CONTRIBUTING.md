# Contributing

Contributions are welcome: bug reports, fixes, HLE improvements, OpenGL ES 3.2 renderer optimizations, controller support, builder improvements, and documentation.

## The one hard rule: no game data

Nothing derived from a game may enter this repository, an issue, or a pull request:

- no ISO/CSO, EBOOT, PRX, PS3/PSP assets, texture packs, save files, or dumps of game files;
- no recompiled/translated code (`build/gen/`) or compiled binaries (`build/switch/`, `build/sd/`, `.nro`, `.elf`);
- no encryption keys and no tools that decrypt PSP or PS3 executables;
- no links to websites where any of the above can be downloaded.

Pull requests containing any of the above will be closed. Session logs (`sdmc:/switch/tkdr-nx/logs/tkdr-nx.log`), crash stack traces, guest addresses, function names, and short descriptions of game behavior are always fine.

## Reporting bugs

When opening a bug report, please include:

- your Switch model (Erista / Mariko / OLED / Lite), **Atmosphère** version, and whether you were playing Docked or Handheld;
- `sdmc:/switch/tkdr-nx/logs/tkdr-nx.log` (and `config.txt` if modified);
- exact steps to reproduce (mode, stage, characters, and any optional content enabled).

## Building and testing

Use the local builder (`builder/build.ps1` on Windows or `builder/build.sh` on Linux/macOS) as documented in [README.md](README.md) and [builder/README.md](builder/README.md).

For incremental Switch builds during development (reusing `build/switch/` with Docker and `devkitpro/devkita64`):

```powershell
.\nx\tools\build_switch.ps1 -Tag mytest
```

See [NOTES.md](NOTES.md) for runtime diagnostic flags (`TKDR_PROF=1`, `TKDR_OVERLAY=1`, `TKDR_GPU_LOAD=0`).

## Code style

Match the surrounding code: C11 / C++17, 4-space indentation, and short comments explaining *why* rather than *what*. Keep commits focused with clear messages describing the change and how it was tested on hardware.

## License

By contributing, you agree that your contribution is licensed under the MIT License of this project ([LICENSE](LICENSE)).
