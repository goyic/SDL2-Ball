# SDL2-Ball

A native Linux port of **DX-Ball v1.07** using SDL2.

Source by [N0zoM1z0](https://github.com/N0zoM1z0/dx-ball) · Assets from [Old Games Download](https://oldgamesdownload.com/) (not included)

> **Unofficial fan project.** DX-Ball was created by Michael P. Welch and is
> © Longbow Digital Arts. This project is not affiliated with or endorsed by them.

## About

SDL2-Ball builds on N0zoM1z0's reconstruction of DX-Ball v1.07 as readable C/C++,
recovered function by function from the original executable. The reconstructed
game core is a shared library (`libdxball_core.so`). A thin SDL2 layer on top of it
replaces the Windows DirectDraw, DirectSound, MIDI and file APIs.

The SDL2 layer lives in `src/linux_sdl2_*.c`:

| File | Role |
| --- | --- |
| `linux_sdl2_main.c` | Entry point, command-line options, asset discovery |
| `linux_sdl2_adapter.c` | DirectDraw-style surfaces, window, input, clock |
| `linux_sdl2_audio.c` | Sound effects and MDS/MIDI music |
| `linux_sdl2_files.c` | File paths, save locations, heap, single-instance lock |

It does not use Vulkan or OpenGL. The game draws into a 2D software surface and
SDL2 presents it.

## Status

Early and experimental. The upstream reconstruction matches the original code
function for function and has been tested on Windows and under Wine (see the
[upstream README](https://github.com/N0zoM1z0/dx-ball)). The SDL2 backend is new, so
expect rough edges in audio, frame pacing and fullscreen behavior. Bug reports are
welcome.

## Game assets (required, not included)

This repository does **not** contain the original game data. You need the original
English DX-Ball v1.07 files (`.PCX`, `.SBK`, `.BDS`, `.WAV`, `.MDS`).

The game refuses to start unless these files are present:

`INTRO.PCX`, `MAINMENU.PCX`, `MBBKGRND.PCX`, `DEFAULT.BDS`, `CANDY.SBK`,
`CHISEL2.SBK`, `MBALL2.SBK`, `MAINMENU.SBK`, `SFONT.SBK`, `SYSFONT.SBK`, `THEFONT.SBK`

Put the whole set of game files in one folder. The game looks for them in this order:

1. `--data-dir <path>`
2. `$DXBALL_DATA_DIR`
3. The current working directory
4. The folder containing the AppImage (or its `assets/` subfolder)
5. The folder containing the executable (or its `assets/` subfolder)
6. `$XDG_DATA_HOME/dxball` or `~/.local/share/dxball`

High scores (`score.dat`) and edited boards (`*.bds`) are written next to the assets.
If that folder is read-only, they go to `~/.local/share/dxball/` instead. You can
override this with `--save-dir <path>`.

## Run

### AppImage

```bash
chmod +x DX-Ball-x86_64.AppImage
./DX-Ball-x86_64.AppImage
```

AppImages need FUSE 2. On Ubuntu 22.04 and later install `libfuse2`
(`libfuse2t64` on 24.04). Without FUSE, run
`./DX-Ball-x86_64.AppImage --appimage-extract-and-run`.

### From source build

```bash
./build/dxball_linux --data-dir /path/to/dxball-assets
```

### Options

| Option | Description |
| --- | --- |
| `--data-dir <path>` | Folder with the original DX-Ball v1.07 assets |
| `--save-dir <path>` | Folder for `score.dat` and edited board banks |
| `--soundfont <path>` | General MIDI SoundFont (`.sf2`/`.sf3`) for music |
| `--fullscreen` / `--windowed` | Start borderless fullscreen / windowed (default) |
| `--scale <1..4>` | Window scale factor (default 2, which is 1280×960) |
| `--no-audio` | Disable sound effects and music |
| `--no-music` | Disable MIDI/MDS music only |
| `--allow-multiple` | Allow more than one running instance |
| `--headless` | Dummy video/audio drivers, for automated testing |
| `--smoke-frames <N>` | Exit cleanly after presenting N frames |
| `--version`, `--help` | Show version / help |

### Music

The original music is MIDI-based. For music playback, install **FluidSynth** and a
General MIDI SoundFont, or pass `--soundfont <path>` (or set `$DXBALL_SOUNDFONT`).
Sound effects work without it.

### Controls

| Input | Action |
| --- | --- |
| Mouse | Move paddle, navigate menus |
| Left / right click | Launch ball, fire laser, select |
| `P` | Pause / resume |
| `Esc` | Return to menu / quit |
| `F11` or `Alt+Enter` | Toggle fullscreen |
| `Ctrl+F1` (on menu) | Open the board editor |
| `F5` / `F6` (in game) | Random music / stop music |

## Build from source

Requirements: Linux on x86 / x86_64, GCC or Clang, CMake 3.20+, `pkg-config` and
the SDL2 development files. The core uses x87 floating-point settings to match the
original behavior, so other architectures such as ARM are not supported.

```bash
# Debian / Ubuntu
sudo apt install build-essential cmake pkg-config libsdl2-dev

git clone https://github.com/N0zoM1z0/dx-ball.git   # or your fork of this repo
cd dx-ball
cmake -S . -B build
cmake --build build --target dxball_linux
```

This produces `build/dxball_linux` next to `build/libdxball_core.so`. The binary
looks for the library in its own folder, so keep the two together.

The SDL2 target is skipped with a message if CMake cannot find SDL2. The build uses
`-Werror`, so a much newer compiler may stop on warnings the authors have not
seen yet. Please open an issue if that happens.

## Project layout

| Path | Contents |
| --- | --- |
| `src/` | Reconstructed game code and the `linux_sdl2_*` platform layer |
| `config/` | Function maps, linker script and symbol map used by the build |
| `tests/` | Differential tests comparing the native code with the original binary |
| `docs/` | Architecture, build notes and reverse-engineering research |
| `CMakeLists.txt` | Builds `libdxball_core.so`, inspector tools and `dxball_linux` |

Start with [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) and
[`src/README.md`](src/README.md) if you want to read the code.

## Credits

- **DX-Ball** by Michael P. Welch, with 3D graphics by Seumas McNally, published by Longbow Digital Arts.
- **Source reconstruction** by [N0zoM1z0](https://github.com/N0zoM1z0/dx-ball), built with AI coding agents and [REA](https://github.com/morluto/rea).
- **SDL2 Linux port** written by the AI coding agent agy, on top of N0zoM1z0's reconstruction.

## License

The reconstruction code is published by its author under the MIT License; see
[LICENSE](LICENSE). That license covers the reconstruction code only. DX-Ball
itself, including its art, sounds and music, remains the property of its
original authors and publisher, and no game assets are distributed here. If you
plan to redistribute builds or the game files, check with the rights holders first.

## Built by

README.md: Claude Sonnet 5.5

The Port: Gemini Helium
