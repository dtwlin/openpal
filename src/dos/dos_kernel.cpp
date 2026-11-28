#include "dos/dos_kernel.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>

#include "dos/dos_kernel_internal.h"
#include "util/byte_util.h"
#include "x86emu_clean.h"

namespace pal {

DosKernel::DosKernel(CaseInsensitiveVfs& vfs, EmsManager& ems)
    : vfs_(vfs), ems_(ems) {}

bool DosKernel::is_pal_save_file(std::string_view base_upper) {
  return base_upper.ends_with(".RPG") || base_upper == "SETUP.DAT";
}

void DosKernel::attach(x86emu_t* emu, std::uint8_t* guest_ram,
                       std::size_t ram_size) {
  emu_ = emu;
  guest_ram_ = guest_ram;
  ram_size_ = ram_size;
  program_exited_ = false;
  process_stack_.clear();
  active_find_matches_.clear();
  root_psp_ = 0u;
  current_psp_ = 0u;
  ems_.set_current_psp(0u);
  root_exe_upper_.clear();
  mcb_alloc_strategy_ = 0u;
  umb_link_state_ = 0u;

  for (auto& f : files_) {
    if (f.stream.is_open()) {
      f.stream.close();
    }
    f = FileSlot{};
  }
  for (int i = 0; i < 5; ++i) {
    files_[i].kind = HandleKind::StdConsole;
    files_[i].owner_psp = 0x0008u;
    files_[i].writable = (i != 0);
  }

  if (guest_ram_ != nullptr && ram_size_ >= 0x0500u) {
    ram_write16(0x041Au, 0x001Eu);
    ram_write16(0x041Cu, 0x001Eu);
    ram_write16(0x0480u, 0x001Eu);
    ram_write16(0x0482u, 0x003Eu);
    ram_write8(0x0417u, kbd_shift_flags_);
  }
  pump_bda_keyboard();
  init_mcb_chain();
}

std::uint8_t DosKernel::guest_read8(std::uint32_t addr) const {
  if (addr >= ram_size_) {
    return 0xFFu;
  }
  if (addr >= 0x00400u && addr < 0xA0000u) {
    return guest_ram_[addr];
  }
  if (emu_ != nullptr) {
    return static_cast<std::uint8_t>(x86emu_read_byte(emu_, addr));
  }
  return guest_ram_[addr];
}

void DosKernel::guest_write8(std::uint32_t addr, std::uint8_t v) {
  if (addr >= ram_size_) {
    return;
  }
  if (addr >= 0x00400u && addr < 0xA0000u) {
    guest_ram_[addr] = v;
    return;
  }
  if (emu_ != nullptr) {
    x86emu_write_byte(emu_, addr, v);
    return;
  }
  if (addr >= 0xF0000u && addr < 0x100000u) {
    return;
  }
  guest_ram_[addr] = v;
}

std::uint16_t DosKernel::guest_read16(std::uint32_t addr) const {
  return static_cast<std::uint16_t>(guest_read8(addr)) |
         (static_cast<std::uint16_t>(guest_read8(addr + 1u)) << 8);
}

void DosKernel::guest_write16(std::uint32_t addr, std::uint16_t v) {
  guest_write8(addr, static_cast<std::uint8_t>(v & 0xFFu));
  guest_write8(addr + 1u, static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void DosKernel::guest_read_block(std::uint32_t src, void* dst,
                                 std::size_t len) const {
  if (len == 0u || dst == nullptr) {
    return;
  }
  auto* out = static_cast<std::uint8_t*>(dst);
  if (src >= ram_size_) {
    std::memset(out, 0xFF, len);
    return;
  }
  const std::size_t avail =
      std::min<std::size_t>(len, ram_size_ - static_cast<std::size_t>(src));
  if (src >= 0x00400u && (static_cast<std::size_t>(src) + avail) <= 0xA0000u) {
    std::memcpy(out, guest_ram_ + src, avail);
  } else {
    for (std::size_t i = 0u; i < avail; ++i) {
      out[i] = guest_read8(src + static_cast<std::uint32_t>(i));
    }
  }
  if (avail < len) {
    std::memset(out + avail, 0xFF, len - avail);
  }
}

void DosKernel::guest_write_block(std::uint32_t dst, const void* src,
                                  std::size_t len) {
  if (len == 0u || src == nullptr || dst >= ram_size_) {
    return;
  }
  const auto* in = static_cast<const std::uint8_t*>(src);
  const std::size_t avail =
      std::min<std::size_t>(len, ram_size_ - static_cast<std::size_t>(dst));
  if (dst >= 0x00400u && (static_cast<std::size_t>(dst) + avail) <= 0xA0000u) {
    std::memcpy(guest_ram_ + dst, in, avail);
  } else {
    for (std::size_t i = 0u; i < avail; ++i) {
      guest_write8(dst + static_cast<std::uint32_t>(i), in[i]);
    }
  }
}

std::string DosKernel::read_asciiz(std::uint16_t seg, std::uint16_t off,
                                   std::size_t max_len) const {
  const std::uint32_t base = util::real_mode_linear(seg, off);
  if (base >= 0x00400u && base < 0xA0000u && base < ram_size_) {
    const std::size_t limit = std::min<std::size_t>(
        max_len, std::min<std::size_t>(0xA0000u, ram_size_) - base);
    const auto* start = guest_ram_ + base;
    const void* nul = std::memchr(start, 0, limit);
    const std::size_t len =
        (nul != nullptr)
            ? static_cast<std::size_t>(static_cast<const std::uint8_t*>(nul) -
                                       start)
            : limit;
    if (nul != nullptr || len == max_len || (base + len) >= ram_size_) {
      return std::string(reinterpret_cast<const char*>(start), len);
    }
  }
  std::string s;
  for (std::size_t i = 0; i < max_len; ++i) {
    const std::uint32_t addr = base + static_cast<std::uint32_t>(i);
    if (addr >= ram_size_) {
      break;
    }
    const std::uint8_t c = guest_read8(addr);
    if (c == 0u) {
      break;
    }
    s.push_back(static_cast<char>(c));
  }
  return s;
}

void DosKernel::handle_int21(x86emu_t* emu, bool* out_was_blocked) {
  if (out_was_blocked != nullptr) {
    *out_was_blocked = false;
  }
  const std::uint8_t ah = emu->x86.R_AH;
  const std::uint8_t al = emu->x86.R_AL;
  if (dos_detail::trace_dos_enabled() && ah != 0x2Cu && ah != 0x06u) {
    std::cerr << "[dos-trace] INT21 AX=0x" << std::hex << emu->x86.R_AX
              << " BX=0x" << emu->x86.R_BX << " CX=0x" << emu->x86.R_CX
              << " DX=0x" << emu->x86.R_DX << " DS=0x" << emu->x86.R_DS
              << " ES=0x" << emu->x86.R_ES << " CS:IP=" << emu->x86.R_CS << ":"
              << emu->x86.R_IP << std::dec << "\n";
  }

  switch (ah) {
    case 0x00u:
      terminate_current_process(emu, 0x0000u, false, 0u);
      break;

    case 0x01u:
    case 0x02u:
    case 0x06u:
    case 0x07u:
    case 0x08u:
    case 0x09u:
    case 0x0Au:
    case 0x0Bu:
    case 0x0Cu:
      int21_console_io(emu, ah, al, out_was_blocked);
      break;

    case 0x0Du:
      dos_detail::set_cf(emu, false);
      break;

    case 0x0Eu:
      current_drive_ = emu->x86.R_DL;
      emu->x86.R_AL = 26u;
      break;

    case 0x19u:
      emu->x86.R_AL = current_drive_;
      break;

    case 0x1Au:
      dta_seg_ = emu->x86.R_DS;
      dta_off_ = emu->x86.R_DX;
      break;

    case 0x25u: {
      const std::uint32_t vec = static_cast<std::uint32_t>(al) * 4u;
      ram_write16(vec + 0u, emu->x86.R_DX);
      ram_write16(vec + 2u, emu->x86.R_DS);
      break;
    }

    case 0x2Au:  // Get System Date (1995-07-11: PAL original release date)
      emu->x86.R_CX = 1995u;
      emu->x86.R_DH = 7u;
      emu->x86.R_DL = 11u;
      emu->x86.R_AL = 2u;  // Tuesday
      break;

    case 0x2Cu: {
      std::int64_t cs = 0;
      if (deterministic_clock_) {
        cs = static_cast<std::int64_t>(ram_read32(0x046Cu)) * 6553600 / 1193182;
      } else {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        cs = std::chrono::duration_cast<std::chrono::milliseconds>(now).count() /
             10;
      }
      emu->x86.R_DL = static_cast<std::uint8_t>(cs % 100);
      emu->x86.R_DH = static_cast<std::uint8_t>((cs / 100) % 60);
      emu->x86.R_CL = static_cast<std::uint8_t>((cs / 6000) % 60);
      emu->x86.R_CH = static_cast<std::uint8_t>((cs / 360000) % 24);
      break;
    }

    case 0x2Fu:
      x86emu_set_seg_register(emu, emu->x86.R_ES_SEL, dta_seg_);
      emu->x86.R_BX = dta_off_;
      break;

    case 0x30u:  // Get DOS Version -> MS-DOS 5.0
      emu->x86.R_AL = 5u;
      emu->x86.R_AH = 0u;
      emu->x86.R_BX = 0u;
      emu->x86.R_CX = 0u;
      break;

    case 0x31u:
      terminate_current_process(
          emu, static_cast<std::uint16_t>(0x0300u | al), true, emu->x86.R_DX);
      break;

    case 0x33u:
      if (al == 0x00u) {
        emu->x86.R_DL = 0u;
      } else if (al == 0x06u) {
        emu->x86.R_BL = 5u;
        emu->x86.R_BH = 0u;
        emu->x86.R_DL = 0u;
        emu->x86.R_DH = 0u;
      }
      dos_detail::set_cf(emu, false);
      break;

    case 0x35u: {
      const std::uint32_t vec = static_cast<std::uint32_t>(al) * 4u;
      emu->x86.R_BX = ram_read16(vec + 0u);
      x86emu_set_seg_register(emu, emu->x86.R_ES_SEL, ram_read16(vec + 2u));
      break;
    }

    case 0x36u:  // Get Disk Free Space (~512 MB free)
      emu->x86.R_AX = 64u;
      emu->x86.R_BX = 16384u;
      emu->x86.R_CX = 512u;
      emu->x86.R_DX = 32768u;
      break;

    case 0x38u: {
      if (al != 0xFFu) {
        const std::uint32_t buf =
            util::real_mode_linear(emu->x86.R_DS, emu->x86.R_DX);
        std::array<std::uint8_t, 34> country{};
        country[0] = 1u;
        guest_write_block(buf, country.data(), country.size());
      }
      emu->x86.R_BX = 1u;
      emu->x86.R_AX = 1u;
      dos_detail::set_cf(emu, false);
      break;
    }

    case 0x3Bu:  // Change Current Directory (accept root / .)
      dos_detail::set_cf(emu, false);
      break;

    case 0x3Cu:
    case 0x3Du:
      int21_open_or_create(emu, ah == 0x3Cu, al);
      break;

    case 0x3Eu:
      int21_close_file(emu);
      break;

    case 0x3Fu:
      int21_read_file(emu);
      break;

    case 0x40u:
      int21_write_file(emu);
      break;

    case 0x41u:
      int21_delete_file(emu);
      break;

    case 0x42u:
      int21_seek_file(emu, al);
      break;

    case 0x43u:
      int21_file_attr(emu, al);
      break;

    case 0x44u:
      int21_ioctl(emu, al);
      break;

    case 0x47u: {
      const std::uint32_t dst =
          util::real_mode_linear(emu->x86.R_DS, emu->x86.R_SI);
      guest_write8(dst, 0u);
      dos_detail::set_cf(emu, false);
      break;
    }

    case 0x48u:
    case 0x49u:
    case 0x4Au:
    case 0x58u:
      int21_memory_ops(emu, ah, al);
      break;

    case 0x4Bu:
      int21_exec(emu, al);
      break;

    case 0x4Cu:
      terminate_current_process(emu, al, false, 0u);
      break;

    case 0x4Du:
      emu->x86.R_AX = last_child_return_code_;
      last_child_return_code_ = 0u;
      dos_detail::set_cf(emu, false);
      break;

    case 0x4Eu:
    case 0x4Fu:
      int21_find_first_next(emu, ah);
      break;

    case 0x50u:
      current_psp_ = emu->x86.R_BX;
      ems_.set_current_psp(current_psp_);
      break;

    case 0x51u:
    case 0x62u:
      emu->x86.R_BX = current_psp_;
      break;

    case 0x56u:
      int21_rename_file(emu);
      break;

    case 0x57u:
      if (al == 0x00u) {
        emu->x86.R_CX = 0x0000u;
        emu->x86.R_DX = 0x1EEBu;  // 1995-07-11
      }
      dos_detail::set_cf(emu, false);
      break;

    case 0x67u:
      dos_detail::set_cf(emu, false);
      break;

    case 0x68u:
    case 0x6Au:
      int21_commit_file(emu);
      break;

    case 0x6Cu:
      int21_extended_open(emu);
      break;

    default:
      dos_detail::set_cf(emu, false);
      break;
  }
}

}  // namespace pal
