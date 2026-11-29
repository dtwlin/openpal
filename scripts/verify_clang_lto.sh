#!/usr/bin/env bash
set -euo pipefail

# Verifies Clang LTO build artifacts:
#   1. Intermediate .o files and project static archives (libpal_opl.a,
#      libpal_tsf.a, libpal_core.a) contain LLVM bitcode (BC\xc0\xde) and carry
#      valid archive symbol tables produced by llvm-ar.
#   2. Optional --static-prefix archives carry valid symbol tables (and
#      libx86emu.a contains LLVM bitcode when --require-bitcode-x86emu is set).
#   3. Final linked executables are native ELF binaries (not raw bitcode), free
#      of host path leaks, and launch cleanly with --help.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

BUILD_DIR=""
STATIC_PREFIX=""
X86EMU_LIB_OVERRIDE=""
REQUIRE_BITCODE_X86EMU=0
VERIFY_PGO_FILE=""
VERIFY_BOLT_LOG=""
ELFS=()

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
    --static-prefix)
      [[ $# -ge 2 ]] || { echo "error: --static-prefix requires an argument" >&2; exit 2; }
      STATIC_PREFIX="$2"
      shift 2
      ;;
    --static-prefix=*)
      STATIC_PREFIX="${1#*=}"
      shift
      ;;
    --x86emu-lib)
      [[ $# -ge 2 ]] || { echo "error: --x86emu-lib requires an argument" >&2; exit 2; }
      X86EMU_LIB_OVERRIDE="$2"
      shift 2
      ;;
    --x86emu-lib=*)
      X86EMU_LIB_OVERRIDE="${1#*=}"
      shift
      ;;
    --require-bitcode-x86emu)
      REQUIRE_BITCODE_X86EMU=1
      shift
      ;;
    --verify-pgo)
      [[ $# -ge 2 ]] || { echo "error: --verify-pgo requires an argument" >&2; exit 2; }
      VERIFY_PGO_FILE="$2"
      shift 2
      ;;
    --verify-pgo=*)
      VERIFY_PGO_FILE="${1#*=}"
      shift
      ;;
    --verify-bolt)
      [[ $# -ge 2 ]] || { echo "error: --verify-bolt requires an argument" >&2; exit 2; }
      VERIFY_BOLT_LOG="$2"
      shift 2
      ;;
    --verify-bolt=*)
      VERIFY_BOLT_LOG="${1#*=}"
      shift
      ;;
    -h|--help)
      echo "usage: $0 --build-dir <DIR> [--static-prefix <DIR>] [--x86emu-lib <FILE>] [--require-bitcode-x86emu] [--verify-pgo <PROFDATA>] [--verify-bolt <BOLT_LOG>] <elf> [<elf>...]"
      exit 0
      ;;
    *)
      ELFS+=("$1")
      shift
      ;;
  esac
done

if [[ -z "${BUILD_DIR}" || ${#ELFS[@]} -eq 0 ]]; then
  echo "usage: $0 --build-dir <DIR> [--static-prefix <DIR>] [--x86emu-lib <FILE>] [--require-bitcode-x86emu] [--verify-pgo <PROFDATA>] [--verify-bolt <BOLT_LOG>] <elf> [<elf>...]" >&2
  exit 2
fi

PYTHONPATH="${SCRIPT_DIR}/lib${PYTHONPATH:+:${PYTHONPATH}}" \
python3 -B - "${BUILD_DIR}" "${STATIC_PREFIX}" "${X86EMU_LIB_OVERRIDE}" "${REQUIRE_BITCODE_X86EMU}" "${VERIFY_PGO_FILE}" "${VERIFY_BOLT_LOG}" "${ELFS[@]}" << 'PYEOF'
import os
import re
import shutil
import subprocess
import sys

from verify_common import (
    ELF_MAGIC,
    is_bitcode_bytes,
    parse_ar,
    scan_binary_leaks,
    verify_cmake_bitcode_objects,
    verify_internal_bitcode_archives,
)

build_dir = sys.argv[1]
static_prefix = sys.argv[2]
x86emu_lib_override = sys.argv[3]
require_bc_x86emu = sys.argv[4] == "1"
verify_pgo_file = sys.argv[5]
verify_bolt_log = sys.argv[6]
elf_paths = sys.argv[7:]

errors = []
target_dirs = ("pal_opl.dir", "pal_tsf.dir", "pal_core.dir", "pal-linux.dir", "pal_tests.dir")

errors.extend(
    verify_cmake_bitcode_objects(
        build_dir, target_dirs, (".o",), log_prefix="[lto-verify]", err_label="Clang LTO build"
    )
)
errors.extend(verify_internal_bitcode_archives(build_dir, log_prefix="[lto-verify]"))

if static_prefix:
    lib_dir = os.path.join(static_prefix, "lib")
    for dep in ("libz.a", "libpng16.a", "libx86emu.a", "libSDL2.a"):
        dep_path = os.path.join(lib_dir, dep)
        if not os.path.isfile(dep_path):
            errors.append(f"missing static dependency archive: {dep_path}")
            continue
        members = parse_ar(dep_path)
        has_symtab = any(name == "<symtab>" for name, _ in members)
        objs = [(n, p) for n, p in members if n != "<symtab>" and len(p) >= 4]
        if not has_symtab:
            errors.append(f"{dep}: missing archive symbol table")
        bc_count = sum(1 for _, p in objs if is_bitcode_bytes(p[:4]))
        elf_count = sum(1 for _, p in objs if p[:4] == ELF_MAGIC)
        print(
            f"[lto-verify] static dep {dep}: {len(objs)} member(s) "
            f"(bitcode={bc_count}, elf={elf_count}), symtab={'OK' if has_symtab else 'MISSING'}"
        )
        if dep == "libx86emu.a" and require_bc_x86emu and bc_count != len(objs):
            errors.append(
                f"{dep_path}: expected 100% LLVM bitcode members for cross-library LTO, "
                f"got bitcode={bc_count}/{len(objs)}"
            )

if x86emu_lib_override:
    if not os.path.isfile(x86emu_lib_override):
        errors.append(f"missing x86emu override archive: {x86emu_lib_override}")
    else:
        members = parse_ar(x86emu_lib_override)
        has_symtab = any(name == "<symtab>" for name, _ in members)
        objs = [(n, p) for n, p in members if n != "<symtab>" and len(p) >= 4]
        if not has_symtab:
            errors.append(f"{x86emu_lib_override}: missing archive symbol table")
        bc_count = sum(1 for _, p in objs if is_bitcode_bytes(p[:4]))
        print(
            f"[lto-verify] override x86emu ({os.path.basename(x86emu_lib_override)}): "
            f"{len(objs)} member(s) (bitcode={bc_count}), symtab={'OK' if has_symtab else 'MISSING'}"
        )
        if require_bc_x86emu and bc_count != len(objs):
            errors.append(
                f"{x86emu_lib_override}: expected 100% LLVM bitcode members, got {bc_count}/{len(objs)}"
            )

if verify_pgo_file:
    if not os.path.isfile(verify_pgo_file) or os.path.getsize(verify_pgo_file) == 0:
        errors.append(f"missing or empty PGO .profdata file: {verify_pgo_file}")
    else:
        profdata_bin = None
        cache_path = os.path.join(build_dir, "CMakeCache.txt")
        if os.path.isfile(cache_path):
            m = re.search(r"^PAL_LLVM_PROFDATA:FILEPATH=(.+)$", open(cache_path).read(), re.M)
            if m and os.path.isfile(m.group(1).strip()):
                profdata_bin = m.group(1).strip()
        if not profdata_bin:
            for sfx in ("", "-23", "-22", "-21", "-20", "-19", "-18", "-17", "-16", "-15"):
                cand = shutil.which(f"llvm-profdata{sfx}")
                if cand:
                    profdata_bin = cand
                    break
        if not profdata_bin:
            errors.append("llvm-profdata not found to verify PGO profile")
        else:
            proc = subprocess.run(
                [profdata_bin, "show", "--all-functions", verify_pgo_file],
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                timeout=30,
            )
            if proc.returncode != 0:
                errors.append(f"llvm-profdata show failed ({proc.returncode}): {proc.stdout[:400]}")
            else:
                out = proc.stdout
                m_fn = re.search(r"Total functions:\s*(\d+)", out)
                m_max_fn = re.search(r"Maximum function count:\s*(\d+)", out)
                m_max_blk = re.search(r"Maximum internal block count:\s*(\d+)", out)
                total_fns = int(m_fn.group(1)) if m_fn else 0
                max_cnt = max(
                    int(m_max_fn.group(1)) if m_max_fn else 0,
                    int(m_max_blk.group(1)) if m_max_blk else 0,
                )
                if total_fns <= 0 or max_cnt <= 0:
                    errors.append(
                        f"{verify_pgo_file}: empty PGO counters (functions={total_fns}, max_count={max_cnt})"
                    )
                elif require_bc_x86emu and "x86emu_run" not in out:
                    errors.append(
                        f"{verify_pgo_file}: static x86emu PGO profile missing hot symbol 'x86emu_run'"
                    )
                else:
                    print(
                        f"[lto-verify] PGO profile {os.path.basename(verify_pgo_file)}: "
                        f"functions={total_fns}, max_count={max_cnt}"
                        + (", x86emu_run=OK" if "x86emu_run" in out else "")
                    )

if verify_bolt_log:
    if not os.path.isfile(verify_bolt_log) or os.path.getsize(verify_bolt_log) == 0:
        errors.append(f"missing or empty BOLT log file: {verify_bolt_log}")
    else:
        btxt = open(verify_bolt_log, "r", errors="replace").read()
        if "BOLT-ERROR:" in btxt:
            errors.append(f"{verify_bolt_log}: contains BOLT-ERROR")
        elif "BOLT-INFO:" not in btxt:
            errors.append(f"{verify_bolt_log}: missing BOLT-INFO output")
        else:
            m_prof = re.search(r"BOLT-INFO:\s*(\d+ out of \d+ functions[^\n]*)", btxt)
            prof_summary = m_prof.group(1) if m_prof else "BOLT-INFO verified"
            readelf_bin = shutil.which("readelf")
            for elf in elf_paths:
                if os.path.basename(elf) == "pal-linux" and os.path.isfile(elf) and readelf_bin:
                    sec_out = subprocess.run(
                        [readelf_bin, "-S", "-W", elf],
                        stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT,
                        text=True,
                    ).stdout
                    if re.search(r"\s\.rela\.text\s", sec_out):
                        errors.append(f"{elf}: unstripped .rela.text relocation bloat remains after BOLT stage")
                    if re.search(r"\s\.note\.bolt_info\s", sec_out):
                        errors.append(f"{elf}: unstripped .note.bolt_info section remains after BOLT stage")
                    if re.search(r"\s\.comment\s", sec_out):
                        errors.append(f"{elf}: unstripped .comment section remains after strip stage")
            print(f"[lto-verify] BOLT log {os.path.basename(verify_bolt_log)}: {prof_summary}")

for elf in elf_paths:
    if not os.path.isfile(elf):
        errors.append(f"missing executable: {elf}")
        continue
    with open(elf, "rb") as rf:
        head = rf.read(4)
    if head != ELF_MAGIC:
        errors.append(f"{elf}: expected native ELF binary, got magic={head.hex()}")
        continue
    leaks = scan_binary_leaks(elf)
    if leaks:
        errors.append(f"{elf}: leaked build/host path strings detected ({len(leaks)} sample(s))")
    base = os.path.basename(elf)
    if base == "pal-linux":
        proc = subprocess.run(
            [elf, "--help"],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=10,
        )
        if proc.returncode != 0:
            errors.append(f"{elf} --help exited with {proc.returncode}: {proc.stdout}")
        else:
            print(f"[lto-verify] {base}: native ELF ({os.path.getsize(elf)} bytes), --help OK")
    else:
        print(f"[lto-verify] {base}: native ELF ({os.path.getsize(elf)} bytes)")

if errors:
    for err in errors:
        print(f"[lto-verify FAIL] {err}", file=sys.stderr)
    sys.exit(1)
PYEOF
