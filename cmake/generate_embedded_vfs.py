#!/usr/bin/env python3
"""Generates ${CMAKE_BINARY_DIR}/generated/embedded_game_data.cpp from a verified
Traditional Chinese DOS PAL directory for personal standalone builds.

Strictly embeds ONLY the verified base game files (never .RPG saves or stray
entries) and emits ZERO host paths into the generated C++ source.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import sys
import zlib

CORE_MANIFEST: tuple[tuple[str, int, str], ...] = (
    ("ABC.MKF", 1022564, "ef2920716b87b5bd0ecb184cbbcf8585512184bc0cbe4dfff07f8a4617f2af0b"),
    ("BALL.MKF", 134704, "be8e7218ee21baf64eaa90ec9f27967544a1b0136ce490604ac5f6dedb22830b"),
    ("DATA.MKF", 66418, "d9e82696a42d93f9623c63714a68a12645c7d650776eaa8510ec27b7c35e819a"),
    ("F.MKF", 186966, "6fc9a9978dd06bee8e381c80e68683b6f3033c2aa40f61eb0e1a2194fc570f65"),
    ("FBP.MKF", 1128064, "f38d0243a4f635886f27324c2a44016e7ff46db2146c853ab8edda12b8d5652c"),
    ("FIRE.MKF", 834728, "eab713c53b4236f4aeefd30239675d62e887f10bb576ce1950a5be5b0d7458dd"),
    ("GOP.MKF", 11530322, "dbb17aeb8fcef6e24232b05abb58d5e9acf06a868b73bc0dc6c9a9e955fffb9c"),
    ("M.MSG", 212668, "f6480a5095e8cc358ecb3e8329ca80996c6068c34327f2f86ec03375ad40b654"),
    ("MAP.MKF", 1532520, "a40f22319d70a97a8871dfc85494c2d28e793c1e10d752734ab8f61704355066"),
    ("MGO.MKF", 1577442, "a9f9fc0ceeccb354906a96eaf6003f9c7ece8db6789856144201d926f5ff76b1"),
    ("MIDI.MKF", 762442, "70587d762bdcea0a6e07f0f13808993045a6f382c713f0ad81793a7f6991f913"),
    ("MPU401.DRV", 2989, "c7262592950acd42db5f7336cb4ecb24c2757f6a557302895143a5018f0f67d5"),
    ("MUS.MKF", 331284, "8367c9d34331f67b20b12380e809a38d3313cae199f260d272d07fcf55e11a21"),
    ("PAT.MKF", 8488, "78b08ef4c4630b703c714da25ab6482d4524a577c56c9554a369bbf30cc67eab"),
    ("RGM.MKF", 453202, "fbeb7cbafd374af8c07088ab18996edcadd6ec52b8bb0a0af644c2cee4e26bac"),
    ("RNG.MKF", 4546074, "226a7932b94548071ecfb6274ac069f890ea347aef99c79c72b69655457310a3"),
    ("SETUP.DAT", 20, "9d71760180d2d60070b35dcf39c714ae9c056809c43202fc8e4e8a9442b0d673"),
    ("SSS.MKF", 569640, "8ebbbcfa5bdae5fe6b73752e3a6e6d3fd28d6fa857ffefcb6c8c0242eaf0252c"),
    ("VOC.MKF", 1997044, "c6e14eaaff50979df269b7d6d5f7401cb354be38e3ad737e4ca3ec473c1c5ab3"),
    ("WOR16.ASC", 5374, "17ed1353b050ea188ee02a4970e59e36dbe33ba560a4abefc62c081f6b415a8c"),
    ("WOR16.FON", 82306, "cda1bfd1b159afedbdef41af00518a38fd903c26d1d02657ea1405cfbde09857"),
    ("WORD.DAT", 5650, "856fd6649a3e5bf143af30281eb33b2c67b1f6776290ce9650b065b1f78f49bb"),
)

EXE_VARIANTS: tuple[tuple[str, int, str], ...] = (
    ("PAL!.EXE", 102831, "44d1c9b15f378b29d72726b9041462a2c1070a8cf19e7c2d14b0f332e25bb932"),
    ("PAL.EXE", 102831, "f02797b352afde77e27e979cc8bdb340d0b0a0ded523dad19a642de6a177c24d"),
    ("PALS!.EXE", 102187, "f205f224c9ea4cb22f3794abccce71fd0782d133b6ea1edca1a86be2d011343d"),
    ("PALS.EXE", 102187, "5ba0b82e6eb88095a5fb443dc6c4d78f97ffc5fa11db906b8e8dd5b50f86aca0"),
)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Pack verified PAL DOS files into C++ embedded VFS source."
    )
    parser.add_argument("--game-dir", required=True, help="Input PAL directory")
    parser.add_argument("--output", required=True, help="Output .cpp path")
    args = parser.parse_args()

    if not os.path.isdir(args.game_dir):
        print(f"[embed-vfs] ERROR: not a directory: {args.game_dir}", file=sys.stderr)
        return 1

    upper_map: dict[str, str] = {}
    for entry in sorted(os.listdir(args.game_dir)):
        full = os.path.join(args.game_dir, entry)
        if os.path.isfile(full) and not os.path.islink(full):
            upper_map[entry.upper()] = full

    chunks: list[bytes] = []
    descs: list[tuple[str, int, int]] = []
    errors: list[str] = []
    offset = 0

    for exp_name, exp_size, exp_sha256 in CORE_MANIFEST:
        path = upper_map.get(exp_name)
        if path is None:
            errors.append(f"Missing required game file: {exp_name}")
            continue
        data = open(path, "rb").read()
        if len(data) != exp_size:
            errors.append(
                f"Size mismatch on {exp_name}: got {len(data)}, expected {exp_size}"
            )
            continue
        if exp_name != "SETUP.DAT":
            actual_sha = hashlib.sha256(data).hexdigest()
            if actual_sha != exp_sha256:
                errors.append(f"SHA-256 mismatch on {exp_name}: got {actual_sha}")
                continue
        descs.append((exp_name, offset, len(data)))
        chunks.append(data)
        offset += len(data)

    found_exe = False
    for exp_name, exp_size, exp_sha256 in EXE_VARIANTS:
        path = upper_map.get(exp_name)
        if path is None:
            continue
        data = open(path, "rb").read()
        if len(data) != exp_size or hashlib.sha256(data).hexdigest() != exp_sha256:
            errors.append(f"Verification failed for executable {exp_name}")
            continue
        found_exe = True
        descs.append((exp_name, offset, len(data)))
        chunks.append(data)
        offset += len(data)

    if not found_exe:
        errors.append("Missing verified PAL executable (PAL!.EXE / PAL.EXE / PALS!.EXE / PALS.EXE)")

    if errors:
        for err in errors:
            print(f"[embed-vfs] ERROR: {err}", file=sys.stderr)
        return 1

    raw_blob = b"".join(chunks)
    assert len(raw_blob) == offset

    crc32_val = zlib.crc32(raw_blob) & 0xFFFFFFFF
    compressed = zlib.compress(raw_blob, level=9)
    if zlib.decompress(compressed) != raw_blob:
        print("[embed-vfs] ERROR: zlib round-trip verification failed", file=sys.stderr)
        return 1

    out_dir = os.path.dirname(os.path.abspath(args.output))
    os.makedirs(out_dir, exist_ok=True)
    tmp_path = args.output + ".tmp"

    hex_table = [f"0x{b:02x}" for b in range(256)]
    with open(tmp_path, "w", encoding="ascii", newline="\n") as out:
        out.write(
            "// Auto-generated in build tree for personal standalone use. "
            "DO NOT COMMIT OR REDISTRIBUTE.\n"
            '#include "dos/embedded_vfs.h"\n\n'
            "#include <cstddef>\n"
            "#include <cstdint>\n\n"
            "namespace pal {\n"
            "namespace {\n\n"
            "alignas(16) constexpr std::uint8_t kCompressedBlob[] = {\n"
        )
        stride = 24
        mv = memoryview(compressed)
        for i in range(0, len(mv), stride):
            row = ",".join(hex_table[b] for b in mv[i : i + stride])
            out.write(f"  {row},\n")
        out.write("};\n\nconstexpr EmbeddedFileDesc kEmbeddedFiles[] = {\n")
        for name, f_off, f_sz in descs:
            out.write(f'  {{"{name}", {f_off}u, {f_sz}u}},\n')
        out.write(
            "};\n\n"
            "constexpr EmbeddedPackedArchive kEmbeddedArchive = {\n"
            "  kCompressedBlob,\n"
            "  sizeof(kCompressedBlob),\n"
            f"  {len(raw_blob)}u,\n"
            f"  0x{crc32_val:08x}u,\n"
            "  kEmbeddedFiles,\n"
            f"  {len(descs)}u,\n"
            "};\n\n"
            "}  // namespace\n\n"
            "const EmbeddedPackedArchive* builtin_embedded_game_archive() noexcept {\n"
            "  return &kEmbeddedArchive;\n"
            "}\n\n"
            "}  // namespace pal\n"
        )

    os.replace(tmp_path, args.output)
    print(
        f"[embed-vfs] Packed {len(descs)} files: {len(raw_blob)} B -> "
        f"{len(compressed)} B zlib (CRC32=0x{crc32_val:08x})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
