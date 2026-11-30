#include "dos/dos_kernel.h"

#include <algorithm>
#include <array>
#include <iostream>

#include "dos/dos_kernel_internal.h"
#include "util/byte_util.h"
#include "x86emu_clean.h"

namespace pal {

void DosKernel::close_files_owned_by(std::uint16_t owner_psp) {
  for (int i = 5; i < kMaxFiles; ++i) {
    if (files_[i].kind != HandleKind::Unused &&
        files_[i].owner_psp == owner_psp) {
      if (files_[i].stream.is_open()) {
        files_[i].stream.flush();
        files_[i].stream.close();
      }
      files_[i] = FileSlot{};
    }
  }
}

void DosKernel::close_handles_for_host_path(const std::filesystem::path& path) {
  if (path.empty()) {
    return;
  }
  for (int i = 5; i < kMaxFiles; ++i) {
    if (files_[i].kind != HandleKind::DiskFile || files_[i].host_path.empty()) {
      continue;
    }
    std::error_code ec;
    const bool same =
        std::filesystem::equivalent(files_[i].host_path, path, ec)
            ? true
            : (!ec ? false : (files_[i].host_path == path));
    if (same) {
      if (files_[i].stream.is_open()) {
        files_[i].stream.flush();
        files_[i].stream.close();
      }
      files_[i] = FileSlot{};
    }
  }
}

void DosKernel::write_dta_entry(const DosDirMatch& match,
                                std::uint16_t search_idx) {
  const std::uint32_t dta = util::real_mode_linear(dta_seg_, dta_off_);
  guest_write16(dta + 0x13u, search_idx);
  std::array<std::uint8_t, 22> rec{};
  rec[0] = match.attr;
  util::write_le16(rec.data() + 1u, match.dos_time);
  util::write_le16(rec.data() + 3u, match.dos_date);
  util::write_le32(rec.data() + 5u, match.size);
  for (std::size_t i = 0u; i < 12u && i < match.dos_name.size(); ++i) {
    rec[9u + i] = static_cast<std::uint8_t>(match.dos_name[i]);
  }
  guest_write_block(dta + 0x15u, rec.data(), rec.size());
}

void DosKernel::int21_open_or_create(x86emu_t* emu, bool create_mode,
                                     std::uint8_t al,
                                     std::string_view explicit_path) {
  const std::string path = explicit_path.empty()
                               ? read_asciiz(emu->x86.R_DS, emu->x86.R_DX)
                               : std::string(explicit_path);
  if (dos_detail::trace_dos_enabled()) {
    std::cerr << "[dos-trace] " << (create_mode ? "CREATE" : "OPEN") << " '"
              << path << "' al=0x" << std::hex << static_cast<unsigned>(al)
              << std::dec << "\n";
  }

  const auto dev_kind = CaseInsensitiveVfs::classify_device(path);
  if (dev_kind == CaseInsensitiveVfs::DosDeviceKind::Rejected) {
    emu->x86.R_AX = 2u;
    dos_detail::set_cf(emu, true);
    return;
  }

  int slot = -1;
  for (int i = 5; i < kMaxFiles; ++i) {
    if (files_[i].kind == HandleKind::Unused) {
      slot = i;
      break;
    }
  }
  if (slot < 0) {
    emu->x86.R_AX = 4u;
    dos_detail::set_cf(emu, true);
    return;
  }

  if (dev_kind == CaseInsensitiveVfs::DosDeviceKind::Emm) {
    files_[slot] = FileSlot{};
    files_[slot].kind = HandleKind::EmmDevice;
    files_[slot].owner_psp = current_psp_;
    files_[slot].dos_name_upper = "EMMXXXX0";
    emu->x86.R_AX = static_cast<std::uint16_t>(slot);
    dos_detail::set_cf(emu, false);
    return;
  }
  if (dev_kind == CaseInsensitiveVfs::DosDeviceKind::NulOrCon) {
    files_[slot] = FileSlot{};
    files_[slot].kind = HandleKind::NulDevice;
    files_[slot].owner_psp = current_psp_;
    files_[slot].writable = true;
    files_[slot].dos_name_upper = CaseInsensitiveVfs::dos_basename_upper(path);
    emu->x86.R_AX = static_cast<std::uint16_t>(slot);
    dos_detail::set_cf(emu, false);
    return;
  }

  const std::uint8_t access = static_cast<std::uint8_t>(al & 0x07u);
  const bool want_write = create_mode || (access == 1u) || (access == 2u);
  const std::string base_upper = CaseInsensitiveVfs::dos_basename_upper(path);
  const bool is_save_file = is_pal_save_file(base_upper);

  // Staged in-memory overrides (e.g. --load-save -> virtual 1.RPG,
  // normalized OPL2+SB SETUP.DAT, or read-only --endings SSS.MKF/M.MSG)
  // take highest priority for read-only opens. Read-only overrides also
  // satisfy non-creating R/W opens (e.g. QuickBASIC `AL=02h`) strictly in
  // memory without materializing onto disk.
  const bool is_ro_override = vfs_.is_read_only_memory_override(path);
  if (!create_mode && (!want_write || is_ro_override)) {
    if (auto ov = vfs_.resolve_memory_override(path)) {
      files_[slot] = FileSlot{};
      files_[slot].kind = HandleKind::MemoryFile;
      files_[slot].owner_psp = current_psp_;
      files_[slot].writable = false;
      files_[slot].dos_name_upper = base_upper;
      files_[slot].owned_mem.assign(ov->begin(), ov->end());
      files_[slot].mem_data = files_[slot].owned_mem.data();
      files_[slot].mem_size = files_[slot].owned_mem.size();
      files_[slot].mem_pos = 0u;
      ++file_activity_;
      emu->x86.R_AX = static_cast<std::uint16_t>(slot);
      dos_detail::set_cf(emu, false);
      return;
    }
  }

  std::optional<std::filesystem::path> resolved =
      want_write ? vfs_.resolve_for_write(path, create_mode)
                 : vfs_.resolve_for_read(path);

  bool opened_writable = want_write;
  std::fstream fs;
  if (resolved) {
    if (create_mode) {
      fs.open(*resolved,
              std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc);
    } else if (want_write) {
      fs.open(*resolved, std::ios::in | std::ios::out | std::ios::binary);
    } else {
      fs.open(*resolved, std::ios::in | std::ios::binary);
    }
  }
  if (!fs.is_open() && !create_mode && want_write && !is_save_file) {
    if (auto ro = vfs_.resolve_for_read(path)) {
      fs.open(*ro, std::ios::in | std::ios::binary);
      if (fs.is_open()) {
        resolved = ro;
        opened_writable = false;
      }
    }
  }

  if (fs.is_open() && resolved) {
    files_[slot] = FileSlot{};
    files_[slot].kind = HandleKind::DiskFile;
    files_[slot].last_io = FileSlot::LastIo::None;
    files_[slot].owner_psp = current_psp_;
    files_[slot].writable = opened_writable;
    files_[slot].dos_name_upper = base_upper;
    files_[slot].disk_pos = 0u;
    files_[slot].host_path = *resolved;
    files_[slot].stream = std::move(fs);
    ++file_activity_;
    emu->x86.R_AX = static_cast<std::uint16_t>(slot);
    dos_detail::set_cf(emu, false);
    return;
  }

  if (!create_mode && (!want_write || !is_save_file)) {
    if (auto mem = vfs_.resolve_embedded_for_read(path)) {
      files_[slot] = FileSlot{};
      files_[slot].kind = HandleKind::MemoryFile;
      files_[slot].last_io = FileSlot::LastIo::None;
      files_[slot].owner_psp = current_psp_;
      files_[slot].writable = false;
      files_[slot].dos_name_upper = base_upper;
      files_[slot].mem_data = mem->data();
      files_[slot].mem_size = mem->size();
      files_[slot].mem_pos = 0u;
      ++file_activity_;
      emu->x86.R_AX = static_cast<std::uint16_t>(slot);
      dos_detail::set_cf(emu, false);
      return;
    }
  }

  if ((is_save_file || is_ro_override) && want_write &&
      (create_mode || resolved.has_value() || is_ro_override ||
       vfs_.resolve_for_read(path).has_value() ||
       vfs_.resolve_embedded_for_read(path).has_value())) {
    emu->x86.R_AX = 5u;  // Access denied
  } else {
    emu->x86.R_AX = 2u;  // File not found
  }
  dos_detail::set_cf(emu, true);
}

void DosKernel::int21_extended_open(x86emu_t* emu) {
  // INT 21h AH=6Ch: DS:SI = filename, BX = mode, DX = action
  const std::string path = read_asciiz(emu->x86.R_DS, emu->x86.R_SI);
  const std::uint8_t mode = static_cast<std::uint8_t>(emu->x86.R_BX & 0x07u);
  const std::uint16_t action = emu->x86.R_DX;
  const bool exists = vfs_.resolve_memory_override(path).has_value() ||
                      vfs_.resolve_for_read(path).has_value() ||
                      vfs_.resolve_embedded_for_read(path).has_value();

  bool create_mode = false;
  std::uint16_t result_action = 1u;  // Opened
  if (exists) {
    const std::uint8_t low = static_cast<std::uint8_t>(action & 0x0Fu);
    if (low == 0x00u) {
      emu->x86.R_AX = 80u;  // File exists
      dos_detail::set_cf(emu, true);
      return;
    }
    if (low == 0x02u) {
      create_mode = true;
      result_action = 3u;  // Replaced/truncated
    }
  } else {
    const std::uint8_t high = static_cast<std::uint8_t>((action >> 4) & 0x0Fu);
    if (high == 0x00u) {
      emu->x86.R_AX = 2u;  // File not found
      dos_detail::set_cf(emu, true);
      return;
    }
    create_mode = true;
    result_action = 2u;  // Created
  }

  int21_open_or_create(emu, create_mode, mode, path);
  if ((emu->x86.R_EFLG & FB_CF) == 0u) {
    emu->x86.R_CX = result_action;
  }
}

void DosKernel::int21_close_file(x86emu_t* emu) {
  const std::uint16_t h = emu->x86.R_BX;
  if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
    emu->x86.R_AX = 6u;
    dos_detail::set_cf(emu, true);
    return;
  }
  if (h >= 5u) {
    if (files_[h].stream.is_open()) {
      files_[h].stream.flush();
      files_[h].stream.close();
    }
    files_[h] = FileSlot{};
  }
  dos_detail::set_cf(emu, false);
}

void DosKernel::int21_read_file(x86emu_t* emu) {
  const std::uint16_t h = emu->x86.R_BX;
  const std::uint16_t count = emu->x86.R_CX;
  if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
    emu->x86.R_AX = 6u;
    dos_detail::set_cf(emu, true);
    return;
  }
  if ((files_[h].kind != HandleKind::DiskFile &&
       files_[h].kind != HandleKind::MemoryFile) ||
      count == 0u) {
    emu->x86.R_AX = 0u;
    dos_detail::set_cf(emu, false);
    return;
  }

  const std::uint32_t dst =
      util::real_mode_linear(emu->x86.R_DS, emu->x86.R_DX);
  if (dst >= ram_size_) {
    emu->x86.R_AX = 0u;
    dos_detail::set_cf(emu, false);
    return;
  }
  const auto max_bytes = static_cast<std::uint16_t>(
      std::min<std::size_t>(count, ram_size_ - static_cast<std::size_t>(dst)));

  auto& f = files_[h];
  if (f.kind == HandleKind::MemoryFile) {
    const auto read_off = static_cast<std::uint32_t>(f.mem_pos);
    const std::size_t avail =
        (f.mem_pos < f.mem_size) ? (f.mem_size - f.mem_pos) : 0u;
    const auto got =
        static_cast<std::uint16_t>(std::min<std::size_t>(max_bytes, avail));
    if (got > 0u) {
      guest_write_block(dst, f.mem_data + f.mem_pos, got);
      f.mem_pos += got;
      if (file_io_cb_) {
        file_io_cb_(f.dos_name_upper, false, read_off, dst, got);
      }
    }
    f.last_io = FileSlot::LastIo::Read;
    ++file_activity_;
    emu->x86.R_AX = got;
    dos_detail::set_cf(emu, false);
    return;
  }

  f.stream.clear();
  if (f.last_io == FileSlot::LastIo::Write) {
    f.stream.seekg(static_cast<std::streamoff>(f.disk_pos), std::ios::beg);
    f.stream.clear();
  }
  const auto read_off = static_cast<std::uint32_t>(f.disk_pos);
  const bool direct_conv =
      (dst >= 0x00400u &&
       (static_cast<std::size_t>(dst) + max_bytes) <= 0xA0000u);
  char* read_buf = direct_conv ? reinterpret_cast<char*>(guest_ram_ + dst)
                               : io_scratch_.data();
  f.stream.read(read_buf, max_bytes);
  const auto got = static_cast<std::uint16_t>(f.stream.gcount());
  f.disk_pos += got;
  f.last_io = FileSlot::LastIo::Read;
  if (got > 0u) {
    if (!direct_conv) {
      guest_write_block(dst, io_scratch_.data(), got);
    }
    if (file_io_cb_) {
      file_io_cb_(f.dos_name_upper, false, read_off, dst, got);
    }
  }
  f.stream.clear();
  ++file_activity_;
  emu->x86.R_AX = got;
  dos_detail::set_cf(emu, false);
}

void DosKernel::int21_write_file(x86emu_t* emu) {
  const std::uint16_t h = emu->x86.R_BX;
  const std::uint16_t count = emu->x86.R_CX;
  if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
    emu->x86.R_AX = 6u;
    dos_detail::set_cf(emu, true);
    return;
  }
  if (files_[h].kind != HandleKind::DiskFile &&
      files_[h].kind != HandleKind::MemoryFile) {
    emu->x86.R_AX = count;
    dos_detail::set_cf(emu, false);
    return;
  }
  if (!files_[h].writable) {
    emu->x86.R_AX = 5u;
    dos_detail::set_cf(emu, true);
    return;
  }

  auto& f = files_[h];
  f.stream.clear();
  if (f.last_io == FileSlot::LastIo::Read) {
    f.stream.seekp(static_cast<std::streamoff>(f.disk_pos), std::ios::beg);
    f.stream.clear();
  }
  if (count == 0u) {
    const auto pos = static_cast<std::streamoff>(f.disk_pos);
    f.stream.flush();
    std::error_code ec;
    std::filesystem::resize_file(f.host_path,
                                 static_cast<std::uintmax_t>(f.disk_pos), ec);
    if (ec) {
      emu->x86.R_AX = 5u;
      dos_detail::set_cf(emu, true);
      return;
    }
    f.stream.clear();
    f.stream.seekg(pos, std::ios::beg);
    f.stream.seekp(pos, std::ios::beg);
    f.last_io = FileSlot::LastIo::None;
    emu->x86.R_AX = 0u;
    dos_detail::set_cf(emu, false);
    return;
  }

  const std::uint32_t src =
      util::real_mode_linear(emu->x86.R_DS, emu->x86.R_DX);
  if (src >= ram_size_) {
    emu->x86.R_AX = 0u;
    dos_detail::set_cf(emu, true);
    return;
  }
  const auto write_off = static_cast<std::uint32_t>(f.disk_pos);
  const auto to_write = static_cast<std::uint16_t>(
      std::min<std::size_t>(count, ram_size_ - static_cast<std::size_t>(src)));
  const bool direct_conv =
      (src >= 0x00400u &&
       (static_cast<std::size_t>(src) + to_write) <= 0xA0000u);
  const char* write_buf = nullptr;
  if (direct_conv) {
    write_buf = reinterpret_cast<const char*>(guest_ram_ + src);
  } else {
    guest_read_block(src, io_scratch_.data(), to_write);
    write_buf = io_scratch_.data();
  }
  f.stream.write(write_buf, to_write);
  f.stream.flush();
  f.last_io = FileSlot::LastIo::Write;
  ++file_activity_;
  const bool ok = f.stream.good();
  if (ok) {
    f.disk_pos += to_write;
    if (file_io_cb_) {
      file_io_cb_(f.dos_name_upper, true, write_off, src, to_write);
    }
  }
  emu->x86.R_AX = ok ? to_write : 0u;
  dos_detail::set_cf(emu, !ok);
}

void DosKernel::int21_delete_file(x86emu_t* emu) {
  const std::string path = read_asciiz(emu->x86.R_DS, emu->x86.R_DX);
  if (vfs_.is_read_only_memory_override(path)) {
    emu->x86.R_AX = 5u;  // Access denied
    dos_detail::set_cf(emu, true);
    return;
  }
  const std::string upper = CaseInsensitiveVfs::dos_basename_upper(path);
  bool deleted = false;
  if (vfs_.resolve_memory_override(path)) {
    vfs_.clear_memory_override(upper);
    deleted = true;
  }
  if (auto wr = vfs_.resolve_existing_in_write_dir(path)) {
    close_handles_for_host_path(*wr);
    std::error_code perm_ec;
    if (vfs_.has_isolated_save_dir()) {
      std::filesystem::permissions(
          *wr,
          std::filesystem::perms::owner_read |
              std::filesystem::perms::owner_write,
          std::filesystem::perm_options::add, perm_ec);
    }
    std::error_code ec;
    if (std::filesystem::remove(*wr, ec) && !ec) {
      deleted = true;
    } else if (!deleted) {
      emu->x86.R_AX = 5u;
      dos_detail::set_cf(emu, true);
      return;
    }
  }
  if (deleted) {
    ++file_activity_;
    dos_detail::set_cf(emu, false);
    return;
  }
  emu->x86.R_AX = 2u;
  dos_detail::set_cf(emu, true);
}

void DosKernel::int21_seek_file(x86emu_t* emu, std::uint8_t al) {
  const std::uint16_t h = emu->x86.R_BX;
  if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
    emu->x86.R_AX = 6u;
    dos_detail::set_cf(emu, true);
    return;
  }
  if (files_[h].kind != HandleKind::DiskFile &&
      files_[h].kind != HandleKind::MemoryFile) {
    emu->x86.R_DX = 0u;
    emu->x86.R_AX = 0u;
    dos_detail::set_cf(emu, false);
    return;
  }
  if (al > 2u) {
    emu->x86.R_AX = 1u;
    dos_detail::set_cf(emu, true);
    return;
  }
  const std::uint32_t raw_off =
      (static_cast<std::uint32_t>(emu->x86.R_CX) << 16) | emu->x86.R_DX;
  const std::int64_t signed_off =
      (al == 0u) ? static_cast<std::int64_t>(raw_off)
                 : static_cast<std::int64_t>(static_cast<std::int32_t>(raw_off));
  auto& f = files_[h];
  if (f.kind == HandleKind::MemoryFile) {
    std::int64_t base = 0;
    if (al == 0u) {
      base = 0;
    } else if (al == 1u) {
      base = static_cast<std::int64_t>(f.mem_pos);
    } else {
      base = static_cast<std::int64_t>(f.mem_size);
    }
    const std::int64_t target = base + signed_off;
    if (target < 0) {
      emu->x86.R_AX = 25u;
      dos_detail::set_cf(emu, true);
      return;
    }
    f.mem_pos = static_cast<std::size_t>(target);
    f.last_io = FileSlot::LastIo::None;
    const auto new_pos = static_cast<std::uint32_t>(f.mem_pos);
    emu->x86.R_DX = static_cast<std::uint16_t>((new_pos >> 16) & 0xFFFFu);
    emu->x86.R_AX = static_cast<std::uint16_t>(new_pos & 0xFFFFu);
    dos_detail::set_cf(emu, false);
    return;
  }

  if (al == 0u || al == 1u) {
    const std::int64_t target =
        (al == 0u) ? signed_off
                   : (static_cast<std::int64_t>(f.disk_pos) + signed_off);
    if (target < 0) {
      emu->x86.R_AX = 25u;
      dos_detail::set_cf(emu, true);
      return;
    }
    const auto target_u64 = static_cast<std::uint64_t>(target);
    // Querying current position (`AX=4201h, CX=0, DX=0`) needs zero syscalls.
    if (al == 1u && signed_off == 0) {
      const auto cur_pos = static_cast<std::uint32_t>(f.disk_pos);
      emu->x86.R_DX = static_cast<std::uint16_t>((cur_pos >> 16) & 0xFFFFu);
      emu->x86.R_AX = static_cast<std::uint16_t>(cur_pos & 0xFFFFu);
      dos_detail::set_cf(emu, false);
      return;
    }
    f.stream.clear();
    f.stream.seekg(static_cast<std::streamoff>(target_u64), std::ios::beg);
    if (f.writable) {
      f.stream.seekp(static_cast<std::streamoff>(target_u64), std::ios::beg);
    }
    if (f.stream.fail()) {
      f.stream.clear();
      emu->x86.R_AX = 25u;
      dos_detail::set_cf(emu, true);
      return;
    }
    f.disk_pos = target_u64;
    f.last_io = FileSlot::LastIo::None;
    const auto new_pos = static_cast<std::uint32_t>(target_u64);
    emu->x86.R_DX = static_cast<std::uint16_t>((new_pos >> 16) & 0xFFFFu);
    emu->x86.R_AX = static_cast<std::uint16_t>(new_pos & 0xFFFFu);
    dos_detail::set_cf(emu, false);
    return;
  }

  f.stream.clear();
  f.stream.seekg(static_cast<std::streamoff>(signed_off), std::ios::end);
  auto pos = f.stream.tellg();
  if (pos != std::streampos(-1)) {
    if (f.writable) {
      f.stream.seekp(pos);
    }
  } else if (f.writable) {
    f.stream.clear();
    f.stream.seekp(static_cast<std::streamoff>(signed_off), std::ios::end);
    pos = f.stream.tellp();
    if (pos != std::streampos(-1)) {
      f.stream.seekg(pos);
    }
  }
  f.stream.clear();
  if (pos == std::streampos(-1) || pos < 0) {
    emu->x86.R_AX = 25u;
    dos_detail::set_cf(emu, true);
    return;
  }
  f.disk_pos = static_cast<std::uint64_t>(pos);
  f.last_io = FileSlot::LastIo::None;
  const auto new_pos = static_cast<std::uint32_t>(pos);
  emu->x86.R_DX = static_cast<std::uint16_t>((new_pos >> 16) & 0xFFFFu);
  emu->x86.R_AX = static_cast<std::uint16_t>(new_pos & 0xFFFFu);
  dos_detail::set_cf(emu, false);
}

void DosKernel::int21_file_attr(x86emu_t* emu, std::uint8_t al) {
  const std::string path = read_asciiz(emu->x86.R_DS, emu->x86.R_DX);
  if (vfs_.is_read_only_memory_override(path)) {
    if (al == 0x01u) {
      emu->x86.R_AX = 5u;
      dos_detail::set_cf(emu, true);
    } else {
      emu->x86.R_CX = 0x0001u;
      dos_detail::set_cf(emu, false);
    }
  } else if (vfs_.resolve_memory_override(path) || vfs_.resolve_for_read(path)) {
    emu->x86.R_CX = 0x0020u;
    dos_detail::set_cf(emu, false);
  } else if (vfs_.resolve_embedded_for_read(path)) {
    if (al == 0x01u) {
      emu->x86.R_AX = 5u;
      dos_detail::set_cf(emu, true);
    } else {
      const std::string upper = CaseInsensitiveVfs::dos_basename_upper(path);
      emu->x86.R_CX = is_pal_save_file(upper) ? 0x0020u : 0x0001u;
      dos_detail::set_cf(emu, false);
    }
  } else {
    emu->x86.R_AX = 2u;
    dos_detail::set_cf(emu, true);
  }
}

void DosKernel::int21_ioctl(x86emu_t* emu, std::uint8_t al) {
  const std::uint16_t h = emu->x86.R_BX;
  if (al == 0x00u) {
    if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
      emu->x86.R_AX = 6u;
      dos_detail::set_cf(emu, true);
      return;
    }
    const bool is_file = (files_[h].kind == HandleKind::DiskFile ||
                          files_[h].kind == HandleKind::MemoryFile);
    const std::uint16_t info = is_file ? 0x0002u : 0x0080u;
    emu->x86.R_DX = info;
    emu->x86.R_AX = info;
    dos_detail::set_cf(emu, false);
  } else if (al == 0x06u) {
    if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
      emu->x86.R_AX = 6u;
      dos_detail::set_cf(emu, true);
      return;
    }
    const std::uint8_t ready =
        (files_[h].kind == HandleKind::MemoryFile &&
         files_[h].mem_pos >= files_[h].mem_size)
            ? 0x00u
            : 0xFFu;
    emu->x86.R_AL = ready;
    dos_detail::set_cf(emu, false);
  } else if (al == 0x07u) {
    emu->x86.R_AL = 0xFFu;
    dos_detail::set_cf(emu, false);
  } else if (al == 0x08u) {
    emu->x86.R_AX = 0x0001u;
    dos_detail::set_cf(emu, false);
  } else {
    dos_detail::set_cf(emu, false);
  }
}

void DosKernel::int21_rename_file(x86emu_t* emu) {
  const std::string old_p = read_asciiz(emu->x86.R_DS, emu->x86.R_DX);
  const std::string new_p = read_asciiz(emu->x86.R_ES, emu->x86.R_DI);
  if (!CaseInsensitiveVfs::is_valid_write_path(old_p) ||
      !CaseInsensitiveVfs::is_valid_write_path(new_p)) {
    emu->x86.R_AX = 2u;
    dos_detail::set_cf(emu, true);
    return;
  }
  // DOS INT 21h AH=56h must fail with error 5 (Access Denied) if the
  // destination already exists, before mutating/materializing the source.
  if (vfs_.resolve_memory_override(new_p).has_value() ||
      vfs_.resolve_existing_in_write_dir(new_p).has_value()) {
    emu->x86.R_AX = 5u;
    dos_detail::set_cf(emu, true);
    return;
  }
  auto src = vfs_.resolve_for_write(old_p, false);
  auto dst = vfs_.resolve_for_write(new_p, true);
  std::error_code ec;
  if (src && dst) {
    close_handles_for_host_path(*src);
    close_handles_for_host_path(*dst);
    std::filesystem::rename(*src, *dst, ec);
    if (!ec) {
      ++file_activity_;
      dos_detail::set_cf(emu, false);
      return;
    }
  }
  emu->x86.R_AX = 2u;
  dos_detail::set_cf(emu, true);
}

void DosKernel::int21_commit_file(x86emu_t* emu) {
  const std::uint16_t h = emu->x86.R_BX;
  if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
    emu->x86.R_AX = 6u;
    dos_detail::set_cf(emu, true);
    return;
  }
  if (files_[h].kind == HandleKind::DiskFile && files_[h].stream.is_open()) {
    files_[h].stream.clear();
    files_[h].stream.flush();
  }
  dos_detail::set_cf(emu, false);
}

void DosKernel::int21_find_first_next(x86emu_t* emu, std::uint8_t ah) {
  const std::uint32_t dta = util::real_mode_linear(dta_seg_, dta_off_);
  if (ah == 0x4Eu) {
    const std::string pat = read_asciiz(emu->x86.R_DS, emu->x86.R_DX);
    auto matches = vfs_.find_matching(pat);
    if (matches.empty()) {
      active_find_matches_.erase(dta);
      emu->x86.R_AX = 18u;
      dos_detail::set_cf(emu, true);
    } else {
      if (!active_find_matches_.contains(dta) &&
          active_find_matches_.size() >= 64u) {
        active_find_matches_.erase(active_find_matches_.begin());
      }
      write_dta_entry(matches[0], 1u);
      active_find_matches_[dta] = std::move(matches);
      emu->x86.R_AX = 0u;
      dos_detail::set_cf(emu, false);
    }
    return;
  }

  const std::uint16_t idx = guest_read16(dta + 0x13u);
  auto it = active_find_matches_.find(dta);
  if (it == active_find_matches_.end() || idx >= it->second.size()) {
    emu->x86.R_AX = 18u;
    dos_detail::set_cf(emu, true);
  } else {
    write_dta_entry(it->second[idx], static_cast<std::uint16_t>(idx + 1u));
    emu->x86.R_AX = 0u;
    dos_detail::set_cf(emu, false);
  }
}

}  // namespace pal
