#!/usr/bin/env bash
set -euo pipefail

# One-command Windows 11 x86_64 self-contained static builder:
#   1. Ensures a local MinGW-w64 sysroot (third_party/mingw64/usr if not installed).
#   2. Builds pinned static Win64 dependencies (zlib 1.3.2, libpng 1.6.59,
#      libx86emu 3.5, SDL2 2.30.12) as LLVM bitcode archives (or COFF under --gcc).
#   3. Cross-compiles pal.exe (GUI + PerMonitorV2/UTF-8 manifest) and pal_tests.exe
#      with static C++/winpthread runtimes.
#   4. Strips unneeded symbol tables while keeping .rsrc (VERSIONINFO + RT_MANIFEST).
#   5. Verifies PE32+ headers, security flags, manifest, and zero non-inbox DLLs.
#   6. Generates THIRD_PARTY_LICENSES.txt and optional pal-win64-portable.zip.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
# shellcheck source=lib/common.sh
source "${SCRIPT_DIR}/lib/common.sh"

BUILD_DIR="${PAL_WIN64_BUILD_DIR:-${ROOT_DIR}/build-win64}"
JOBS="${PAL_STATIC_JOBS:-$(nproc)}"
PREFIX_OVERRIDE="${PAL_STATIC_PREFIX:-}"
MINGW_SYSROOT_OVERRIDE="${PAL_MINGW_SYSROOT:-}"

compiler_mode="clang-lto"
lto_mode="FULL"
clean_build=0
package_zip=0
run_tests=0
PAL_NO_GAME=0
PAL_GAME_DIR_VAL="${PAL_GAME_DIR:-}"
PAL_EMBED_GAME_DIR_VAL="${PAL_EMBED_GAME_DIR:-}"
cmake_args=()

usage() {
  cat << 'EOF'
Usage: build_win64_static.sh [options] [extra cmake configure args...]

Builds a self-contained Windows 11 x86_64 pal.exe binary.

Options:
  --clang-lto            Build static deps & PE32+ binary with Clang + LLD Full LTO (default)
  --thin-lto             Build static deps & PE32+ binary with Clang + LLD ThinLTO
  --gcc                  Build static deps & PE32+ binary with MinGW-w64 GCC (POSIX threads)
  --game-dir <DIR>       Path to original PAL DOS game directory (external BYOG, read-only)
  --embed-game-dir <DIR> Embed verified DOS PAL files into standalone pal.exe (personal use only)
  --no-game              Build without local game files (-DPAL_CI_NO_GAME=ON)
  --build-dir <DIR>      Build directory (default: PAL_WIN64_BUILD_DIR or ./build-win64)
  --prefix <DIR>         Static dependency prefix (overrides PAL_STATIC_PREFIX)
  --mingw-sysroot <DIR>  MinGW-w64 usr sysroot directory (overrides PAL_MINGW_SYSROOT)
  --clean                Remove the build directory before configuring
  --package-zip          Create <build-dir>/pal-win64-portable.zip
  --test                 Run ctest --output-on-failure after building
  -j, --jobs <N>         Parallel build jobs (default: PAL_STATIC_JOBS or nproc)
  -h, --help             Show this help message and exit
EOF
}

log() { echo "[win64-build] $*"; }
die() { echo "[win64-build] ERROR: $*" >&2; exit 1; }

while (( $# > 0 )); do
  case "$1" in
    --clang-lto)
      compiler_mode="clang-lto"
      lto_mode="FULL"
      shift
      ;;
    --thin-lto)
      compiler_mode="clang-lto"
      lto_mode="THIN"
      shift
      ;;
    --gcc)
      compiler_mode="gcc"
      shift
      ;;
    --game-dir)
      [[ $# -ge 2 ]] || { echo "error: --game-dir requires an argument" >&2; exit 2; }
      PAL_GAME_DIR_VAL="$2"
      shift 2
      ;;
    --game-dir=*)
      PAL_GAME_DIR_VAL="${1#*=}"
      shift
      ;;
    --embed-game-dir)
      [[ $# -ge 2 ]] || { echo "error: --embed-game-dir requires an argument" >&2; exit 2; }
      PAL_EMBED_GAME_DIR_VAL="$2"
      shift 2
      ;;
    --embed-game-dir=*)
      PAL_EMBED_GAME_DIR_VAL="${1#*=}"
      shift
      ;;
    --no-game)
      PAL_NO_GAME=1
      shift
      ;;
    --build-dir)
      [[ $# -ge 2 ]] || { echo "error: --build-dir requires an argument" >&2; exit 2; }
      BUILD_DIR="$2"
      shift 2
      ;;
    --build-dir=*)
      BUILD_DIR="${1#*=}"
      shift
      ;;
    --prefix)
      [[ $# -ge 2 ]] || { echo "error: --prefix requires an argument" >&2; exit 2; }
      PREFIX_OVERRIDE="$2"
      shift 2
      ;;
    --prefix=*)
      PREFIX_OVERRIDE="${1#*=}"
      shift
      ;;
    --mingw-sysroot)
      [[ $# -ge 2 ]] || { echo "error: --mingw-sysroot requires an argument" >&2; exit 2; }
      MINGW_SYSROOT_OVERRIDE="$2"
      shift 2
      ;;
    --mingw-sysroot=*)
      MINGW_SYSROOT_OVERRIDE="${1#*=}"
      shift
      ;;
    --clean)
      clean_build=1
      shift
      ;;
    --package-zip)
      package_zip=1
      shift
      ;;
    --test)
      run_tests=1
      shift
      ;;
    -j|--jobs)
      [[ $# -ge 2 ]] || { echo "error: $1 requires an argument" >&2; exit 2; }
      JOBS="$2"
      shift 2
      ;;
    --jobs=*)
      JOBS="${1#*=}"
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      cmake_args+=("$1")
      shift
      ;;
  esac
done

pal_reconcile_game_cmake_args

ensure_mode="clang"
if [[ "${compiler_mode}" == "gcc" ]]; then
  ensure_mode="gcc"
fi

ensure_mingw_args=(--mode "${ensure_mode}")
if [[ -n "${MINGW_SYSROOT_OVERRIDE}" ]]; then
  ensure_mingw_args+=(--sysroot "${MINGW_SYSROOT_OVERRIDE}")
fi
mingw_env="$("${SCRIPT_DIR}/ensure_mingw64.sh" "${ensure_mingw_args[@]}")"
eval "${mingw_env}"

if [[ "${compiler_mode}" == "gcc" ]]; then
  export PATH="${MINGW_SYSROOT_USR}/bin:${MINGW_SYSROOT_USR}/x86_64-w64-mingw32/bin:${PATH}"
fi

if [[ -n "${PREFIX_OVERRIDE}" ]]; then
  PREFIX="${PREFIX_OVERRIDE}"
elif [[ "${compiler_mode}" == "clang-lto" ]]; then
  if [[ "${lto_mode}" == "THIN" ]]; then
    PREFIX="${ROOT_DIR}/third_party/static-win64-clang-thinlto"
  else
    PREFIX="${ROOT_DIR}/third_party/static-win64-clang-lto"
  fi
else
  PREFIX="${ROOT_DIR}/third_party/static-win64-gcc"
fi

BUILD_DIR="$(pal_abspath "${BUILD_DIR}")"
PREFIX="$(pal_abspath "${PREFIX}")"

deps_mode_args=()
if [[ "${compiler_mode}" == "clang-lto" ]]; then
  if [[ "${lto_mode}" == "THIN" ]]; then
    deps_mode_args+=(--thin-lto)
  else
    deps_mode_args+=(--clang-lto)
  fi
  TOOLCHAIN_FILE="${ROOT_DIR}/cmake/toolchains/win64-clang-mingw.cmake"
  cmake_lto_args=(
    -DPAL_ENABLE_LTO=ON
    -DPAL_LTO_MODE="${lto_mode}"
  )
else
  deps_mode_args+=(--gcc)
  TOOLCHAIN_FILE="${ROOT_DIR}/cmake/toolchains/win64-gcc-mingw.cmake"
  cmake_lto_args=(
    -DPAL_ENABLE_LTO=OFF
  )
fi

PAL_STATIC_PREFIX="${PREFIX}" PAL_STATIC_JOBS="${JOBS}" \
  "${SCRIPT_DIR}/build_static_deps.sh" \
  --target win64 \
  --mingw-sysroot "${MINGW_SYSROOT_USR}" \
  --prefix "${PREFIX}" \
  --jobs "${JOBS}" \
  "${deps_mode_args[@]}"

if (( clean_build )); then
  rm -rf "${BUILD_DIR}"
fi

emulator_args=()
if command -v wine64 >/dev/null 2>&1; then
  emulator_args+=(-DCMAKE_CROSSCOMPILING_EMULATOR="$(command -v wine64)")
fi

log "Configuring Win64 static build in ${BUILD_DIR} (${compiler_mode})"
cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" \
  -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
  -DPAL_MINGW_SYSROOT="${MINGW_SYSROOT_USR}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DPAL_STATIC=ON \
  -DPAL_STATIC_PREFIX="${PREFIX}" \
  "${cmake_lto_args[@]}" \
  "${emulator_args[@]}" \
  "${cmake_args[@]}"

cmake --build "${BUILD_DIR}" -j "${JOBS}"

if STRIP_BIN="$(pal_find_strip_tool pe)"; then
  log "Stripping symbol and debug tables with ${STRIP_BIN} --strip-all"
  "${STRIP_BIN}" --strip-all "${BUILD_DIR}/pal.exe"
fi

verify_args=(
  --expect-gui "${BUILD_DIR}/pal.exe"
  --expect-manifest "${BUILD_DIR}/pal.exe"
)
if [[ "${compiler_mode}" == "clang-lto" ]]; then
  verify_args+=(
    --verify-lto
    --build-dir "${BUILD_DIR}"
    --static-prefix "${PREFIX}"
  )
fi

"${SCRIPT_DIR}/verify_win64_binary.sh" \
  "${verify_args[@]}" \
  "${BUILD_DIR}/pal.exe" \
  "${BUILD_DIR}/pal_tests.exe"

LICENSES_OUT="${BUILD_DIR}/THIRD_PARTY_LICENSES.txt"
pal_generate_third_party_licenses "${ROOT_DIR}" "${PREFIX}" "${LICENSES_OUT}" \
  "${MINGW_SYSROOT_USR}/share/doc/mingw-w64-common/copyright" \
  "${MINGW_SYSROOT_USR}/share/doc/mingw-w64-x86-64-dev/copyright" \
  "${MINGW_SYSROOT_USR}/share/doc/gcc-mingw-w64-base/copyright"

if (( package_zip )); then
  README_WIN="${BUILD_DIR}/README-WINDOWS.txt"
  if (( ! PAL_NO_GAME )) && [[ -n "${PAL_EMBED_GAME_DIR_VAL}" ]]; then
    cat > "${README_WIN}" << 'WINEOF'
OpenPal - Native Windows 11 x86_64 (Personal Standalone Single-EXE Build)
=========================================================================

IMPORTANT PERSONAL-USE NOTICE:
  This pal.exe was locally built with --embed-game-dir and embeds your own
  original DOS game files in memory. It is strictly for your personal local
  use — DO NOT redistribute pal.exe.

Quick Start (Windows Explorer Double-Click):
--------------------------------------------
1. Copy pal.exe (or extract this folder) anywhere on your PC.
2. Double-click pal.exe to play — no external PAL folder is needed!
   - Saves (1.RPG..5.RPG) are stored automatically in %LOCALAPPDATA%\PAL\saves.

Command-Line Options (PowerShell / cmd.exe):
--------------------------------------------
  .\pal.exe --music midi --soundfont C:\path\to\gm.sf2
  .\pal.exe --music midi                  # uses soundfont.sf2 beside pal.exe or WinMM fallback
  .\pal.exe --cheat-preset story
  .\pal.exe --load-save C:\path\to\15.rpg
  .\pal.exe --save-dir C:\path\to\saves
  .\pal.exe --help
WINEOF
  else
    cat > "${README_WIN}" << 'WINEOF'
OpenPal - Native Windows 11 x86_64 (Self-Contained Portable Build)
==================================================================

Quick Start (Windows Explorer Double-Click):
--------------------------------------------
1. Extract this folder anywhere on your PC.
2. Copy your original 1995 Traditional Chinese DOS PAL game folder next to
   pal.exe as a folder named "pal" (so that "pal\PAL!.EXE" and "pal\SSS.MKF"
   exist beside pal.exe):

     <folder>\
       pal.exe
       pal\               <-- original DOS PAL game files (read-only)

   Saves (1.RPG..5.RPG) are isolated automatically in %LOCALAPPDATA%\PAL\saves.
   Optional: place a SoundFont 2 bank as "soundfont.sf2" beside pal.exe and run
   with --music midi (or rely on Windows 11's inbox winmm.dll MIDI fallback).
3. Double-click pal.exe to play!

Command-Line Options (PowerShell / cmd.exe):
--------------------------------------------
  .\pal.exe --game-dir C:\path\to\pal
  .\pal.exe --game-dir C:\path\to\pal --music midi --soundfont C:\path\to\gm.sf2
  .\pal.exe --game-dir C:\path\to\pal --cheat-preset story
  .\pal.exe --game-dir C:\path\to\pal --load-save 15 --cheat-god --cheat-noclip
  .\pal.exe --help
WINEOF
  fi

  ZIP_OUT="${BUILD_DIR}/pal-win64-portable.zip"
  ZIP_ARGS=(
    "${BUILD_DIR}/pal.exe"
    "${README_WIN}"
    "${ROOT_DIR}/LICENSE"
    "${LICENSES_OUT}"
  )
  if [[ -f "${ROOT_DIR}/README.md" ]]; then
    ZIP_ARGS+=("${ROOT_DIR}/README.md")
  fi
  if [[ -f "${ROOT_DIR}/README.zh-TW.md" ]]; then
    ZIP_ARGS+=("${ROOT_DIR}/README.zh-TW.md")
  fi
  python3 -B - "${ZIP_OUT}" "${ZIP_ARGS[@]}" << 'PYEOF'
import os
import sys
import zipfile

zip_path = sys.argv[1]
files = sorted(sys.argv[2:], key=lambda p: os.path.basename(p))
with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
    for fpath in files:
        zi = zipfile.ZipInfo(filename=os.path.basename(fpath), date_time=(2020, 1, 1, 0, 0, 0))
        zi.compress_type = zipfile.ZIP_DEFLATED
        zi.create_system = 0
        zi.external_attr = 0o644 << 16
        with open(fpath, "rb") as rf:
            zf.writestr(zi, rf.read(), compress_type=zipfile.ZIP_DEFLATED, compresslevel=9)
print(f"[win64-build] Packaged {zip_path} ({os.path.getsize(zip_path)} bytes)")
PYEOF
fi

if (( run_tests )); then
  ctest --test-dir "${BUILD_DIR}" --output-on-failure
fi

log "Portable Windows 11 x86_64 binary: ${BUILD_DIR}/pal.exe"
log "Ship together with: ${ROOT_DIR}/LICENSE ${LICENSES_OUT}"
