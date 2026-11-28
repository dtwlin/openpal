#!/usr/bin/env bash
set -euo pipefail

# One-command portable Linux build: builds pinned static dependencies, then
# configures and builds build-static/ with PAL_STATIC=ON (plus optional Clang
# Full/Thin LTO, two-stage LLVM IR PGO including libx86emu.a, and post-link
# llvm-bolt) and verifies glibc-only portability.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
# shellcheck source=lib/common.sh
source "${SCRIPT_DIR}/lib/common.sh"

BUILD_DIR="${PAL_STATIC_BUILD_DIR:-${ROOT_DIR}/build-static}"
JOBS="${PAL_STATIC_JOBS:-$(nproc)}"
PREFIX_OVERRIDE="${PAL_STATIC_PREFIX:-}"

use_clang=0
use_lto=0
lto_mode="FULL"
use_pgo=0
use_bolt=0
emit_bolt_relocs=0
clean_build=0
run_tests=0
PAL_NO_GAME=0
PAL_GAME_DIR_VAL="${PAL_GAME_DIR:-}"
PAL_EMBED_GAME_DIR_VAL="${PAL_EMBED_GAME_DIR:-}"
deps_args=()
cmake_args=()

usage() {
  cat << 'EOF'
Usage: build_static.sh [options] [extra cmake configure args...]

Builds a self-contained portable pal-linux binary (glibc-only dynamic deps).

Options:
  --clang-lto            Build static deps & binary with Clang + Full LTO
  --thin-lto             Build static deps & binary with Clang + ThinLTO
  --lto                  Enable LTO (GCC -flto=auto unless --clang-lto is also set)
  --pgo                  Enable 2-stage LLVM IR PGO (implies --clang-lto; instruments libx86emu.a)
  --bolt                 Enable post-link llvm-bolt optimization (implies --clang-lto)
  --pgo-bolt             Enable both LLVM IR PGO and post-link llvm-bolt (implies --clang-lto)
  --bolt-relocs          Emit -Wl,--emit-relocs without running llvm-bolt (implies --clang-lto)
  --game-dir <DIR>       Path to original PAL DOS game directory (external BYOG, read-only)
  --embed-game-dir <DIR> Embed verified DOS PAL files into standalone pal-linux (personal use only)
  --no-game              Build and train using synthetic suites without game files
  --build-dir <DIR>      Build directory (default: PAL_STATIC_BUILD_DIR or ./build-static)
  --prefix <DIR>         Static dependency prefix (overrides PAL_STATIC_PREFIX)
  --clean                Remove the build directory before configuring
  --test                 Run ctest --output-on-failure after building
  -j, --jobs <N>         Parallel build jobs (default: PAL_STATIC_JOBS or nproc)
  -h, --help             Show this help message and exit
EOF
}

log() { echo "[static-build] $*"; }
die() { echo "[static-build] ERROR: $*" >&2; exit 1; }

while (( $# > 0 )); do
  case "$1" in
    --clang-lto)
      use_clang=1
      use_lto=1
      shift
      ;;
    --thin-lto)
      use_clang=1
      use_lto=1
      lto_mode="THIN"
      shift
      ;;
    --lto)
      use_lto=1
      shift
      ;;
    --pgo)
      use_pgo=1
      use_clang=1
      use_lto=1
      shift
      ;;
    --bolt)
      use_bolt=1
      use_clang=1
      use_lto=1
      shift
      ;;
    --pgo-bolt)
      use_pgo=1
      use_bolt=1
      use_clang=1
      use_lto=1
      shift
      ;;
    --bolt-relocs)
      emit_bolt_relocs=1
      use_clang=1
      use_lto=1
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
    --clean)
      clean_build=1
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

if [[ -n "${PREFIX_OVERRIDE}" ]]; then
  PREFIX="${PREFIX_OVERRIDE}"
elif (( use_clang )); then
  if [[ "${lto_mode}" == "THIN" ]]; then
    PREFIX="${ROOT_DIR}/third_party/static-clang-thinlto"
  else
    PREFIX="${ROOT_DIR}/third_party/static-clang-lto"
  fi
elif (( use_lto )); then
  PREFIX="${ROOT_DIR}/third_party/static-gcc-lto"
else
  PREFIX="${ROOT_DIR}/third_party/static"
fi

BUILD_DIR="$(pal_abspath "${BUILD_DIR}")"
PREFIX="$(pal_abspath "${PREFIX}")"

if (( use_clang )); then
  if [[ "${lto_mode}" == "THIN" ]]; then
    deps_args+=(--thin-lto)
  else
    deps_args+=(--clang-lto)
  fi
  cmake_toolchain_args=(
    -DPAL_USE_CLANG=ON
    -DPAL_ENABLE_LTO=ON
    -DPAL_LTO_MODE="${lto_mode}"
  )
elif (( use_lto )); then
  deps_args+=(--lto)
  cmake_toolchain_args=(
    -DPAL_ENABLE_LTO=ON
  )
else
  cmake_toolchain_args=()
fi

PAL_STATIC_PREFIX="${PREFIX}" PAL_STATIC_JOBS="${JOBS}" \
  "${SCRIPT_DIR}/build_static_deps.sh" --prefix "${PREFIX}" --jobs "${JOBS}" "${deps_args[@]}"

if (( clean_build )); then
  rm -rf "${BUILD_DIR}"
fi

bolt_relocs_flag="OFF"
if (( use_bolt || emit_bolt_relocs )); then
  bolt_relocs_flag="ON"
fi

train_args=(--build-dir "${BUILD_DIR}")
if (( PAL_NO_GAME )); then
  train_args+=(--no-game)
else
  if [[ -n "${PAL_GAME_DIR_VAL}" ]]; then
    train_args+=(--game-dir "${PAL_GAME_DIR_VAL}")
  elif [[ -n "${PAL_EMBED_GAME_DIR_VAL}" ]]; then
    train_args+=(--game-dir "${PAL_EMBED_GAME_DIR_VAL}")
  fi
fi

PGO_RAW_DIR="${BUILD_DIR}/pgo_raw"
PROFDATA_FILE="${BUILD_DIR}/pal.profdata"
PGO_X86EMU_DIR="${BUILD_DIR}/pgo_x86emu"
X86EMU_GEN_LIB="${PGO_X86EMU_DIR}/libx86emu_gen.a"
X86EMU_USE_LIB="${PGO_X86EMU_DIR}/libx86emu_use.a"
BOLT_WORK="${BUILD_DIR}/bolt_work"

if (( use_pgo )); then
  log "Stage 1/2: Building PGO-instrumented libx86emu.a & binaries (-fprofile-generate)"
  rm -rf "${PGO_RAW_DIR}" "${PROFDATA_FILE}" "${PGO_X86EMU_DIR}"
  mkdir -p "${PGO_RAW_DIR}" "${PGO_X86EMU_DIR}"

  PAL_STATIC_PREFIX="${PREFIX}" PAL_STATIC_JOBS="${JOBS}" \
    "${SCRIPT_DIR}/build_static_deps.sh" --prefix "${PREFIX}" --jobs "${JOBS}" "${deps_args[@]}" \
    --only-x86emu \
    --extra-cflags "-fprofile-generate=${PGO_RAW_DIR}" \
    --output-lib "${X86EMU_GEN_LIB}"

  cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DPAL_STATIC=ON \
    -DPAL_STATIC_PREFIX="${PREFIX}" \
    "${cmake_toolchain_args[@]}" \
    -DPAL_PGO_MODE=GENERATE \
    -DPAL_PGO_PROFILE_DIR="${PGO_RAW_DIR}" \
    -DPAL_PGO_X86EMU_LIB="${X86EMU_GEN_LIB}" \
    -DPAL_BOLT_RELOCS=OFF \
    "${cmake_args[@]}"
  cmake --build "${BUILD_DIR}" -j "${JOBS}"

  "${SCRIPT_DIR}/run_pgo_training.sh" --mode pgo --profile-dir "${PGO_RAW_DIR}" "${train_args[@]}"
  pal_merge_pgo_profiles "${BUILD_DIR}" "${PGO_RAW_DIR}" "${PROFDATA_FILE}"

  log "Stage 2/2: Building PGO-optimized libx86emu.a & binaries (-fprofile-use)"
  PAL_STATIC_PREFIX="${PREFIX}" PAL_STATIC_JOBS="${JOBS}" \
    "${SCRIPT_DIR}/build_static_deps.sh" --prefix "${PREFIX}" --jobs "${JOBS}" "${deps_args[@]}" \
    --only-x86emu \
    --extra-cflags "-fprofile-use=${PROFDATA_FILE} -Wno-backend-plugin -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date" \
    --output-lib "${X86EMU_USE_LIB}"

  cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DPAL_STATIC=ON \
    -DPAL_STATIC_PREFIX="${PREFIX}" \
    "${cmake_toolchain_args[@]}" \
    -DPAL_PGO_MODE=USE \
    -DPAL_PGO_PROFILE_FILE="${PROFDATA_FILE}" \
    -DPAL_PGO_X86EMU_LIB="${X86EMU_USE_LIB}" \
    -DPAL_BOLT_RELOCS="${bolt_relocs_flag}" \
    "${cmake_args[@]}"
  cmake --build "${BUILD_DIR}" --clean-first -j "${JOBS}"
else
  cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DPAL_STATIC=ON \
    -DPAL_STATIC_PREFIX="${PREFIX}" \
    "${cmake_toolchain_args[@]}" \
    -DPAL_PGO_MODE=OFF \
    -DPAL_PGO_X86EMU_LIB="" \
    -DPAL_BOLT_RELOCS="${bolt_relocs_flag}" \
    "${cmake_args[@]}"
  if (( use_bolt )); then
    rm -f "${BUILD_DIR}/pal-linux"
  fi
  cmake --build "${BUILD_DIR}" -j "${JOBS}"
fi

if (( use_bolt )); then
  pal_run_bolt_pipeline "${SCRIPT_DIR}" "${BUILD_DIR}" "${BOLT_WORK}" "static pal-linux" "${train_args[@]}"
fi

STRIP_ELF_BIN="$(pal_find_strip_tool elf)" || die "neither llvm-strip nor strip found in PATH"
"${STRIP_ELF_BIN}" --strip-unneeded \
  --remove-section=.note.bolt_info \
  --remove-section=.comment \
  "${BUILD_DIR}/pal-linux"

"${SCRIPT_DIR}/verify_static_binary.sh" "${BUILD_DIR}/pal-linux"

if (( use_clang )); then
  lto_verify_args=(
    --build-dir "${BUILD_DIR}"
    --static-prefix "${PREFIX}"
    --require-bitcode-x86emu
  )
  (( use_pgo )) && lto_verify_args+=(--x86emu-lib "${X86EMU_USE_LIB}" --verify-pgo "${PROFDATA_FILE}")
  (( use_bolt )) && lto_verify_args+=(--verify-bolt "${BOLT_WORK}/bolt.log")

  "${SCRIPT_DIR}/verify_clang_lto.sh" \
    "${lto_verify_args[@]}" \
    "${BUILD_DIR}/pal-linux" "${BUILD_DIR}/pal_tests"
fi

LICENSES_OUT="${BUILD_DIR}/THIRD_PARTY_LICENSES.txt"
pal_generate_third_party_licenses "${ROOT_DIR}" "${PREFIX}" "${LICENSES_OUT}"

if (( run_tests )); then
  ctest --test-dir "${BUILD_DIR}" --output-on-failure
fi

log "Portable binary: ${BUILD_DIR}/pal-linux"
log "Ship together with: ${ROOT_DIR}/LICENSE ${LICENSES_OUT}"
