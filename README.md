# Dreamcast Studio

A desktop app for taking apart Dreamcast games you own: import a disc, decompile its program with
Ghidra, read the C, and export it as C, C++ or Rust projects that compile for Linux and Windows.

## What it does

- **Import** `.gdi`, `.cue` (Redump) and `.chd` (MAME, read directly, no chdman needed) discs. It reads the IP.BIN header (title, product code,
  version, region) and pulls out the boot program (`1ST_READ.BIN`).
- **Decompile with Ghidra**: analyses the boot program as SuperH-4 code loaded at `0x8C010000` and
  exports every function as C, with globals and types.
- **Open in Ghidra**: opens the game's Ghidra project in the full Ghidra window.
- **Functions & C**: searchable function list with a syntax-coloured C viewer. Also a disc file
  browser and "Extract all files".
- **C → C++** and **C → Rust** (via [c2rust](https://github.com/immunant/c2rust)).
- **Build for Linux / Windows** from C, C++ or Rust: `libgame.so`/`libgame.a` or `game.dll`.
  Functions that do not compile are replaced by stand-ins, and a report lists why each failed.

**These builds are not playable games.** The code still talks to Dreamcast hardware (PowerVR
graphics, AICA sound, GD-ROM, Maple controllers) that a PC does not have. They are source and
libraries to study and port by hand.

## Requirements

- Python 3 with PySide6
- [Ghidra](https://ghidra-sre.org/) at `/opt/ghidra` (with its Java)
- For building: `gcc`/`g++`, `x86_64-w64-mingw32-gcc`/`g++` for Windows
- For Rust: `cargo` and `c2rust` (`cargo install --git https://github.com/immunant/c2rust c2rust`);
  c2rust's output uses the nightly toolchain it pins, plus `rustup target add x86_64-pc-windows-gnu`
  for that toolchain to build for Windows

## Running

```sh
python3 dc_studio.py                         # the window
python3 dc_studio.py --import game.chd       # import a disc (.gdi, .cue or .chd)
python3 dc_studio.py --decompile <project>   # Ghidra analysis + C export
python3 dc_studio.py --convert <project> cpp|rust
python3 dc_studio.py --build <project> c|cpp|rust linux|windows
python3 build_appimage.py                    # build Dreamcast-Studio-x86_64.AppImage
```

Projects are stored in `~/N64 Recomp Studio/Dreamcast Studio/Projects` (set `DC_STUDIO_HOME` to
change it). "Import my Dreamcast folder" scans `DC_LIBRARY`.

`build_appimage.py` uses the library bundling and AppImage runtime from AppImage Maker
(`~/.local/share/appimage-maker/appimage_maker.py`).

No game data is included. Use discs you own.

## Windows

The code runs on Windows too (Ghidra's `.bat` launchers, MinGW-w64 `gcc`/`g++`, builds for Windows
only). Download `Dreamcast-Studio-Windows-x64.zip` from Releases, unzip it and run `DreamcastStudio.exe`.
Building and playing a native PC game is Linux only for now. Not tested on a real Windows PC yet. `build_windows.py` packs it into
`DreamcastStudio.exe` from Linux using Wine, Windows Python and PyInstaller.

## Download

A ready-to-run AppImage for x86-64 Linux is on the
[Releases page](https://github.com/RAZIELGOD777/dreamcast-studio/releases). Make it executable and
run it. Ghidra and the compilers are not bundled; install them as listed above.

## License

MIT, see [LICENSE](LICENSE). The AppImage also bundles Python, Qt and PySide6, which keep their
own licenses (PSF, LGPL v3).
