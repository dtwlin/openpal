#!/usr/bin/env bash
set -euo pipefail

# Configures and builds pal-linux and pal_tests using Clang with Link-Time
# Optimization (Full LTO by default, or ThinLTO with --thin), plus optional
# two-stage LLVM IR PGO (--pgo) and post-link llvm-bolt (--bolt).

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
# shellcheck source=lib/common.sh
source "${SCRIPT_DIR}/lib/common.sh"

BUILD_DIR="${PAL_BUILD_DIR:-${ROOT_DIR}/build}"
JOBS="${PAL_JOBS:-$(nproc)}"
LTO_MODE="FULL"
USE_PGO=0
USE_BOLT=0
EMIT_BOLT_RELOCS=0
CLEAN_BUILD=0
RUN_TESTS=0
PAL_NO_GAME=0
PAL_GAME_DIR_VAL="${PAL_GAME_DIR:-}"
PAL_EMBED_GAME_DIR_VAL="${PAL_EMBED_GAME_DIR:-}"
cmake_args=()

usage() {
  cat << 'EOF'
Usage: build_clang_lto.sh [options] [extra cmake configure args...]

Configures and builds pal-linux and pal_tests with Clang + LTO, with optional
LLVM IR Profile-Guided Optimization (--pgo) and llvm-bolt (--bolt).

Options:
  --build-dir <DIR>      Build directory (default: PAL_BUILD_DIR or ./build)
  --thin                 Use Clang ThinLTO (PAL_LTO_MODE=THIN)
  --full                 Use Clang Full LTO (PAL_LTO_MODE=FULL, default)
  --pgo                  Enable 2-stage LLVM IR Profile-Guided Optimization
  --bolt                 Enable post-link llvm-bolt optimization on pal-linux
  --pgo-bolt             Enable both LLVM IR PGO and post-link llvm-bolt
  --bolt-relocs          Emit -Wl,--emit-relocs without running llvm-bolt
  --game-dir <DIR>       Path to original PAL DOS game directory (external BYOG, read-only)
  --embed-game-dir <DIR> Embed verified DOS PAL files into standalone pal-linux (personal use only)
  --no-game              Build and train using synthetic suites without game files
  --clean                Remove the build directory before configuring
  --test                 Run ctest --output-on-failure after building
  -j, --jobs <N>         Parallel build jobs (default: PAL_JOBS or nproc)
  -h, --help             Show this help message and exit
EOF
}

log() { echo "[clang-lto] $*"; }
die() { echo "[clang-lto] ERROR: $*" >&2; exit 1; }

while (( $# > 0 )); do
  case "$1" in
    --build-dir)
      [[ $# -ge 2 ]] || { echo "error: --build-dir requires an argument" >&2; exit 2; }
      BUILD_DIR="$2"
      shift 2
      ;;
    --build-dir=*)
      BUILD_DIR="${1#*=}"
      shift
      ;;
    --thin)
      LTO_MODE="THIN"
      shift
      ;;
    --full)
      LTO_MODE="FULL"
      shift
      ;;
    --pgo)
      USE_PGO=1
      shift
      ;;
    --bolt)
      USE_BOLT=1
      shift
      ;;
    --pgo-bolt)
      USE_PGO=1
      USE_BOLT=1
      shift
      ;;
    --bolt-relocs)
      EMIT_BOLT_RELOCS=1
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
    --clean)
      CLEAN_BUILD=1
      shift
      ;;
    --test)
      RUN_TESTS=1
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
BUILD_DIR="$(pal_abspath "${BUILD_DIR}")"

if (( CLEAN_BUILD )); then
  rm -rf "${BUILD_DIR}"
fi

BOLT_RELOCS_FLAG="OFF"
if (( USE_BOLT || EMIT_BOLT_RELOCS )); then
  BOLT_RELOCS_FLAG="ON"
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
BOLT_WORK="${BUILD_DIR}/bolt_work"

if (( USE_PGO )); then
  log "Stage 1/2: Configuring & building IR PGO instrumented binaries (-fprofile-generate)"
  rm -rf "${PGO_RAW_DIR}" "${PROFDATA_FILE}"
  cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DPAL_USE_CLANG=ON \
    -DPAL_ENABLE_LTO=ON \
    -DPAL_LTO_MODE="${LTO_MODE}" \
    -DPAL_PGO_MODE=GENERATE \
    -DPAL_PGO_PROFILE_DIR="${PGO_RAW_DIR}" \
    -DPAL_BOLT_RELOCS=OFF \
    "${cmake_args[@]}"
  cmake --build "${BUILD_DIR}" -j "${JOBS}"

  "${SCRIPT_DIR}/run_pgo_training.sh" --mode pgo --profile-dir "${PGO_RAW_DIR}" "${train_args[@]}"
  pal_merge_pgo_profiles "${BUILD_DIR}" "${PGO_RAW_DIR}" "${PROFDATA_FILE}"

  log "Stage 2/2: Reconfiguring & building PGO-optimized binaries (-fprofile-use)"
  cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DPAL_USE_CLANG=ON \
    -DPAL_ENABLE_LTO=ON \
    -DPAL_LTO_MODE="${LTO_MODE}" \
    -DPAL_PGO_MODE=USE \
    -DPAL_PGO_PROFILE_FILE="${PROFDATA_FILE}" \
    -DPAL_BOLT_RELOCS="${BOLT_RELOCS_FLAG}" \
    "${cmake_args[@]}"
  cmake --build "${BUILD_DIR}" --clean-first -j "${JOBS}"
else
  cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DPAL_USE_CLANG=ON \
    -DPAL_ENABLE_LTO=ON \
    -DPAL_LTO_MODE="${LTO_MODE}" \
    -DPAL_PGO_MODE=OFF \
    -DPAL_BOLT_RELOCS="${BOLT_RELOCS_FLAG}" \
    "${cmake_args[@]}"
  if (( USE_BOLT )); then
    rm -f "${BUILD_DIR}/pal-linux"
  fi
  cmake --build "${BUILD_DIR}" -j "${JOBS}"
fi

if (( USE_BOLT )); then
  pal_run_bolt_pipeline "${SCRIPT_DIR}" "${BUILD_DIR}" "${BOLT_WORK}" "pal-linux" "${train_args[@]}"
fi

STRIP_ELF_BIN="$(pal_find_strip_tool elf)" || die "neither llvm-strip nor strip found in PATH"
"${STRIP_ELF_BIN}" --strip-unneeded \
  --remove-section=.note.bolt_info \
  --remove-section=.comment \
  "${BUILD_DIR}/pal-linux"

verify_args=(--build-dir "${BUILD_DIR}")
(( USE_PGO )) && verify_args+=(--verify-pgo "${PROFDATA_FILE}")
(( USE_BOLT )) && verify_args+=(--verify-bolt "${BOLT_WORK}/bolt.log")

"${SCRIPT_DIR}/verify_clang_lto.sh" "${verify_args[@]}" \
  "${BUILD_DIR}/pal-linux" \
  "${BUILD_DIR}/pal_tests"

if (( RUN_TESTS )); then
  ctest --test-dir "${BUILD_DIR}" --output-on-failure
fi

mode_desc="${LTO_MODE}"
(( USE_PGO )) && mode_desc+="+PGO"
(( USE_BOLT )) && mode_desc+="+BOLT"
log "Built (${mode_desc}): ${BUILD_DIR}/pal-linux"
