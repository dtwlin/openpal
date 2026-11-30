#include "dos/vfs.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>

#include "util/byte_util.h"
#include "util/string_util.h"

namespace pal {
namespace {

std::string_view leaf_device_stem_raw(std::string_view dos_path) noexcept {
  while (!dos_path.empty() &&
         (dos_path.back() == '\0' || dos_path.back() == '\r' ||
          dos_path.back() == '\n' || dos_path.back() == ' ')) {
    dos_path.remove_suffix(1u);
  }
  if (dos_path.size() >= 2u &&
      std::isalpha(static_cast<unsigned char>(dos_path[0])) &&
      dos_path[1] == ':') {
    dos_path.remove_prefix(2u);
  }
  const std::size_t sep = dos_path.find_last_of("/\\");
  const std::string_view leaf =
      (sep == std::string_view::npos) ? dos_path : dos_path.substr(sep + 1u);
  return util::trim_win32_device_stem_raw(leaf);
}

void ensure_owner_rw(const std::filesystem::path& path) noexcept {
  std::error_code perm_ec;
  std::filesystem::permissions(
      path,
      std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
      std::filesystem::perm_options::add, perm_ec);
}

bool has_invalid_dos_chars(std::string_view sv) {
  for (char ch : sv) {
    const auto uc = static_cast<unsigned char>(ch);
    if (uc <= 0x1Fu || uc >= 0x7Fu || ch == ':' || ch == '*' || ch == '?' ||
        ch == '<' || ch == '>' || ch == '"' || ch == '|') {
      return true;
    }
  }
  return false;
}

bool has_reserved_segment(std::string_view rel) {
  std::size_t pos = 0u;
  while (pos < rel.size()) {
    const auto next = rel.find('/', pos);
    const std::string_view part =
        (next == std::string_view::npos) ? rel.substr(pos)
                                         : rel.substr(pos, next - pos);
    if (!part.empty() && util::is_dos_special_device_stem(part)) {
      return true;
    }
    pos = (next == std::string_view::npos) ? rel.size() : (next + 1u);
  }
  return false;
}

bool validate_write_leaf(std::string_view dos_path, std::string& out_rel) {
  out_rel.clear();
  std::string_view raw = dos_path;
  while (!raw.empty() && raw.back() == '\0') {
    raw.remove_suffix(1u);
  }
  if (raw.empty() || raw.back() == '.' || raw.back() == ' ') {
    return false;
  }
  for (char ch : raw) {
    const auto uc = static_cast<unsigned char>(ch);
    if (uc <= 0x1Fu || uc >= 0x7Fu || ch == '*' || ch == '?' || ch == '<' ||
        ch == '>' || ch == '"' || ch == '|') {
      return false;
    }
  }

  std::string rel = CaseInsensitiveVfs::normalize_dos_relpath(raw);
  if (rel.empty() || rel == "." || rel == ".." || rel.back() == '.' ||
      rel.back() == ' ' || rel.find('/') != std::string::npos ||
      rel.find("..") != std::string::npos || has_invalid_dos_chars(rel) ||
      has_reserved_segment(rel)) {
    return false;
  }
  out_rel = std::move(rel);
  return true;
}

bool contains_parent_ref(std::string_view rel) {
  std::size_t pos = 0;
  while (pos < rel.size()) {
    const auto next = rel.find('/', pos);
    const std::string_view part =
        (next == std::string_view::npos) ? rel.substr(pos)
                                         : rel.substr(pos, next - pos);
    if (part == "..") {
      return true;
    }
    pos = (next == std::string_view::npos) ? rel.size() : (next + 1);
  }
  return false;
}

std::optional<std::filesystem::path> lookup_case_insensitive(
    const std::filesystem::path& base, std::string_view rel,
    bool require_regular_file = true) {
  if (base.empty() || rel.empty()) {
    return std::nullopt;
  }
  if (require_regular_file && rel.back() == '/') {
    return std::nullopt;
  }
  std::error_code ec;
  std::filesystem::path cur = base;
  std::size_t pos = 0;
  bool matched_any = false;
  bool have_last_st = false;
  std::filesystem::file_status last_st{};
  while (pos < rel.size()) {
    const auto next = rel.find('/', pos);
    const std::string_view part =
        (next == std::string_view::npos) ? rel.substr(pos)
                                         : rel.substr(pos, next - pos);
    pos = (next == std::string_view::npos) ? rel.size() : (next + 1);
    if (part.empty() || part == ".") {
      continue;
    }
    if (part == "..") {
      return std::nullopt;
    }
    auto try_direct_segment = [&](std::string_view seg_name) -> bool {
      const std::filesystem::path cand = cur / util::utf8_to_path(seg_name);
      std::error_code cand_ec;
      const auto st = std::filesystem::symlink_status(cand, cand_ec);
      if (cand_ec || !std::filesystem::exists(st) ||
          std::filesystem::is_symlink(st)) {
        return false;
      }
      cur = cand;
      last_st = st;
      have_last_st = true;
      return true;
    };

    bool matched = try_direct_segment(part);
    std::string want;
    if (!matched) {
      want = util::ascii_upper(part);
      if (want != part) {
        matched = try_direct_segment(want);
      }
    }
    if (!matched) {
      have_last_st = false;
      for (const auto& ent : std::filesystem::directory_iterator(cur, ec)) {
        std::error_code sym_ec;
        if (ent.is_symlink(sym_ec) || sym_ec) {
          continue;
        }
        if (util::ascii_upper(util::path_to_utf8(ent.path().filename())) ==
            want) {
          cur = ent.path();
          matched = true;
          break;
        }
      }
    }
    if (!matched) {
      return std::nullopt;
    }
    matched_any = true;
  }
  if (!matched_any) {
    return std::nullopt;
  }
  std::error_code st_ec;
  const auto st =
      have_last_st ? last_st : std::filesystem::symlink_status(cur, st_ec);
  if (st_ec || std::filesystem::is_symlink(st)) {
    return std::nullopt;
  }
  if (require_regular_file) {
    if (!std::filesystem::is_regular_file(st)) {
      return std::nullopt;
    }
  } else {
    if (!std::filesystem::is_directory(st)) {
      return std::nullopt;
    }
  }
  return cur;
}

bool read_host_file_bytes(const std::filesystem::path& path,
                          std::vector<std::uint8_t>& out) {
  constexpr std::size_t kMaxHostFileBytes = 256u * 1024u * 1024u;
  out.clear();
  std::error_code st_ec;
  if (!std::filesystem::is_regular_file(path, st_ec) || st_ec) {
    return false;
  }
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs) {
    return false;
  }
  const auto end_pos = ifs.tellg();
  if (end_pos < 0) {
    return false;
  }
  const auto fsize = static_cast<std::size_t>(end_pos);
  if (fsize > kMaxHostFileBytes) {
    return false;
  }
  out.resize(fsize);
  if (fsize > 0u) {
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(out.data()),
                  static_cast<std::streamsize>(fsize))) {
      out.clear();
      return false;
    }
  }
  return true;
}

}  // namespace

CaseInsensitiveVfs::CaseInsensitiveVfs(std::filesystem::path root_dir,
                                       std::filesystem::path save_dir) {
  set_directories(std::move(root_dir), std::move(save_dir));
}

CaseInsensitiveVfs::CaseInsensitiveVfs(
    std::filesystem::path root_dir, std::filesystem::path save_dir,
    std::shared_ptr<const EmbeddedGameVfs> embedded_vfs)
    : embedded_vfs_(std::move(embedded_vfs)) {
  set_directories(std::move(root_dir), std::move(save_dir));
}

void CaseInsensitiveVfs::set_directories(std::filesystem::path root_dir,
                                         std::filesystem::path save_dir) {
  root_dir_ = std::move(root_dir);
  save_dir_ = save_dir.empty() ? root_dir_ : std::move(save_dir);
  isolated_save_dir_ =
      !save_dir_.empty() && !is_same_directory(save_dir_, root_dir_);
}

bool CaseInsensitiveVfs::is_same_directory(const std::filesystem::path& a,
                                           const std::filesystem::path& b) {
  if (a.empty() && b.empty()) {
    return true;
  }
  if (a.empty() || b.empty()) {
    return false;
  }
  std::error_code ec;
  if (std::filesystem::equivalent(a, b, ec) && !ec) {
    return true;
  }
  std::error_code ca_ec;
  std::error_code cb_ec;
  const auto ca = std::filesystem::weakly_canonical(a, ca_ec);
  const auto cb = std::filesystem::weakly_canonical(b, cb_ec);
  if (!ca_ec && !cb_ec) {
    return ca == cb;
  }
  return a.lexically_normal() == b.lexically_normal();
}

bool CaseInsensitiveVfs::has_isolated_save_dir() const {
  return isolated_save_dir_;
}

bool CaseInsensitiveVfs::is_valid_write_path(std::string_view dos_path) {
  std::string rel;
  return validate_write_leaf(dos_path, rel);
}

void CaseInsensitiveVfs::set_memory_override(std::string_view dos_name,
                                             std::vector<std::uint8_t> bytes,
                                             bool read_only) {
  const std::string key = dos_basename_upper(dos_name);
  if (!key.empty()) {
    mem_overrides_[key] = MemoryOverride{std::move(bytes), read_only};
  }
}

bool CaseInsensitiveVfs::is_read_only_memory_override(
    std::string_view dos_path) const {
  if (mem_overrides_.empty() ||
      classify_device(dos_path) != DosDeviceKind::None) {
    return false;
  }
  const std::string rel = normalize_dos_relpath(dos_path);
  if (rel.empty() || rel.find('/') != std::string::npos ||
      contains_parent_ref(rel) || has_invalid_dos_chars(rel) ||
      has_reserved_segment(rel)) {
    return false;
  }
  const auto it = mem_overrides_.find(util::ascii_upper(rel));
  return it != mem_overrides_.end() && it->second.read_only;
}

void CaseInsensitiveVfs::clear_memory_override(std::string_view dos_name) {
  const std::string key = dos_basename_upper(dos_name);
  mem_overrides_.erase(key);
}

void CaseInsensitiveVfs::clear_all_memory_overrides() {
  mem_overrides_.clear();
}

bool CaseInsensitiveVfs::stage_bookmark_save(std::string_view spec,
                                             std::string* out_error) {
  if (spec.empty()) {
    if (out_error) *out_error = "Empty --load-save argument.";
    return false;
  }

  std::filesystem::path src_path;
  int bookmark_idx = -1;
  if (util::parse_int_strict(spec, 0, 999, bookmark_idx)) {
    const std::string rel = "SAVES/" + std::to_string(bookmark_idx) + ".RPG";
    if (auto found = lookup_case_insensitive(root_dir_, rel)) {
      src_path = std::move(*found);
    } else if (auto found_save = lookup_case_insensitive(save_dir_, rel)) {
      src_path = std::move(*found_save);
    } else {
      if (out_error) {
        *out_error = "Bookmark save not found: " + rel;
      }
      return false;
    }
  } else {
    src_path = util::utf8_to_path(spec);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(src_path, ec) || ec) {
      if (auto rel_hit = resolve_for_read(spec)) {
        src_path = std::move(*rel_hit);
      } else {
        if (out_error) {
          *out_error = "Save file not found: " + std::string(spec);
        }
        return false;
      }
    }
  }

  std::vector<std::uint8_t> bytes;
  if (!read_host_file_bytes(src_path, bytes) || bytes.empty()) {
    if (out_error) {
      *out_error = "Failed to read save file: " + util::path_to_utf8(src_path);
    }
    return false;
  }
  set_memory_override("1.RPG", std::move(bytes));
  return true;
}

void CaseInsensitiveVfs::ensure_audio_setup_override(MusicMode mode) {
  std::vector<std::uint8_t> setup;
  if (!read_all_bytes("SETUP.DAT", setup) || setup.size() != 20u) {
    setup.assign(20u, 0u);
    // Default XT arrow scancodes: Left=0x4B, Up=0x48, Right=0x4D, Down=0x50
    setup[0] = 0x4Bu;
    setup[2] = 0x48u;
    setup[4] = 0x4Du;
    setup[6] = 0x50u;
  }
  const std::uint16_t want_music_flags = (mode == MusicMode::Midi) ? 3u : 1u;
  const std::uint16_t want_mpu_port =
      (mode == MusicMode::Midi) ? Mpu401Device::kDataPort : 0x0000u;

  const std::uint16_t music_mode = util::read_le16(setup.data() + 8u);
  const std::uint16_t sfx_mode = util::read_le16(setup.data() + 10u);
  const std::uint16_t sb_irq = util::read_le16(setup.data() + 12u);
  const std::uint16_t sb_port = util::read_le16(setup.data() + 14u);
  const std::uint16_t mpu_port = util::read_le16(setup.data() + 16u);
  if (music_mode == want_music_flags && sfx_mode == 1u && sb_irq == 7u &&
      sb_port == 0x0220u && mpu_port == want_mpu_port) {
    return;
  }
  util::write_le16(setup.data() + 8u, want_music_flags);
  util::write_le16(setup.data() + 10u, 1u);
  util::write_le16(setup.data() + 12u, 7u);
  util::write_le16(setup.data() + 14u, 0x0220u);
  util::write_le16(setup.data() + 16u, want_mpu_port);
  set_memory_override("SETUP.DAT", std::move(setup));
}

std::string CaseInsensitiveVfs::normalize_dos_relpath(
    std::string_view dos_path) {
  std::string s(dos_path);
  while (!s.empty() &&
         (s.back() == '\0' || s.back() == '\r' || s.back() == '\n' ||
          s.back() == ' ')) {
    s.pop_back();
  }
  if (s.size() >= 2 && std::isalpha(static_cast<unsigned char>(s[0])) &&
      s[1] == ':') {
    s = s.substr(2);
  }
  for (char& c : s) {
    const auto uc = static_cast<unsigned char>(c);
    if (uc <= 0x1Fu || uc >= 0x7Fu || c == ':') {
      return {};
    }
    if (c == '\\') {
      c = '/';
    }
  }
  while (!s.empty()) {
    if (s.front() == '/') {
      s.erase(s.begin());
    } else if (s.starts_with("./")) {
      s.erase(0u, 2u);
    } else {
      break;
    }
  }
  return s;
}

std::string CaseInsensitiveVfs::dos_basename_upper(std::string_view dos_path) {
  std::string norm = normalize_dos_relpath(dos_path);
  const auto slash = norm.rfind('/');
  if (slash != std::string::npos) {
    norm = norm.substr(slash + 1);
  }
  return util::ascii_upper(norm);
}

CaseInsensitiveVfs::DosDeviceKind CaseInsensitiveVfs::classify_device(
    std::string_view dos_path) noexcept {
  char buf[16];
  const std::string_view dev =
      util::ascii_upper_stack(leaf_device_stem_raw(dos_path), buf);
  if (dev.empty()) {
    return DosDeviceKind::None;
  }
  if (dev == "EMMXXXX0") {
    return DosDeviceKind::Emm;
  }
  if (dev == "NUL" || dev == "CON") {
    return DosDeviceKind::NulOrCon;
  }
  if (util::is_dos_special_device_upper(dev)) {
    return DosDeviceKind::Rejected;
  }
  return DosDeviceKind::None;
}

bool CaseInsensitiveVfs::is_rejected_device(std::string_view dos_path) {
  return classify_device(dos_path) == DosDeviceKind::Rejected;
}

bool CaseInsensitiveVfs::is_emm_device(std::string_view dos_path) {
  return classify_device(dos_path) == DosDeviceKind::Emm;
}

bool CaseInsensitiveVfs::is_nul_or_con_device(std::string_view dos_path) {
  return classify_device(dos_path) == DosDeviceKind::NulOrCon;
}

std::optional<std::span<const std::uint8_t>>
CaseInsensitiveVfs::resolve_memory_override(std::string_view dos_path) const {
  if (mem_overrides_.empty() ||
      classify_device(dos_path) != DosDeviceKind::None) {
    return std::nullopt;
  }
  const std::string rel = normalize_dos_relpath(dos_path);
  if (rel.empty() || rel.find('/') != std::string::npos ||
      contains_parent_ref(rel) || has_invalid_dos_chars(rel) ||
      has_reserved_segment(rel)) {
    return std::nullopt;
  }
  const auto it = mem_overrides_.find(util::ascii_upper(rel));
  if (it == mem_overrides_.end()) {
    return std::nullopt;
  }
  return std::span<const std::uint8_t>(it->second.bytes.data(),
                                       it->second.bytes.size());
}

std::optional<std::filesystem::path> CaseInsensitiveVfs::resolve_for_read(
    std::string_view dos_path) const {
  if (classify_device(dos_path) != DosDeviceKind::None) {
    return std::nullopt;
  }
  const std::string rel = normalize_dos_relpath(dos_path);
  if (rel.empty() || rel == "." || rel.back() == '/' ||
      contains_parent_ref(rel) || has_invalid_dos_chars(rel) ||
      has_reserved_segment(rel)) {
    return std::nullopt;
  }
  if (isolated_save_dir_) {
    if (auto hit = lookup_case_insensitive(save_dir_, rel, true)) {
      return hit;
    }
  }
  return lookup_case_insensitive(root_dir_, rel, true);
}

std::optional<std::span<const std::uint8_t>>
CaseInsensitiveVfs::resolve_embedded_for_read(std::string_view dos_path) const {
  if (embedded_vfs_ == nullptr ||
      classify_device(dos_path) != DosDeviceKind::None) {
    return std::nullopt;
  }
  const std::string rel = normalize_dos_relpath(dos_path);
  if (rel.empty() || rel == "." || contains_parent_ref(rel) ||
      has_invalid_dos_chars(rel) || has_reserved_segment(rel)) {
    return std::nullopt;
  }
  return embedded_vfs_->try_find_file(rel);
}

bool CaseInsensitiveVfs::read_all_bytes(std::string_view dos_path,
                                        std::vector<std::uint8_t>& out) const {
  out.clear();
  if (auto ov = resolve_memory_override(dos_path)) {
    out.assign(ov->begin(), ov->end());
    return true;
  }
  if (auto host_path = resolve_for_read(dos_path)) {
    return read_host_file_bytes(*host_path, out);
  }
  if (auto mem = resolve_embedded_for_read(dos_path)) {
    out.assign(mem->begin(), mem->end());
    return true;
  }
  return false;
}

bool CaseInsensitiveVfs::read_base_asset_bytes(
    std::string_view dos_path, std::vector<std::uint8_t>& out) const {
  out.clear();
  if (classify_device(dos_path) != DosDeviceKind::None) {
    return false;
  }
  const std::string rel = normalize_dos_relpath(dos_path);
  if (rel.empty() || rel == "." || rel.back() == '/' ||
      contains_parent_ref(rel) || has_invalid_dos_chars(rel) ||
      has_reserved_segment(rel)) {
    return false;
  }
  if (auto host_path = lookup_case_insensitive(root_dir_, rel, true)) {
    return read_host_file_bytes(*host_path, out);
  }
  if (embedded_vfs_ != nullptr) {
    if (auto mem = embedded_vfs_->try_find_file(rel)) {
      out.assign(mem->begin(), mem->end());
      return true;
    }
  }
  return false;
}

std::optional<std::filesystem::path> CaseInsensitiveVfs::resolve_for_write(
    std::string_view dos_path, bool truncate_or_create) {
  std::string rel;
  if (!validate_write_leaf(dos_path, rel)) {
    return std::nullopt;
  }
  const std::filesystem::path target_base =
      save_dir_.empty() ? root_dir_ : save_dir_;
  if (target_base.empty()) {
    return std::nullopt;
  }
  const std::string upper_rel = util::ascii_upper(rel);
  if (const auto ro_it = mem_overrides_.find(upper_rel);
      ro_it != mem_overrides_.end() && ro_it->second.read_only) {
    return std::nullopt;
  }
  std::error_code ec;
  std::filesystem::create_directories(target_base, ec);
  isolated_save_dir_ =
      !save_dir_.empty() && !is_same_directory(save_dir_, root_dir_);
  const bool using_cow_save_dir = !is_same_directory(target_base, root_dir_);

  auto existing = lookup_case_insensitive(target_base, rel, true);
  const std::filesystem::path dst =
      existing ? *existing : (target_base / util::utf8_to_path(upper_rel));
  {
    std::error_code sym_ec;
    const auto dst_st = std::filesystem::symlink_status(dst, sym_ec);
    if (!sym_ec && (std::filesystem::is_symlink(dst_st) ||
                    (std::filesystem::exists(dst_st) &&
                     !std::filesystem::is_regular_file(dst_st)))) {
      return std::nullopt;
    }
  }

  // If the guest opens a staged mutable memory-override file for write,
  // materialize it (when not truncating) or supersede it cleanly after symlink
  // validation.
  auto ov_it = mem_overrides_.find(upper_rel);
  if (ov_it != mem_overrides_.end()) {
    if (existing && using_cow_save_dir) {
      ensure_owner_rw(dst);
    }
    if (!truncate_or_create) {
      std::ofstream ofs(dst, std::ios::binary | std::ios::trunc);
      if (!ofs ||
          (!ov_it->second.bytes.empty() &&
           !ofs.write(reinterpret_cast<const char*>(ov_it->second.bytes.data()),
                      static_cast<std::streamsize>(
                          ov_it->second.bytes.size())))) {
        ofs.close();
        if (!existing) {
          std::filesystem::remove(dst, ec);
        }
        return std::nullopt;
      }
      ofs.flush();
      if (!ofs.good()) {
        ofs.close();
        if (!existing) {
          std::filesystem::remove(dst, ec);
        }
        return std::nullopt;
      }
      ofs.close();
    }
    mem_overrides_.erase(ov_it);
    return dst;
  }

  if (existing) {
    if (using_cow_save_dir) {
      ensure_owner_rw(*existing);
    }
    return existing;
  }

  if (!truncate_or_create && using_cow_save_dir) {
    if (auto orig = lookup_case_insensitive(root_dir_, rel, true)) {
      std::filesystem::copy_file(
          *orig, dst, std::filesystem::copy_options::overwrite_existing, ec);
      if (!ec) {
        ensure_owner_rw(dst);
        return dst;
      }
    } else if (embedded_vfs_ != nullptr) {
      if (auto bytes = embedded_vfs_->try_find_file(upper_rel)) {
        std::ofstream ofs(dst, std::ios::binary | std::ios::trunc);
        if (ofs &&
            (bytes->empty() ||
             ofs.write(reinterpret_cast<const char*>(bytes->data()),
                       static_cast<std::streamsize>(bytes->size())))) {
          ofs.flush();
          if (ofs.good()) {
            ofs.close();
            return dst;
          }
        }
        std::filesystem::remove(dst, ec);
      }
    }
    return std::nullopt;
  }
  if (!truncate_or_create) {
    return std::nullopt;
  }
  return dst;
}

std::optional<std::filesystem::path>
CaseInsensitiveVfs::resolve_existing_in_write_dir(
    std::string_view dos_path) const {
  std::string rel;
  if (!validate_write_leaf(dos_path, rel)) {
    return std::nullopt;
  }
  const std::filesystem::path target_base =
      save_dir_.empty() ? root_dir_ : save_dir_;
  if (target_base.empty()) {
    return std::nullopt;
  }
  return lookup_case_insensitive(target_base, rel, true);
}

bool CaseInsensitiveVfs::wildcard_match(std::string_view pattern,
                                        std::string_view name) {
  const auto p_dot = pattern.find('.');
  if (p_dot != std::string_view::npos && pattern != "*.*") {
    const auto n_dot = name.find('.');
    const std::string_view p_stem = pattern.substr(0, p_dot);
    const std::string_view p_ext = pattern.substr(p_dot + 1);
    const std::string_view n_stem =
        (n_dot == std::string_view::npos) ? name : name.substr(0, n_dot);
    const std::string_view n_ext =
        (n_dot == std::string_view::npos) ? std::string_view{}
                                          : name.substr(n_dot + 1);
    return wildcard_match(p_stem, n_stem) && wildcard_match(p_ext, n_ext);
  }
  if (pattern == "*.*") {
    return true;
  }

  std::size_t pi = 0;
  std::size_t ni = 0;
  std::size_t star_p = std::string_view::npos;
  std::size_t star_n = 0;

  while (ni < name.size()) {
    if (pi < pattern.size() && (pattern[pi] == '?' || pattern[pi] == name[ni])) {
      ++pi;
      ++ni;
    } else if (pi < pattern.size() && pattern[pi] == '*') {
      star_p = pi++;
      star_n = ni;
    } else if (star_p != std::string_view::npos) {
      pi = star_p + 1;
      ni = ++star_n;
    } else {
      return false;
    }
  }
  while (pi < pattern.size() && (pattern[pi] == '*' || pattern[pi] == '?')) {
    ++pi;
  }
  return pi == pattern.size();
}

std::vector<DosDirMatch> CaseInsensitiveVfs::find_matching(
    std::string_view dos_pattern) const {
  // Reject illegal control/non-ASCII/special characters upfront so invalid
  // patterns (e.g. "C:D:*.*", "\x01") never silently collapse to "*.*".
  std::string_view raw = dos_pattern;
  while (!raw.empty() &&
         (raw.back() == '\0' || raw.back() == '\r' || raw.back() == '\n' ||
          raw.back() == ' ')) {
    raw.remove_suffix(1u);
  }
  if (raw.size() >= 2u &&
      std::isalpha(static_cast<unsigned char>(raw[0])) && raw[1] == ':') {
    raw.remove_prefix(2u);
  }
  for (char ch : raw) {
    const auto uc = static_cast<unsigned char>(ch);
    if (uc <= 0x1Fu || uc >= 0x7Fu || ch == ':' || ch == '<' || ch == '>' ||
        ch == '"' || ch == '|') {
      return {};
    }
  }

  const std::string norm = normalize_dos_relpath(dos_pattern);
  if (contains_parent_ref(norm) || has_reserved_segment(norm)) {
    return {};
  }

  std::string dir_part;
  std::string file_pat = norm;
  const auto slash = norm.rfind('/');
  if (slash != std::string::npos) {
    dir_part = norm.substr(0, slash);
    file_pat = norm.substr(slash + 1);
  }
  while (dir_part == ".") {
    dir_part.clear();
  }
  if (file_pat == ".") {
    return {};
  }
  if (file_pat.empty()) {
    file_pat = "*.*";
  }
  const std::string up_pat = util::ascii_upper(file_pat);

  std::unordered_map<std::string, DosDirMatch> merged;

  auto scan_dir = [&](const std::filesystem::path& base_dir) {
    if (base_dir.empty()) {
      return;
    }
    std::filesystem::path target_dir = base_dir;
    if (!dir_part.empty()) {
      auto resolved = lookup_case_insensitive(base_dir, dir_part, false);
      if (!resolved) {
        return;
      }
      target_dir = std::move(*resolved);
    }

    std::error_code ec;
    if (!std::filesystem::is_directory(target_dir, ec) || ec) {
      return;
    }
    for (const auto& ent : std::filesystem::directory_iterator(target_dir, ec)) {
      std::error_code sym_ec;
      if (ent.is_symlink(sym_ec) || sym_ec) {
        continue;
      }
      std::error_code reg_ec;
      if (!ent.is_regular_file(reg_ec) || reg_ec) {
        continue;
      }
      const std::string up_name =
          util::ascii_upper(util::path_to_utf8(ent.path().filename()));
      if (up_name.size() > 12u || !wildcard_match(up_pat, up_name)) {
        continue;
      }
      std::error_code sz_ec;
      const auto sz = std::filesystem::file_size(ent.path(), sz_ec);
      merged[up_name] = DosDirMatch{
          .dos_name = up_name,
          .size = sz_ec ? 0u : static_cast<std::uint32_t>(sz),
      };
    }
  };

  if (embedded_vfs_ != nullptr && dir_part.empty()) {
    for (const auto& ent : embedded_vfs_->entries()) {
      const std::string up_name(ent.dos_name);
      if (up_name.size() <= 12u && wildcard_match(up_pat, up_name)) {
        merged[up_name] = DosDirMatch{
            .dos_name = up_name,
            .size = static_cast<std::uint32_t>(ent.data.size()),
            .attr = 0x20u,
        };
      }
    }
  }
  scan_dir(root_dir_);
  if (has_isolated_save_dir()) {
    scan_dir(save_dir_);
  }
  if (dir_part.empty()) {
    for (const auto& [up_name, ov] : mem_overrides_) {
      if (up_name.size() <= 12u && wildcard_match(up_pat, up_name)) {
        merged[up_name] = DosDirMatch{
            .dos_name = up_name,
            .size = static_cast<std::uint32_t>(ov.bytes.size()),
            .attr = ov.read_only ? std::uint8_t{0x01u} : std::uint8_t{0x20u},
        };
      }
    }
  }

  std::vector<DosDirMatch> out;
  out.reserve(merged.size());
  for (auto& kv : merged) {
    out.push_back(std::move(kv.second));
  }
  std::sort(out.begin(), out.end(),
            [](const DosDirMatch& a, const DosDirMatch& b) {
              return a.dos_name < b.dos_name;
            });
  return out;
}

}  // namespace pal
