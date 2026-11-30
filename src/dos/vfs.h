#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "dos/embedded_vfs.h"
#include "midi_synth.h"

namespace pal {

struct DosDirMatch {
  std::string dos_name;  // Uppercase 8.3 name (<= 12 chars + NUL)
  std::uint32_t size = 0;
  std::uint16_t dos_time = 0;
  std::uint16_t dos_date = 0x1EEBu;  // 1995-07-11 default
  std::uint8_t attr = 0x20;          // Archive
};

class CaseInsensitiveVfs {
 public:
  CaseInsensitiveVfs() = default;
  explicit CaseInsensitiveVfs(std::filesystem::path root_dir,
                              std::filesystem::path save_dir = {});
  CaseInsensitiveVfs(std::filesystem::path root_dir,
                     std::filesystem::path save_dir,
                     std::shared_ptr<const EmbeddedGameVfs> embedded_vfs);

  void set_directories(std::filesystem::path root_dir,
                       std::filesystem::path save_dir = {});
  void set_embedded_vfs(std::shared_ptr<const EmbeddedGameVfs> embedded_vfs) {
    embedded_vfs_ = std::move(embedded_vfs);
  }

  // Installs a virtual in-memory read override for a root DOS 8.3 file
  // (e.g. "1.RPG" from `--load-save`, normalized "SETUP.DAT" for OPL2+SB, or
  // read-only virtual `SSS.MKF`/`M.MSG` overrides for `--endings`).
  // Mutable overrides (`read_only == false`, default) are materialized/cleared
  // if the guest opens them for write. Read-only overrides (`read_only == true`)
  // stay strictly in memory even on R/W opens (e.g. QuickBASIC `AL=02h`) and
  // never materialize onto disk or overwrite base files.
  void set_memory_override(std::string_view dos_name,
                           std::vector<std::uint8_t> bytes,
                           bool read_only = false);
  bool is_read_only_memory_override(std::string_view dos_path) const;
  void clear_memory_override(std::string_view dos_name);
  void clear_all_memory_overrides();

  // Stages a bookmark save from `<path>` (or numeric index `0..48` under
  // `<root_dir>/SAVES/<N>.rpg`) as virtual `1.RPG` without mutating `root_dir_`.
  bool stage_bookmark_save(std::string_view spec,
                           std::string* out_error = nullptr);

  // Installs an in-memory normalized `SETUP.DAT` for either OPL2 RIX (`mode ==
  // MusicMode::Opl`: flags=1, sfx=1, irq=7, sb=0x220, mpu=0) or General MIDI
  // (`mode == MusicMode::Midi`: flags=3, sfx=1, irq=7, sb=0x220, mpu=0x330).
  void ensure_audio_setup_override(MusicMode mode);
  void ensure_opl_sb_setup_override() {
    ensure_audio_setup_override(MusicMode::Opl);
  }

  const std::filesystem::path& root_dir() const { return root_dir_; }
  const std::filesystem::path& save_dir() const { return save_dir_; }
  bool has_isolated_save_dir() const;
  const std::shared_ptr<const EmbeddedGameVfs>& embedded_vfs() const {
    return embedded_vfs_;
  }

  enum class DosDeviceKind : std::uint8_t {
    None = 0,
    Rejected,
    Emm,
    NulOrCon,
  };

  static bool is_same_directory(const std::filesystem::path& a,
                                const std::filesystem::path& b);
  static bool is_valid_write_path(std::string_view dos_path);
  static DosDeviceKind classify_device(std::string_view dos_path) noexcept;
  static bool is_rejected_device(std::string_view dos_path);
  static bool is_emm_device(std::string_view dos_path);
  static bool is_nul_or_con_device(std::string_view dos_path);
  static std::string normalize_dos_relpath(std::string_view dos_path);
  static std::string dos_basename_upper(std::string_view dos_path);

  std::optional<std::span<const std::uint8_t>> resolve_memory_override(
      std::string_view dos_path) const;
  std::optional<std::filesystem::path> resolve_for_read(
      std::string_view dos_path) const;
  std::optional<std::span<const std::uint8_t>> resolve_embedded_for_read(
      std::string_view dos_path) const;
  bool read_all_bytes(std::string_view dos_path,
                      std::vector<std::uint8_t>& out) const;
  // Reads immutable base game asset bytes directly from `root_dir_` or
  // `embedded_vfs_`, bypassing `save_dir_` and `mem_overrides_`.
  bool read_base_asset_bytes(std::string_view dos_path,
                             std::vector<std::uint8_t>& out) const;
  std::optional<std::filesystem::path> resolve_for_write(
      std::string_view dos_path, bool truncate_or_create);
  std::optional<std::filesystem::path> resolve_existing_in_write_dir(
      std::string_view dos_path) const;

  std::vector<DosDirMatch> find_matching(std::string_view dos_pattern) const;

 private:
  static bool wildcard_match(std::string_view pattern, std::string_view name);

  struct MemoryOverride {
    std::vector<std::uint8_t> bytes;
    bool read_only = false;
  };

  std::filesystem::path root_dir_;
  std::filesystem::path save_dir_;
  bool isolated_save_dir_ = false;
  std::shared_ptr<const EmbeddedGameVfs> embedded_vfs_;
  std::unordered_map<std::string, MemoryOverride> mem_overrides_;
};

}  // namespace pal
