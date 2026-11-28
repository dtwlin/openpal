#include "dos/dos_kernel.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>

#include "util/string_util.h"
#include "x86emu_clean.h"

namespace pal {
namespace {

bool trace_dos_enabled() {
  static const bool enabled = (std::getenv("PAL_TRACE") != nullptr);
  return enabled;
}

void set_cf(x86emu_t* emu, bool carry) {
  if (carry) {
    emu->x86.R_EFLG |= FB_CF;
  } else {
    emu->x86.R_EFLG &= ~static_cast<unsigned>(FB_CF);
  }
}

void set_zf(x86emu_t* emu, bool zero) {
  if (zero) {
    emu->x86.R_EFLG |= FB_ZF;
  } else {
    emu->x86.R_EFLG &= ~static_cast<unsigned>(FB_ZF);
  }
}

void set_iret_zf(x86emu_t* emu, bool zero) { set_zf(emu, zero); }

std::uint16_t read_le16(const std::vector<std::uint8_t>& buf, std::size_t off) {
  return static_cast<std::uint16_t>(buf[off]) |
         (static_cast<std::uint16_t>(buf[off + 1u]) << 8);
}

}  // namespace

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

void DosKernel::init_mcb_chain() {
  const std::uint32_t mcb = static_cast<std::uint32_t>(kFirstMcbSeg) << 4;
  const std::uint16_t total_paras =
      static_cast<std::uint16_t>(kConventionalTopSeg - kFirstMcbSeg - 1u);
  ram_write8(mcb + 0u, 'Z');
  ram_write16(mcb + 1u, 0x0000u);
  ram_write16(mcb + 3u, total_paras);
  for (std::uint32_t i = 5; i < 16; ++i) {
    ram_write8(mcb + i, 0u);
  }
}

void DosKernel::coalesce_free_mcbs() {
  std::uint16_t cur = kFirstMcbSeg;
  for (int guard = 0; guard < 4096; ++guard) {
    if (cur < kFirstMcbSeg || cur >= kConventionalTopSeg) {
      break;
    }
    const std::uint32_t addr = static_cast<std::uint32_t>(cur) << 4;
    const std::uint8_t tag = ram_read8(addr + 0u);
    if (tag != 'M' && tag != 'Z') {
      break;
    }
    const std::uint16_t owner = ram_read16(addr + 1u);
    std::uint16_t sz = ram_read16(addr + 3u);
    if (tag == 'Z') {
      break;
    }
    const std::uint32_t next32 = static_cast<std::uint32_t>(cur) + 1u + sz;
    if (next32 >= kConventionalTopSeg) {
      break;
    }
    const auto next = static_cast<std::uint16_t>(next32);
    const std::uint32_t next_addr = static_cast<std::uint32_t>(next) << 4;
    const std::uint8_t next_tag = ram_read8(next_addr + 0u);
    const std::uint16_t next_owner = ram_read16(next_addr + 1u);
    const std::uint16_t next_sz = ram_read16(next_addr + 3u);
    if (owner == 0u && next_owner == 0u &&
        (next_tag == 'M' || next_tag == 'Z')) {
      const std::uint32_t merged32 =
          static_cast<std::uint32_t>(sz) + 1u + next_sz;
      if (static_cast<std::uint32_t>(cur) + 1u + merged32 >
          kConventionalTopSeg) {
        break;
      }
      sz = static_cast<std::uint16_t>(merged32);
      ram_write8(addr + 0u, next_tag);
      ram_write16(addr + 3u, sz);
      continue;
    }
    cur = next;
  }
}

std::optional<std::uint16_t> DosKernel::mcb_alloc(
    std::uint16_t paras, std::uint16_t owner_psp,
    std::uint16_t* out_max_free) {
  coalesce_free_mcbs();
  std::uint16_t max_free = 0;
  std::uint16_t cur = kFirstMcbSeg;
  const std::uint8_t mode =
      static_cast<std::uint8_t>(mcb_alloc_strategy_ & 0x3Fu);

  bool have_cand = false;
  std::uint16_t cand_cur = 0;
  std::uint16_t cand_sz = 0;
  std::uint8_t cand_tag = 'M';

  for (int guard = 0; guard < 4096; ++guard) {
    if (cur < kFirstMcbSeg || cur >= kConventionalTopSeg) {
      break;
    }
    const std::uint32_t addr = static_cast<std::uint32_t>(cur) << 4;
    const std::uint8_t tag = ram_read8(addr + 0u);
    if (tag != 'M' && tag != 'Z') {
      break;
    }
    const std::uint16_t owner = ram_read16(addr + 1u);
    const std::uint16_t sz = ram_read16(addr + 3u);
    const std::uint32_t next32 = static_cast<std::uint32_t>(cur) + 1u + sz;
    if (next32 > kConventionalTopSeg) {
      break;
    }
    if (owner == 0u) {
      max_free = std::max(max_free, sz);
      if (sz >= paras) {
        if (!have_cand) {
          have_cand = true;
          cand_cur = cur;
          cand_sz = sz;
          cand_tag = tag;
        } else if (mode == 1u && sz < cand_sz) {
          cand_cur = cur;
          cand_sz = sz;
          cand_tag = tag;
        } else if (mode >= 2u) {
          cand_cur = cur;
          cand_sz = sz;
          cand_tag = tag;
        }
      }
    }
    if (tag == 'Z' || next32 >= kConventionalTopSeg) {
      break;
    }
    cur = static_cast<std::uint16_t>(next32);
  }

  if (out_max_free) {
    *out_max_free = max_free;
  }
  if (!have_cand) {
    return std::nullopt;
  }

  const std::uint32_t cand_addr = static_cast<std::uint32_t>(cand_cur) << 4;
  if (mode >= 2u && cand_sz >= static_cast<std::uint32_t>(paras) + 1u) {
    const std::uint16_t rem = static_cast<std::uint16_t>(cand_sz - paras - 1u);
    const std::uint16_t alloc_mcb =
        static_cast<std::uint16_t>(cand_cur + 1u + rem);
    const std::uint32_t alloc_addr =
        static_cast<std::uint32_t>(alloc_mcb) << 4;

    ram_write8(cand_addr + 0u, 'M');
    ram_write16(cand_addr + 1u, 0x0000u);
    ram_write16(cand_addr + 3u, rem);

    ram_write8(alloc_addr + 0u, cand_tag);
    ram_write16(alloc_addr + 1u, owner_psp);
    ram_write16(alloc_addr + 3u, paras);
    for (std::uint32_t i = 5; i < 16; ++i) {
      ram_write8(alloc_addr + i, 0u);
    }
    return static_cast<std::uint16_t>(alloc_mcb + 1u);
  }

  ram_write16(cand_addr + 1u, owner_psp);
  if (cand_sz > static_cast<std::uint32_t>(paras) + 1u) {
    const std::uint16_t rem = static_cast<std::uint16_t>(cand_sz - paras - 1u);
    const std::uint16_t split_mcb =
        static_cast<std::uint16_t>(cand_cur + 1u + paras);
    const std::uint32_t split_addr =
        static_cast<std::uint32_t>(split_mcb) << 4;
    ram_write8(cand_addr + 0u, 'M');
    ram_write16(cand_addr + 3u, paras);

    ram_write8(split_addr + 0u, cand_tag);
    ram_write16(split_addr + 1u, 0x0000u);
    ram_write16(split_addr + 3u, rem);
  }
  return static_cast<std::uint16_t>(cand_cur + 1u);
}

bool DosKernel::mcb_free(std::uint16_t block_seg) {
  if (block_seg <= kFirstMcbSeg || block_seg >= kConventionalTopSeg) {
    return false;
  }
  const std::uint32_t mcb_addr =
      static_cast<std::uint32_t>(block_seg - 1u) << 4;
  const std::uint8_t tag = ram_read8(mcb_addr + 0u);
  if (tag != 'M' && tag != 'Z') {
    return false;
  }
  ram_write16(mcb_addr + 1u, 0x0000u);
  coalesce_free_mcbs();
  return true;
}

bool DosKernel::mcb_resize(std::uint16_t block_seg, std::uint16_t new_paras,
                           std::uint16_t* out_max_possible) {
  if (block_seg <= kFirstMcbSeg || block_seg >= kConventionalTopSeg) {
    if (out_max_possible) *out_max_possible = 0;
    return false;
  }
  coalesce_free_mcbs();
  const std::uint16_t mcb_seg = static_cast<std::uint16_t>(block_seg - 1u);
  const std::uint32_t addr = static_cast<std::uint32_t>(mcb_seg) << 4;
  std::uint8_t tag = ram_read8(addr + 0u);
  if (tag != 'M' && tag != 'Z') {
    if (out_max_possible) *out_max_possible = 0;
    return false;
  }
  std::uint16_t cur_sz = ram_read16(addr + 3u);
  if (static_cast<std::uint32_t>(mcb_seg) + 1u + cur_sz > kConventionalTopSeg) {
    if (out_max_possible) *out_max_possible = 0;
    return false;
  }
  std::uint16_t max_possible = cur_sz;

  if (tag == 'M') {
    const std::uint32_t next_seg32 =
        static_cast<std::uint32_t>(mcb_seg) + 1u + cur_sz;
    if (next_seg32 < kConventionalTopSeg) {
      const auto next_seg = static_cast<std::uint16_t>(next_seg32);
      const std::uint32_t next_addr = static_cast<std::uint32_t>(next_seg) << 4;
      const std::uint8_t next_tag = ram_read8(next_addr + 0u);
      const std::uint16_t next_owner = ram_read16(next_addr + 1u);
      const std::uint16_t next_sz = ram_read16(next_addr + 3u);
      if (next_owner == 0u && (next_tag == 'M' || next_tag == 'Z') &&
          next_seg32 + 1u + next_sz <= kConventionalTopSeg) {
        max_possible = static_cast<std::uint16_t>(
            static_cast<std::uint32_t>(cur_sz) + 1u + next_sz);
        if (new_paras > cur_sz && new_paras <= max_possible) {
          tag = next_tag;
          cur_sz = max_possible;
          ram_write8(addr + 0u, tag);
          ram_write16(addr + 3u, cur_sz);
        }
      }
    }
  }

  if (out_max_possible) {
    *out_max_possible = max_possible;
  }
  if (new_paras > cur_sz) {
    return false;
  }

  if (cur_sz > static_cast<std::uint32_t>(new_paras) + 1u) {
    const std::uint16_t rem =
        static_cast<std::uint16_t>(cur_sz - new_paras - 1u);
    const std::uint16_t split_seg =
        static_cast<std::uint16_t>(mcb_seg + 1u + new_paras);
    const std::uint32_t split_addr = static_cast<std::uint32_t>(split_seg) << 4;
    ram_write8(addr + 0u, 'M');
    ram_write16(addr + 3u, new_paras);

    ram_write8(split_addr + 0u, tag);
    ram_write16(split_addr + 1u, 0x0000u);
    ram_write16(split_addr + 3u, rem);
    coalesce_free_mcbs();
  }

  if (block_seg == current_psp_) {
    const std::uint32_t psp_addr = static_cast<std::uint32_t>(block_seg) << 4;
    ram_write16(psp_addr + 0x02u,
                static_cast<std::uint16_t>(block_seg + ram_read16(addr + 3u)));
  }
  return true;
}

void DosKernel::free_mcbs_owned_by(std::uint16_t owner_psp) {
  if (owner_psp == 0u) {
    return;
  }
  std::uint16_t cur = kFirstMcbSeg;
  for (int guard = 0; guard < 4096; ++guard) {
    if (cur < kFirstMcbSeg || cur >= kConventionalTopSeg) {
      break;
    }
    const std::uint32_t addr = static_cast<std::uint32_t>(cur) << 4;
    const std::uint8_t tag = ram_read8(addr + 0u);
    if (tag != 'M' && tag != 'Z') {
      break;
    }
    const std::uint16_t sz = ram_read16(addr + 3u);
    const std::uint32_t next32 = static_cast<std::uint32_t>(cur) + 1u + sz;
    if (next32 > kConventionalTopSeg) {
      break;
    }
    if (ram_read16(addr + 1u) == owner_psp) {
      ram_write16(addr + 1u, 0x0000u);
    }
    if (tag == 'Z' || next32 >= kConventionalTopSeg) {
      break;
    }
    cur = static_cast<std::uint16_t>(next32);
  }
  coalesce_free_mcbs();
}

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

std::uint8_t DosKernel::guest_read8(std::uint32_t addr) const {
  if (addr >= ram_size_) {
    return 0xFFu;
  }
  if (addr >= 0x00400u && addr < 0xA0000u) {
    return guest_ram_[addr];
  }
  if (emu_ != nullptr) {
    return x86emu_read_byte(emu_, addr);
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
  std::string s;
  const std::uint32_t base = (static_cast<std::uint32_t>(seg) << 4) + off;
  for (std::size_t i = 0; i < max_len; ++i) {
    const std::uint8_t c = guest_read8(base + static_cast<std::uint32_t>(i));
    if (c == 0u || (base + static_cast<std::uint32_t>(i) >= ram_size_)) {
      break;
    }
    s.push_back(static_cast<char>(c));
  }
  return s;
}

std::uint16_t DosKernel::build_environment_block(
    std::string_view upper_exe_name) {
  std::vector<std::uint8_t> env;
  const char kVars[] =
      "PATH=C:\\\0COMSPEC=C:\\COMMAND.COM\0BLASTER=A220 I7 D1 T3\0";
  env.insert(env.end(), kVars, kVars + sizeof(kVars));
  env.push_back(0x01u);
  env.push_back(0x00u);
  const std::string prog_path = "C:\\" + std::string(upper_exe_name);
  env.insert(env.end(), prog_path.begin(), prog_path.end());
  env.push_back(0x00u);

  const auto paras = static_cast<std::uint16_t>((env.size() + 15u) / 16u);
  const std::uint16_t alloc_p = std::max<std::uint16_t>(paras, 6u);
  auto seg_opt = mcb_alloc(alloc_p, 0xFFFEu);
  if (!seg_opt) {
    return 0u;
  }
  const std::size_t base = static_cast<std::size_t>(*seg_opt) << 4;
  const std::size_t byte_len = static_cast<std::size_t>(alloc_p) * 16u;
  if (base + byte_len > ram_size_) {
    mcb_free(*seg_opt);
    return 0u;
  }
  std::memset(guest_ram_ + base, 0, byte_len);
  std::memcpy(guest_ram_ + base, env.data(), env.size());
  return *seg_opt;
}

bool DosKernel::boot_program(std::string_view dos_prog_name,
                             std::string_view cmd_tail) {
  if (emu_ == nullptr || guest_ram_ == nullptr) {
    return false;
  }
  std::string formatted_tail;
  formatted_tail.push_back(
      static_cast<char>(std::min<std::size_t>(126, cmd_tail.size())));
  formatted_tail.append(cmd_tail.substr(0, 126));
  formatted_tail.push_back('\r');
  return launch_executable(emu_, dos_prog_name, formatted_tail, true);
}

bool DosKernel::load_com_image(const std::vector<std::uint8_t>& exe_bytes,
                               std::uint16_t max_free, LoadedImage& out) {
  if (exe_bytes.empty() || exe_bytes.size() > 0xFE00u) {
    return false;
  }
  const std::size_t min_needed = (exe_bytes.size() + 256u + 512u + 15u) / 16u;
  if (static_cast<std::size_t>(max_free) < min_needed) {
    return false;
  }

  const std::uint16_t alloc_paras = max_free;
  auto seg_opt = mcb_alloc(alloc_paras, 0xFFFDu);
  if (!seg_opt) {
    return false;
  }

  const std::uint16_t child_psp = *seg_opt;
  const std::size_t psp_lin = static_cast<std::size_t>(child_psp) << 4;
  const std::size_t load_addr = psp_lin + 0x0100u;
  const std::size_t block_end =
      psp_lin + static_cast<std::size_t>(alloc_paras) * 16u;
  if (load_addr + exe_bytes.size() > block_end || block_end > ram_size_) {
    mcb_free(child_psp);
    return false;
  }

  std::memset(guest_ram_ + psp_lin, 0, block_end - psp_lin);
  std::memcpy(guest_ram_ + load_addr, exe_bytes.data(), exe_bytes.size());

  out.child_psp = child_psp;
  out.alloc_paras = alloc_paras;
  out.init_cs = child_psp;
  out.init_ip = 0x0100u;
  out.init_ss = child_psp;
  out.init_sp = (alloc_paras >= 0x1000u)
                    ? 0xFFFEu
                    : static_cast<std::uint16_t>(alloc_paras * 16u - 2u);
  ram_write16((static_cast<std::uint32_t>(out.init_ss) << 4) + out.init_sp,
              0x0000u);
  return true;
}

bool DosKernel::load_mz_exe_image(const std::vector<std::uint8_t>& exe_bytes,
                                  std::uint16_t max_free, LoadedImage& out) {
  if (exe_bytes.size() < 0x1Cu) {
    return false;
  }
  const std::uint16_t e_cblp = read_le16(exe_bytes, 0x02u);
  const std::uint16_t e_cp = read_le16(exe_bytes, 0x04u);
  const std::uint16_t e_crlc = read_le16(exe_bytes, 0x06u);
  const std::uint16_t e_cparhdr = read_le16(exe_bytes, 0x08u);
  const std::uint16_t e_minalloc = read_le16(exe_bytes, 0x0Au);
  const std::uint16_t e_maxalloc = read_le16(exe_bytes, 0x0Cu);
  const std::uint16_t e_ss = read_le16(exe_bytes, 0x0Eu);
  const std::uint16_t e_sp = read_le16(exe_bytes, 0x10u);
  const std::uint16_t e_ip = read_le16(exe_bytes, 0x14u);
  const std::uint16_t e_cs = read_le16(exe_bytes, 0x16u);
  const std::uint16_t e_lfarlc = read_le16(exe_bytes, 0x18u);

  if (e_cp == 0u || e_cblp > 512u) {
    return false;
  }
  const std::size_t hdr_bytes = static_cast<std::size_t>(e_cparhdr) * 16u;
  std::size_t declared_total =
      static_cast<std::size_t>(e_cp - 1u) * 512u +
      (e_cblp == 0u ? 512u : static_cast<std::size_t>(e_cblp));
  declared_total = std::min(declared_total, exe_bytes.size());
  if (declared_total <= hdr_bytes) {
    return false;
  }

  const std::size_t img_bytes = declared_total - hdr_bytes;
  const std::size_t img_paras = (img_bytes + 15u) / 16u;
  const std::size_t min_paras =
      16u + img_paras + static_cast<std::size_t>(e_minalloc);
  std::size_t want_paras =
      (e_maxalloc == 0u)
          ? min_paras
          : (16u + img_paras + static_cast<std::size_t>(e_maxalloc));
  want_paras = std::max(min_paras, want_paras);

  if (static_cast<std::size_t>(max_free) < min_paras) {
    return false;
  }

  const std::size_t rel_table_end =
      static_cast<std::size_t>(e_lfarlc) + static_cast<std::size_t>(e_crlc) * 4u;
  if (e_crlc > 0u && rel_table_end > exe_bytes.size()) {
    return false;
  }

  const auto alloc_paras =
      static_cast<std::uint16_t>(std::min<std::size_t>(max_free, want_paras));
  auto seg_opt = mcb_alloc(alloc_paras, 0xFFFDu);
  if (!seg_opt) {
    return false;
  }

  const std::uint16_t child_psp = *seg_opt;
  const std::uint16_t load_seg = static_cast<std::uint16_t>(child_psp + 16u);
  const std::size_t psp_lin = static_cast<std::size_t>(child_psp) << 4;
  const std::size_t load_lin = static_cast<std::size_t>(load_seg) << 4;
  const std::size_t block_end =
      psp_lin + static_cast<std::size_t>(alloc_paras) * 16u;

  if (block_end > ram_size_ || load_lin + img_bytes > block_end) {
    mcb_free(child_psp);
    return false;
  }

  for (std::uint16_t r = 0; r < e_crlc; ++r) {
    const std::size_t roff =
        static_cast<std::size_t>(e_lfarlc) + static_cast<std::size_t>(r) * 4u;
    const std::uint16_t item_off = read_le16(exe_bytes, roff + 0u);
    const std::uint16_t item_seg = read_le16(exe_bytes, roff + 2u);
    const std::uint16_t rel_seg = static_cast<std::uint16_t>(load_seg + item_seg);
    const std::uint32_t rel_lin =
        (static_cast<std::uint32_t>(rel_seg) << 4) + item_off;
    if (rel_lin < load_lin ||
        static_cast<std::size_t>(rel_lin) + 2u > block_end) {
      mcb_free(child_psp);
      return false;
    }
  }

  std::memset(guest_ram_ + psp_lin, 0, block_end - psp_lin);
  std::memcpy(guest_ram_ + load_lin, exe_bytes.data() + hdr_bytes, img_bytes);

  for (std::uint16_t r = 0; r < e_crlc; ++r) {
    const std::size_t roff =
        static_cast<std::size_t>(e_lfarlc) + static_cast<std::size_t>(r) * 4u;
    const std::uint16_t item_off = read_le16(exe_bytes, roff + 0u);
    const std::uint16_t item_seg = read_le16(exe_bytes, roff + 2u);
    const std::uint16_t rel_seg = static_cast<std::uint16_t>(load_seg + item_seg);
    const std::uint32_t rel_lin =
        (static_cast<std::uint32_t>(rel_seg) << 4) + item_off;
    ram_write16(rel_lin,
                static_cast<std::uint16_t>(ram_read16(rel_lin) + load_seg));
  }

  out.child_psp = child_psp;
  out.alloc_paras = alloc_paras;
  out.init_cs = static_cast<std::uint16_t>(load_seg + e_cs);
  out.init_ip = e_ip;
  out.init_ss = static_cast<std::uint16_t>(load_seg + e_ss);
  out.init_sp = e_sp;
  return true;
}

bool DosKernel::launch_executable(x86emu_t* emu, std::string_view dos_path,
                                  std::string_view raw_cmd_tail,
                                  bool is_root_process) {
  const std::string upper_base = CaseInsensitiveVfs::dos_basename_upper(dos_path);
  if (trace_dos_enabled()) {
    std::cerr << "[dos-trace] EXEC '" << dos_path << "' (upper='" << upper_base
              << "', root=" << is_root_process << ")\n";
  }

  std::vector<std::uint8_t> exe_bytes;
  if (!vfs_.read_all_bytes(dos_path, exe_bytes) || exe_bytes.empty()) {
    return false;
  }
  ++file_activity_;

  const bool has_mz_sig =
      exe_bytes.size() >= 2u &&
      ((exe_bytes[0] == 'M' && exe_bytes[1] == 'Z') ||
       (exe_bytes[0] == 'Z' && exe_bytes[1] == 'M'));
  if (has_mz_sig && exe_bytes.size() < 0x1Cu) {
    return false;
  }

  const std::uint16_t env_seg = build_environment_block(upper_base);
  if (env_seg == 0u) {
    return false;
  }

  std::uint16_t max_free = 0;
  mcb_alloc(0xFFFFu, 0xFFFFu, &max_free);

  LoadedImage img{};
  const bool loaded_ok =
      has_mz_sig ? load_mz_exe_image(exe_bytes, max_free, img)
                 : load_com_image(exe_bytes, max_free, img);
  if (!loaded_ok) {
    mcb_free(env_seg);
    return false;
  }

  const std::uint16_t child_psp = img.child_psp;
  const std::uint16_t alloc_paras = img.alloc_paras;

  ram_write16((static_cast<std::uint32_t>(env_seg - 1u) << 4) + 1u, child_psp);
  ram_write16((static_cast<std::uint32_t>(child_psp - 1u) << 4) + 1u, child_psp);

  const std::uint32_t psp_base = static_cast<std::uint32_t>(child_psp) << 4;
  ram_write8(psp_base + 0x00u, 0xCDu);  // INT 20h
  ram_write8(psp_base + 0x01u, 0x20u);
  ram_write16(psp_base + 0x02u,
              static_cast<std::uint16_t>(child_psp + alloc_paras));
  ram_write32(psp_base + 0x0Au, ram_read32(0x22u * 4u));
  ram_write32(psp_base + 0x0Eu, ram_read32(0x23u * 4u));
  ram_write32(psp_base + 0x12u, ram_read32(0x24u * 4u));
  ram_write16(psp_base + 0x16u, is_root_process ? child_psp : current_psp_);
  ram_write16(psp_base + 0x2Cu, env_seg);

  if (raw_cmd_tail.empty()) {
    ram_write8(psp_base + 0x80u, 0x00u);
    ram_write8(psp_base + 0x81u, 0x0Du);
  } else {
    const std::size_t copy_n = std::min<std::size_t>(128u, raw_cmd_tail.size());
    std::memcpy(guest_ram_ + psp_base + 0x80u, raw_cmd_tail.data(), copy_n);
  }

  if (is_root_process) {
    root_psp_ = child_psp;
    root_exe_upper_ = upper_base;
  } else {
    SavedProcessFrame frame{};
    frame.gen = {
        .eax = emu->x86.R_EAX,
        .ebx = emu->x86.R_EBX,
        .ecx = emu->x86.R_ECX,
        .edx = emu->x86.R_EDX,
    };
    frame.spc = {
        .esp = emu->x86.R_ESP,
        .ebp = emu->x86.R_EBP,
        .esi = emu->x86.R_ESI,
        .edi = emu->x86.R_EDI,
        .eip = emu->x86.R_EIP,
        .eflags = emu->x86.R_EFLG,
    };
    frame.seg_sels = {
        static_cast<std::uint16_t>(emu->x86.seg[R_ES_INDEX].sel),
        static_cast<std::uint16_t>(emu->x86.seg[R_CS_INDEX].sel),
        static_cast<std::uint16_t>(emu->x86.seg[R_SS_INDEX].sel),
        static_cast<std::uint16_t>(emu->x86.seg[R_DS_INDEX].sel),
        static_cast<std::uint16_t>(emu->x86.seg[R_FS_INDEX].sel),
        static_cast<std::uint16_t>(emu->x86.seg[R_GS_INDEX].sel),
    };
    frame.psp_seg = current_psp_;
    frame.dta_seg = dta_seg_;
    frame.dta_off = dta_off_;
    frame.mcb_alloc_strategy = mcb_alloc_strategy_;
    frame.umb_link_state = umb_link_state_;
    frame.ivt_1c = ram_read32(0x1Cu * 4u);
    frame.ivt_22 = ram_read32(0x22u * 4u);
    frame.ivt_23 = ram_read32(0x23u * 4u);
    frame.ivt_24 = ram_read32(0x24u * 4u);
    frame.ivt_3f = ram_read32(0x3Fu * 4u);
    frame.active_find_matches = active_find_matches_;
    process_stack_.push_back(std::move(frame));
  }

  current_psp_ = child_psp;
  ems_.set_current_psp(current_psp_);
  dta_seg_ = child_psp;
  dta_off_ = 0x0080u;

  x86emu_set_seg_register(emu, emu->x86.R_CS_SEL, img.init_cs);
  x86emu_set_seg_register(emu, emu->x86.R_SS_SEL, img.init_ss);
  x86emu_set_seg_register(emu, emu->x86.R_DS_SEL, child_psp);
  x86emu_set_seg_register(emu, emu->x86.R_ES_SEL, child_psp);
  emu->x86.R_EIP = img.init_ip;
  emu->x86.R_ESP = img.init_sp;
  emu->x86.R_EAX = 0x0000u;
  emu->x86.R_EBX = 0x0000u;
  emu->x86.R_ECX = 0x00FFu;
  emu->x86.R_EDX = child_psp;
  emu->x86.R_ESI = img.init_ip;
  emu->x86.R_EDI = img.init_sp;
  emu->x86.R_EBP = 0x091Cu;
  emu->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
  return true;
}

void DosKernel::terminate_current_process(x86emu_t* emu,
                                          std::uint16_t return_code,
                                          bool keep_resident,
                                          std::uint16_t keep_paras) {
  if (trace_dos_enabled()) {
    std::cerr << "[dos-trace] TERM psp=0x" << std::hex << current_psp_
              << " rc=0x" << return_code << " tsr=" << keep_resident
              << " keep_paras=0x" << keep_paras << std::dec << "\n";
  }
  last_child_return_code_ = return_code;
  const std::uint16_t exiting_psp = current_psp_;

  if (keep_resident) {
    mcb_resize(exiting_psp, std::max<std::uint16_t>(keep_paras, 16u));
    ems_.mark_tsr_watermark(exiting_psp);
  } else {
    close_files_owned_by(exiting_psp);
    free_mcbs_owned_by(exiting_psp);
    if (process_stack_.empty()) {
      ems_.reset_above_tsr();
    } else {
      ems_.free_handles_owned_by(exiting_psp);
    }
  }

  if (process_stack_.empty()) {
    program_exited_ = true;
    x86emu_stop(emu);
    return;
  }

  SavedProcessFrame parent = std::move(process_stack_.back());
  process_stack_.pop_back();

  if (!keep_resident) {
    mcb_alloc_strategy_ = parent.mcb_alloc_strategy;
    umb_link_state_ = parent.umb_link_state;
    active_find_matches_ = std::move(parent.active_find_matches);

    ram_write32(0x22u * 4u, parent.ivt_22);
    ram_write32(0x23u * 4u, parent.ivt_23);
    ram_write32(0x24u * 4u, parent.ivt_24);

    const std::uint16_t cur_1c_seg = ram_read16(0x1Cu * 4u + 2u);
    if (cur_1c_seg >= exiting_psp) {
      ram_write32(0x1Cu * 4u, parent.ivt_1c);
    }
    const std::uint16_t cur_3f_seg = ram_read16(0x3Fu * 4u + 2u);
    if (cur_3f_seg >= exiting_psp) {
      ram_write32(0x3Fu * 4u, parent.ivt_3f);
    }
  }

  current_psp_ = parent.psp_seg;
  ems_.set_current_psp(current_psp_);
  dta_seg_ = parent.dta_seg;
  dta_off_ = parent.dta_off;

  emu->x86.R_EAX = parent.gen.eax;
  emu->x86.R_EBX = parent.gen.ebx;
  emu->x86.R_ECX = parent.gen.ecx;
  emu->x86.R_EDX = parent.gen.edx;
  emu->x86.R_ESP = parent.spc.esp;
  emu->x86.R_EBP = parent.spc.ebp;
  emu->x86.R_ESI = parent.spc.esi;
  emu->x86.R_EDI = parent.spc.edi;
  emu->x86.R_EIP = parent.spc.eip;
  emu->x86.R_EFLG = parent.spc.eflags;

  x86emu_set_seg_register(emu, emu->x86.R_ES_SEL, parent.seg_sels[R_ES_INDEX]);
  x86emu_set_seg_register(emu, emu->x86.R_CS_SEL, parent.seg_sels[R_CS_INDEX]);
  x86emu_set_seg_register(emu, emu->x86.R_SS_SEL, parent.seg_sels[R_SS_INDEX]);
  x86emu_set_seg_register(emu, emu->x86.R_DS_SEL, parent.seg_sels[R_DS_INDEX]);
  x86emu_set_seg_register(emu, emu->x86.R_FS_SEL, parent.seg_sels[R_FS_INDEX]);
  x86emu_set_seg_register(emu, emu->x86.R_GS_SEL, parent.seg_sels[R_GS_INDEX]);
  emu->x86.R_AX = 0x0000u;
  set_cf(emu, false);
}

void DosKernel::write_dta_entry(const DosDirMatch& match,
                                std::uint16_t search_idx) {
  const std::uint32_t dta =
      (static_cast<std::uint32_t>(dta_seg_) << 4) + dta_off_;
  guest_write16(dta + 0x13u, search_idx);
  std::array<std::uint8_t, 22> rec{};
  rec[0] = match.attr;
  rec[1] = static_cast<std::uint8_t>(match.dos_time & 0xFFu);
  rec[2] = static_cast<std::uint8_t>((match.dos_time >> 8) & 0xFFu);
  rec[3] = static_cast<std::uint8_t>(match.dos_date & 0xFFu);
  rec[4] = static_cast<std::uint8_t>((match.dos_date >> 8) & 0xFFu);
  rec[5] = static_cast<std::uint8_t>(match.size & 0xFFu);
  rec[6] = static_cast<std::uint8_t>((match.size >> 8) & 0xFFu);
  rec[7] = static_cast<std::uint8_t>((match.size >> 16) & 0xFFu);
  rec[8] = static_cast<std::uint8_t>((match.size >> 24) & 0xFFu);
  for (std::size_t i = 0u; i < 12u && i < match.dos_name.size(); ++i) {
    rec[9u + i] = static_cast<std::uint8_t>(match.dos_name[i]);
  }
  guest_write_block(dta + 0x15u, rec.data(), rec.size());
}

bool DosKernel::bda_has_key() const {
  if (guest_ram_ == nullptr || ram_size_ < 0x0500u) {
    return false;
  }
  return ram_read16(0x041Au) != ram_read16(0x041Cu);
}

void DosKernel::pump_bda_keyboard() {
  if (guest_ram_ == nullptr || ram_size_ < 0x0500u || bda_has_key() ||
      key_queue_.empty()) {
    return;
  }
  std::uint16_t head = ram_read16(0x041Au);
  if (head < 0x001Eu || head >= 0x003Eu || (head & 1u) != 0u) {
    head = 0x001Eu;
    ram_write16(0x041Au, head);
  }
  const BiosKey k = key_queue_.front();
  key_queue_.pop_front();
  const std::uint16_t word =
      static_cast<std::uint16_t>(k.ascii) |
      (static_cast<std::uint16_t>(k.scancode) << 8);
  ram_write16(0x0400u + head, word);
  const std::uint16_t next_tail =
      (head + 2u >= 0x003Eu) ? 0x001Eu : static_cast<std::uint16_t>(head + 2u);
  ram_write16(0x041Cu, next_tail);
}

void DosKernel::set_shift_flags(std::uint8_t flags) {
  kbd_shift_flags_ = flags;
  if (guest_ram_ != nullptr && ram_size_ >= 0x0500u) {
    ram_write8(0x0417u, flags);
  }
}

bool DosKernel::has_keys() const {
  return bda_has_key() || !key_queue_.empty();
}

void DosKernel::clear_keys() {
  key_queue_.clear();
  if (guest_ram_ != nullptr && ram_size_ >= 0x0500u) {
    ram_write16(0x041Au, 0x001Eu);
    ram_write16(0x041Cu, 0x001Eu);
  }
}

BiosKey DosKernel::peek_key() {
  pump_bda_keyboard();
  if (bda_has_key()) {
    const std::uint16_t head = ram_read16(0x041Au);
    if (head >= 0x001Eu && head < 0x003Eu) {
      const std::uint16_t w = ram_read16(0x0400u + head);
      return BiosKey{
          .ascii = static_cast<std::uint8_t>(w & 0xFFu),
          .scancode = static_cast<std::uint8_t>(w >> 8),
      };
    }
  }
  if (!key_queue_.empty()) {
    return key_queue_.front();
  }
  return BiosKey{};
}

BiosKey DosKernel::pop_key() {
  pump_bda_keyboard();
  if (bda_has_key()) {
    const std::uint16_t head = ram_read16(0x041Au);
    const std::uint16_t tail = ram_read16(0x041Cu);
    std::uint16_t w = 0u;
    if (head >= 0x001Eu && head < 0x003Eu) {
      w = ram_read16(0x0400u + head);
    }
    const std::uint16_t adv =
        (head + 2u >= 0x003Eu) ? 0x001Eu : static_cast<std::uint16_t>(head + 2u);
    ram_write16(0x041Au, (adv == tail) ? tail : adv);
    pump_bda_keyboard();
    return BiosKey{
        .ascii = static_cast<std::uint8_t>(w & 0xFFu),
        .scancode = static_cast<std::uint8_t>(w >> 8),
    };
  }
  if (!key_queue_.empty()) {
    const BiosKey k = key_queue_.front();
    key_queue_.pop_front();
    return k;
  }
  return BiosKey{};
}

void DosKernel::push_key(std::uint8_t ascii, std::uint8_t scancode) {
  if (key_queue_.size() < 64u) {
    key_queue_.push_back(BiosKey{ascii, scancode});
  }
  pump_bda_keyboard();
}

void DosKernel::handle_int16(x86emu_t* emu, bool& out_was_poll) {
  out_was_poll = false;
  const std::uint8_t ah = emu->x86.R_AH;

  switch (ah) {
    case 0x00u:
    case 0x10u: {
      pump_bda_keyboard();
      if (!has_keys()) {
        out_was_poll = true;
        emu->x86.R_IP = static_cast<std::uint16_t>(emu->x86.R_IP - 2u);
        x86emu_stop(emu);
        return;
      }
      const BiosKey k = pop_key();
      emu->x86.R_AL = k.ascii;
      emu->x86.R_AH = k.scancode;
      break;
    }

    case 0x01u:
    case 0x11u: {
      out_was_poll = true;
      pump_bda_keyboard();
      if (!has_keys()) {
        emu->x86.R_AX = 0x0000u;
        set_iret_zf(emu, true);
      } else {
        const BiosKey k = peek_key();
        emu->x86.R_AL = k.ascii;
        emu->x86.R_AH = k.scancode;
        set_iret_zf(emu, false);
      }
      break;
    }

    case 0x02u:
    case 0x12u:
      emu->x86.R_AL = kbd_shift_flags_;
      emu->x86.R_AH = 0x00u;
      break;

    case 0x03u:
    case 0x05u:
      if (ah == 0x05u) {
        push_key(emu->x86.R_CL, emu->x86.R_CH);
        emu->x86.R_AL = 0x00u;
      }
      break;

    default:
      break;
  }
}

void DosKernel::handle_int20(x86emu_t* emu) {
  terminate_current_process(emu, 0x0000u, false, 0u);
}

void DosKernel::int21_console_io(x86emu_t* emu, std::uint8_t ah,
                                 std::uint8_t al, bool* out_was_blocked) {
  switch (ah) {
    case 0x01u:
    case 0x07u:
    case 0x08u: {
      pump_bda_keyboard();
      if (!has_keys()) {
        if (out_was_blocked != nullptr) {
          *out_was_blocked = true;
        }
        emu->x86.R_IP = static_cast<std::uint16_t>(emu->x86.R_IP - 2u);
        x86emu_stop(emu);
        return;
      }
      emu->x86.R_AL = pop_key().ascii;
      break;
    }

    case 0x02u:
      emu->x86.R_AL = emu->x86.R_DL;
      break;

    case 0x06u: {
      if (emu->x86.R_DL == 0xFFu) {
        pump_bda_keyboard();
        if (!has_keys()) {
          emu->x86.R_AL = 0x00u;
          set_iret_zf(emu, true);
        } else {
          emu->x86.R_AL = pop_key().ascii;
          set_iret_zf(emu, false);
        }
      } else {
        emu->x86.R_AL = emu->x86.R_DL;
      }
      break;
    }

    case 0x09u:
      emu->x86.R_AL = '$';
      break;

    case 0x0Au: {
      const std::uint32_t buf =
          (static_cast<std::uint32_t>(emu->x86.R_DS) << 4) + emu->x86.R_DX;
      const std::uint8_t max_chars = guest_read8(buf + 0u);
      if (max_chars == 0u || buf >= ram_size_) {
        break;
      }
      pump_bda_keyboard();
      if (!has_keys()) {
        if (out_was_blocked != nullptr) {
          *out_was_blocked = true;
        }
        emu->x86.R_IP = static_cast<std::uint16_t>(emu->x86.R_IP - 2u);
        x86emu_stop(emu);
        return;
      }
      const std::size_t cap =
          (max_chars > 1u) ? static_cast<std::size_t>(max_chars - 1u) : 0u;
      std::vector<std::uint8_t> line;
      line.reserve(cap + 1u);
      while (has_keys()) {
        const std::uint8_t ch = pop_key().ascii;
        if (ch == '\r' || ch == '\n') {
          break;
        }
        if (ch == 0x08u) {
          if (!line.empty()) {
            line.pop_back();
          }
          continue;
        }
        if (ch != 0u && line.size() < cap) {
          line.push_back(ch);
        }
      }
      guest_write8(buf + 1u, static_cast<std::uint8_t>(line.size()));
      line.push_back(0x0Du);
      guest_write_block(buf + 2u, line.data(), line.size());
      break;
    }

    case 0x0Bu:
      pump_bda_keyboard();
      emu->x86.R_AL = has_keys() ? 0xFFu : 0x00u;
      break;

    case 0x0Cu:
      clear_keys();
      if (al == 0x01u || al == 0x06u || al == 0x07u || al == 0x08u ||
          al == 0x0Au) {
        emu->x86.R_AH = al;
        int21_console_io(emu, al, al, out_was_blocked);
      }
      break;

    default:
      break;
  }
}

void DosKernel::int21_open_or_create(x86emu_t* emu, bool create_mode,
                                     std::uint8_t al,
                                     std::string_view explicit_path) {
  const std::string path = explicit_path.empty()
                               ? read_asciiz(emu->x86.R_DS, emu->x86.R_DX)
                               : std::string(explicit_path);
  if (trace_dos_enabled()) {
    std::cerr << "[dos-trace] " << (create_mode ? "CREATE" : "OPEN") << " '"
              << path << "' al=0x" << std::hex << static_cast<unsigned>(al)
              << std::dec << "\n";
  }
  if (CaseInsensitiveVfs::is_rejected_device(path)) {
    emu->x86.R_AX = 2u;
    set_cf(emu, true);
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
    set_cf(emu, true);
    return;
  }

  if (CaseInsensitiveVfs::is_emm_device(path)) {
    files_[slot] = FileSlot{};
    files_[slot].kind = HandleKind::EmmDevice;
    files_[slot].owner_psp = current_psp_;
    files_[slot].dos_name_upper = "EMMXXXX0";
    emu->x86.R_AX = static_cast<std::uint16_t>(slot);
    set_cf(emu, false);
    return;
  }
  if (CaseInsensitiveVfs::is_nul_or_con_device(path)) {
    files_[slot] = FileSlot{};
    files_[slot].kind = HandleKind::NulDevice;
    files_[slot].owner_psp = current_psp_;
    files_[slot].writable = true;
    files_[slot].dos_name_upper = CaseInsensitiveVfs::dos_basename_upper(path);
    emu->x86.R_AX = static_cast<std::uint16_t>(slot);
    set_cf(emu, false);
    return;
  }

  const std::uint8_t access = static_cast<std::uint8_t>(al & 0x07u);
  const bool want_write = create_mode || (access == 1u) || (access == 2u);
  const std::string base_upper = CaseInsensitiveVfs::dos_basename_upper(path);
  const bool is_save_file = is_pal_save_file(base_upper);

  // Staged in-memory overrides (e.g. --load-save -> virtual 1.RPG, or
  // normalized OPL2+SB SETUP.DAT) take highest priority for read-only opens.
  if (!create_mode && !want_write) {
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
      set_cf(emu, false);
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
    files_[slot].host_path = *resolved;
    files_[slot].stream = std::move(fs);
    ++file_activity_;
    emu->x86.R_AX = static_cast<std::uint16_t>(slot);
    set_cf(emu, false);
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
      set_cf(emu, false);
      return;
    }
  }

  if (is_save_file && want_write &&
      (create_mode || resolved.has_value() ||
       vfs_.resolve_for_read(path).has_value() ||
       vfs_.resolve_embedded_for_read(path).has_value())) {
    emu->x86.R_AX = 5u;  // Access denied
  } else {
    emu->x86.R_AX = 2u;  // File not found
  }
  set_cf(emu, true);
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
      set_cf(emu, true);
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
      set_cf(emu, true);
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

void DosKernel::int21_read_file(x86emu_t* emu) {
  const std::uint16_t h = emu->x86.R_BX;
  const std::uint16_t count = emu->x86.R_CX;
  if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
    emu->x86.R_AX = 6u;
    set_cf(emu, true);
    return;
  }
  if ((files_[h].kind != HandleKind::DiskFile &&
       files_[h].kind != HandleKind::MemoryFile) ||
      count == 0u) {
    emu->x86.R_AX = 0u;
    set_cf(emu, false);
    return;
  }

  const std::uint32_t dst =
      (static_cast<std::uint32_t>(emu->x86.R_DS) << 4) + emu->x86.R_DX;
  if (dst >= ram_size_) {
    emu->x86.R_AX = 0u;
    set_cf(emu, false);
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
    set_cf(emu, false);
    return;
  }

  f.stream.clear();
  if (f.last_io == FileSlot::LastIo::Write) {
    const auto pos = f.stream.tellp();
    if (pos != std::streampos(-1)) {
      f.stream.seekg(pos);
    } else {
      f.stream.seekg(0, std::ios::cur);
    }
    f.stream.clear();
  }
  const auto before_pos = f.stream.tellg();
  const std::uint32_t read_off =
      (before_pos >= 0) ? static_cast<std::uint32_t>(before_pos) : 0u;
  f.stream.read(io_scratch_.data(), max_bytes);
  const auto got = static_cast<std::uint16_t>(f.stream.gcount());
  f.last_io = FileSlot::LastIo::Read;
  if (got > 0u) {
    guest_write_block(dst, io_scratch_.data(), got);
    if (file_io_cb_) {
      file_io_cb_(f.dos_name_upper, false, read_off, dst, got);
    }
  }
  f.stream.clear();
  ++file_activity_;
  emu->x86.R_AX = got;
  set_cf(emu, false);
}

void DosKernel::int21_write_file(x86emu_t* emu) {
  const std::uint16_t h = emu->x86.R_BX;
  const std::uint16_t count = emu->x86.R_CX;
  if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
    emu->x86.R_AX = 6u;
    set_cf(emu, true);
    return;
  }
  if (files_[h].kind != HandleKind::DiskFile &&
      files_[h].kind != HandleKind::MemoryFile) {
    emu->x86.R_AX = count;
    set_cf(emu, false);
    return;
  }
  if (!files_[h].writable) {
    emu->x86.R_AX = 5u;
    set_cf(emu, true);
    return;
  }

  auto& f = files_[h];
  f.stream.clear();
  if (f.last_io == FileSlot::LastIo::Read) {
    const auto pos = f.stream.tellg();
    if (pos != std::streampos(-1)) {
      f.stream.seekp(pos);
    } else {
      f.stream.seekp(0, std::ios::cur);
    }
    f.stream.clear();
  }
  if (count == 0u) {
    const auto pos = f.stream.tellp();
    f.stream.flush();
    if (pos < 0) {
      emu->x86.R_AX = 5u;
      set_cf(emu, true);
      return;
    }
    std::error_code ec;
    std::filesystem::resize_file(f.host_path,
                                 static_cast<std::uintmax_t>(pos), ec);
    if (ec) {
      emu->x86.R_AX = 5u;
      set_cf(emu, true);
      return;
    }
    f.stream.clear();
    f.stream.seekg(pos);
    f.stream.seekp(pos);
    f.last_io = FileSlot::LastIo::None;
    emu->x86.R_AX = 0u;
    set_cf(emu, false);
    return;
  }

  const std::uint32_t src =
      (static_cast<std::uint32_t>(emu->x86.R_DS) << 4) + emu->x86.R_DX;
  if (src >= ram_size_) {
    emu->x86.R_AX = 0u;
    set_cf(emu, true);
    return;
  }
  const auto before_pos = f.stream.tellp();
  const std::uint32_t write_off =
      (before_pos >= 0) ? static_cast<std::uint32_t>(before_pos) : 0u;
  const auto to_write = static_cast<std::uint16_t>(
      std::min<std::size_t>(count, ram_size_ - static_cast<std::size_t>(src)));
  guest_read_block(src, io_scratch_.data(), to_write);
  f.stream.write(io_scratch_.data(), to_write);
  f.stream.flush();
  f.last_io = FileSlot::LastIo::Write;
  ++file_activity_;
  if (f.stream.good() && file_io_cb_) {
    file_io_cb_(f.dos_name_upper, true, write_off, src, to_write);
  }
  emu->x86.R_AX = f.stream.good() ? to_write : 0u;
  set_cf(emu, !f.stream.good());
}

void DosKernel::int21_seek_file(x86emu_t* emu, std::uint8_t al) {
  const std::uint16_t h = emu->x86.R_BX;
  if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
    emu->x86.R_AX = 6u;
    set_cf(emu, true);
    return;
  }
  if (files_[h].kind != HandleKind::DiskFile &&
      files_[h].kind != HandleKind::MemoryFile) {
    emu->x86.R_DX = 0u;
    emu->x86.R_AX = 0u;
    set_cf(emu, false);
    return;
  }
  if (al > 2u) {
    emu->x86.R_AX = 1u;
    set_cf(emu, true);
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
      set_cf(emu, true);
      return;
    }
    f.mem_pos = static_cast<std::size_t>(target);
    f.last_io = FileSlot::LastIo::None;
    const auto new_pos = static_cast<std::uint32_t>(f.mem_pos);
    emu->x86.R_DX = static_cast<std::uint16_t>((new_pos >> 16) & 0xFFFFu);
    emu->x86.R_AX = static_cast<std::uint16_t>(new_pos & 0xFFFFu);
    set_cf(emu, false);
    return;
  }
  std::ios_base::seekdir dir = std::ios::beg;
  if (al == 1u) {
    dir = std::ios::cur;
  } else if (al == 2u) {
    dir = std::ios::end;
  }
  f.stream.clear();
  if (al == 1u && f.last_io == FileSlot::LastIo::Write) {
    const auto wp = f.stream.tellp();
    if (wp != std::streampos(-1)) {
      f.stream.seekg(wp);
    }
    f.stream.clear();
  }
  f.stream.seekg(static_cast<std::streamoff>(signed_off), dir);
  auto pos = f.stream.tellg();
  if (pos != std::streampos(-1)) {
    f.stream.seekg(pos);
    if (f.writable) {
      f.stream.seekp(pos);
    }
  } else if (f.writable) {
    f.stream.clear();
    f.stream.seekp(static_cast<std::streamoff>(signed_off), dir);
    pos = f.stream.tellp();
    if (pos != std::streampos(-1)) {
      f.stream.seekg(pos);
    }
  }
  f.last_io = FileSlot::LastIo::None;
  f.stream.clear();
  if (pos == std::streampos(-1) || pos < 0) {
    emu->x86.R_AX = 25u;
    set_cf(emu, true);
    return;
  }
  const auto new_pos = static_cast<std::uint32_t>(pos);
  emu->x86.R_DX = static_cast<std::uint16_t>((new_pos >> 16) & 0xFFFFu);
  emu->x86.R_AX = static_cast<std::uint16_t>(new_pos & 0xFFFFu);
  set_cf(emu, false);
}

void DosKernel::int21_ioctl(x86emu_t* emu, std::uint8_t al) {
  const std::uint16_t h = emu->x86.R_BX;
  if (al == 0x00u) {
    if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
      emu->x86.R_AX = 6u;
      set_cf(emu, true);
      return;
    }
    const bool is_file = (files_[h].kind == HandleKind::DiskFile ||
                          files_[h].kind == HandleKind::MemoryFile);
    const std::uint16_t info = is_file ? 0x0002u : 0x0080u;
    emu->x86.R_DX = info;
    emu->x86.R_AX = info;
    set_cf(emu, false);
  } else if (al == 0x06u) {
    if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
      emu->x86.R_AX = 6u;
      set_cf(emu, true);
      return;
    }
    const std::uint8_t ready =
        (files_[h].kind == HandleKind::MemoryFile &&
         files_[h].mem_pos >= files_[h].mem_size)
            ? 0x00u
            : 0xFFu;
    emu->x86.R_AL = ready;
    set_cf(emu, false);
  } else if (al == 0x07u) {
    emu->x86.R_AL = 0xFFu;
    set_cf(emu, false);
  } else if (al == 0x08u) {
    emu->x86.R_AX = 0x0001u;
    set_cf(emu, false);
  } else {
    set_cf(emu, false);
  }
}

void DosKernel::int21_exec(x86emu_t* emu, std::uint8_t al) {
  if (al != 0x00u) {
    emu->x86.R_AX = 1u;
    set_cf(emu, true);
    return;
  }
  const std::string prog = read_asciiz(emu->x86.R_DS, emu->x86.R_DX);
  const std::uint32_t pb =
      (static_cast<std::uint32_t>(emu->x86.R_ES) << 4) + emu->x86.R_BX;
  const std::uint16_t tail_off = guest_read16(pb + 2u);
  const std::uint16_t tail_seg = guest_read16(pb + 4u);
  const std::uint32_t tail_lin =
      (static_cast<std::uint32_t>(tail_seg) << 4) + tail_off;

  std::string raw_tail;
  const std::uint8_t tlen =
      std::min<std::uint8_t>(126u, guest_read8(tail_lin));
  raw_tail.reserve(static_cast<std::size_t>(tlen) + 2u);
  raw_tail.push_back(static_cast<char>(tlen));
  for (std::size_t i = 1u; i <= static_cast<std::size_t>(tlen); ++i) {
    raw_tail.push_back(static_cast<char>(
        guest_read8(tail_lin + static_cast<std::uint32_t>(i))));
  }
  raw_tail.push_back('\r');

  if (!launch_executable(emu, prog, raw_tail, false)) {
    emu->x86.R_AX = 2u;
    set_cf(emu, true);
  } else {
    set_cf(emu, false);
  }
}

void DosKernel::int21_find_first_next(x86emu_t* emu, std::uint8_t ah) {
  const std::uint32_t dta =
      (static_cast<std::uint32_t>(dta_seg_) << 4) + dta_off_;
  if (ah == 0x4Eu) {
    const std::string pat = read_asciiz(emu->x86.R_DS, emu->x86.R_DX);
    auto matches = vfs_.find_matching(pat);
    if (matches.empty()) {
      active_find_matches_.erase(dta);
      emu->x86.R_AX = 18u;
      set_cf(emu, true);
    } else {
      if (!active_find_matches_.contains(dta) &&
          active_find_matches_.size() >= 64u) {
        active_find_matches_.erase(active_find_matches_.begin());
      }
      write_dta_entry(matches[0], 1u);
      active_find_matches_[dta] = std::move(matches);
      emu->x86.R_AX = 0u;
      set_cf(emu, false);
    }
    return;
  }

  const std::uint16_t idx = guest_read16(dta + 0x13u);
  auto it = active_find_matches_.find(dta);
  if (it == active_find_matches_.end() || idx >= it->second.size()) {
    emu->x86.R_AX = 18u;
    set_cf(emu, true);
  } else {
    write_dta_entry(it->second[idx], static_cast<std::uint16_t>(idx + 1u));
    emu->x86.R_AX = 0u;
    set_cf(emu, false);
  }
}

void DosKernel::int21_memory_ops(x86emu_t* emu, std::uint8_t ah,
                                 std::uint8_t al) {
  if (ah == 0x48u) {
    std::uint16_t max_free = 0;
    if (auto seg = mcb_alloc(emu->x86.R_BX, current_psp_, &max_free)) {
      emu->x86.R_AX = *seg;
      set_cf(emu, false);
    } else {
      emu->x86.R_AX = 8u;
      emu->x86.R_BX = max_free;
      set_cf(emu, true);
    }
  } else if (ah == 0x49u) {
    if (mcb_free(emu->x86.R_ES)) {
      set_cf(emu, false);
    } else {
      emu->x86.R_AX = 9u;
      set_cf(emu, true);
    }
  } else if (ah == 0x4Au) {
    std::uint16_t max_poss = 0;
    if (mcb_resize(emu->x86.R_ES, emu->x86.R_BX, &max_poss)) {
      set_cf(emu, false);
    } else {
      emu->x86.R_AX = 8u;
      emu->x86.R_BX = max_poss;
      set_cf(emu, true);
    }
  } else if (ah == 0x58u) {
    if (al == 0x00u) {
      emu->x86.R_AX = mcb_alloc_strategy_;
      set_cf(emu, false);
    } else if (al == 0x01u) {
      mcb_alloc_strategy_ = static_cast<std::uint8_t>(emu->x86.R_BX & 0xFFu);
      set_cf(emu, false);
    } else if (al == 0x02u) {
      emu->x86.R_AL = umb_link_state_;
      set_cf(emu, false);
    } else if (al == 0x03u) {
      umb_link_state_ = static_cast<std::uint8_t>(emu->x86.R_BX & 0x01u);
      set_cf(emu, false);
    } else {
      emu->x86.R_AX = 1u;
      set_cf(emu, true);
    }
  }
}

void DosKernel::handle_int21(x86emu_t* emu, bool* out_was_blocked) {
  if (out_was_blocked != nullptr) {
    *out_was_blocked = false;
  }
  const std::uint8_t ah = emu->x86.R_AH;
  const std::uint8_t al = emu->x86.R_AL;
  if (trace_dos_enabled() && ah != 0x2Cu && ah != 0x06u) {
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
      set_cf(emu, false);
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
      set_cf(emu, false);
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
            (static_cast<std::uint32_t>(emu->x86.R_DS) << 4) + emu->x86.R_DX;
        std::array<std::uint8_t, 34> country{};
        country[0] = 1u;
        guest_write_block(buf, country.data(), country.size());
      }
      emu->x86.R_BX = 1u;
      emu->x86.R_AX = 1u;
      set_cf(emu, false);
      break;
    }

    case 0x3Bu:  // Change Current Directory (accept root / .)
      set_cf(emu, false);
      break;

    case 0x3Cu:
    case 0x3Du:
      int21_open_or_create(emu, ah == 0x3Cu, al);
      break;

    case 0x3Eu: {
      const std::uint16_t h = emu->x86.R_BX;
      if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
        emu->x86.R_AX = 6u;
        set_cf(emu, true);
        break;
      }
      if (h >= 5u) {
        if (files_[h].stream.is_open()) {
          files_[h].stream.flush();
          files_[h].stream.close();
        }
        files_[h] = FileSlot{};
      }
      set_cf(emu, false);
      break;
    }

    case 0x3Fu:
      int21_read_file(emu);
      break;

    case 0x40u:
      int21_write_file(emu);
      break;

    case 0x41u: {
      const std::string path = read_asciiz(emu->x86.R_DS, emu->x86.R_DX);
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
          set_cf(emu, true);
          break;
        }
      }
      if (deleted) {
        ++file_activity_;
        set_cf(emu, false);
        break;
      }
      emu->x86.R_AX = 2u;
      set_cf(emu, true);
      break;
    }

    case 0x42u:
      int21_seek_file(emu, al);
      break;

    case 0x43u: {
      const std::string path = read_asciiz(emu->x86.R_DS, emu->x86.R_DX);
      if (vfs_.resolve_memory_override(path) || vfs_.resolve_for_read(path)) {
        emu->x86.R_CX = 0x0020u;
        set_cf(emu, false);
      } else if (vfs_.resolve_embedded_for_read(path)) {
        if (al == 0x01u) {
          emu->x86.R_AX = 5u;
          set_cf(emu, true);
        } else {
          const std::string upper = CaseInsensitiveVfs::dos_basename_upper(path);
          emu->x86.R_CX = is_pal_save_file(upper) ? 0x0020u : 0x0001u;
          set_cf(emu, false);
        }
      } else {
        emu->x86.R_AX = 2u;
        set_cf(emu, true);
      }
      break;
    }

    case 0x44u:
      int21_ioctl(emu, al);
      break;

    case 0x47u: {
      const std::uint32_t dst =
          (static_cast<std::uint32_t>(emu->x86.R_DS) << 4) + emu->x86.R_SI;
      guest_write8(dst, 0u);
      set_cf(emu, false);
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
      set_cf(emu, false);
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

    case 0x56u: {
      const std::string old_p = read_asciiz(emu->x86.R_DS, emu->x86.R_DX);
      const std::string new_p = read_asciiz(emu->x86.R_ES, emu->x86.R_DI);
      if (!CaseInsensitiveVfs::is_valid_write_path(old_p) ||
          !CaseInsensitiveVfs::is_valid_write_path(new_p)) {
        emu->x86.R_AX = 2u;
        set_cf(emu, true);
        break;
      }
      // DOS INT 21h AH=56h must fail with error 5 (Access Denied) if the
      // destination already exists, before mutating/materializing the source.
      if (vfs_.resolve_memory_override(new_p).has_value() ||
          vfs_.resolve_existing_in_write_dir(new_p).has_value()) {
        emu->x86.R_AX = 5u;
        set_cf(emu, true);
        break;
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
          set_cf(emu, false);
          break;
        }
      }
      emu->x86.R_AX = 2u;
      set_cf(emu, true);
      break;
    }

    case 0x57u:
      if (al == 0x00u) {
        emu->x86.R_CX = 0x0000u;
        emu->x86.R_DX = 0x1EEBu;  // 1995-07-11
      }
      set_cf(emu, false);
      break;

    case 0x67u:
      set_cf(emu, false);
      break;

    case 0x68u:
    case 0x6Au: {
      const std::uint16_t h = emu->x86.R_BX;
      if (h >= kMaxFiles || files_[h].kind == HandleKind::Unused) {
        emu->x86.R_AX = 6u;
        set_cf(emu, true);
        break;
      }
      if (files_[h].kind == HandleKind::DiskFile && files_[h].stream.is_open()) {
        files_[h].stream.clear();
        files_[h].stream.flush();
      }
      set_cf(emu, false);
      break;
    }

    case 0x6Cu:
      int21_extended_open(emu);
      break;

    default:
      set_cf(emu, false);
      break;
  }
}

}  // namespace pal
