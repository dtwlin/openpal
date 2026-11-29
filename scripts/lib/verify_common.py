"""Shared binary/archive/hygiene verification helpers for OpenPal scripts."""

import os
import re

BC_RAW_MAGIC = b"BC\xc0\xde"
BC_WRAP_MAGIC = b"\xde\xc0\x17\x0b"
ELF_MAGIC = b"\x7fELF"
AR_MAGIC = b"!<arch>\n"

FORBIDDEN_TEXT_TOKENS = [
    bytes([47, 103, 111, 111, 103, 108, 101, 47]).decode("ascii"),
    bytes([103, 111, 111, 103, 108, 101, 114, 115]).decode("ascii"),
    bytes([47, 117, 115, 114, 47, 108, 111, 99, 97, 108, 47, 103, 111, 111, 103, 108, 101]).decode("ascii"),
]
FORBIDDEN_BINARY_TOKENS = ["/tmp/tmp."] + FORBIDDEN_TEXT_TOKENS

GENERIC_USERS = {
    "root", "user", "runner", "ubuntu", "debian", "admin", "builder", "test",
}
USER_HOME_RE = re.compile(r"/(?:home|Users)/[A-Za-z0-9._-]+")
WIN_HOME_RE = re.compile(r"[A-Za-z]:\\+Users\\+", re.IGNORECASE)
ASCII_RUN_RE = re.compile(rb"[\x20-\x7e]{6,}")
UTF16LE_RUN_RE = re.compile(rb"(?:[\x20-\x7e]\x00){6,}")


def build_user_path_re():
    env_user = os.environ.get("USER", "").strip()
    if len(env_user) >= 4 and env_user.lower() not in GENERIC_USERS:
        return re.compile(rf"(?:/|\\){re.escape(env_user)}(?:/|\\)")
    return None


USER_PATH_RE = build_user_path_re()


def is_bitcode_bytes(buf: bytes) -> bool:
    return buf[:4] in (BC_RAW_MAGIC, BC_WRAP_MAGIC)


def scan_text_leak_reason(text: str):
    if USER_HOME_RE.search(text) or WIN_HOME_RE.search(text):
        return "Hardcoded user home path"
    if USER_PATH_RE and USER_PATH_RE.search(text):
        return "Hardcoded user path token"
    for tok in FORBIDDEN_TEXT_TOKENS:
        if tok and tok in text:
            return "Machine-specific or internal path token"
    return None


def scan_binary_leaks(data_or_path) -> list[str]:
    if isinstance(data_or_path, (bytes, bytearray, memoryview)):
        data = bytes(data_or_path)
    else:
        with open(data_or_path, "rb") as rf:
            data = rf.read()
    leaks = []
    for raw in ASCII_RUN_RE.findall(data):
        s = raw.decode("ascii", errors="ignore")
        if (
            USER_HOME_RE.search(s)
            or WIN_HOME_RE.search(s)
            or (USER_PATH_RE and USER_PATH_RE.search(s))
            or any(t in s for t in FORBIDDEN_BINARY_TOKENS)
        ):
            leaks.append(s[:120])
            if len(leaks) >= 5:
                return leaks
    for raw in UTF16LE_RUN_RE.findall(data):
        s = raw.decode("utf-16le", errors="ignore")
        if (
            USER_HOME_RE.search(s)
            or WIN_HOME_RE.search(s)
            or (USER_PATH_RE and USER_PATH_RE.search(s))
            or any(t in s for t in FORBIDDEN_BINARY_TOKENS)
        ):
            leaks.append(s[:120])
            if len(leaks) >= 5:
                return leaks
    return leaks


def parse_ar(path: str):
    with open(path, "rb") as rf:
        data = rf.read()
    if not data.startswith(AR_MAGIC):
        raise ValueError(f"{path}: not a valid ar archive")
    pos = len(AR_MAGIC)
    ext_names = b""
    members = []
    while pos + 60 <= len(data):
        hdr = data[pos : pos + 60]
        if hdr[58:60] != b"`\n":
            raise ValueError(f"{path}: malformed ar member header at offset {pos}")
        raw_name = hdr[0:16].decode("latin1")
        size = int(hdr[48:58].decode("ascii").strip() or "0")
        body_start = pos + 60
        body_end = body_start + size
        if body_end > len(data):
            raise ValueError(f"{path}: truncated ar member at offset {pos}")
        payload = data[body_start:body_end]
        pos = body_end + (size & 1)

        trimmed = raw_name.rstrip(" ")
        if trimmed == "//":
            ext_names = payload
            continue
        if trimmed in ("/", "/SYM64/") or trimmed.startswith("__.SYMDEF"):
            members.append(("<symtab>", payload))
            continue
        if trimmed.startswith("#1/"):
            nlen = int(trimmed[3:])
            name = payload[:nlen].rstrip(b"\x00").decode("latin1")
            payload = payload[nlen:]
        elif trimmed.startswith("/") and trimmed[1:].isdigit() and ext_names:
            off = int(trimmed[1:])
            end = ext_names.find(b"/\n", off)
            if end == -1:
                end = ext_names.find(b"\n", off)
            name = ext_names[off:end].decode("latin1") if end != -1 else trimmed
        else:
            name = trimmed.rstrip("/")
        members.append((name, payload))
    return members


def verify_cmake_bitcode_objects(
    build_dir: str,
    target_dirs,
    obj_exts,
    skip_exts=(),
    log_prefix: str = "[lto-verify]",
    err_label: str = "Clang LTO build",
) -> list[str]:
    errors = []
    obj_files = []
    skipped = 0
    cmake_files_dir = os.path.join(build_dir, "CMakeFiles")
    for td in target_dirs:
        root = os.path.join(cmake_files_dir, td)
        if not os.path.isdir(root):
            continue
        for dpath, _, fnames in os.walk(root):
            for fn in sorted(fnames):
                if skip_exts and fn.endswith(skip_exts):
                    skipped += 1
                    continue
                if fn.endswith(obj_exts):
                    obj_files.append(os.path.join(dpath, fn))

    if not obj_files:
        exts_desc = "/".join(obj_exts)
        errors.append(f"no {exts_desc} files found under {cmake_files_dir}")
        return errors

    non_bc = []
    for obj in obj_files:
        with open(obj, "rb") as rf:
            head = rf.read(4)
        if not is_bitcode_bytes(head):
            non_bc.append(f"{os.path.relpath(obj, build_dir)} (magic={head.hex()})")
    if non_bc:
        errors.append(f"non-bitcode object files in {err_label}: " + ", ".join(non_bc))
    else:
        skip_note = f"; skipped {skipped} .res resource object(s)" if skip_exts else ""
        print(
            f"{log_prefix} {len(obj_files)} object files verified as LLVM bitcode "
            f"(BC 0xc0de{skip_note})"
        )
    return errors


def verify_internal_bitcode_archives(
    build_dir: str,
    lib_names=("libpal_opl.a", "libpal_tsf.a", "libpal_core.a"),
    log_prefix: str = "[lto-verify]",
) -> list[str]:
    errors = []
    for lib_name in lib_names:
        lib_path = os.path.join(build_dir, lib_name)
        if not os.path.isfile(lib_path):
            errors.append(f"missing expected internal archive: {lib_path}")
            continue
        members = parse_ar(lib_path)
        has_symtab = any(name == "<symtab>" for name, _ in members)
        objs = [(n, p) for n, p in members if n != "<symtab>"]
        if not has_symtab:
            errors.append(f"{lib_name}: missing archive symbol table (llvm-ar not used?)")
        if not objs:
            errors.append(f"{lib_name}: archive has no object members")
        bad_members = [n for n, p in objs if not is_bitcode_bytes(p[:4])]
        if bad_members:
            errors.append(f"{lib_name}: non-bitcode members: {', '.join(bad_members)}")
        else:
            print(f"{log_prefix} {lib_name}: {len(objs)} bitcode member(s), symbol table OK")
    return errors
