#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pal {

class CaseInsensitiveVfs;
class XmsManager;

// Ending route selection for DOS PAL (`PAL!.EXE` / `PALS!.EXE`).
// `Canonical` keeps original 1995 `SSS.MKF` / `M.MSG` completely unmodified.
enum class EndingsMode : std::uint8_t {
  Canonical = 0,  // Default: 100% original 1995 ending
  Branching,      // Organic in-game relic checks + dialogue choices + 5 routes
  Golden,         // Direct override: True Reunion / Golden Ending
  Linger,         // Direct override: Zhao Ling'er Fairy Island Ending
  Yueru,          // Direct override: Lin Yueru Jianghu Ending
  Anu,            // Direct override: Anu Miaojiang / Sword Immortal Ending
};

bool parse_endings_mode(std::string_view text, EndingsMode& out) noexcept;
const char* endings_mode_name(EndingsMode mode) noexcept;

struct PatchedEndingsArchives {
  std::vector<std::uint8_t> sss_mkf;
  std::vector<std::uint8_t> m_msg;
  std::uint32_t added_messages = 0u;
  std::uint32_t added_scripts = 0u;
  std::uint32_t chunk3_bytes = 0u;
  std::uint32_t chunk4_bytes = 0u;
};

// Encodes clean-room UTF-8 Traditional Chinese text into Big5 bytes using the
// verified `WOR16.ASC` glyph subset. If `wor16_asc` is non-empty, it must have
// an even byte length (`>= 2`) and every emitted double-byte Big5 code is
// verified to exist inside `wor16_asc`.
bool encode_endings_big5(std::string_view utf8,
                         std::span<const std::uint8_t> wor16_asc,
                         std::vector<std::uint8_t>& out_big5,
                         std::string* out_error = nullptr);

// Builds in-memory patched `SSS.MKF` and `M.MSG` archives for `mode` without
// modifying any files on disk. Returns false on invalid/truncated input
// archives or when `mode == EndingsMode::Canonical` (no override needed).
bool build_endings_archive_overrides(
    EndingsMode mode, std::span<const std::uint8_t> base_sss_mkf,
    std::span<const std::uint8_t> base_m_msg,
    std::span<const std::uint8_t> wor16_asc, PatchedEndingsArchives& out,
    std::string* out_error = nullptr);

// Reads immutable base `SSS.MKF`, `M.MSG`, and optional `WOR16.ASC` directly
// from `vfs` (`read_base_asset_bytes`) and installs read-only virtual in-memory
// `SSS.MKF` + `M.MSG` overrides for non-canonical modes.
// If `xms` is provided, manages only the `52 KB` / `332 KB` EMB minimum-size
// overrides (preserving unrelated overrides such as `78 -> 80 KB` `WOR16.FON`)
// when extended Chunk 3 / Chunk 4 exceed `PAL!.EXE`'s compile-time allocations.
// For `EndingsMode::Canonical`, clears prior endings overrides and returns true.
bool install_endings_vfs_overrides(CaseInsensitiveVfs& vfs, EndingsMode mode,
                                   std::string* out_error = nullptr,
                                   XmsManager* xms = nullptr);

}  // namespace pal
