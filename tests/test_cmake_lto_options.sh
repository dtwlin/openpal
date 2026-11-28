#!/usr/bin/env bash
set -euo pipefail

# Synthetic CMake configure-time contract tests for PAL_USE_CLANG,
# PAL_ENABLE_LTO, PAL_LTO_MODE, PAL_PGO_MODE, PAL_BOLT_RELOCS,
# PAL_PGO_X86EMU_LIB, PAL_EMBED_GAME_DIR, and sanitizer interaction.
# Runnable everywhere with -DPAL_CI_NO_GAME=ON (no game files required).

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
CMAKE_BIN="$(command -v cmake)"

WORK_DIR="$(mktemp -d)"
cleanup() {
  rm -rf "${WORK_DIR}"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# Capture optional static test context forwarded by CMakeLists.txt before
# sanitizing ambient compiler/build environment variables.
TEST_STATIC="${PAL_TEST_STATIC:-OFF}"
TEST_STATIC_PREFIX="${PAL_TEST_STATIC_PREFIX:-}"
unset CC CXX CFLAGS CXXFLAGS LDFLAGS CPPFLAGS CMAKE_TOOLCHAIN_FILE PAL_GAME_DIR || true

is_truthy() {
  case "${1:-}" in
    1|ON|on|TRUE|true|YES|yes) return 0 ;;
    *) return 1 ;;
  esac
}

# Detect whether dynamic development dependencies (libpng, SDL2, libx86emu)
# are available on this host. When built under PAL_STATIC=ON on a minimal
# static-only host, route non-sanitizer/non-coverage positive configures
# through PAL_STATIC_PREFIX and skip dynamic-only positive configures.
has_dynamic_deps=1
STATIC_CFG_ARGS=()
if is_truthy "${TEST_STATIC}"; then
  has_png=0
  has_sdl=0
  has_x86=0
  if (command -v pkg-config >/dev/null 2>&1 && pkg-config --exists libpng) || \
     [[ -f /usr/include/png.h || -f /usr/local/include/png.h ]]; then
    has_png=1
  fi
  if (command -v pkg-config >/dev/null 2>&1 && pkg-config --exists sdl2) || \
     [[ -f "${ROOT_DIR}/third_party/sdl2_dev/lib/libSDL2.so" ]]; then
    has_sdl=1
  fi
  if [[ -f /usr/include/x86emu.h || -f /usr/local/include/x86emu.h || \
        -f "${ROOT_DIR}/third_party/x86emu/usr/include/x86emu.h" ]]; then
    has_x86=1
  fi
  if (( ! has_png || ! has_sdl || ! has_x86 )); then
    has_dynamic_deps=0
    if [[ -n "${TEST_STATIC_PREFIX}" && -d "${TEST_STATIC_PREFIX}" ]]; then
      STATIC_CFG_ARGS=(-DPAL_STATIC=ON "-DPAL_STATIC_PREFIX=${TEST_STATIC_PREFIX}")
    fi
  fi
fi

fail() {
  echo "[cmake-lto-test FAIL] $*" >&2
  exit 1
}

assert_contains() {
  local haystack needle="$2" label="$3"
  haystack="$(printf '%s' "$1" | tr '\r\n' '  ' | tr -s ' ')"
  if [[ "${haystack}" != *"${needle}"* ]]; then
    echo "--- output ---" >&2
    echo "$1" >&2
    fail "${label}: expected output to contain '${needle}'"
  fi
}

# 1. Invalid PAL_LTO_MODE must fail at configure time with a clear message.
if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/bad_mode" \
    -DPAL_CI_NO_GAME=ON -DPAL_LTO_MODE=INVALID_MODE 2>&1)"; then
  fail "PAL_LTO_MODE=INVALID_MODE unexpectedly succeeded"
fi
assert_contains "${out}" "Invalid PAL_LTO_MODE" "invalid LTO mode rejection"

# 2. PAL_USE_CLANG=ON when no clang binary exists in PATH must fail cleanly.
mkdir -p "${WORK_DIR}/no_clang_bin"
ln -s "${CMAKE_BIN}" "${WORK_DIR}/no_clang_bin/cmake"
if out="$(PATH="${WORK_DIR}/no_clang_bin" "${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/no_clang" \
    -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON 2>&1)"; then
  fail "PAL_USE_CLANG=ON with empty PATH unexpectedly succeeded"
fi
assert_contains "${out}" "PAL_USE_CLANG=ON, but no matching clang/clang++ compiler pair" \
  "missing clang failure message"

# 3. PAL_ENABLE_LTO=ON combined with PAL_ENABLE_SANITIZERS=ON must warn and
#    skip LTO cleanly rather than breaking sanitizer configuration.
if (( has_dynamic_deps )); then
  out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/san_lto_skip" \
    -DPAL_CI_NO_GAME=ON -DPAL_ENABLE_SANITIZERS=ON -DPAL_ENABLE_LTO=ON 2>&1)" ||
    fail "PAL_ENABLE_SANITIZERS=ON + PAL_ENABLE_LTO=ON should configure cleanly: ${out}"
  assert_contains "${out}" "skipping LTO" "sanitizer LTO skip warning"
  assert_contains "${out}" "LTO=OFF (skipped for sanitizers)" "sanitizer LTO status summary"
fi

# 4. If a Clang pair is installed on this host, verify default LTO/PGO/BOLT/Coverage behavior.
#    Probe LTO linker (ld.lld / LLVMgold.so) and llvm-profdata separately so clean
#    runners that ship clang/clang++ without lld or llvm still run all applicable checks.
has_clang=0
clang_bin=""
for sfx in "" -23 -22 -21 -20 -19 -18 -17 -16 -15; do
  if command -v "clang${sfx}" >/dev/null 2>&1 && command -v "clang++${sfx}" >/dev/null 2>&1; then
    has_clang=1
    clang_bin="$(command -v "clang${sfx}")"
    break
  fi
done

has_clang_lto_linker=0
has_clang_profdata=0
if (( has_clang )); then
  clang_real="$(readlink -f "${clang_bin}" 2>/dev/null || printf '%s' "${clang_bin}")"
  llvm_bindir="$(dirname "${clang_real}")"
  llvm_libdir="$(cd "${llvm_bindir}/../lib" 2>/dev/null && pwd || true)"
  clang_major="$("${clang_bin}" -dumpversion 2>/dev/null | cut -d. -f1 || true)"

  if [[ -x "${llvm_bindir}/ld.lld" ]] || \
     { [[ -n "${clang_major}" ]] && command -v "ld.lld-${clang_major}" >/dev/null 2>&1; } || \
     command -v ld.lld >/dev/null 2>&1 || \
     { [[ -n "${llvm_libdir}" && -f "${llvm_libdir}/LLVMgold.so" ]]; } || \
     { [[ -n "${clang_major}" ]] && command -v ld.gold >/dev/null 2>&1 && [[ -f "/usr/lib/bfd-plugins/LLVMgold-${clang_major}.so" ]]; }; then
    has_clang_lto_linker=1
  fi

  if [[ -x "${llvm_bindir}/llvm-profdata" ]] || \
     { [[ -n "${clang_major}" ]] && command -v "llvm-profdata-${clang_major}" >/dev/null 2>&1; } || \
     command -v llvm-profdata >/dev/null 2>&1; then
    has_clang_profdata=1
  fi
fi

if (( has_clang )); then
  if (( has_dynamic_deps || ${#STATIC_CFG_ARGS[@]} > 0 )); then
    out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/clang_debug" \
      -DCMAKE_BUILD_TYPE=Debug -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON \
      "${STATIC_CFG_ARGS[@]}" 2>&1)" ||
      fail "Clang Debug configure failed: ${out}"
    assert_contains "${out}" "compiler=Clang" "Clang auto-discovery in Debug"
    assert_contains "${out}" "LTO=OFF" "Clang Debug defaults LTO=OFF"
  fi

  if (( has_clang_lto_linker && (has_dynamic_deps || ${#STATIC_CFG_ARGS[@]} > 0) )); then
    out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/clang_rel" \
      -DCMAKE_BUILD_TYPE=Release -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON \
      "${STATIC_CFG_ARGS[@]}" 2>&1)" ||
      fail "Clang Release default LTO configure failed: ${out}"
    assert_contains "${out}" "compiler=Clang" "Clang auto-discovery in Release"
    assert_contains "${out}" "LTO=ON (FULL)" "Clang Release defaults LTO=ON (FULL)"

    out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/clang_thin" \
      -DCMAKE_BUILD_TYPE=Release -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON -DPAL_LTO_MODE=thin \
      "${STATIC_CFG_ARGS[@]}" 2>&1)" ||
      fail "Clang ThinLTO case-insensitive configure failed: ${out}"
    assert_contains "${out}" "LTO=ON (THIN)" "Clang ThinLTO case-insensitive mode"

    out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/clang_bolt_relocs" \
      -DCMAKE_BUILD_TYPE=Release -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON \
      -DPAL_BOLT_RELOCS=ON "${STATIC_CFG_ARGS[@]}" 2>&1)" ||
      fail "Clang PAL_BOLT_RELOCS=ON configure failed: ${out}"
    assert_contains "${out}" "BOLT_RELOCS=ON" "Clang BOLT_RELOCS=ON summary"
  fi

  if (( has_clang_profdata )); then
    if (( has_dynamic_deps || ${#STATIC_CFG_ARGS[@]} > 0 )); then
      pgo_lto_args=()
      if (( ! has_clang_lto_linker )); then
        pgo_lto_args=(-DPAL_ENABLE_LTO=OFF)
      fi
      out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/clang_pgo_gen" \
        -DCMAKE_BUILD_TYPE=Release -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON \
        -DPAL_PGO_MODE=generate -DPAL_PGO_PROFILE_DIR="${WORK_DIR}/pgo_raw" \
        "${pgo_lto_args[@]}" "${STATIC_CFG_ARGS[@]}" 2>&1)" ||
        fail "Clang PAL_PGO_MODE=generate configure failed: ${out}"
      assert_contains "${out}" "PGO=GENERATE" "Clang PGO=GENERATE summary"
      assert_contains "${out}" "BOLT_RELOCS=OFF" "default BOLT_RELOCS=OFF summary"
    fi

    if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/clang_pgo_missing" \
        -DCMAKE_BUILD_TYPE=Release -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON \
        -DPAL_PGO_MODE=USE -DPAL_PGO_PROFILE_FILE="${WORK_DIR}/does_not_exist.profdata" 2>&1)"; then
      fail "PAL_PGO_MODE=USE with missing profdata unexpectedly succeeded"
    fi
    assert_contains "${out}" "PAL_PGO_MODE=USE requires an existing merged profile" \
      "missing profdata rejection"
  fi

  if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/pgo_asan_bad" \
      -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON \
      -DPAL_ENABLE_SANITIZERS=ON -DPAL_PGO_MODE=GENERATE 2>&1)"; then
    fail "PAL_PGO_MODE=GENERATE + PAL_ENABLE_SANITIZERS=ON unexpectedly succeeded"
  fi
  assert_contains "${out}" "cannot be combined with PAL_ENABLE_SANITIZERS or PAL_ENABLE_TSAN" \
    "PGO + ASan mutual exclusion"

  if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/pgo_tsan_bad" \
      -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON \
      -DPAL_ENABLE_TSAN=ON -DPAL_PGO_MODE=GENERATE 2>&1)"; then
    fail "PAL_PGO_MODE=GENERATE + PAL_ENABLE_TSAN=ON unexpectedly succeeded"
  fi
  assert_contains "${out}" "cannot be combined with PAL_ENABLE_SANITIZERS or PAL_ENABLE_TSAN" \
    "PGO + TSan mutual exclusion"

  if (( has_dynamic_deps )); then
    out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/clang_cov_ok" \
      -DCMAKE_BUILD_TYPE=RelWithDebInfo -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON \
      -DPAL_ENABLE_COVERAGE=ON 2>&1)" ||
      fail "Clang PAL_ENABLE_COVERAGE=ON configure failed: ${out}"
    assert_contains "${out}" "LTO=OFF" "Clang coverage defaults LTO=OFF"
  fi

  if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/clang_cov_asan_bad" \
      -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON \
      -DPAL_ENABLE_COVERAGE=ON -DPAL_ENABLE_SANITIZERS=ON 2>&1)"; then
    fail "PAL_ENABLE_COVERAGE=ON + PAL_ENABLE_SANITIZERS=ON unexpectedly succeeded"
  fi
  assert_contains "${out}" "PAL_ENABLE_COVERAGE cannot be combined" \
    "coverage + ASan mutual exclusion"

  if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/clang_cov_pgo_bad" \
      -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=ON \
      -DPAL_ENABLE_COVERAGE=ON -DPAL_PGO_MODE=GENERATE 2>&1)"; then
    fail "PAL_ENABLE_COVERAGE=ON + PAL_PGO_MODE=GENERATE unexpectedly succeeded"
  fi
  assert_contains "${out}" "PAL_ENABLE_COVERAGE cannot be combined with PAL_PGO_MODE" \
    "coverage + PGO mutual exclusion"
fi

# 5. Invalid PAL_PGO_MODE must fail at configure time on any compiler.
if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/bad_pgo_mode" \
    -DPAL_CI_NO_GAME=ON -DPAL_PGO_MODE=BOGUS_MODE 2>&1)"; then
  fail "PAL_PGO_MODE=BOGUS_MODE unexpectedly succeeded"
fi
assert_contains "${out}" "Invalid PAL_PGO_MODE" "invalid PGO mode rejection"

# 6. Non-Clang compiler + PAL_PGO_MODE / PAL_ENABLE_COVERAGE must fail cleanly.
if command -v gcc >/dev/null 2>&1 && command -v g++ >/dev/null 2>&1; then
  if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/gcc_pgo_bad" \
      -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=OFF \
      -DCMAKE_C_COMPILER="$(command -v gcc)" \
      -DCMAKE_CXX_COMPILER="$(command -v g++)" \
      -DPAL_PGO_MODE=GENERATE 2>&1)"; then
    fail "GCC + PAL_PGO_MODE=GENERATE unexpectedly succeeded"
  fi
  assert_contains "${out}" "requires Clang" "non-Clang PGO rejection"

  if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/gcc_cov_bad" \
      -DPAL_CI_NO_GAME=ON -DPAL_USE_CLANG=OFF \
      -DCMAKE_C_COMPILER="$(command -v gcc)" \
      -DCMAKE_CXX_COMPILER="$(command -v g++)" \
      -DPAL_ENABLE_COVERAGE=ON 2>&1)"; then
    fail "GCC + PAL_ENABLE_COVERAGE=ON unexpectedly succeeded"
  fi
  assert_contains "${out}" "PAL_ENABLE_COVERAGE requires Clang" "non-Clang coverage rejection"
fi

# 7. PAL_STATIC=ON + missing PAL_PGO_X86EMU_LIB override must fail fast.
if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/bad_x86emu_override" \
    -DPAL_CI_NO_GAME=ON -DPAL_STATIC=ON \
    -DPAL_PGO_X86EMU_LIB="${WORK_DIR}/missing_x86emu.a" 2>&1)"; then
  fail "missing PAL_PGO_X86EMU_LIB unexpectedly succeeded"
fi
assert_contains "${out}" "PAL_PGO_X86EMU_LIB" "missing PAL_PGO_X86EMU_LIB rejection"

# 8. PAL_EMBED_GAME_DIR contract checks.
if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/embed_missing_dir" \
    -DPAL_EMBED_GAME_DIR="${WORK_DIR}/no_such_dir" 2>&1)"; then
  fail "PAL_EMBED_GAME_DIR pointing to missing directory unexpectedly succeeded"
fi
assert_contains "${out}" "PAL_EMBED_GAME_DIR does not exist or is not a directory" \
  "missing PAL_EMBED_GAME_DIR rejection"

mkdir -p "${WORK_DIR}/empty_embed_dir"
if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/embed_empty_dir" \
    -DPAL_EMBED_GAME_DIR="${WORK_DIR}/empty_embed_dir" 2>&1)"; then
  fail "PAL_EMBED_GAME_DIR pointing to empty directory unexpectedly succeeded"
fi
assert_contains "${out}" "Embedded game file verification failed" \
  "empty PAL_EMBED_GAME_DIR manifest rejection"
assert_contains "${out}" "Missing: ABC.MKF" \
  "empty PAL_EMBED_GAME_DIR missing file detail"

if out="$("${CMAKE_BIN}" -S "${ROOT_DIR}" -B "${WORK_DIR}/embed_ci_conflict" \
    -DPAL_CI_NO_GAME=ON -DPAL_EMBED_GAME_DIR="${WORK_DIR}/empty_embed_dir" 2>&1)"; then
  fail "PAL_EMBED_GAME_DIR + PAL_CI_NO_GAME=ON unexpectedly succeeded"
fi
assert_contains "${out}" "PAL_EMBED_GAME_DIR cannot be combined with PAL_CI_NO_GAME=ON" \
  "PAL_EMBED_GAME_DIR + PAL_CI_NO_GAME mutual exclusion"

echo "[cmake-lto-test OK] All CMake Clang/LTO/PGO/BOLT/Embed contract checks passed."
