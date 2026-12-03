# OpenPal — Native Linux & Windows 11 Runtime for *The Legend of Sword and Fairy / Chinese Paladin* (`仙劍奇俠傳`, DOS 1995)

[![Made by Antigravity](https://img.shields.io/badge/Made%20by-Antigravity-4285F4?style=flat-square&logo=google&logoColor=white)](https://antigravity.google)

**Language / 語言:** English | [繁體中文（臺灣）](README.zh-TW.md) | **Made by:** [Antigravity](https://antigravity.google) (https://antigravity.google)
**Game Guides (繁體中文):** [Quick Walkthrough & Maps](docs/WALKTHROUGH.zh-TW.md) | [Items, Equipment & Magic Reference](docs/ITEMS_AND_MAGIC.zh-TW.md)

**OpenPal** (`openpal` — `pal-linux` on Linux and `pal.exe` on Windows 11) is a clean-room, open-source (`GPL-2.0-or-later`) native `x86_64` Linux and Windows 11 runtime for the 1995 Traditional Chinese MS-DOS release of *The Legend of Sword and Fairy / Chinese Paladin* (`仙劍奇俠傳`, `PAL!.EXE`). It runs the original 16-bit DOS executable directly in a lightweight multithreaded C++20 process—without DOSBox—combining real-time OpenGL 3.3 Core GPU shaders (with automatic multi-threaded CPU/AVX2 fallback), crisp unscaled pixel-exact Big5 Traditional Chinese fonts and UI numbers (with optional `--hd-font` / `--scale-font` modes), native OPL2 FM + optional General MIDI (`MIDI.MKF` + SoundFont `.sf2`) + Sound Blaster DMA PCM stereo audio, isolated saves, and launch-time CLI cheats and hacks.

## Legal & Bring-Your-Own-Game (BYOG) Notice

- **Zero Proprietary Assets Included**: This repository contains **only** clean-room engine source code, build scripts, and synthetic unit tests. No Softstar Entertainment Inc. (`大宇資訊`) executables (`.EXE`), archives (`.MKF`), text/font files (`M.MSG`, `WORD.DAT`, `WOR16.FON`, `WOR16.ASC`), or save files (`.RPG`) are distributed in this repository or compiled into the default `pal-linux` or `pal.exe` binaries. (If you opt in locally to `--embed-game-dir` / `-DPAL_EMBED_GAME_DIR` to pack your own DOS files into a personal single-file executable, that compiled binary contains your game assets and is strictly for your own personal local use—**never redistribute it**.)
- **Non-Affiliation**: *The Legend of Sword and Fairy / Chinese Paladin* (`仙劍奇俠傳`) is a trademark of Softstar Entertainment Inc. (`大宇資訊股份有限公司`) / CMGE. This project is an independent interoperability and preservation runtime and is neither affiliated with nor endorsed by the trademark holders.
- **Bring Your Own Game**: To build the default local configuration and run the game, you must supply your own legitimately owned copy of the 1995 Traditional Chinese MS-DOS `PAL` directory (`22` core data/font/audio files plus a supported DOS executable such as `PAL!.EXE`, verified by size and SHA-256 at configure time and runtime startup).

## Key Features

- **Zero-DOSBox Native 16-bit Runtime**:
  - `libx86emu` 16-bit x86 execution with real-mode A20 wraparound, XMS 3.0 (`INT 2Fh` / `4300h` & `4310h`), zero-copy `x86emu_set_page()` 4 MB LIM EMS 4.0 (`INT 67h`) page-frame mapping, and a complete DOS `INT 21h` / BIOS / PIT / PIC / 8042 / `INT 33h` virtual environment capable of unpacking PKLITE 1.14 + Microsoft EXEPACK natively.
  - Native VGA Mode 13h (`320x200` 256-color linear framebuffer at `0xA0000`) with 6-bit DAC palette capture, atomic VSync/frame latching, and 60–144 Hz true-color 24-bit smooth palette crossfades (`--smooth-fade` default; `--no-smooth-fade` opt-out; bypassed automatically under `--deterministic`).
  - Case-insensitive virtual filesystem (`INT 21h`) with **isolated saves by default** (`$XDG_DATA_HOME/pal/saves` or `~/.local/share/pal/saves` on Linux; `%LOCALAPPDATA%\PAL\saves` on Windows 11) so your original DOS game folder stays 100% untouched.
- **Real-Time OpenGL 3.3 Core GPU Pipeline, Multi-Threaded CPU/AVX2 Fallback & Crisp Unscaled Big5 Font**:
  - Hardware OpenGL 3.3 Core GLSL `#version 330 core` fragment shaders (`256x1` `GL_RGBA8UI` palette texture + `320x200` indexed framebuffer) offload all 6 pixel upscalers (`nearest`, `sharp2x`, `sharp4x` default `1280x800`, `scale2x`, `xbr2x`, and `xbr4x`) directly to the GPU—with zero static OpenGL library dependencies (`SDL_GL_GetProcAddress` runtime loading) and automatic fallback to the multi-threaded CPU + AVX2 runtime-dispatched upscaler (`SDL_Renderer`) when no hardware GPU is available or under software rasterizers (`llvmpipe`, `softpipe`, `swrast`, `lavapipe`, `SVGA3D`, `GDI Generic`, `Microsoft Basic Render Driver`, `WARP`).
  - Assembly-verified `WOR16.FON` / `WOR16.ASC` Big5 glyph, offscreen screen-copy, and RLE UI-number hooks track exact `1x` font and number pixels in a per-pixel mask so `--no-scale-font` (default) keeps all Traditional Chinese dialogue, menus, dimmed disabled spells, and HP/MP/gold digits razor-sharp and unscaled while surrounding artwork scales smoothly without seams. Pass `--scale-font` to let the active `--scale` upscaler filter font pixels too, or `--hd-font` to enable the `4x` EPX/anti-aliased high-DPI Big5 overlay.
  - Default `4:3` CRT aspect correction (`1280x960` at default `--window-scale 4`) with instant `F7` toggle between `4:3` CRT and `16:10` square pixels.
- **Native OPL2 FM, Optional General MIDI (`MIDI.MKF`) & Sound Blaster 2.0/Pro Stereo Audio**:
  - Sample-accurate `44.1 kHz` stereo mixer combining `DBOPL` YM3812 OPL2 FM synthesis (`MUS.MKF` 86 RIX tracks, default `--music opl`, zero SoundFonts required), optional Roland MPU-401 General MIDI playback (`MIDI.MKF` 86 arranged multi-instrument tracks via `--music midi` or `--soundfont <PATH>`, powered by embedded `TinySoundFont` `.sf2` synthesis + `CC 91` stereo room reverb, Windows 11 `winmm.dll` fallback when no `.sf2` is present, and in-RAM restoration of `MPU401.DRV`'s omitted pitch-bend MSB byte), Sound Blaster 2.0/Pro 8-bit DMA PCM (`VOC.MKF` 211 sound effects with IRQ 7 signaling), and PC Speaker, with independent `--music-vol` and `--sfx-vol` controls.
- **Fluidity, Modern Input & Bookmark Saves**:
  - Unthrottled CPU burst scheduling with PAL-aware quiescent idle-loop yielding (detecting `PAL_Delay`, `PAL_WaitFrame`, and `PAL_UpdateKeyState` busy-waits to cut idle CPU usage dramatically), independent fast-forward (`F4` `1x / 2x / 4x` with OPL2/MIDI music staying `1.0x`; hold `Tab` for `16x` Turbo), SDL2 Gamepad support, `INT 33h` mouse support, preserved native PAL keys (`A/W/S/E/R/F/Q`, opt-in `--wasd`), `--skip-intro`, and `--load-save <PATH|N>` (numeric index `0..999`, e.g., `SAVES/0.rpg`..`SAVES/50.rpg`) to stage any bookmark `.rpg` file as virtual `1.RPG`.
- **Launch-Time CLI Cheats & Hacks (No In-Game Cheat UI)**:
  - Full trainer suite configured strictly via CLI flags and presets (`--cheat-preset story|god|rich|all`, God Mode, Infinite HP/MP, One-Hit Kill, Starting/Infinite Cash, Max Stats + Lv99, All/Infinite Items, All Spells, No Encounters, Shift-gated Noclip, and EXP/Gold multipliers) with zero in-game cheat overlays or hotkeys cluttering the experience.
- **Opt-In In-Memory Branching Endings (`--endings`)**:
  - Default `--endings canonical` preserves the 1995 ending untouched. Opt-in `--endings branching` patches `SSS.MKF` and `M.MSG` strictly in memory (zero disk edits, full `.RPG` save compatibility) to offer 5 ending routes—**Canonical 1995**, **True Reunion / Golden (`golden`)**, **Zhao Ling'er Fairy Island (`linger`)**, **Lin Yueru Jianghu (`yueru`)**, and **Anu Miaojiang / Sword Immortal (`anu`)**—with organic endgame relic checks (Five Elemental Spirit Pearls + Holy Spirit Pearl = 6 Spirit Pearls, plus **36 extra Puppet Worms** remaining in inventory in addition to the 36 turned in to Saint Aunt), looping dialogue choices, and a playable Phase-2 Fused Water Beast final boss (with defeat-rematch support). Direct route flags (`golden`, `linger`, `yueru`, `anu`; aliases: `original`/`1995`/`default`, `branch`/`all`, `reunion`/`true`, `ling`) trigger at the endgame climax and still include the Phase-2 boss battle.

## Dependencies

On Debian / Ubuntu (native Linux build):

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake pkg-config libsdl2-dev libx86emu-dev libpng-dev
# Optional (recommended for Clang + LTO + PGO release builds; for llvm-bolt also
# install the versioned bolt-<major> and libbolt-<major>-dev matching your Clang,
# or let scripts/ensure_bolt.sh provision them rootlessly):
sudo apt-get install -y clang lld llvm
```

SDL `2.0.12` or newer is required; with SDL older than `2.0.18`, VSync is unavailable and frames are paced by the host.

If you are on a machine without root privileges where `libpng-dev` is present, run `./scripts/bootstrap_deps.sh` to fetch and unpack `libsdl2-dev` and `libx86emu` locally into untracked `third_party/` (upstream DOSBox `src/opl/dbopl.{h,cpp}` are already vendored in-tree; `bootstrap_deps.sh` only re-extracts them from `apt-get source dosbox` if removed and `deb-src` is enabled).

For **Windows 11 (`pal.exe`) cross-compilation** on Debian / Ubuntu (Linux `-dev` packages such as `libsdl2-dev`, `libx86emu-dev`, and `libpng-dev` are not required because `scripts/build_static_deps.sh` compiles `zlib`, `libpng`, `libx86emu`, and `SDL2` from source for `win64`):

```bash
sudo apt-get update
# Default Clang + LLD LTO cross-build (./scripts/build_win64_static.sh --clang-lto):
sudo apt-get install -y \
  cmake make curl python3 xz-utils ca-certificates \
  clang lld llvm \
  mingw-w64-common mingw-w64-x86-64-dev \
  gcc-mingw-w64-x86-64-posix g++-mingw-w64-x86-64-posix

# Alternative MinGW-w64 GCC cross-build (./scripts/build_win64_static.sh --gcc; no clang/lld/llvm needed):
sudo apt-get install -y \
  cmake make curl python3 xz-utils ca-certificates \
  mingw-w64-common mingw-w64-x86-64-dev \
  gcc-mingw-w64-x86-64-posix g++-mingw-w64-x86-64-posix \
  binutils-mingw-w64-x86-64

# Optional: run pal_tests.exe under Wine during --test / ctest:
sudo apt-get install -y wine64
```

Without root privileges (or if the `mingw-w64` packages are not installed system-wide), `scripts/ensure_mingw64.sh` automatically downloads and extracts the required MinGW-w64 `.deb` packages into untracked `third_party/mingw64/` via `apt-get download` and `dpkg-deb`.

## Building

### Standard Build (Bring Your Own Game)

Point `-DPAL_GAME_DIR` at your original `PAL` DOS directory. CMake verifies all required original game files and builds `pal-linux`:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPAL_WARNINGS_AS_ERRORS=ON -DPAL_GAME_DIR=/path/to/pal
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### Clang + LTO + Profile-Guided Optimization (PGO) + `llvm-bolt` Build

`pal-linux` supports Clang Link-Time Optimization (`FULL` and `ThinLTO`), two-stage **LLVM IR Profile-Guided Optimization (PGO)**, and **`llvm-bolt` post-link binary optimization** (`ext-tsp` basic-block layout, `cdsort` cache-directed function reordering, hot/cold splitting, and identical code folding). When `llvm-bolt` is not pre-installed on a Debian/Ubuntu host, `scripts/ensure_bolt.sh` automatically provisions matching `bolt-<major>` and `libbolt-<major>-dev` archives rootlessly into `third_party/bolt-<major>/`:

```bash
# One-command Clang Full-LTO + IR PGO + llvm-bolt build (trains on real PAL!.EXE
# xBR4x, crisp 1x Big5 font, OPL2 + General MIDI, and synthetic suites using an isolated --save-dir):
./scripts/build_clang_lto.sh --pgo-bolt --clean --test \
  --game-dir /path/to/pal -DPAL_WARNINGS_AS_ERRORS=ON

# Standard single-stage Clang Full-LTO build (pass --thin for ThinLTO):
./scripts/build_clang_lto.sh --test -DPAL_WARNINGS_AS_ERRORS=ON -DPAL_GAME_DIR=/path/to/pal

# Equivalent direct CMake invocation (or: cmake --preset clang-lto -DPAL_GAME_DIR=/path/to/pal):
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPAL_USE_CLANG=ON -DPAL_ENABLE_LTO=ON -DPAL_LTO_MODE=FULL -DPAL_GAME_DIR=/path/to/pal
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### Public CI / Engine-Only Build (No Game Files Needed)

Contributors and CI runners can compile `pal-linux` and `pal_tests` (`-Wall -Wextra -Wpedantic -Werror`) and run the synthetic unit, DOS/XMS/EMS, VGA/glyph, OPL2/MIDI/SB audio, upscaler, OpenGL parity, cheat engine, CLI/host, LTO/SIMD, and clean-repo hygiene suites under AddressSanitizer + UndefinedBehaviorSanitizer, ThreadSanitizer (TSan), and Clang `llvm-cov` source-based code coverage (`>= 90%` first-party line coverage) without owning the game files:

```bash
# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -DPAL_CI_NO_GAME=ON -DPAL_ENABLE_SANITIZERS=ON -DPAL_WARNINGS_AS_ERRORS=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure

# ThreadSanitizer
cmake -S . -B build-tsan -DPAL_CI_NO_GAME=ON -DPAL_ENABLE_TSAN=ON -DPAL_WARNINGS_AS_ERRORS=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-tsan -j
ctest --test-dir build-tsan --output-on-failure

# Clang source-based code coverage report (llvm-cov)
./scripts/run_coverage.sh --min-line-pct 90
```

### CMake Options

- `-DPAL_GAME_DIR=/path/to/pal`: Path to user-supplied DOS `PAL` directory (verified at configure time unless `PAL_CI_NO_GAME=ON` or `PAL_EMBED_GAME_DIR` is used).
- `-DPAL_EMBED_GAME_DIR=/path/to/pal`: Optional personal-use-only build mode (`""` by default). Verifies the original DOS `PAL` files, compresses them with `zlib` into `${CMAKE_BINARY_DIR}/generated/embedded_game_data.cpp` (never touching the source tree), and links an in-memory VFS directly into `pal-linux` / `pal.exe` so no external `pal` folder is needed at runtime. **Do not redistribute binaries built with this option.**
- `-DPAL_CI_NO_GAME=ON`: Build the clean-room engine and synthetic test suite without local game files (`OFF` by default).
- `-DPAL_USE_CLANG=ON`: Auto-discover matching `clang` and `clang++` (unversioned first, then `clang-23` down to `clang-15`) when `CMAKE_C_COMPILER` / `CMAKE_CXX_COMPILER` are not explicitly set (`OFF` by default).
- `-DPAL_ENABLE_LTO=ON|OFF`: Enable Link-Time Optimization (defaults to `ON` on Clang non-`Debug` non-sanitizer non-coverage builds, `OFF` otherwise).
- `-DPAL_LTO_MODE=FULL|THIN`: Select Full LTO (`-flto`, default) or ThinLTO (`-flto=thin`) on Clang.
- `-DPAL_PGO_MODE=OFF|GENERATE|USE`: Select Clang LLVM IR PGO stage (`OFF` by default; controlled via `PAL_PGO_PROFILE_DIR` and `PAL_PGO_PROFILE_FILE`).
- `-DPAL_BOLT_RELOCS=ON|OFF`: Emit `-Wl,--emit-relocs` on `pal-linux` for `llvm-bolt` optimization (`OFF` by default).
- `-DPAL_ENABLE_AVX2=ON|OFF`: Compatibility toggle (`OFF` by default). AVX2 pixel kernels in `simd_blend.cpp` are always compiled on `x86_64` with runtime `__builtin_cpu_supports("avx2")` dispatch while omitting global `-mavx2` so binaries run on any baseline `x86_64` CPU.
- `-DPAL_WARNINGS_AS_ERRORS=ON`: Treat compiler warnings as errors (`-Werror`).
- `-DPAL_ENABLE_SANITIZERS=ON`: Instrument targets with AddressSanitizer + UndefinedBehaviorSanitizer (mutually exclusive with `PAL_ENABLE_TSAN`).
- `-DPAL_ENABLE_TSAN=ON`: Instrument targets with ThreadSanitizer (mutually exclusive with `PAL_ENABLE_SANITIZERS`).
- `-DPAL_ENABLE_COVERAGE=ON`: Instrument targets with Clang source-based code coverage (`-fprofile-instr-generate -fcoverage-mapping`).
- `-DPAL_STATIC=ON`: Portable static build linking SDL2, libx86emu, libpng, zlib, `libstdc++`, and `libgcc` statically from `PAL_STATIC_PREFIX` (`OFF` by default).
- `-DPAL_STATIC_PREFIX=<DIR>`: Prefix populated by `scripts/build_static_deps.sh`.

### Portable Static Linux Build (`pal-linux`)

Build `pal-linux` once and copy it to any `x86_64` Linux machine with a compatible glibc—no SDL2, libx86emu, libpng, zlib, or C++ runtime needs to be installed on the target machine, and no `RPATH` or `LD_LIBRARY_PATH` is used:

```bash
# Clang + Full-LTO + IR PGO (including libx86emu.a) + llvm-bolt portable static build:
./scripts/build_static.sh --clang-lto --pgo-bolt --clean --test \
  --game-dir /path/to/pal -DPAL_WARNINGS_AS_ERRORS=ON

# Single-stage Clang + Full-LTO portable static build:
./scripts/build_static.sh --clang-lto --test -DPAL_GAME_DIR=/path/to/pal   # or -DPAL_CI_NO_GAME=ON

# Default system compiler (GCC) portable static build:
./scripts/build_static.sh --test -DPAL_GAME_DIR=/path/to/pal
# => build-static/pal-linux, build-static/THIRD_PARTY_LICENSES.txt
```

`scripts/build_static_deps.sh` downloads SHA-256-verified upstream releases (`SDL2 2.30.12`, `libx86emu 3.5`, `libpng 1.6.59`, `zlib 1.3.2`) into `third_party/downloads/` and compiles them into static PIC archives (LLVM bitcode `.a` archives under `--clang-lto`). `scripts/verify_static_binary.sh` verifies glibc-only `DT_NEEDED`, zero `RPATH`/`RUNPATH`, and zero host path leaks. Display, GPU, and audio stacks (X11, Wayland, GLX/EGL, PulseAudio, PipeWire, ALSA) are `dlopen()`ed from the host at runtime by SDL2.

Redistributing a static binary redistributes the bundled components: ship [LICENSE](LICENSE) and `build-static/THIRD_PARTY_LICENSES.txt` alongside `pal-linux` (see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

### Portable Windows 11 Self-Contained Build (`pal.exe`)

Cross-compile (or natively build under MSYS2 MinGW-w64) a self-contained `x86_64` Windows 11 PE32+ executable (`pal.exe`) with **zero non-inbox DLL dependencies**—statically bundling `SDL2 2.30.12`, `libx86emu 3.5`, `libpng 1.6.59`, `zlib 1.3.2`, `libstdc++`, `libgcc`, and `libwinpthread`:

```bash
# One-command Clang + LLD Full-LTO Windows 11 static cross-build + portable .zip:
./scripts/build_win64_static.sh --clang-lto --clean --package-zip --test \
  -DPAL_GAME_DIR=/path/to/pal -DPAL_WARNINGS_AS_ERRORS=ON

# Engine-only / CI build without local game files (also supports --thin-lto or --gcc):
./scripts/build_win64_static.sh --clang-lto --test -DPAL_CI_NO_GAME=ON -DPAL_WARNINGS_AS_ERRORS=ON
# => build-win64/pal.exe, build-win64/THIRD_PARTY_LICENSES.txt, build-win64/pal-win64-portable.zip
```

- **Cross-Build Prerequisites & Rootless MinGW-w64 Bootstrap**: Install the Debian/Ubuntu cross-build packages listed in [Dependencies](#dependencies) (Linux `-dev` packages are not needed). If `/usr/x86_64-w64-mingw32` is not installed system-wide, `scripts/ensure_mingw64.sh` automatically unpacks Debian/Ubuntu's `mingw-w64-common`, `mingw-w64-x86-64-dev`, `gcc-mingw-w64-x86-64-posix`, and `g++-mingw-w64-x86-64-posix` (plus `binutils-mingw-w64-x86-64` under `--gcc`) archives into untracked `third_party/mingw64/`. Install optional `wine64` to run `pal_tests.exe` via `--test`.
- **Windows 11 Subsystem, Manifest & Security Hardening**:
  - `pal.exe` links as `IMAGE_SUBSYSTEM_WINDOWS_GUI` (no console flash when double-clicked in File Explorer) while attaching automatically to a parent `wt.exe` / PowerShell / `cmd.exe` console when run from a terminal.
  - Embeds `src/win32/pal.manifest` declaring `PerMonitorV2` DPI awareness and `<activeCodePage>UTF-8</activeCodePage>`, parses `CommandLineToArgvW` UTF-16 CLI arguments to UTF-8, and links with `HIGH_ENTROPY_VA`, `DYNAMIC_BASE`, `NX_COMPAT`, `--no-insert-timestamp`, and `16 MB` stack reserve.
  - `scripts/verify_win64_binary.sh` verifies PE32+ headers, `.rsrc` manifest, LLVM bitcode LTO archives, and COFF import tables (failing if any non-Windows DLL is imported).
- **Portable Windows 11 Folder Layout**: Extract `pal-win64-portable.zip` next to your original `pal\` directory and double-click `pal.exe`:
  ```text
  pal-win64\
  ├── pal.exe                   (Self-contained Windows 11 GUI runtime)
  ├── pal\                      (User-supplied original DOS PAL files; or PAL_GAME_DIR / --game-dir)
  ├── README-WINDOWS.txt
  ├── LICENSE
  ├── THIRD_PARTY_LICENSES.txt
  ├── README.md
  └── README.zh-TW.md
  ```

### Personal Single-File Standalone Build (No External `pal` Folder Needed)

To build a personal single-file `pal.exe` (Windows 11) or `pal-linux` (Linux) that embeds your own DOS files in memory—requiring no external `pal` directory at runtime—pass `--embed-game-dir /path/to/pal` (or `-DPAL_EMBED_GAME_DIR=/path/to/pal`):

```bash
# Windows 11 single-EXE personal build:
./scripts/build_win64_static.sh --clang-lto --clean --package-zip --test \
  --embed-game-dir /path/to/pal -DPAL_WARNINGS_AS_ERRORS=ON

# Linux portable static single-binary personal build:
./scripts/build_static.sh --clang-lto --clean --test \
  --embed-game-dir /path/to/pal -DPAL_WARNINGS_AS_ERRORS=ON
```

- At build time, `cmake/generate_embedded_vfs.py` verifies all official DOS files, compresses them with `zlib` into `${CMAKE_BINARY_DIR}/generated/embedded_game_data.cpp` with zero host path strings, and links them into `pal.exe` / `pal-linux` (`pal_tests` stays unembedded).
- Saves (`1.RPG`..`5.RPG`) persist automatically in `%LOCALAPPDATA%\PAL\saves` on Windows 11 or `$XDG_DATA_HOME/pal/saves` (`~/.local/share/pal/saves`) on Linux.
- **Personal Use Only**: Binaries compiled with `--embed-game-dir` embed your proprietary DOS game files and **must never be redistributed**.

## Running & Controls

```bash
./build/pal-linux --game-dir /path/to/pal
```

### In-Game Controls & Quality-of-Life Hotkeys

Native *Chinese Paladin* keyboard bindings are preserved by default so battle shortcuts (`A` Attack, `W` Throw, `S` Status, `E` Equip/Use, `R` Repeat, `F` Auto-Fight, `Q` Flee) continue to work identically to DOS:

| Input / Hotkey | Action |
| :--- | :--- |
| **Arrow Keys / Numpad** | Move / Navigate menus (add `--wasd` to also map `W/A/S/D` to arrows) |
| **`Space` / `Enter`** | Confirm / Talk / Search / Open battle menu |
| **`Esc` / `Alt`** | Cancel / Open system menu |
| **Native Battle Keys (`A`/`W`/`S`/`E`/`R`/`F`/`Q`)** | Original DOS PAL battle & menu shortcuts |
| **Mouse (`INT 33h`)** | Click-to-move / menu interaction in supported contexts |
| **SDL2 Gamepad** | D-Pad / Left Stick movement, `A` / `Start` Confirm (`Space`/`Enter`), `B` Menu/Cancel (`Esc`), `X`/`Y`/`LB`/`RB` Battle shortcuts (`R`/`E`/`A`/`F`), `Back` Cycle speed |
| **`F4`** | Cycle gameplay speed (`1x` / `2x` / `4x`; OPL2 FM / General MIDI music stays `1.0x`) |
| **Hold `Tab`** | `16x` Turbo fast-forward while held |
| **`F5`** | Cycle upscaler (`nearest` -> `sharp2x` -> `sharp4x` -> `scale2x` -> `xbr2x` -> `xbr4x`) |
| **`F7`** | Toggle display aspect ratio (`4:3` CRT <-> `16:10` square pixels) |
| **`F11` / `Alt+Enter`** | Toggle borderless desktop fullscreen |

### General CLI Options

All value-taking flags accept both `--flag <VALUE>` and `--flag=<VALUE>`:

- `--game-dir <DIR>`: Path to your original DOS `PAL` directory (also supported via `PAL_GAME_DIR`, or a `pal/` folder next to the executable).
- `--save-dir <DIR>`: Directory for `1.RPG`..`5.RPG` writes (default: `$XDG_DATA_HOME/pal/saves` / `~/.local/share/pal/saves` on Linux, `%LOCALAPPDATA%\PAL\saves` on Windows 11, keeping `--game-dir` read-only).
- `--load-save <PATH|N>`: Stage any `.rpg` save file—or numeric bookmark index `0..999` from `SAVES/<N>.rpg` (e.g., `0..50`)—as virtual `1.RPG` in `--save-dir` so you can load it immediately from the title screen.
- `--exe <NAME>`: Launch a specific DOS executable in `--game-dir` (default: `PAL!.EXE`).
- `--skip-intro`: Skip intro splash screens cleanly directly to the title screen.
- `--scale <nearest|sharp2x|sharp4x|scale2x|xbr2x|xbr4x>`: Choose initial pixel upscaler (`sharp4x` default).
- `--aspect <4:3|16:10>`: Choose display aspect ratio (`4:3` CRT default).
- `--no-scale-font`: Keep Big5 fonts and UI numbers crisp and unscaled (`1x` pixel-exact) while pixel-art scalers (`xbr4x`, `xbr2x`, `scale2x`) upscale surrounding graphics (**default**).
- `--scale-font`: Allow the active `--scale` upscaler to scale font and number pixels along with the rest of the frame.
- `--hd-font`: Enable the `4x` EPX/anti-aliased `WOR16.FON` / `WOR16.ASC` Big5 high-DPI font overlay.
- `--no-hd-font`: Backward-compatible alias for `--no-scale-font`.
- `--smooth-fade` / `--no-smooth-fade`: Enable (**default**) or disable 60–144 Hz 24-bit temporal VGA palette crossfades (automatically bypassed under `--deterministic`).
- `--window-scale <1..8>`: Choose initial window multiplier (`4` -> `1280x960` `4:3` default).
- `--speed <1|2|4>`: Choose initial gameplay speed multiplier (`1` default).
- `--music <opl|midi>`: Select background music engine (`opl` default plays `MUS.MKF` via YM3812 OPL2 FM; `midi` plays `MIDI.MKF` via Roland MPU-401 General MIDI, automatically warning and falling back to OPL2 FM if no valid `.sf2` SoundFont—and on Windows 11 no interactive `winmm.dll` MIDI device—is available).
- `--soundfont <PATH>`: Path to a SoundFont 2 (`.sf2`) bank for General MIDI synthesis (automatically implies `--music midi` unless `--music` was explicitly specified; fails fast with an error if the specified file is missing or invalid). When `--music midi` is used without `--soundfont`, OpenPal searches `PAL_SOUNDFONT`, `<exe_dir>` and `--game-dir` (`soundfont.sf2`, `default.sf2`, `gm.sf2`, `soundfonts/*.sf2`), user data directories (`$XDG_DATA_HOME/pal/soundfonts` or `~/.local/share/pal/soundfonts` on Linux; `%LOCALAPPDATA%\PAL\soundfonts` or `%APPDATA%\PAL\soundfonts` on Windows 11), standard Linux system SoundFonts (`/usr/share/sounds/sf2/...`, `/usr/share/soundfonts/...`), and Windows 11's interactive inbox `winmm.dll` (`MIDI_MAPPER`) fallback.
- `--music-vol <0..100>`: Background music volume percent for both OPL2 RIX and General MIDI (`100` default).
- `--sfx-vol <0..100>`: Sound Blaster VOC sound effects volume percent (`100` default).
- `--endings <canonical|branching|golden|linger|yueru|anu>`: Opt-in in-memory branching endings mode (case-insensitive; aliases: `original`/`1995`/`default` -> `canonical`, `branch`/`all` -> `branching`, `reunion`/`true` -> `golden`, `ling` -> `linger`). `canonical` (**default**) preserves 100% original 1995 endings. `branching` adds an in-game Saint Aunt hint, endgame relic checks—without all 6 Spirit Pearls, **Anu Miaojiang / Sword Immortal (`anu`)** and **Canonical 1995** are offered; collecting all 6 Spirit Pearls (Five Elemental Spirit Pearls + Holy Spirit Pearl) also unlocks **Zhao Ling'er Fairy Island (`linger`)**; also holding **36 extra Puppet Worms** remaining in inventory (in addition to the 36 turned in to Saint Aunt) unlocks **True Reunion / Golden (`golden`)** and **Lin Yueru Jianghu (`yueru`)** for all 5 routes—looping dialogue choices, and a playable Phase-2 Fused Water Beast final boss with defeat-rematch support. Direct route overrides (`golden`, `linger`, `yueru`, `anu`) bypass relic checks at the endgame climax (after defeating Baiyue) and launch directly into that route's playable Phase-2 boss battle and epilogue, strictly in memory without altering files on disk or breaking existing `.RPG` saves.
- `--wasd`: Map `W/A/S/D` to directional arrows (off by default to preserve native PAL battle keys).
- `--fullscreen` / `--windowed`: Start in borderless desktop fullscreen or windowed mode (`--windowed` default).
- `--no-mouse-warp`: Disable automatic host cursor snapping on DOS `INT 33h AX=0004h`.
- `--renderer <auto|gpu|cpu>`: Rendering backend (`auto` probes OpenGL 3.3 Core hardware GPU and falls back automatically to multi-threaded CPU/AVX2 + `SDL_Renderer` on software rasterizers or headless environments).
- `--threads <0..64>`: Shared worker pool size for CPU upscaling and glyph compositing (`0` = auto).
- `--headless-script <S>` & `--deterministic`: Run `;`-separated automation commands on SDL's `dummy` video driver and exit (end scripts with `quit`).
- `--profile-frames <TSV>`: Write per-frame emulation, upscale, upload, and present timings to a TSV file.

## CLI Cheats & Hacks (Launch-Time Only)

Cheats and hacks are configured **strictly via CLI flags and presets at launch time**—there is intentionally no in-game cheat menu, no in-game cheat hotkeys, and no HUD overlay.

### Cheat Presets (`--cheat-preset <NAME>`)

| Preset | Enabled Cheats |
| :--- | :--- |
| `story` | `--cheat-god`, `--cheat-no-encounters`, `--cheat-inf-cash` |
| `god` | `--cheat-god`, `--cheat-one-hit`, `--cheat-max-stats`, `--cheat-all-spells` |
| `rich` | `--cheat-inf-cash`, `--cheat-all-items`, `--cheat-inf-items` |
| `all` | All cheats enabled (`god`, `inf-hp`, `inf-mp`, `one-hit`, `inf-cash`, `max-stats`, `all-items`, `inf-items`, `all-spells`, `no-encounters`, `noclip`, `--cheat-xp-mult 5`, `--cheat-gold-mult 5`) |

### Individual Cheat Flags

| Flag | Effect |
| :--- | :--- |
| `--cheat-god` | Keeps all party members at full HP/MP every frame and clears poison/status ailments |
| `--cheat-inf-hp` | Keeps party HP refilled to MaxHP |
| `--cheat-inf-mp` | Keeps party MP refilled to MaxMP |
| `--cheat-one-hit` | Sets active battle enemies to 1 HP for instant kills |
| `--cheat-cash <N>` | Injects starting cash (`0..9999999`) |
| `--cheat-inf-cash` | Keeps cash topped up to `9,999,999` |
| `--cheat-max-stats` | Sets party Level to `99` and maximizes Attack, Magic, Defense, Dexterity, and Flee |
| `--cheat-all-items` | Stocks inventory with `99` of key consumables and items |
| `--cheat-inf-items` | Keeps owned item quantities at `>= 99` |
| `--cheat-all-spells` | Unlocks full spellbooks for all party heroes |
| `--cheat-no-encounters` | Zeros overworld enemy chase range to avoid random/chased battles |
| `--cheat-noclip` | Walk through walls/obstacles **only while holding `Left Shift`** (normal collision resumes when released) |
| `--cheat-xp-mult <1..100>` | Multiplies battle EXP gains (`1..100`) |
| `--cheat-gold-mult <1..100>` | Multiplies battle/quest gold gains (`1..100`) |

Examples:

```bash
# Story-focused playthrough with instant bookmark #15 loaded into save slot 1:
./build/pal-linux --game-dir /path/to/pal --load-save 15 --cheat-preset story

# Custom trainer run with Shift-gated noclip and 10x EXP:
./build/pal-linux --game-dir /path/to/pal --cheat-god --cheat-noclip --cheat-xp-mult 10 --skip-intro

# Branching endings (organic relic checks: Five Elemental + Holy Spirit Pearls
# + 36 extra Puppet Worms in inventory; or direct True Reunion / Golden Ending
# climax + Phase-2 boss preview from late-game bookmark #50):
./build/pal-linux --game-dir /path/to/pal --endings branching
./build/pal-linux --game-dir /path/to/pal --load-save 50 --endings golden
```

## License

OpenPal (`pal-linux` / `pal.exe`) is licensed under the **GNU General Public License v2.0 or later (`GPL-2.0-or-later`)**; see [LICENSE](LICENSE) for full terms and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for third-party components (`DBOPL` from DOSBox `GPL-2.0-or-later`, `TinySoundFont` `MIT`, `libx86emu` `HPND-sell-variant`, `SDL2` `Zlib`, `libpng` `libpng-2.0`, `zlib` `Zlib`).
