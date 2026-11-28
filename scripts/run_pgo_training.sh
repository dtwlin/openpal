#!/usr/bin/env bash
set -euo pipefail

# Deterministic training workload driver for LLVM IR PGO (--mode pgo) and
# llvm-bolt binary instrumentation (--mode bolt).
#
# Always isolates DOS writes into a temporary --save-dir (cleaned on exit) so
# --game-dir remains strictly read-only.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

MODE="pgo"
BUILD_DIR=""
PAL_BIN=""
TESTS_BIN=""
GAME_DIR="${PAL_GAME_DIR:-}"
NO_GAME=0
PROFILE_DIR=""

usage() {
  cat << 'EOF'
Usage: run_pgo_training.sh [options]

Runs deterministic training workloads for Clang IR PGO or llvm-bolt.

Options:
  --mode <pgo|bolt>       Training mode (default: pgo)
  --build-dir <DIR>       Build directory for default binary paths
  --pal-bin <FILE>        Path to pal-linux (or pal-linux.inst in bolt mode)
  --tests-bin <FILE>      Path to pal_tests
  --game-dir <DIR>        Path to original PAL DOS game directory (read-only)
  --no-game               Force synthetic no-game fallback workload
  --profile-dir <DIR>     Output directory for .profraw files in --mode pgo
  -h, --help              Show this help message and exit
EOF
}

log() { echo "[pgo-train:${MODE}] $*"; }
die() { echo "[pgo-train:${MODE}] ERROR: $*" >&2; exit 1; }

while (( $# > 0 )); do
  case "$1" in
    --mode)
      [[ $# -ge 2 ]] || die "--mode requires an argument"
      MODE="$2"
      shift 2
      ;;
    --mode=*)
      MODE="${1#*=}"
      shift
      ;;
    --build-dir)
      [[ $# -ge 2 ]] || die "--build-dir requires an argument"
      BUILD_DIR="$2"
      shift 2
      ;;
    --build-dir=*)
      BUILD_DIR="${1#*=}"
      shift
      ;;
    --pal-bin)
      [[ $# -ge 2 ]] || die "--pal-bin requires an argument"
      PAL_BIN="$2"
      shift 2
      ;;
    --pal-bin=*)
      PAL_BIN="${1#*=}"
      shift
      ;;
    --tests-bin)
      [[ $# -ge 2 ]] || die "--tests-bin requires an argument"
      TESTS_BIN="$2"
      shift 2
      ;;
    --tests-bin=*)
      TESTS_BIN="${1#*=}"
      shift
      ;;
    --game-dir)
      [[ $# -ge 2 ]] || die "--game-dir requires an argument"
      GAME_DIR="$2"
      shift 2
      ;;
    --game-dir=*)
      GAME_DIR="${1#*=}"
      shift
      ;;
    --no-game)
      NO_GAME=1
      shift
      ;;
    --profile-dir)
      [[ $# -ge 2 ]] || die "--profile-dir requires an argument"
      PROFILE_DIR="$2"
      shift 2
      ;;
    --profile-dir=*)
      PROFILE_DIR="${1#*=}"
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      die "unknown argument '$1'"
      ;;
  esac
done

case "${MODE}" in
  pgo|bolt) ;;
  *) die "invalid --mode '${MODE}' (expected pgo or bolt)" ;;
esac

if [[ -n "${BUILD_DIR}" ]]; then
  [[ -n "${PAL_BIN}" ]] || PAL_BIN="${BUILD_DIR}/pal-linux"
  [[ -n "${TESTS_BIN}" ]] || TESTS_BIN="${BUILD_DIR}/pal_tests"
  [[ -n "${PROFILE_DIR}" ]] || PROFILE_DIR="${BUILD_DIR}/pgo_raw"
  if [[ -z "${GAME_DIR}" && -f "${BUILD_DIR}/pal_game_dir.txt" ]]; then
    GAME_DIR="$(head -n 1 "${BUILD_DIR}/pal_game_dir.txt" | tr -d '\r\n')"
  fi
fi

[[ -n "${PAL_BIN}" && -x "${PAL_BIN}" ]] || die "pal-linux binary not executable: '${PAL_BIN}'"

if [[ "${MODE}" == "pgo" ]]; then
  [[ -n "${PROFILE_DIR}" ]] || die "--profile-dir (or --build-dir) is required in --mode pgo"
  [[ -n "${TESTS_BIN}" && -x "${TESTS_BIN}" ]] ||
    die "pal_tests binary not executable: '${TESTS_BIN}'"
  mkdir -p "${PROFILE_DIR}"
  export LLVM_PROFILE_FILE="${PROFILE_DIR}/pal_%p_%m.profraw"
fi

extra_ld_paths=()
for tp_lib in "${ROOT_DIR}/third_party/sdl2_dev/lib" "${ROOT_DIR}/third_party/x86emu/lib"; do
  if [[ -d "${tp_lib}" ]]; then
    extra_ld_paths+=("${tp_lib}")
  fi
done
if (( ${#extra_ld_paths[@]} > 0 )); then
  joined_ld="$(IFS=:; echo "${extra_ld_paths[*]}")"
  export LD_LIBRARY_PATH="${joined_ld}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
fi

TMP_SAVE_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_SAVE_DIR}"' EXIT

has_pal_exe() {
  local dir="$1"
  [[ -n "${dir}" && -d "${dir}" ]] || return 1
  python3 - "${dir}" << 'PYEOF'
import os, sys
for fn in os.listdir(sys.argv[1]):
    if fn.upper() in ("PAL!.EXE", "PAL.EXE", "PALS!.EXE", "PALS.EXE") and os.path.isfile(os.path.join(sys.argv[1], fn)):
        sys.exit(0)
sys.exit(1)
PYEOF
}

if (( ! NO_GAME )) && has_pal_exe "${GAME_DIR}"; then
  # Run 1: Boot PAL!.EXE -> title bamboo scroll -> New Game opening dialog
  # (exercises PKLITE+EXEPACK unpack, x86emu_run, OPL2 RIX, SB VOC, xBR4x, 4x Big5 font)
  NEWGAME_SCRIPT="frames:120;key:space;frames:340;key:space;frames:120;key:space;frames:240;key:space;frames:120;stats;quit"
  for scale_mode in sharp4x xbr4x xbr2x; do
    log "Run 1 (${scale_mode}): Deterministic PAL!.EXE New Game replay (x86emu + DBOPL + 4x Big5 + ${scale_mode})"
    timeout 120s "${PAL_BIN}" \
      --deterministic --skip-intro \
      --game-dir "${GAME_DIR}" \
      --save-dir "${TMP_SAVE_DIR}" \
      --scale "${scale_mode}" \
      --headless-script "${NEWGAME_SCRIPT}"
  done

  # Run 2: Bookmark save load (if SAVES/15.rpg exists) -> overworld movement + status menu + cheats
  if [[ -f "${GAME_DIR}/SAVES/15.rpg" || -f "${GAME_DIR}/SAVES/15.RPG" ]]; then
    SAVE_SCRIPT="frames:120;key:space;frames:340;key:down;frames:30;key:space;frames:60;key:space;frames:180;hold:up:30;hold:right:30;key:esc;frames:40;key:space;frames:40;stats;quit"
    log "Run 2 (xbr4x + bookmark 15 + cheats): Overworld & status menu replay"
    timeout 120s "${PAL_BIN}" \
      --deterministic --skip-intro \
      --game-dir "${GAME_DIR}" \
      --save-dir "${TMP_SAVE_DIR}" \
      --load-save 15 \
      --cheat-preset story \
      --scale xbr4x \
      --headless-script "${SAVE_SCRIPT}"
  fi

  if [[ "${MODE}" == "pgo" ]]; then
    log "Run 3: Synthetic conformance test suite (pal_tests + pal-linux --help)"
    timeout 120s "${TESTS_BIN}" >/dev/null
    timeout 15s "${PAL_BIN}" --help >/dev/null
  fi
else
  log "Running synthetic no-game fallback training workload"
  if [[ "${MODE}" == "pgo" ]]; then
    timeout 120s "${TESTS_BIN}" >/dev/null
    timeout 15s "${PAL_BIN}" --help >/dev/null
  else
    timeout 30s "${PAL_BIN}" --help >/dev/null
  fi
fi

log "Training completed."
