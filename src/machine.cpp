#include "machine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>

#include "game_manifest.h"

namespace pal {
namespace {

constexpr std::uint16_t kBiosRomSeg = 0xF000u;
constexpr std::uint16_t kRomInt08Off = 0x0080u;
constexpr std::uint16_t kRomInt09Off = 0x00C0u;
constexpr std::uint16_t kRomInt1COff = 0x01C0u;
constexpr std::uint16_t kRomInt33Off = 0x0330u;
constexpr std::uint16_t kRomDefaultIretOff = 0x0400u;
constexpr std::uint16_t kRomFont8x16Off = 0xB000u;

constexpr std::uint8_t kTrapBiosInt09 = 0xF3u;
constexpr std::uint8_t kTrapPalBig5Glyph = 0xF4u;

bool trace_enabled() {
  static const bool enabled = (std::getenv("PAL_TRACE") != nullptr);
  return enabled;
}

}  // namespace

X86Machine::X86Machine(const MachineConfig& cfg)
    : guest_ram_(kGuestRamBytes, 0u),
      vfs_(cfg.game_dir, cfg.save_dir, cfg.embedded_vfs),
      dos_(vfs_, ems_),
      cheats_(cfg.cheats),
      default_exe_(cfg.exe_name),
      skip_intro_(cfg.skip_intro) {
  set_base_speed_multiplier(cfg.speed_multiplier);
  set_deterministic(cfg.deterministic);
  dos_.set_skip_intro(cfg.skip_intro);
  mouse_.set_warp_enabled(cfg.mouse_warp);
  glyph_layer_.set_enabled(cfg.high_dpi_font);
  audio_.set_music_volume(cfg.music_vol);
  audio_.set_sfx_volume(cfg.sfx_vol);

  if (!cfg.game_dir.empty() || cfg.embedded_vfs != nullptr) {
    vfs_.ensure_opl_sb_setup_override();
    if (!cfg.load_save_spec.empty()) {
      std::string err;
      if (!vfs_.stage_bookmark_save(cfg.load_save_spec, &err)) {
        std::cerr << "[pal] warning: " << err << "\n";
      }
    }
  }

  emu_ = x86emu_new(X86EMU_PERM_RWX, X86EMU_PERM_RW);
  emu_->_private = this;
  default_memio_ = x86emu_set_memio_handler(emu_, &X86Machine::memio_thunk);
  x86emu_set_intr_handler(emu_, &X86Machine::intr_thunk);

  // Map conventional & upper memory pages 1..255 (0x01000..0xFFFFF).
  // Leave page 0 unmapped for BDA keyboard/idle hooks, and leave HMA pages
  // >= 256 unmapped so real-mode 1 MB A20 wraparound (`addr & 0xFFFFF` while
  // A20 is disabled, needed by Microsoft EXEPACK below 64 KB) works faithfully.
  for (unsigned pg = 1u; pg < 256u; ++pg) {
    x86emu_set_page(emu_, pg * 4096u, guest_ram_.data() + pg * 4096u);
  }
  x86emu_set_perm(emu_, 0u, static_cast<unsigned>(kGuestRamBytes - 1u),
                  X86EMU_PERM_RWX | X86EMU_PERM_VALID);

  ems_.attach(emu_, guest_ram_.data());
  xms_.attach(emu_, guest_ram_.data(), guest_ram_.size());
  dos_.attach(emu_, guest_ram_.data(), guest_ram_.size());
  audio_.attach_guest_ram(guest_ram_.data(), guest_ram_.size());
  audio_.set_sb_irq_callback([this]() { irq7_pending_ = true; });
  dos_.set_file_io_callback([this](std::string_view name, bool is_write,
                                   std::uint32_t file_off,
                                   std::uint32_t guest_lin,
                                   std::uint16_t count) {
    cheats_.on_file_io(name, is_write, file_off, guest_lin, count,
                       guest_ram_.data(), guest_ram_.size());
  });

  install_bios_rom();
  x86emu_set_perm(emu_, static_cast<unsigned>(kBiosRomSeg) << 4, 0xFFFFFu,
                  X86EMU_PERM_RX | X86EMU_PERM_VALID);
}

X86Machine::~X86Machine() {
  cheats_.restore_noclip(guest_ram_.data(), guest_ram_.size());
  if (emu_ != nullptr) {
    x86emu_done(emu_);
    emu_ = nullptr;
  }
}

void X86Machine::install_bios_rom() {
  const std::uint32_t rom_base = static_cast<std::uint32_t>(kBiosRomSeg) << 4;

  // Default IRET stub at F000:0400
  guest_ram_[rom_base + kRomDefaultIretOff] = 0xCFu;
  for (unsigned vec = 0; vec < 256u; ++vec) {
    const std::uint32_t addr = vec * 4u;
    guest_ram_[addr + 0] = static_cast<std::uint8_t>(kRomDefaultIretOff & 0xFFu);
    guest_ram_[addr + 1] = static_cast<std::uint8_t>(kRomDefaultIretOff >> 8);
    guest_ram_[addr + 2] = static_cast<std::uint8_t>(kBiosRomSeg & 0xFFu);
    guest_ram_[addr + 3] = static_cast<std::uint8_t>(kBiosRomSeg >> 8);
  }

  auto set_ivt = [&](std::uint8_t vec, std::uint16_t seg, std::uint16_t off) {
    const std::uint32_t addr = static_cast<std::uint32_t>(vec) * 4u;
    guest_ram_[addr + 0] = static_cast<std::uint8_t>(off & 0xFFu);
    guest_ram_[addr + 1] = static_cast<std::uint8_t>(off >> 8);
    guest_ram_[addr + 2] = static_cast<std::uint8_t>(seg & 0xFFu);
    guest_ram_[addr + 3] = static_cast<std::uint8_t>(seg >> 8);
  };

  // BIOS INT 08h at F000:0080:
  //   push ax; push ds; xor ax, ax; mov ds, ax;
  //   add word [0x046C], 1; adc word [0x046E], 0;
  //   int 0x1C; mov al, 0x20; out 0x20, al; pop ds; pop ax; iret
  static constexpr std::uint8_t kInt08Stub[] = {
      0x50, 0x1E, 0x31, 0xC0, 0x8E, 0xD8, 0x83, 0x06, 0x6C, 0x04, 0x01,
      0x83, 0x16, 0x6E, 0x04, 0x00, 0xCD, 0x1C, 0xB0, 0x20, 0xE6, 0x20,
      0x1F, 0x58, 0xCF,
  };
  std::memcpy(guest_ram_.data() + rom_base + kRomInt08Off, kInt08Stub,
              sizeof(kInt08Stub));
  set_ivt(0x08u, kBiosRomSeg, kRomInt08Off);

  // BIOS INT 09h at F000:0090:
  //   push ax; int 0xF3; mov al, 0x20; out 0x20, al; pop ax; iret
  static constexpr std::uint8_t kInt09Stub[] = {
      0x50, 0xCD, kTrapBiosInt09, 0xB0, 0x20, 0xE6, 0x20, 0x58, 0xCF,
  };
  std::memcpy(guest_ram_.data() + rom_base + kRomInt09Off, kInt09Stub,
              sizeof(kInt09Stub));
  set_ivt(0x09u, kBiosRomSeg, kRomInt09Off);

  // BIOS INT 1Ch at F000:01C0: iret
  guest_ram_[rom_base + kRomInt1COff] = 0xCFu;
  set_ivt(0x1Cu, kBiosRomSeg, kRomInt1COff);

  // Boot INT 33h at F000:0330 (`int 0x33; iret`)
  guest_ram_[rom_base + kRomInt33Off + 0] = 0xCDu;
  guest_ram_[rom_base + kRomInt33Off + 1] = 0x33u;
  guest_ram_[rom_base + kRomInt33Off + 2] = 0xCFu;
  set_ivt(0x33u, kBiosRomSeg, kRomInt33Off);

  // XMS entry thunk at F000:0430 (`int 0xF2; retf`)
  guest_ram_[rom_base + XmsManager::kEntryOff + 0] = 0xCDu;
  guest_ram_[rom_base + XmsManager::kEntryOff + 1] = XmsManager::kTrapInt;
  guest_ram_[rom_base + XmsManager::kEntryOff + 2] = 0xCBu;

  // EMS INT 67h vector -> E000:0000
  set_ivt(0x67u, EmsManager::kDeviceHeaderSeg, 0x0000u);

  // Copy 4096-byte 8x16 VGA ROM font into F000:B000
  const auto font = VgaMode13Video::builtin_font_8x16();
  std::memcpy(guest_ram_.data() + rom_base + kRomFont8x16Off, font.data(),
              font.size());

  // Populate BIOS Data Area (BDA 0x0400):
  // CRITICAL: Equipment Word at 0x0410 MUST be 0x0024 (bit 1 = 0, NO 8087 FPU)
  // so QuickBASIC 4.5 installs its software FPU emulator on INT 34h..3Eh!
  guest_ram_[0x0410] = 0x24u;
  guest_ram_[0x0411] = 0x00u;
  guest_ram_[0x0413] = 0x80u;  // 640 KB conventional memory (`0x0280`)
  guest_ram_[0x0414] = 0x02u;
  guest_ram_[0x041A] = 0x1Eu;
  guest_ram_[0x041B] = 0x00u;
  guest_ram_[0x041C] = 0x1Eu;
  guest_ram_[0x041D] = 0x00u;
  guest_ram_[0x0449] = 0x03u;  // Current video mode
  guest_ram_[0x044A] = 80u;    // Screen columns
  guest_ram_[0x0463] = 0xD4u;  // CRTC base port 0x03D4
  guest_ram_[0x0464] = 0x03u;
  guest_ram_[0x0480] = 0x1Eu;
  guest_ram_[0x0481] = 0x00u;
  guest_ram_[0x0482] = 0x3Eu;
  guest_ram_[0x0483] = 0x00u;
  guest_ram_[0x0484] = 24u;
}

bool X86Machine::boot(std::string_view program, std::string_view cmd_tail) {
  std::string target(program);
  if (target.empty()) {
    target = default_exe_;
  }
  if (target.empty()) {
    for (const ManifestEntry& e : supported_exe_manifest()) {
      if (vfs_.resolve_for_read(e.filename).has_value() ||
          vfs_.resolve_embedded_for_read(e.filename).has_value()) {
        target = e.filename;
        break;
      }
    }
    if (target.empty()) {
      target = "PAL!.EXE";
    }
  }
  pal_ticks_found_ = false;
  pal_tick_a_lin_ = 0u;
  pal_tick_b_lin_ = 0u;
  pal_glyph_hooked_ = false;
  pal_glyph_fn_lin_ = 0u;
  intro_skip_sent_ = false;
  intro_skip_boosting_ = false;
  intro_skip_space_held_ = false;
  intro_skip_countdown_ = skip_intro_ ? 450 : 0;
  glyph_layer_.reset();
  cheats_.reset(guest_ram_.data(), guest_ram_.size());
  return dos_.boot_program(target, cmd_tail);
}

void X86Machine::load_synthetic_code(std::uint16_t seg, std::uint16_t off,
                                     std::span<const std::uint8_t> code,
                                     std::uint16_t stack_seg,
                                     std::uint16_t stack_sp) {
  const std::uint32_t lin = (static_cast<std::uint32_t>(seg) << 4) + off;
  if (lin + code.size() <= guest_ram_.size()) {
    std::memcpy(guest_ram_.data() + lin, code.data(), code.size());
  }
  x86emu_set_seg_register(emu_, emu_->x86.R_CS_SEL, seg);
  x86emu_set_seg_register(emu_, emu_->x86.R_DS_SEL, seg);
  x86emu_set_seg_register(emu_, emu_->x86.R_ES_SEL, seg);
  x86emu_set_seg_register(emu_, emu_->x86.R_SS_SEL, stack_seg);
  emu_->x86.R_EIP = off;
  emu_->x86.R_ESP = stack_sp;
  emu_->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
}

void X86Machine::set_base_speed_multiplier(int mult) {
  if (mult <= 1) {
    base_speed_mult_ = 1;
  } else if (mult <= 2) {
    base_speed_mult_ = 2;
  } else {
    base_speed_mult_ = 4;
  }
}

void X86Machine::set_deterministic(bool enabled) {
  deterministic_ = enabled;
  dos_.set_deterministic_clock(enabled);
}

int X86Machine::cycle_base_speed_multiplier() {
  if (base_speed_mult_ == 1) {
    base_speed_mult_ = 2;
  } else if (base_speed_mult_ == 2) {
    base_speed_mult_ = 4;
  } else {
    base_speed_mult_ = 1;
  }
  return base_speed_mult_;
}

bool X86Machine::guest_hooked_int09() const {
  const std::uint16_t off =
      static_cast<std::uint16_t>(guest_ram_[0x09u * 4u + 0u]) |
      (static_cast<std::uint16_t>(guest_ram_[0x09u * 4u + 1u]) << 8);
  const std::uint16_t seg =
      static_cast<std::uint16_t>(guest_ram_[0x09u * 4u + 2u]) |
      (static_cast<std::uint16_t>(guest_ram_[0x09u * 4u + 3u]) << 8);
  return (seg != kBiosRomSeg || off != kRomInt09Off);
}

void X86Machine::inject_key_scancode(std::uint8_t scancode_7bit, bool pressed) {
  scancode_7bit &= 0x7Fu;
  if (scancode_7bit == 0u) {
    return;
  }
  keyboard_.push_scancode(scancode_7bit, pressed);

  // Keep BIOS shift flags synchronized for both BIOS & direct keyboard readers.
  std::uint8_t shift_flags = 0u;
  if (keyboard_.is_scancode_down(0x36u)) shift_flags |= 0x01u;  // Right Shift
  if (keyboard_.is_scancode_down(0x2Au)) shift_flags |= 0x02u;  // Left Shift
  if (keyboard_.is_scancode_down(0x1Du)) shift_flags |= 0x04u;  // Ctrl
  if (keyboard_.is_scancode_down(0x38u)) shift_flags |= 0x08u;  // Alt
  dos_.set_shift_flags(shift_flags);
}

void X86Machine::release_all_keys() {
  keyboard_.release_all_keys();
  dos_.set_shift_flags(0u);
}

void X86Machine::handle_bios_int09_trap() {
  const std::uint8_t raw = keyboard_.port_in8(0x0060u);
  if ((raw & 0x80u) != 0u) {
    return;  // Key release
  }
  const std::uint8_t sc = static_cast<std::uint8_t>(raw & 0x7Fu);
  // Modifier and lock keys update BDA shift flags only; BIOS INT 09h never
  // enqueues them into the keyboard character buffer.
  if (sc == 0x1Du || sc == 0x2Au || sc == 0x36u || sc == 0x38u ||
      sc == 0x3Au || sc == 0x45u || sc == 0x46u) {
    return;
  }
  const bool shifted =
      keyboard_.is_scancode_down(0x2Au) || keyboard_.is_scancode_down(0x36u);
  const std::uint8_t ascii = Keyboard8042::scancode_to_ascii(sc, shifted);
  dos_.push_key(ascii, sc);
}

void X86Machine::scan_and_install_pal_hooks() {
  const std::uint16_t load_seg = dos_.root_load_seg();
  if (load_seg == 0u) {
    return;
  }
  const std::uint32_t start_lin = static_cast<std::uint32_t>(load_seg) << 4;
  constexpr std::uint32_t kEndLin = 0xA0000u;
  if (start_lin >= kEndLin) {
    return;
  }

  // 1. Discover PAL!.EXE's INT 08h gameplay delay counters (`%cs:0x1599` &
  //    `%cs:0x159B`) using its verified 14-byte instruction sequence:
  //      2E FF 06 99 15  inc word ptr cs:[1599h]
  //      2E A1 9B 15     mov ax, cs:[159Bh]
  //      40              inc ax
  //      2E A3 9B 15     mov cs:[159Bh], ax
  if (!pal_ticks_found_) {
    static constexpr std::uint8_t kTickSig[14] = {
        0x2Eu, 0xFFu, 0x06u, 0x99u, 0x15u, 0x2Eu, 0xA1u,
        0x9Bu, 0x15u, 0x40u, 0x2Eu, 0xA3u, 0x9Bu, 0x15u,
    };
    const std::uint8_t* begin = guest_ram_.data() + start_lin;
    const std::uint8_t* end = guest_ram_.data() + kEndLin;
    const auto* hit =
        std::search(begin, end, std::begin(kTickSig), std::end(kTickSig));
    if (hit != end) {
      // Determine the CS segment owning this INT 08h routine from IVT[0x08] if
      // hooked, otherwise derive from paragraph alignment of the hit.
      const std::uint16_t ivt08_seg =
          static_cast<std::uint16_t>(guest_ram_[0x08u * 4u + 2u]) |
          (static_cast<std::uint16_t>(guest_ram_[0x08u * 4u + 3u]) << 8);
      if (ivt08_seg != kBiosRomSeg && ivt08_seg >= load_seg) {
        const std::uint32_t cs_lin = static_cast<std::uint32_t>(ivt08_seg) << 4;
        const std::uint32_t hit_lin =
            static_cast<std::uint32_t>(hit - guest_ram_.data());
        if (hit_lin >= cs_lin && hit_lin < cs_lin + 0x10000u &&
            cs_lin + 0x159Du <= kEndLin) {
          pal_tick_a_lin_ = cs_lin + 0x1599u;
          pal_tick_b_lin_ = cs_lin + 0x159Bu;
          pal_ticks_found_ = true;
          if (trace_enabled()) {
            std::cerr << "[pal-hook] anchored INT 08h tick counters at 0x"
                      << std::hex << pal_tick_a_lin_ << " / 0x"
                      << pal_tick_b_lin_ << std::dec << "\n";
          }
        }
      }
    }
  }

  // 2. Discover & hook PAL!.EXE's 15x15 Big5 font blitter (`0x286D0`,
  //    `push bp; mov bp, sp; ... lret 0x1C`) when high-DPI font is enabled.
  if (!pal_glyph_hooked_ && glyph_layer_.enabled()) {
    // Verified unpacked prologue of PAL!.EXE's 15x15 glyph renderer at +0x286D0:
    //   55 8B EC 1E 06 56 57  (push bp; mov bp,sp; push ds; push es; push si; push di)
    //   followed shortly by 0xC2 0x1C 0x00 or 0xCA 0x1C 0x00 (`retf 0x1C`).
    const std::uint32_t expected_lin = start_lin + 0x286D0u;
    if (expected_lin + 0x122u <= kEndLin && guest_ram_[expected_lin] == 0x55u &&
        guest_ram_[expected_lin + 1u] == 0x8Bu &&
        guest_ram_[expected_lin + 2u] == 0xECu) {
      // Confirm `retf 0x1C` (`CA 1C 00`) exists within the function body
      bool has_retf1c = false;
      for (std::uint32_t off = 8u; off < 0x120u; ++off) {
        if (guest_ram_[expected_lin + off] == 0xCAu &&
            guest_ram_[expected_lin + off + 1u] == 0x1Cu &&
            guest_ram_[expected_lin + off + 2u] == 0x00u) {
          has_retf1c = true;
          break;
        }
      }
      if (has_retf1c) {
        // Patch `push bp; mov bp, sp` (`55 8B EC`, 3 bytes) -> `int 0xF4; nop`
        // (`CD F4 90`). The trap performs `push bp; mov bp, sp` in C++, captures
        // the 15x15 Big5 glyph into GlyphLayer4x, and lets PAL's own 1x renderer
        // continue uninterrupted so VRAM stays 100% authentic!
        pal_glyph_fn_lin_ = expected_lin;
        guest_ram_[expected_lin + 0u] = 0xCDu;
        guest_ram_[expected_lin + 1u] = kTrapPalBig5Glyph;
        guest_ram_[expected_lin + 2u] = 0x90u;
        pal_glyph_hooked_ = true;
        if (trace_enabled()) {
          std::cerr << "[pal-hook] hooked 15x15 Big5 font blitter at 0x"
                    << std::hex << pal_glyph_fn_lin_ << std::dec << "\n";
        }
      }
    }
  }
}

void X86Machine::handle_pal_big5_glyph_trap() {
  // Emulate the replaced 3-byte prologue: `push bp; mov bp, sp`.
  const std::uint16_t new_sp = static_cast<std::uint16_t>(emu_->x86.R_SP - 2u);
  const std::uint32_t push_lin =
      (static_cast<std::uint32_t>(emu_->x86.R_SS) << 4) + new_sp;
  if (push_lin + 2u <= guest_ram_.size()) {
    guest_ram_[push_lin + 0u] = static_cast<std::uint8_t>(emu_->x86.R_BP & 0xFFu);
    guest_ram_[push_lin + 1u] = static_cast<std::uint8_t>(emu_->x86.R_BP >> 8);
  }
  emu_->x86.R_SP = new_sp;
  emu_->x86.R_BP = new_sp;

  // Read stack args (far call frame: [bp+0]=saved bp, [bp+2..5]=far ret):
  //   [bp+0x06] = dst_seg_ptr (word or segment), [bp+0x0A] = shadow_flag,
  //   [bp+0x0E] = fg_color, [bp+0x12] = style_mode, [bp+0x16] = glyph_ptr,
  //   [bp+0x1A] = y, [bp+0x1E] = x
  // QuickBASIC passes parameters by near pointer (DS:off) or value; dereference
  // cleanly within DS bounds!
  const std::uint32_t ss_bp =
      (static_cast<std::uint32_t>(emu_->x86.R_SS) << 4) + emu_->x86.R_BP;
  if (ss_bp + 0x22u > guest_ram_.size()) {
    return;
  }
  auto read_u16 = [&](std::uint32_t lin) -> std::uint16_t {
    if (lin + 2u > guest_ram_.size()) {
      return 0u;
    }
    return static_cast<std::uint16_t>(guest_ram_[lin]) |
           (static_cast<std::uint16_t>(guest_ram_[lin + 1u]) << 8);
  };
  const std::uint32_t ds_base = static_cast<std::uint32_t>(emu_->x86.R_DS) << 4;
  auto deref_qb_arg = [&](std::uint16_t bp_off) -> std::uint16_t {
    const std::uint16_t arg_off = read_u16(ss_bp + bp_off);
    return read_u16(ds_base + arg_off);
  };

  // PAL!.EXE QuickBASIC CALL ABSOLUTE / ASM far-call convention passes 4-byte
  // far pointers (off, seg) for each argument (`retf 0x1C` = 7 * 4 bytes).
  auto deref_far_u16 = [&](std::uint16_t bp_off) -> std::uint16_t {
    const std::uint16_t off = read_u16(ss_bp + bp_off);
    const std::uint16_t seg = read_u16(ss_bp + bp_off + 2u);
    if (seg == 0u) {
      return deref_qb_arg(bp_off);
    }
    return read_u16((static_cast<std::uint32_t>(seg) << 4) + off);
  };

  const std::uint16_t dst_seg = deref_far_u16(0x06u);
  const std::uint16_t fg_val = deref_far_u16(0x0Eu);
  const std::uint16_t style_val = deref_far_u16(0x12u);
  const std::uint8_t style = static_cast<std::uint8_t>(style_val & 0x07u);
  const bool with_shadow = (style != 2u && style != 3u);
  const std::uint16_t glyph_off = read_u16(ss_bp + 0x16u);
  const std::uint16_t glyph_seg = read_u16(ss_bp + 0x18u);
  const auto y = static_cast<std::int16_t>(deref_far_u16(0x1Au));
  const auto x = static_cast<std::int16_t>(deref_far_u16(0x1Eu));

  if (x < -16 || x >= VgaMode13Video::kWidth || y < -16 ||
      y >= VgaMode13Video::kHeight) {
    return;
  }
  const std::uint32_t glyph_lin =
      (static_cast<std::uint32_t>(glyph_seg) << 4) + glyph_off;
  if (glyph_lin + 30u > guest_ram_.size()) {
    return;
  }

  glyph_layer_.on_big5_glyph_15x15(
      x, y, std::span<const std::uint8_t>(guest_ram_.data() + glyph_lin, 30u),
      static_cast<std::uint8_t>(fg_val & 0xFFu), with_shadow, style, dst_seg,
      video_);
}

void X86Machine::advance_pal_speed_counters() {
  const int mult = effective_speed_multiplier();
  if (!pal_ticks_found_ || mult <= 1) {
    return;
  }
  const auto extra = static_cast<std::uint16_t>(mult - 1);
  auto add_u16 = [&](std::uint32_t lin) {
    if (lin + 2u <= guest_ram_.size()) {
      const std::uint16_t cur =
          static_cast<std::uint16_t>(guest_ram_[lin]) |
          (static_cast<std::uint16_t>(guest_ram_[lin + 1u]) << 8);
      const auto next = static_cast<std::uint16_t>(cur + extra);
      guest_ram_[lin + 0u] = static_cast<std::uint8_t>(next & 0xFFu);
      guest_ram_[lin + 1u] = static_cast<std::uint8_t>(next >> 8);
    }
  };
  add_u16(pal_tick_a_lin_);
  add_u16(pal_tick_b_lin_);
}

double X86Machine::current_pit_period_sec() const {
  const double div =
      (pit_ch0_divisor_ == 0u) ? 65536.0 : static_cast<double>(pit_ch0_divisor_);
  return div / kPitBaseHz;
}

std::uint16_t X86Machine::current_pit_ch0_count() const {
  const std::uint32_t eff_div =
      (pit_ch0_divisor_ == 0u) ? 65536u
                               : static_cast<std::uint32_t>(pit_ch0_divisor_);
  const std::uint64_t tsc_delta =
      (emu_ != nullptr && emu_->x86.R_TSC >= pit_tsc_anchor_)
          ? (emu_->x86.R_TSC - pit_tsc_anchor_)
          : 0u;
  const double elapsed_raw =
      std::fmod(pit_accum_sec_ * kPitBaseHz + static_cast<double>(tsc_delta),
                static_cast<double>(eff_div));
  const auto elapsed = static_cast<std::uint32_t>(
      std::clamp(elapsed_raw, 0.0, static_cast<double>(eff_div - 1u)));
  return static_cast<std::uint16_t>((eff_div - elapsed) & 0xFFFFu);
}

void X86Machine::vector_hardware_irq(std::uint8_t vec) {
  if (emu_ == nullptr) {
    return;
  }
  const std::uint32_t ivt_addr = static_cast<std::uint32_t>(vec) * 4u;
  const auto new_ip =
      static_cast<std::uint16_t>(x86emu_read_word(emu_, ivt_addr));
  const auto new_cs =
      static_cast<std::uint16_t>(x86emu_read_word(emu_, ivt_addr + 2u));

  auto push16 = [&](std::uint16_t v) {
    const std::uint16_t sp = static_cast<std::uint16_t>(emu_->x86.R_SP - 2u);
    emu_->x86.R_SP = sp;
    const std::uint32_t ss_base = static_cast<std::uint32_t>(emu_->x86.R_SS) << 4;
    if (sp == 0xFFFFu) {
      // Real-mode 16-bit stack wrap: low byte at SS:FFFF, high byte at SS:0000.
      x86emu_write_byte_noperm(emu_, ss_base + 0xFFFFu,
                               static_cast<unsigned>(v & 0xFFu));
      x86emu_write_byte_noperm(emu_, ss_base + 0x0000u,
                               static_cast<unsigned>((v >> 8) & 0xFFu));
    } else {
      x86emu_write_word(emu_, ss_base + sp, v);
    }
  };

  push16(static_cast<std::uint16_t>(emu_->x86.R_FLG & 0xFFFFu));
  push16(emu_->x86.R_CS);
  push16(emu_->x86.R_IP);

  emu_->x86.R_EFLG &= ~static_cast<unsigned>(FB_IF | FB_TF);
  x86emu_set_seg_register(emu_, emu_->x86.R_CS_SEL, new_cs);
  emu_->x86.R_EIP = new_ip;
  emu_->x86.intr_stats[vec]++;
}

bool X86Machine::try_dispatch_pending_irq(double pit_period) {
  const bool if_enabled = (emu_->x86.R_EFLG & FB_IF) != 0u;
  // Vector hardware IRQs directly at the real-mode instruction boundary before
  // x86emu_run() rather than via x86emu_intr_raise(), which defers delivery
  // until after the next instruction and collides with software INTs / CLI.
  const bool clean_boundary =
      ((emu_->x86.R_CR0 & 1u) == 0u) && (emu_->x86.intr_type == 0u);

  // Priority 0: PIT IRQ 0 (INT 08h)
  if (pit_accum_sec_ >= pit_period) {
    if (if_enabled && clean_boundary && (pic_isr_ & 0x01u) == 0u &&
        (pic_imr_ & 0x01u) == 0u) {
      pit_accum_sec_ -= pit_period;
      pit_tsc_anchor_ = emu_->x86.R_TSC;
      if (audio_accum_sec_ > 0.0) {
        const double step = std::min(audio_accum_sec_, pit_period);
        audio_.advance_seconds(step);
        audio_accum_sec_ -= step;
      }
      advance_pal_speed_counters();
      pic_isr_ |= 0x01u;
      irq_service_instrs_ = 0u;
      ++irq0_count_;
      if (trace_enabled() && irq0_count_ <= 8u) {
        std::cerr << "[irq0] #" << irq0_count_ << " CS:IP=" << std::hex
                  << emu_->x86.R_CS << ":" << emu_->x86.R_IP
                  << " SS:SP=" << emu_->x86.R_SS << ":" << emu_->x86.R_SP
                  << " mode=" << emu_->x86.mode << " tsc=" << std::dec
                  << emu_->x86.R_TSC << "\n";
      }
      vector_hardware_irq(0x08u);
      return true;
    }
    if (pit_accum_sec_ > pit_period * 8.0) {
      // Guest held CLI for an extended stretch: keep OPL2+SB audio flowing.
      pit_accum_sec_ -= pit_period;
      pit_tsc_anchor_ = emu_->x86.R_TSC;
      if (audio_accum_sec_ > 0.0) {
        const double step = std::min(audio_accum_sec_, pit_period);
        audio_.advance_seconds(step);
        audio_accum_sec_ -= step;
      }
    }
  }

  // Priority 1: Keyboard IRQ 1 (INT 09h)
  if (if_enabled && clean_boundary && keyboard_.has_pending_scancode() &&
      (pic_isr_ & 0x03u) == 0u && (pic_imr_ & 0x02u) == 0u) {
    std::uint8_t sc = 0u;
    if (keyboard_.pop_for_irq1(sc)) {
      pic_isr_ |= 0x02u;
      irq_service_instrs_ = 0u;
      ++irq1_count_;
      vector_hardware_irq(0x09u);
      return true;
    }
  }

  // Priority 7: Sound Blaster IRQ 7 (INT 0Fh)
  if (if_enabled && clean_boundary && irq7_pending_ && pic_isr_ == 0u &&
      (pic_imr_ & 0x80u) == 0u) {
    irq7_pending_ = false;
    pic_isr_ |= 0x80u;
    irq_service_instrs_ = 0u;
    ++irq7_count_;
    vector_hardware_irq(0x0Fu);
    return true;
  }

  return false;
}

void X86Machine::step_instructions(std::uint64_t max_instructions) {
  if (max_instructions == 0u || dos_.program_exited()) {
    return;
  }
  emu_->max_instr = emu_->x86.R_TSC + max_instructions;
  x86emu_run(emu_, X86EMU_RUN_MAX_INSTR);
}

void X86Machine::run_frame(double dt_sec, double max_cpu_budget_sec) {
  last_frame_stats_ = GuestFrameStats{};
  if (dos_.program_exited()) {
    cheats_.restore_noclip(guest_ram_.data(), guest_ram_.size());
    last_frame_stats_.yield_reason = GuestYieldReason::Exited;
    return;
  }
  const std::uint64_t frame_start_tsc = emu_->x86.R_TSC;
  GuestYieldReason reason = GuestYieldReason::Exited;
  dt_sec = std::clamp(dt_sec, 0.0, 0.050);

  // Optional --skip-intro: fast-forward the Softstar splash & crane intro at
  // 16x and tap Space cleanly until the title menu (`新的故事 / 舊的回憶`)
  // appears, then restore normal speed immediately.
  if (skip_intro_ && !intro_skip_sent_ && video_.current_mode() == 0x13u &&
      pal_ticks_found_) {
    if (glyph_layer_.active_tile_count() > 0 || intro_skip_countdown_ <= 0) {
      if (intro_skip_space_held_) {
        inject_key_scancode(0x39u, false);
        intro_skip_space_held_ = false;
      }
      intro_skip_boosting_ = false;
      intro_skip_sent_ = true;
    } else {
      intro_skip_boosting_ = true;
      --intro_skip_countdown_;
      // Tap Space once to dismiss the Softstar logo, then periodically once
      // the cranes finish so the bamboo-scroll title menu appears immediately.
      if (intro_skip_countdown_ == 430 || intro_skip_countdown_ == 150 ||
          intro_skip_countdown_ == 100) {
        inject_key_scancode(0x39u, true);
        intro_skip_space_held_ = true;
      } else if (intro_skip_countdown_ == 427 || intro_skip_countdown_ == 147 ||
                 intro_skip_countdown_ == 97) {
        inject_key_scancode(0x39u, false);
        intro_skip_space_held_ = false;
      }
    }
  }

  // Synchronize Shift-gated noclip before guest execution so Shift release or
  // focus loss restores original bytes immediately prior to the next frame.
  cheats_.sync_noclip(guest_ram_.data(), guest_ram_.size(), keyboard_);

  pit_accum_sec_ += dt_sec;
  audio_accum_sec_ += dt_sec;
  pit_tsc_anchor_ = emu_->x86.R_TSC;
  consecutive_idle_polls_ = 0;
  yield_burst_now_ = false;
  video_.consume_vram_activity();
  dos_.consume_file_activity();

  const auto start_tp = std::chrono::steady_clock::now();
  static constexpr std::uint64_t kSliceInstrs = 6000u;

  while (!dos_.program_exited()) {
    const double pit_period = current_pit_period_sec();
    try_dispatch_pending_irq(pit_period);

    const bool irq_pending_and_deliverable =
        (emu_->x86.R_EFLG & FB_IF) != 0u &&
        ((pit_accum_sec_ >= pit_period && (pic_isr_ & 0x01u) == 0u &&
          (pic_imr_ & 0x01u) == 0u) ||
         (keyboard_.has_pending_scancode() && (pic_isr_ & 0x03u) == 0u &&
          (pic_imr_ & 0x02u) == 0u) ||
         (irq7_pending_ && pic_isr_ == 0u && (pic_imr_ & 0x80u) == 0u));

    if (yield_burst_now_ && !irq_pending_and_deliverable && pic_isr_ == 0u) {
      reason = GuestYieldReason::Idle;
      break;
    }

    const auto prev_tsc = emu_->x86.R_TSC;
    emu_->max_instr = prev_tsc + kSliceInstrs;
    x86emu_run(emu_, X86EMU_RUN_MAX_INSTR);
    const auto ran = emu_->x86.R_TSC - prev_tsc;
    if (ran == 0u) {
      reason = GuestYieldReason::Stalled;
      break;
    }

    // Sub-slice Sound Blaster Auto-IRQ DMA progression: PAL!.EXE tests SB IRQ 7
    // with a 1-byte DMA transfer while spinning 0x2000 loops. Advancing short
    // DMA transfers within slices ensures IRQ 7 always arrives before timeout.
    if (audio_.sb_dma_short_probe()) {
      audio_.step_sb_dma_us(250.0);
    }

    if (pic_isr_ != 0u) {
      irq_service_instrs_ += ran;
      if (irq_service_instrs_ > 128000u) {
        pic_isr_ = 0u;
        irq_service_instrs_ = 0u;
      }
    }

    const bool budget_spent =
        deterministic_
            ? static_cast<double>(emu_->x86.R_TSC - frame_start_tsc) >=
                  max_cpu_budget_sec * kDeterministicInstrsPerSec
            : std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                            start_tp)
                      .count() >= max_cpu_budget_sec;
    if (budget_spent && !irq_pending_and_deliverable) {
      reason = GuestYieldReason::Budget;
      break;
    }
  }

  last_frame_stats_.guest_instrs = emu_->x86.R_TSC - frame_start_tsc;
  last_frame_stats_.yield_reason = reason;

  // Keep audio synthesis continuously paced to wall-clock dt_sec without
  // starving PIT IRQ 0 accumulation (especially at 18.2 Hz where 54.9ms > 16.7ms).
  if (audio_accum_sec_ > 0.0) {
    audio_.advance_seconds(audio_accum_sec_);
    audio_accum_sec_ = 0.0;
  }

  if (!pal_ticks_found_ && video_.current_mode() == 0x13u) {
    scan_and_install_pal_hooks();
  }

  // Apply CLI-configured cheats (no-op if no cheats enabled), or restore noclip
  // bytes cleanly if the guest exited during this frame.
  if (dos_.program_exited()) {
    cheats_.restore_noclip(guest_ram_.data(), guest_ram_.size());
  } else if (cheats_.config().any_enabled()) {
    cheats_.tick(guest_ram_.data(), guest_ram_.size(), xms_, keyboard_,
                 dos_.root_load_seg());
  }

  video_.latch_frame();
  glyph_layer_.sync_and_latch(video_);
}

unsigned X86Machine::memio_thunk(x86emu_t* emu, std::uint32_t addr,
                                 std::uint32_t* val, unsigned type) {
  auto* self = static_cast<X86Machine*>(emu->_private);
  return self->on_memio(addr, val, type);
}

int X86Machine::intr_thunk(x86emu_t* emu, std::uint8_t num, unsigned type) {
  auto* self = static_cast<X86Machine*>(emu->_private);
  return self->on_interrupt(num, type);
}

void X86Machine::record_idle_poll(bool stop_emu_immediately) {
  if (video_.consume_vram_activity() == 0u &&
      dos_.consume_file_activity() == 0u) {
    if (++consecutive_idle_polls_ >= 2) {
      yield_burst_now_ = true;
      if (stop_emu_immediately) {
        x86emu_stop(emu_);
      } else {
        emu_->max_instr = std::min(emu_->max_instr, emu_->x86.R_TSC + 16u);
      }
    }
  } else {
    consecutive_idle_polls_ = 0;
  }
}

void X86Machine::on_bda_byte_read(std::uint32_t addr) {
  if (addr == 0x041Au) {
    dos_.pump_bda_keyboard();
  } else if (addr == 0x041Cu) {
    dos_.pump_bda_keyboard();
    if (!dos_.bda_has_key()) {
      record_idle_poll(false);
    } else {
      consecutive_idle_polls_ = 0;
    }
  }
}

unsigned X86Machine::on_memio(std::uint32_t addr, std::uint32_t* val,
                              unsigned type) {
  const unsigned op = type & 0xFF00u;
  const unsigned sz = type & 0xFFu;
  const unsigned nbytes =
      (sz == X86EMU_MEMIO_32) ? 4u : ((sz == X86EMU_MEMIO_16) ? 2u : 1u);
  const bool is_single_byte =
      (sz == X86EMU_MEMIO_8 || sz == X86EMU_MEMIO_8_NOPERM);
  constexpr std::uint32_t kBiosRomBase =
      static_cast<std::uint32_t>(kBiosRomSeg) << 4;

  const bool a20_on = xms_.a20_enabled();
  if (op <= X86EMU_MEMIO_X && !a20_on && addr >= 0x100000u) {
    addr &= 0xFFFFFu;
  }

  const std::uint64_t end_addr = static_cast<std::uint64_t>(addr) + nbytes;

  // Hot path 1: Conventional RAM [0x01000, 0xA0000).
  if (op <= X86EMU_MEMIO_X && addr - 0x01000u < 0x9F000u &&
      end_addr <= 0xA0000u) {
    return default_memio_(emu_, addr, val, type);
  }

  // Hot path 2: Linear VGA Mode 13h VRAM [0xA0000, 0xB0000) with native
  // 8/16/32-bit fast paths for PAL!.EXE's `rep movsd` / `rep stosd` blits!
  if ((op == X86EMU_MEMIO_R || op == X86EMU_MEMIO_W) && addr >= 0xA0000u &&
      end_addr <= 0xB0000u) {
    const std::uint32_t off = addr - 0xA0000u;
    if (op == X86EMU_MEMIO_W) {
      if (nbytes == 4u) {
        video_.vram_write32(off, *val);
      } else if (nbytes == 2u) {
        video_.vram_write16(off, static_cast<std::uint16_t>(*val & 0xFFFFu));
      } else {
        video_.vram_write8(off, static_cast<std::uint8_t>(*val & 0xFFu));
      }
    } else {
      if (nbytes == 4u) {
        *val = video_.vram_read32(off);
      } else if (nbytes == 2u) {
        *val = video_.vram_read16(off);
      } else {
        *val = video_.vram_read8(off);
      }
    }
    return 0u;
  }

  if (op == X86EMU_MEMIO_R || op == X86EMU_MEMIO_W || op == X86EMU_MEMIO_X) {
    if (is_single_byte && addr < 0x01000u) {
      if (op == X86EMU_MEMIO_W) {
        guest_ram_[addr] = static_cast<std::uint8_t>(*val & 0xFFu);
      } else {
        if (op == X86EMU_MEMIO_R) {
          on_bda_byte_read(addr);
        }
        *val = guest_ram_[addr];
      }
      return 0u;
    }

    const bool touches_rom_write =
        (op == X86EMU_MEMIO_W && addr < 0x100000u && end_addr > kBiosRomBase);
    const bool in_upper_mem =
        (!touches_rom_write && addr >= 0xB0000u && end_addr <= kBiosRomBase);
    const bool in_hma =
        (a20_on && addr >= 0x100000u && end_addr <= kGuestRamBytes);
    const bool in_rom_ro =
        (op != X86EMU_MEMIO_W && addr >= kBiosRomBase && end_addr <= 0x100000u);
    if (in_upper_mem || in_rom_ro) {
      return default_memio_(emu_, addr, val, type);
    }
    if (in_hma) {
      if (op == X86EMU_MEMIO_W) {
        const std::uint32_t v = *val;
        for (unsigned i = 0; i < nbytes; ++i) {
          guest_ram_[addr + i] = static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu);
        }
      } else {
        std::uint32_t out = 0u;
        for (unsigned i = 0; i < nbytes; ++i) {
          out |= static_cast<std::uint32_t>(guest_ram_[addr + i]) << (i * 8u);
        }
        *val = out;
      }
      return 0u;
    }

    const unsigned byte_sz =
        (sz == X86EMU_MEMIO_8_NOPERM) ? X86EMU_MEMIO_8_NOPERM : X86EMU_MEMIO_8;
    if (op == X86EMU_MEMIO_W) {
      const std::uint32_t v = *val;
      for (unsigned i = 0; i < nbytes; ++i) {
        std::uint64_t a64 = static_cast<std::uint64_t>(addr) + i;
        if (!a20_on && a64 >= 0x100000u) {
          a64 &= 0xFFFFFu;
        }
        if (a64 >= kGuestRamBytes) {
          continue;
        }
        const auto a = static_cast<std::uint32_t>(a64);
        const auto b = static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu);
        if (a < 0x01000u || a >= 0x100000u) {
          guest_ram_[a] = b;
        } else if (a >= 0xA0000u && a < 0xB0000u) {
          video_.vram_write8(a - 0xA0000u, b);
        } else if (a >= kBiosRomBase && a < 0x100000u) {
          // BIOS ROM write-protected
        } else {
          std::uint32_t tmp = b;
          default_memio_(emu_, a, &tmp, X86EMU_MEMIO_W | byte_sz);
        }
      }
      return 0u;
    }

    std::uint32_t out = 0u;
    for (unsigned i = 0; i < nbytes; ++i) {
      std::uint64_t a64 = static_cast<std::uint64_t>(addr) + i;
      if (!a20_on && a64 >= 0x100000u) {
        a64 &= 0xFFFFFu;
      }
      std::uint8_t b = 0xFFu;
      if (a64 < kGuestRamBytes) {
        const auto a = static_cast<std::uint32_t>(a64);
        if (a < 0x01000u) {
          if (op == X86EMU_MEMIO_R) {
            on_bda_byte_read(a);
          }
          b = guest_ram_[a];
        } else if (a >= 0xA0000u && a < 0xB0000u) {
          b = video_.vram_read8(a - 0xA0000u);
        } else if ((a >= kBiosRomBase && a < 0x100000u) || a >= 0x100000u) {
          b = guest_ram_[a];
        } else {
          std::uint32_t tmp = 0u;
          default_memio_(emu_, a, &tmp, op | byte_sz);
          b = static_cast<std::uint8_t>(tmp & 0xFFu);
        }
      }
      out |= (static_cast<std::uint32_t>(b) << (i * 8u));
    }
    *val = out;
    return 0u;
  }

  if (op == X86EMU_MEMIO_O) {
    const std::uint32_t v = *val;
    for (unsigned i = 0; i < nbytes; ++i) {
      port_out8(static_cast<std::uint16_t>(addr + i),
                static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
    return 0u;
  }

  if (op == X86EMU_MEMIO_I) {
    std::uint32_t out = 0u;
    for (unsigned i = 0; i < nbytes; ++i) {
      const std::uint8_t b = port_in8(static_cast<std::uint16_t>(addr + i));
      out |= (static_cast<std::uint32_t>(b) << (i * 8u));
    }
    *val = out;
    return 0u;
  }

  return default_memio_(emu_, addr, val, type);
}

std::uint8_t X86Machine::port_in8(std::uint16_t port) {
  if (video_.handles_port(port)) {
    return video_.port_in8(port);
  }
  if (audio_.handles_port(port)) {
    return audio_.port_in8(port);
  }
  switch (port) {
    case 0x0020u:
      return pic_isr_;
    case 0x0021u:
      return pic_imr_;
    case 0x0040u: {
      if (pit_ch0_access_mode_ == 1u) {
        const std::uint16_t v =
            pit_ch0_latched_ ? pit_ch0_latched_count_ : current_pit_ch0_count();
        pit_ch0_latched_ = false;
        return static_cast<std::uint8_t>(v & 0xFFu);
      }
      if (pit_ch0_access_mode_ == 2u) {
        const std::uint16_t v =
            pit_ch0_latched_ ? pit_ch0_latched_count_ : current_pit_ch0_count();
        pit_ch0_latched_ = false;
        return static_cast<std::uint8_t>((v >> 8) & 0xFFu);
      }
      if (!pit_ch0_read_msb_) {
        if (!pit_ch0_latched_) {
          pit_ch0_unlatched_snap_ = current_pit_ch0_count();
        }
        pit_ch0_read_msb_ = true;
        const std::uint16_t v =
            pit_ch0_latched_ ? pit_ch0_latched_count_ : pit_ch0_unlatched_snap_;
        return static_cast<std::uint8_t>(v & 0xFFu);
      }
      const std::uint16_t v =
          pit_ch0_latched_ ? pit_ch0_latched_count_ : pit_ch0_unlatched_snap_;
      pit_ch0_read_msb_ = false;
      pit_ch0_latched_ = false;
      return static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    }
    case 0x0060u:
    case 0x0064u:
      return keyboard_.port_in8(port);
    case 0x0201u:  // Gameport / Joystick (no joystick attached)
      return 0xFFu;
    default:
      return 0xFFu;
  }
}

void X86Machine::port_out8(std::uint16_t port, std::uint8_t val) {
  if (video_.handles_port(port)) {
    video_.port_out8(port, val);
    return;
  }
  if (audio_.handles_port(port)) {
    audio_.port_out8(port, val);
    return;
  }
  switch (port) {
    case 0x0020u:
      if (val == 0x20u) {
        // Non-specific EOI: clear highest-priority active ISR bit.
        if ((pic_isr_ & 0x01u) != 0u) {
          pic_isr_ &= ~static_cast<std::uint8_t>(0x01u);
        } else if ((pic_isr_ & 0x02u) != 0u) {
          pic_isr_ &= ~static_cast<std::uint8_t>(0x02u);
        } else if ((pic_isr_ & 0x80u) != 0u) {
          pic_isr_ &= ~static_cast<std::uint8_t>(0x80u);
        } else {
          pic_isr_ = 0u;
        }
      } else if ((val & 0xE0u) == 0x60u) {
        // Specific EOI for IRQ (val & 7)
        const std::uint8_t irq = static_cast<std::uint8_t>(val & 0x07u);
        pic_isr_ &= static_cast<std::uint8_t>(~(1u << irq));
      }
      break;
    case 0x0021u:
      pic_imr_ = val;
      break;
    case 0x0040u:
      if (pit_ch0_access_mode_ == 1u) {
        pit_ch0_divisor_ = val;
        pit_tsc_anchor_ = emu_ ? emu_->x86.R_TSC : 0u;
      } else if (pit_ch0_access_mode_ == 2u) {
        pit_ch0_divisor_ = static_cast<std::uint16_t>(val) << 8;
        pit_tsc_anchor_ = emu_ ? emu_->x86.R_TSC : 0u;
      } else if (!pit_ch0_write_msb_) {
        pit_ch0_lo_ = val;
        pit_ch0_write_msb_ = true;
      } else {
        pit_ch0_divisor_ = static_cast<std::uint16_t>(pit_ch0_lo_) |
                           (static_cast<std::uint16_t>(val) << 8);
        pit_ch0_write_msb_ = false;
        pit_tsc_anchor_ = emu_ ? emu_->x86.R_TSC : 0u;
      }
      break;
    case 0x0043u: {
      const std::uint8_t sc = static_cast<std::uint8_t>((val >> 6) & 3u);
      const std::uint8_t rl = static_cast<std::uint8_t>((val >> 4) & 3u);
      if (sc == 0u) {
        if (rl == 0u) {
          if (!pit_ch0_latched_) {
            pit_ch0_latched_ = true;
            pit_ch0_latched_count_ = current_pit_ch0_count();
            pit_ch0_read_msb_ = false;
          }
        } else {
          pit_ch0_access_mode_ = rl;
          pit_ch0_write_msb_ = false;
          pit_ch0_read_msb_ = false;
          pit_ch0_latched_ = false;
        }
      } else if (sc == 2u) {
        audio_.on_pit_control(val);
      }
      break;
    }
    case 0x0060u:
    case 0x0064u:
      keyboard_.port_out8(port, val);
      break;
    default:
      break;
  }
}

int X86Machine::on_interrupt(std::uint8_t num, unsigned type) {
  if ((type & 0xFFu) == INTR_TYPE_FAULT && num != 0x00u) {
    if (trace_enabled()) {
      const std::uint32_t lin =
          (static_cast<std::uint32_t>(emu_->x86.R_CS) << 4) + emu_->x86.R_IP;
      std::cerr << "[x86-fault] num=0x" << std::hex << static_cast<int>(num)
                << " type=0x" << type << " CS:IP=" << emu_->x86.R_CS << ":"
                << emu_->x86.R_IP << " SS:SP=" << emu_->x86.R_SS << ":"
                << emu_->x86.R_SP << " DS=" << emu_->x86.R_DS
                << " ES=" << emu_->x86.R_ES << " AX=" << emu_->x86.R_AX
                << " bytes=";
      for (int i = -4; i < 12; ++i) {
        const std::int64_t p = static_cast<std::int64_t>(lin) + i;
        if (p >= 0 && static_cast<std::size_t>(p) < guest_ram_.size()) {
          if (i == 0) std::cerr << "[";
          std::cerr << static_cast<unsigned>(guest_ram_[static_cast<std::size_t>(p)]) << " ";
          if (i == 0) std::cerr << "]";
        }
      }
      std::cerr << std::dec << "\n";
    }
    return 1;
  }

  switch (num) {
    case 0x10u: {
      std::uint16_t ax = emu_->x86.R_AX;
      std::uint16_t bx = emu_->x86.R_BX;
      std::uint16_t cx = emu_->x86.R_CX;
      std::uint16_t dx = emu_->x86.R_DX;
      std::uint16_t es = emu_->x86.R_ES;
      std::uint16_t bp = emu_->x86.R_BP;
      const std::uint16_t di = emu_->x86.R_DI;
      video_.handle_int10(ax, bx, cx, dx, es, bp, di, guest_ram_, kBiosRomSeg,
                          kRomFont8x16Off, emu_);
      if ((ax & 0xFF00u) == 0x0000u && (ax & 0x7Fu) == 0x13u) {
        glyph_layer_.reset();
        scan_and_install_pal_hooks();
      }
      emu_->x86.R_AX = ax;
      emu_->x86.R_BX = bx;
      emu_->x86.R_CX = cx;
      emu_->x86.R_DX = dx;
      if (es != emu_->x86.R_ES) {
        x86emu_set_seg_register(emu_, emu_->x86.R_ES_SEL, es);
      }
      emu_->x86.R_BP = bp;
      return 1;
    }

    case 0x11u:
      // CRITICAL: bit 1 = 0 (NO 8087 FPU!) so QuickBASIC 4.5 uses software FP.
      emu_->x86.R_AX = 0x0024u;
      return 1;

    case 0x12u:
      emu_->x86.R_AX = 640u;
      return 1;

    case 0x13u:
      emu_->x86.R_AH = 0x00u;
      emu_->x86.R_EFLG &= ~static_cast<unsigned>(FB_CF);
      return 1;

    case 0x15u:
      if (emu_->x86.R_AH == 0x88u) {
        // Extended memory size above 1 MB: report 0 KB since XMS manages it.
        emu_->x86.R_AX = 0u;
        emu_->x86.R_EFLG &= ~static_cast<unsigned>(FB_CF);
      } else {
        emu_->x86.R_AH = 0x86u;
        emu_->x86.R_EFLG |= FB_CF;
      }
      return 1;

    case 0x16u: {
      bool was_poll = false;
      dos_.handle_int16(emu_, was_poll);
      if (was_poll) {
        record_idle_poll(true);
      } else {
        consecutive_idle_polls_ = 0;
      }
      return 1;
    }

    case 0x1Au:
      if (emu_->x86.R_AH == 0x00u) {
        const std::uint16_t lo =
            static_cast<std::uint16_t>(guest_ram_[0x046C]) |
            (static_cast<std::uint16_t>(guest_ram_[0x046D]) << 8);
        const std::uint16_t hi =
            static_cast<std::uint16_t>(guest_ram_[0x046E]) |
            (static_cast<std::uint16_t>(guest_ram_[0x046F]) << 8);
        emu_->x86.R_DX = lo;
        emu_->x86.R_CX = hi;
        emu_->x86.R_AL = 0u;
      }
      emu_->x86.R_EFLG &= ~static_cast<unsigned>(FB_CF);
      return 1;

    case 0x20u:
      dos_.handle_int20(emu_);
      return 1;

    case 0x21u: {
      bool was_blocked = false;
      dos_.handle_int21(emu_, &was_blocked);
      if (was_blocked) {
        record_idle_poll(true);
      } else {
        consecutive_idle_polls_ = 0;
      }
      return 1;
    }

    case 0x2Fu: {
      // Multiplex interrupt: XMS (4300h/4310h) and MSCDEX (1500h/150Bh/1510h).
      if (xms_.handle_int2f(emu_)) {
        return 1;
      }
      if (emu_->x86.R_AX == 0x1500u) {
        // MSCDEX installation check -> 0 CD-ROM drives (force OPL2 RIX music)
        emu_->x86.R_BX = 0u;
        return 1;
      }
      if (emu_->x86.R_AX == 0x150Bu) {
        emu_->x86.R_AX = 0u;
        return 1;
      }
      if (emu_->x86.R_AX == 0x1510u) {
        emu_->x86.R_AX = 15u;
        emu_->x86.R_EFLG |= FB_CF;
        return 1;
      }
      return 1;
    }

    case 0x33u: {
      bool was_poll = false;
      mouse_.handle_int33(emu_, was_poll);
      if (was_poll) {
        record_idle_poll(true);
      }
      return 1;
    }

    case 0x67u:
      ems_.handle_int67(emu_);
      return 1;

    case XmsManager::kTrapInt:
      xms_.handle_xms_call(emu_);
      return 1;

    case kTrapBiosInt09:
      handle_bios_int09_trap();
      return 1;

    case kTrapPalBig5Glyph:
      handle_pal_big5_glyph_trap();
      return 1;

    // Vector guest-hooked interrupts through guest IVT:
    //   08h (PAL 100 Hz PIT), 09h (PAL direct XT keyboard), 0Fh (SB IRQ 7),
    //   1Ch, 23h, 24h, 34h..3Eh (QuickBASIC software 8087 FPU emulator!)
    default:
      return 0;
  }
}

}  // namespace pal
