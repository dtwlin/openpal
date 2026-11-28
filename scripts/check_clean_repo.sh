#!/usr/bin/env bash
set -euo pipefail

# Verifies that the repository contains zero proprietary game files, binary
# package archives, screenshots, or machine-specific local paths.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

python3 - "${ROOT_DIR}" << 'PYEOF'
import os, re, subprocess, sys

root = os.path.abspath(sys.argv[1])
skip_dirs = {".git", "build", "third_party", "game", "pal", "saves"}
forbidden_exts = {
    ".exe", ".com", ".mkf", ".rpg", ".fon", ".asc", ".drv", ".msg", ".dat",
    ".sav", ".bak", ".deb", ".png", ".zip", ".dll", ".so", ".a", ".o", ".obj",
}
forbidden_basenames = {"embedded_game_data.cpp", "pal_game_dir.txt"}
so_versioned_re = re.compile(r"\.so\.\d+", re.IGNORECASE)
forbidden_tokens = [
    bytes([47, 103, 111, 111, 103, 108, 101, 47]).decode("ascii"),
    bytes([103, 111, 111, 103, 108, 101, 114, 115]).decode("ascii"),
    bytes([47, 117, 115, 114, 47, 108, 111, 99, 97, 108, 47, 103, 111, 111, 103, 108, 101]).decode("ascii"),
]
env_user = os.environ.get("USER", "").strip()
generic_users = {"root", "user", "runner", "ubuntu", "debian", "admin", "builder", "test"}
user_path_re = None
if len(env_user) >= 4 and env_user.lower() not in generic_users:
    user_path_re = re.compile(rf"(?:/|\\){re.escape(env_user)}(?:/|\\)")

user_home_re = re.compile(r"/(?:home|Users)/[A-Za-z0-9._-]+")
win_user_home_re = re.compile(r"[A-Za-z]:\\+Users\\+", re.IGNORECASE)

errors = []


def is_forbidden_name(fn: str) -> bool:
    low = fn.lower()
    if low in forbidden_basenames:
        return True
    _, ext = os.path.splitext(low)
    if ext in forbidden_exts:
        return True
    if so_versioned_re.search(low):
        return True
    return False


def check_text_file(full_path: str, label: str, check_elf: bool = True) -> None:
    try:
        data = open(full_path, "rb").read()
    except OSError:
        return
    if check_elf and len(data) >= 4 and (
        (data[0] == 127 and data[1:4] == b"ELF") or data[:2] == b"MZ"
    ):
        errors.append(f"Compiled binary in repo tree: {label}")
        return
    text = data.decode("utf-8", errors="ignore")
    if user_home_re.search(text) or win_user_home_re.search(text):
        errors.append(f"Hardcoded user home path in {label}")
        return
    if user_path_re and user_path_re.search(text):
        errors.append(f"Hardcoded user path token in {label}")
        return
    for tok in forbidden_tokens:
        if tok and tok in text:
            errors.append(f"Machine-specific or internal path token in {label}")
            return


for dirpath, dirnames, filenames in os.walk(root):
    dirnames[:] = [
        d for d in dirnames
        if d not in skip_dirs and not d.startswith("build-")
    ]
    for fn in filenames:
        full = os.path.join(dirpath, fn)
        rel = os.path.relpath(full, root)
        if is_forbidden_name(fn):
            errors.append(f"Forbidden proprietary/binary/generated file in repo: {rel}")
            continue
        check_text_file(full, rel, check_elf=True)

if os.path.exists(os.path.join(root, ".git")):
    proc = subprocess.run(
        ["git", "-C", root, "ls-files", "-z"],
        check=False,
        capture_output=True,
    )
    if proc.returncode == 0 and proc.stdout:
        for raw_rel in proc.stdout.split(b"\x00"):
            if not raw_rel:
                continue
            rel = raw_rel.decode("utf-8", errors="replace")
            parts = rel.split("/")
            if any(p in skip_dirs or p.startswith("build-") for p in parts[:-1]):
                errors.append(f"Tracked file in forbidden/ignored directory: {rel}")
                continue
            if is_forbidden_name(parts[-1]):
                errors.append(f"Tracked forbidden proprietary/binary/generated file: {rel}")

if errors:
    for e in errors:
        print(f"[clean-repo FAIL] {e}", file=sys.stderr)
    sys.exit(1)

print("[clean-repo OK] Zero proprietary files or host-specific paths found.")
PYEOF
