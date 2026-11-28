#include "dos/dos_kernel.h"

#include <algorithm>
#include <cstring>
#include <iostream>

#include "dos/dos_kernel_internal.h"
#include "util/byte_util.h"
#include "x86emu_clean.h"

namespace pal {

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
  ram_write16(util::real_mode_linear(out.init_ss, out.init_sp), 0x0000u);
  return true;
}

bool DosKernel::load_mz_exe_image(const std::vector<std::uint8_t>& exe_bytes,
                                  std::uint16_t max_free, LoadedImage& out) {
  if (exe_bytes.size() < 0x1Cu) {
    return false;
  }
  const std::uint8_t* raw = exe_bytes.data();
  const std::uint16_t e_cblp = util::read_le16(raw + 0x02u);
  const std::uint16_t e_cp = util::read_le16(raw + 0x04u);
  const std::uint16_t e_crlc = util::read_le16(raw + 0x06u);
  const std::uint16_t e_cparhdr = util::read_le16(raw + 0x08u);
  const std::uint16_t e_minalloc = util::read_le16(raw + 0x0Au);
  const std::uint16_t e_maxalloc = util::read_le16(raw + 0x0Cu);
  const std::uint16_t e_ss = util::read_le16(raw + 0x0Eu);
  const std::uint16_t e_sp = util::read_le16(raw + 0x10u);
  const std::uint16_t e_ip = util::read_le16(raw + 0x14u);
  const std::uint16_t e_cs = util::read_le16(raw + 0x16u);
  const std::uint16_t e_lfarlc = util::read_le16(raw + 0x18u);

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
    const std::uint16_t item_off = util::read_le16(raw + roff + 0u);
    const std::uint16_t item_seg = util::read_le16(raw + roff + 2u);
    const std::uint16_t rel_seg =
        static_cast<std::uint16_t>(load_seg + item_seg);
    const std::uint32_t rel_lin = util::real_mode_linear(rel_seg, item_off);
    if (rel_lin < load_lin ||
        static_cast<std::size_t>(rel_lin) + 2u > block_end) {
      mcb_free(child_psp);
      return false;
    }
  }

  std::memset(guest_ram_ + psp_lin, 0, block_end - psp_lin);
  std::memcpy(guest_ram_ + load_lin, raw + hdr_bytes, img_bytes);

  for (std::uint16_t r = 0; r < e_crlc; ++r) {
    const std::size_t roff =
        static_cast<std::size_t>(e_lfarlc) + static_cast<std::size_t>(r) * 4u;
    const std::uint16_t item_off = util::read_le16(raw + roff + 0u);
    const std::uint16_t item_seg = util::read_le16(raw + roff + 2u);
    const std::uint16_t rel_seg =
        static_cast<std::uint16_t>(load_seg + item_seg);
    const std::uint32_t rel_lin = util::real_mode_linear(rel_seg, item_off);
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
  if (dos_detail::trace_dos_enabled()) {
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
  ram_write16((static_cast<std::uint32_t>(child_psp - 1u) << 4) + 1u,
              child_psp);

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
  if (dos_detail::trace_dos_enabled()) {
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
  dos_detail::set_cf(emu, false);
}

void DosKernel::handle_int20(x86emu_t* emu) {
  terminate_current_process(emu, 0x0000u, false, 0u);
}

void DosKernel::int21_exec(x86emu_t* emu, std::uint8_t al) {
  if (al != 0x00u) {
    emu->x86.R_AX = 1u;
    dos_detail::set_cf(emu, true);
    return;
  }
  const std::string prog = read_asciiz(emu->x86.R_DS, emu->x86.R_DX);
  const std::uint32_t pb = util::real_mode_linear(emu->x86.R_ES, emu->x86.R_BX);
  const std::uint16_t tail_off = guest_read16(pb + 2u);
  const std::uint16_t tail_seg = guest_read16(pb + 4u);
  const std::uint32_t tail_lin = util::real_mode_linear(tail_seg, tail_off);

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
    dos_detail::set_cf(emu, true);
  } else {
    dos_detail::set_cf(emu, false);
  }
}

}  // namespace pal
