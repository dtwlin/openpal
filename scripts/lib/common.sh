# Shared helper functions sourced by OpenPal build scripts.
# Callers define `log()` and `die()` before invoking helpers that log/fail.

pal_abspath() {
  python3 -B -c 'import os, sys; print(os.path.abspath(sys.argv[1]))' "$1"
}

pal_cmake_cache_var() {
  local build_dir="$1"
  local key="$2"
  local cache_file="${build_dir}/CMakeCache.txt"
  python3 -B - "${cache_file}" "${key}" << 'PYEOF'
import re, sys
txt = open(sys.argv[1]).read()
m = re.search(rf"^{re.escape(sys.argv[2])}:[^=]*=(.*)$", txt, re.M)
if m:
    print(m.group(1).strip())
PYEOF
}

# Reconciles --game-dir / --embed-game-dir / --no-game with explicit -DPAL_*
# CMake arguments in caller's `cmake_args` array, updating caller's
# `PAL_NO_GAME`, `PAL_GAME_DIR_VAL`, `PAL_EMBED_GAME_DIR_VAL`, and `cmake_args`.
pal_reconcile_game_cmake_args() {
  local has_cmake_game_dir=0
  local has_cmake_embed_game_dir=0
  local has_cmake_ci_no_game=0
  local arg val
  for arg in "${cmake_args[@]}"; do
    case "${arg}" in
      -DPAL_GAME_DIR=*|-DPAL_GAME_DIR:PATH=*)
        has_cmake_game_dir=1
        PAL_GAME_DIR_VAL="${arg#*=}"
        ;;
      -DPAL_EMBED_GAME_DIR=*|-DPAL_EMBED_GAME_DIR:PATH=*)
        has_cmake_embed_game_dir=1
        PAL_EMBED_GAME_DIR_VAL="${arg#*=}"
        ;;
      -DPAL_CI_NO_GAME=*|-DPAL_CI_NO_GAME:BOOL=*)
        has_cmake_ci_no_game=1
        val="${arg#*=}"
        case "${val^^}" in
          ON|TRUE|1|YES) PAL_NO_GAME=1 ;;
          OFF|FALSE|0|NO) PAL_NO_GAME=0 ;;
        esac
        ;;
    esac
  done

  if (( PAL_NO_GAME )) && (( ! has_cmake_ci_no_game )); then
    cmake_args+=("-DPAL_CI_NO_GAME=ON")
  fi
  if (( ! PAL_NO_GAME )) && [[ -n "${PAL_EMBED_GAME_DIR_VAL}" ]] && (( ! has_cmake_embed_game_dir )); then
    cmake_args+=("-DPAL_EMBED_GAME_DIR=${PAL_EMBED_GAME_DIR_VAL}")
  fi
  if (( ! PAL_NO_GAME )) && [[ -n "${PAL_GAME_DIR_VAL}" ]] && (( ! has_cmake_game_dir )); then
    cmake_args+=("-DPAL_GAME_DIR=${PAL_GAME_DIR_VAL}")
  fi
}

# Finds llvm-strip (or fallback strip) for ELF (`elf`) or Win64 PE (`pe`).
pal_find_strip_tool() {
  local mode="${1:-elf}"
  if [[ "${mode}" == "elf" && -n "${LLVM_STRIP_BIN:-}" && -x "${LLVM_STRIP_BIN}" ]]; then
    echo "${LLVM_STRIP_BIN}"
    return 0
  fi
  local sfx
  for sfx in "" -23 -22 -21 -20 -19 -18 -17 -16 -15; do
    if command -v "llvm-strip${sfx}" >/dev/null 2>&1; then
      command -v "llvm-strip${sfx}"
      return 0
    fi
  done
  if [[ "${mode}" == "pe" ]]; then
    if command -v x86_64-w64-mingw32-strip >/dev/null 2>&1; then
      command -v x86_64-w64-mingw32-strip
      return 0
    fi
  else
    if command -v strip >/dev/null 2>&1; then
      command -v strip
      return 0
    fi
  fi
  return 1
}

pal_merge_pgo_profiles() {
  local build_dir="$1"
  local pgo_raw_dir="$2"
  local profdata_file="$3"

  local profdata_bin
  profdata_bin="$(pal_cmake_cache_var "${build_dir}" PAL_LLVM_PROFDATA)"
  [[ -n "${profdata_bin}" && -x "${profdata_bin}" ]] ||
    die "PAL_LLVM_PROFDATA ('${profdata_bin}') missing or not executable"

  shopt -s nullglob
  local profraw_files=("${pgo_raw_dir}"/*.profraw)
  shopt -u nullglob
  (( ${#profraw_files[@]} > 0 )) || die "no .profraw files generated in ${pgo_raw_dir}"

  log "Merging ${#profraw_files[@]} raw profile(s) -> ${profdata_file}"
  "${profdata_bin}" merge -output="${profdata_file}" "${profraw_files[@]}"
}

pal_run_bolt_pipeline() {
  local script_dir="$1"
  local build_dir="$2"
  local bolt_work="$3"
  local bin_label="$4"
  shift 4

  local clang_cxx bolt_env
  clang_cxx="$(pal_cmake_cache_var "${build_dir}" CMAKE_CXX_COMPILER)"
  bolt_env="$("${script_dir}/ensure_bolt.sh" --clang "${clang_cxx}")"
  eval "${bolt_env}"

  rm -rf "${bolt_work}"
  mkdir -p "${bolt_work}"
  cp -p "${build_dir}/pal-linux" "${bolt_work}/pal-linux.prebolt"

  log "BOLT Stage 1/2: Instrumenting ${bin_label} -> ${bolt_work}/pal-linux.inst"
  "${BOLT_BIN}" "${bolt_work}/pal-linux.prebolt" \
    -o "${bolt_work}/pal-linux.inst" \
    --instrument \
    --runtime-instrumentation-lib="${BOLT_RT_INSTR_LIB}" \
    --instrumentation-file="${bolt_work}/pal_trace.fdata" \
    --instrumentation-file-append-pid

  "${script_dir}/run_pgo_training.sh" \
    --mode bolt \
    --pal-bin "${bolt_work}/pal-linux.inst" \
    "$@"

  shopt -s nullglob
  local fdata_files=("${bolt_work}"/pal_trace*.fdata)
  shopt -u nullglob
  (( ${#fdata_files[@]} > 0 )) || die "no BOLT .fdata traces generated in ${bolt_work}"

  log "Merging ${#fdata_files[@]} BOLT trace(s) -> ${bolt_work}/pal.fdata"
  "${MERGE_FDATA_BIN}" -o "${bolt_work}/pal.fdata" "${fdata_files[@]}"
  rm -f "${bolt_work}/pal-linux.inst" "${bolt_work}"/pal_trace*.fdata

  log "BOLT Stage 2/2: Optimizing ${bin_label} (ext-tsp + cdsort + split-functions)"
  (
    cd "${bolt_work}" &&
    "${BOLT_BIN}" ./pal-linux.prebolt \
      -o ./pal-linux.bolt \
      -data=./pal.fdata \
      -reorder-blocks=ext-tsp \
      -reorder-functions=cdsort \
      -split-functions \
      -split-all-cold \
      -split-eh \
      -icf=1 \
      -use-old-text \
      -no-huge-pages \
      -dyno-stats
  ) 2>&1 | tee "${bolt_work}/bolt.log"

  cp -p "${bolt_work}/pal-linux.bolt" "${build_dir}/pal-linux.bolt.tmp"
  mv -f "${build_dir}/pal-linux.bolt.tmp" "${build_dir}/pal-linux"
}

pal_generate_third_party_licenses() {
  local root_dir="$1"
  local prefix="$2"
  local out_file="$3"
  shift 3

  {
    cat "${root_dir}/THIRD_PARTY_NOTICES.md"
    shopt -s nullglob
    local lic
    for lic in "${prefix}"/share/licenses/*/*; do
      if [[ -f "${lic}" ]]; then
        printf '\n\n===== %s =====\n\n' "$(basename "$(dirname "${lic}")")"
        cat "${lic}"
      fi
    done
    shopt -u nullglob
    local extra
    for extra in "$@"; do
      if [[ -f "${extra}" ]]; then
        printf '\n\n===== %s =====\n\n' "$(basename "$(dirname "${extra}")")"
        cat "${extra}"
      fi
    done
  } > "${out_file}"
}
