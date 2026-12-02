#!/usr/bin/env bash
set -euo pipefail

# End-to-end subprocess CLI contract tests for `pal-linux`.
# Uses only synthetic temporary directories (runnable under -DPAL_CI_NO_GAME=ON
# with zero proprietary game files).

if [[ $# -lt 1 ]]; then
  echo "usage: $0 <pal-linux-bin>" >&2
  exit 2
fi

RUNTIME_BIN="$1"

WORK_DIR="$(mktemp -d)"
cleanup() {
  rm -rf "${WORK_DIR}"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

mkdir -p "${WORK_DIR}/home" "${WORK_DIR}/xdg" "${WORK_DIR}/empty_game"
export HOME="${WORK_DIR}/home"
export XDG_DATA_HOME="${WORK_DIR}/xdg"
export SDL_VIDEODRIVER=dummy
export SDL_AUDIODRIVER=dummy
export PAL_NO_ERROR_DIALOG=1
export PAL_NO_SYSTEM_SOUNDFONTS=1
unset PAL_GAME_DIR || true
unset PAL_SOUNDFONT || true

fail() {
  echo "[cli-test FAIL] $*" >&2
  exit 1
}

expect_exit() {
  local expected_rc="$1"
  local needle="$2"
  local label="$3"
  shift 3
  local out=""
  local rc=0
  set +e
  out="$(timeout 15s "$@" 2>&1)"
  rc=$?
  set -e
  if [[ "${rc}" -ne "${expected_rc}" ]]; then
    echo "--- output ---" >&2
    echo "${out}" >&2
    fail "${label}: expected exit ${expected_rc}, got ${rc}"
  fi
  if [[ -n "${needle}" && "${out}" != *"${needle}"* ]]; then
    echo "--- output ---" >&2
    echo "${out}" >&2
    fail "${label}: expected output to contain '${needle}'"
  fi
}

if [[ -n "${PAL_COV_CLI_DIR:-}" ]]; then
  mkdir -p "${PAL_COV_CLI_DIR}/runtime"
  export LLVM_PROFILE_FILE="${PAL_COV_CLI_DIR}/runtime/%p-%m.profraw"
fi

# 1. pal-linux CLI flags, cheat options & BYOG verification gate
expect_exit 0 "--no-scale-font" "pal-linux --help" "${RUNTIME_BIN}" --help
expect_exit 0 "--no-smooth-fade" "pal-linux --help smooth-fade" "${RUNTIME_BIN}" --help
expect_exit 0 "--soundfont" "pal-linux --help soundfont" "${RUNTIME_BIN}" --help
expect_exit 0 "--endings" "pal-linux --help endings" "${RUNTIME_BIN}" --help
expect_exit 0 "canonical (default) | branching | golden | linger | yueru | anu" "pal-linux --help endings modes" "${RUNTIME_BIN}" --help
expect_exit 0 "PAL_SOUNDFONT" "pal-linux --help PAL_SOUNDFONT" "${RUNTIME_BIN}" --help
expect_exit 0 "PAL_GAME_DIR" "pal-linux --help PAL_GAME_DIR" "${RUNTIME_BIN}" --help
expect_exit 0 "--cheat-preset" "pal-linux -h" "${RUNTIME_BIN}" -h
expect_exit 0 "--cheat-travel" "pal-linux --help cheat-travel" "${RUNTIME_BIN}" --help
expect_exit 0 "--cheat-warp" "pal-linux --help cheat-warp" "${RUNTIME_BIN}" --help
expect_exit 0 "--cheat-warp-enter" "pal-linux --help cheat-warp-enter" "${RUNTIME_BIN}" --help
expect_exit 2 "Unknown option" "pal-linux unknown flag" "${RUNTIME_BIN}" --not-a-real-flag
expect_exit 2 "Missing argument for --scale" "pal-linux missing value" "${RUNTIME_BIN}" --scale
expect_exit 2 "Missing argument for --scale" "pal-linux empty =value" "${RUNTIME_BIN}" --scale=
expect_exit 2 "Missing argument for --headless-script" "pal-linux empty separate value" \
  "${RUNTIME_BIN}" --headless-script ""
expect_exit 2 "Unknown --scale mode" "pal-linux invalid scale" "${RUNTIME_BIN}" --scale=bogus
expect_exit 2 "Unknown --aspect" "pal-linux invalid aspect" "${RUNTIME_BIN}" --aspect=21:9
expect_exit 2 "Invalid --window-scale" "pal-linux invalid window-scale low" "${RUNTIME_BIN}" --window-scale=0
expect_exit 2 "Invalid --window-scale" "pal-linux invalid window-scale high" "${RUNTIME_BIN}" --window-scale=9
expect_exit 2 "Invalid --speed" "pal-linux invalid speed" "${RUNTIME_BIN}" --speed=3
expect_exit 2 "Unknown --renderer" "pal-linux invalid renderer" "${RUNTIME_BIN}" --renderer=vulkan
expect_exit 2 "Invalid --threads" "pal-linux invalid threads" "${RUNTIME_BIN}" --threads=999
expect_exit 2 "Unknown --cheat-preset" "pal-linux invalid cheat preset" "${RUNTIME_BIN}" --cheat-preset=bogus
expect_exit 2 "Unknown --music mode" "pal-linux invalid music mode" "${RUNTIME_BIN}" --music=bogus
expect_exit 2 "Missing argument for --music" "pal-linux missing music value" "${RUNTIME_BIN}" --music
expect_exit 2 "Missing argument for --music" "pal-linux empty =music value" "${RUNTIME_BIN}" --music=
expect_exit 2 "Unknown --endings mode" "pal-linux invalid endings mode" "${RUNTIME_BIN}" --endings=bogus
expect_exit 2 "Missing argument for --endings" "pal-linux missing endings value" "${RUNTIME_BIN}" --endings
expect_exit 2 "Missing argument for --endings" "pal-linux empty =endings value" "${RUNTIME_BIN}" --endings=
expect_exit 2 "Missing argument for --endings" "pal-linux empty separate endings value" "${RUNTIME_BIN}" --endings ""
expect_exit 2 "Missing argument for --soundfont" "pal-linux missing soundfont" "${RUNTIME_BIN}" --soundfont
expect_exit 2 "Missing argument for --soundfont" "pal-linux empty =soundfont" "${RUNTIME_BIN}" --soundfont=
expect_exit 2 "Missing argument for --soundfont" "pal-linux empty soundfont arg" "${RUNTIME_BIN}" --soundfont ""
printf 'NOT_AN_SF2' > "${WORK_DIR}/corrupt.sf2"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux BYOG checked before --soundfont load" \
  "${RUNTIME_BIN}" --soundfont "${WORK_DIR}/missing.sf2" --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --soundfont=path accepted" \
  "${RUNTIME_BIN}" --soundfont="${WORK_DIR}/corrupt.sf2" --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 2 "Invalid --music-vol" "pal-linux invalid music vol" "${RUNTIME_BIN}" --music-vol=150
expect_exit 2 "Invalid --sfx-vol" "pal-linux invalid sfx vol" "${RUNTIME_BIN}" --sfx-vol=-1
expect_exit 2 "Invalid --cheat-cash" "pal-linux invalid cheat cash" "${RUNTIME_BIN}" --cheat-cash=-1
expect_exit 2 "Invalid --cheat-xp-mult" "pal-linux invalid xp mult" "${RUNTIME_BIN}" --cheat-xp-mult=0
expect_exit 2 "Invalid --cheat-gold-mult" "pal-linux invalid gold mult" "${RUNTIME_BIN}" --cheat-gold-mult=101
expect_exit 2 "Missing argument for --cheat-warp" "pal-linux missing cheat-warp" "${RUNTIME_BIN}" --cheat-warp
expect_exit 2 "Missing argument for --cheat-warp" "pal-linux empty =cheat-warp" "${RUNTIME_BIN}" --cheat-warp=
expect_exit 2 "Missing argument for --cheat-warp" "pal-linux empty separate cheat-warp" "${RUNTIME_BIN}" --cheat-warp ""
expect_exit 2 "Invalid --cheat-warp" "pal-linux invalid cheat-warp scene" "${RUNTIME_BIN}" --cheat-warp=999
expect_exit 2 "Invalid --cheat-warp" "pal-linux invalid cheat-warp slug" "${RUNTIME_BIN}" --cheat-warp=no-such-place
expect_exit 2 "Invalid --cheat-warp" "pal-linux invalid cheat-warp coords" "${RUNTIME_BIN}" --cheat-warp=suzhou:99,99
expect_exit 2 "Invalid --cheat-warp" "pal-linux invalid cheat-warp trailing comma" "${RUNTIME_BIN}" --cheat-warp=suzhou:10,20,
expect_exit 2 "--cheat-warp-enter requires --cheat-warp" "pal-linux standalone cheat-warp-enter" "${RUNTIME_BIN}" --cheat-warp-enter
expect_exit 2 "--cheat-warp-enter requires --cheat-warp" "pal-linux cheat-warp-enter without cheat-warp" "${RUNTIME_BIN}" --cheat-travel --cheat-warp-enter
expect_exit 2 "--deterministic requires --headless-script" "pal-linux deterministic guard" \
  "${RUNTIME_BIN}" --deterministic
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --cheat-travel CLI accepted" \
  "${RUNTIME_BIN}" --cheat-travel --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --cheat-warp CLI accepted" \
  "${RUNTIME_BIN}" --cheat-warp suzhou --cheat-warp-enter --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --cheat-warp=id:coords CLI accepted" \
  "${RUNTIME_BIN}" --cheat-warp=173:20,30,1 --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux BYOG empty dir rejection" \
  "${RUNTIME_BIN}" --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --music=midi CLI accepted" \
  "${RUNTIME_BIN}" --music=midi --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --music=opl CLI accepted" \
  "${RUNTIME_BIN}" --music=opl --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --endings=canonical CLI accepted" \
  "${RUNTIME_BIN}" --endings=canonical --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --endings=branching CLI accepted" \
  "${RUNTIME_BIN}" --endings=branching --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --endings golden CLI accepted" \
  "${RUNTIME_BIN}" --endings golden --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --endings=linger CLI accepted" \
  "${RUNTIME_BIN}" --endings=linger --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --endings=yueru CLI accepted" \
  "${RUNTIME_BIN}" --endings=yueru --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --endings=anu CLI accepted" \
  "${RUNTIME_BIN}" --endings=anu --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --endings aliases + last-flag-wins accepted" \
  "${RUNTIME_BIN}" --endings original --endings=1995 --endings=reunion --endings=ling --endings=branch --endings=all --endings=true --endings=default --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --no-smooth-fade CLI accepted" \
  "${RUNTIME_BIN}" --no-smooth-fade --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux --smooth-fade CLI accepted" \
  "${RUNTIME_BIN}" --no-smooth-fade --smooth-fade --game-dir "${WORK_DIR}/empty_game" --headless-script "quit"
expect_exit 1 "Bring-Your-Own-Game required" "pal-linux explicit missing --game-dir no fallback" \
  "${RUNTIME_BIN}" --game-dir "${WORK_DIR}/definitely_missing_game_dir" --headless-script "quit"

echo "[cli-test OK] All pal-linux CLI entrypoint checks passed."
