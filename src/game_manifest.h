#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace pal {

struct ManifestEntry {
  const char* filename;
  std::uint64_t size;
  const char* sha256_hex;
};

struct ManifestCheckResult {
  bool ok = false;
  std::filesystem::path resolved_dir;
  std::string default_exe;  // Best verified EXE found (e.g. "PAL!.EXE")
  std::vector<std::string> errors;
};

// Standalone clean-room SHA-256 hex digest helper.
std::string sha256_hex(std::span<const std::uint8_t> data);

// Returns the 22 core data/font/driver files of Traditional Chinese DOS PAL.
std::span<const ManifestEntry> immutable_game_manifest();

// Returns the 4 supported Traditional Chinese DOS PAL executable variants.
std::span<const ManifestEntry> supported_exe_manifest();

// Resolves the user-supplied game directory from explicit CLI arg,
// $PAL_GAME_DIR, <exe_dir>/pal_game_dir.txt, <exe_dir>/pal, or
// $XDG_DATA_HOME/pal/game, and validates the core files + executable.
ManifestCheckResult resolve_and_verify_game_dir(
    const std::string& cli_game_dir,
    const std::filesystem::path& exe_path);

}  // namespace pal
