#include "machine.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>

#include "util/byte_util.h"

namespace pal {
namespace {

constexpr std::uint32_t kConvMemEndLin = 0xA0000u;

// PAL!.EXE unpacked INT 08h gameplay delay counters (`%cs:0x1599`, `%cs:0x159B`).
constexpr std::uint32_t kPalTickAOff = 0x1599u;
constexpr std::uint32_t kPalTickBOff = 0x159Bu;
constexpr std::uint32_t kPalTickEndOff = 0x159Du;
constexpr std::uint8_t kPalTickSig[14] = {
    0x2Eu, 0xFFu, 0x06u, 0x99u, 0x15u, 0x2Eu, 0xA1u,
    0x9Bu, 0x15u, 0x40u, 0x2Eu, 0xA3u, 0x9Bu, 0x15u,
};

// PAL!.EXE unpacked 15x15 Big5 font blitter offset and stack-arg frame layout.
constexpr std::uint32_t kPalBig5BlitterOff = 0x286D0u;
constexpr std::uint32_t kPalBig5ScanWindow = 0x120u;
constexpr std::uint16_t kArgOffDstSeg = 0x06u;
constexpr std::uint16_t kArgOffFgColor = 0x0Eu;
constexpr std::uint16_t kArgOffStyle = 0x12u;
constexpr std::uint16_t kArgOffGlyphPtr = 0x16u;
constexpr std::uint16_t kArgOffY = 0x1Au;
constexpr std::uint16_t kArgOffX = 0x1Eu;

// `--skip-intro` synthetic Space tap countdowns (XT Set 1 scancode 0x39).
constexpr std::uint8_t kXtScancodeSpace = 0x39u;

bool hook_trace_enabled() {
  static const bool enabled = (std::getenv("PAL_TRACE") != nullptr);
  return enabled;
}

}  // namespace

void X86Machine::step_intro_skip() {
  // Optional --skip-intro: fast-forward the Softstar splash & crane intro at
  // 16x and tap Space cleanly until the title menu (`新的故事 / 舊的回憶`)
  // appears, then restore normal speed immediately.
  if (!skip_intro_ || intro_skip_sent_ || video_.current_mode() != 0x13u ||
      !pal_ticks_found_) {
    return;
  }
  if (glyph_layer_.active_tile_count() > 0 || intro_skip_countdown_ <= 0) {
    if (intro_skip_space_held_) {
      inject_key_scancode(kXtScancodeSpace, false);
      intro_skip_space_held_ = false;
    }
    intro_skip_boosting_ = false;
    intro_skip_sent_ = true;
    return;
  }

  intro_skip_boosting_ = true;
  --intro_skip_countdown_;
  // Tap Space once to dismiss the Softstar logo, then periodically once
  // the cranes finish so the bamboo-scroll title menu appears immediately.
  if (intro_skip_countdown_ == 430 || intro_skip_countdown_ == 150 ||
      intro_skip_countdown_ == 100) {
    inject_key_scancode(kXtScancodeSpace, true);
    intro_skip_space_held_ = true;
  } else if (intro_skip_countdown_ == 427 || intro_skip_countdown_ == 147 ||
             intro_skip_countdown_ == 97) {
    inject_key_scancode(kXtScancodeSpace, false);
    intro_skip_space_held_ = false;
  }
}

void X86Machine::scan_and_install_pal_hooks() {
  const std::uint16_t load_seg = dos_.root_load_seg();
  if (load_seg == 0u) {
    return;
  }
  const std::uint32_t start_lin = static_cast<std::uint32_t>(load_seg) << 4;
  if (start_lin >= kConvMemEndLin) {
    return;
  }

  // 1. Discover PAL!.EXE's INT 08h gameplay delay counters (`%cs:0x1599` &
  //    `%cs:0x159B`) using its verified 14-byte instruction sequence:
  //      2E FF 06 99 15  inc word ptr cs:[1599h]
  //      2E A1 9B 15     mov ax, cs:[159Bh]
  //      40              inc ax
  //      2E A3 9B 15     mov cs:[159Bh], ax
  //    Check IVT[0x08] first and scan only the owning 64 KB segment window.
  if (!pal_ticks_found_) {
    const std::uint16_t ivt08_seg =
        util::read_le16(guest_ram_.data() + 0x08u * 4u + 2u);
    if (ivt08_seg != kBiosRomSeg && ivt08_seg >= load_seg) {
      const std::uint32_t cs_lin = static_cast<std::uint32_t>(ivt08_seg) << 4;
      if (cs_lin + kPalTickEndOff <= kConvMemEndLin) {
        const std::uint32_t seg_end =
            std::min<std::uint32_t>(cs_lin + 0x10000u, kConvMemEndLin);
        const std::uint8_t* begin = guest_ram_.data() + cs_lin;
        const std::uint8_t* end = guest_ram_.data() + seg_end;
        const auto* hit = util::find_bytes(begin, end, kPalTickSig);
        if (hit != end) {
          pal_tick_a_lin_ = cs_lin + kPalTickAOff;
          pal_tick_b_lin_ = cs_lin + kPalTickBOff;
          pal_ticks_found_ = true;
          if (hook_trace_enabled()) {
            std::cerr << "[pal-hook] anchored INT 08h tick counters at 0x"
                      << std::hex << pal_tick_a_lin_ << " / 0x"
                      << pal_tick_b_lin_ << std::dec << "\n";
          }
        }
      }
    }
  }

  // 2. Discover & hook PAL!.EXE's 15x15 Big5 font blitter (`+0x286D0`,
  //    `push bp; mov bp, sp; ... lret 0x1C`) when high-DPI font is enabled.
  if (!pal_glyph_hooked_ && glyph_layer_.enabled()) {
    const std::uint32_t expected_lin = start_lin + kPalBig5BlitterOff;
    if (expected_lin + kPalBig5ScanWindow + 2u <= kConvMemEndLin &&
        guest_ram_[expected_lin + 0u] == 0x55u &&
        guest_ram_[expected_lin + 1u] == 0x8Bu &&
        guest_ram_[expected_lin + 2u] == 0xECu) {
      // Confirm `retf 0x1C` (`CA 1C 00`) exists within the function body.
      static constexpr std::uint8_t kRetf1C[3] = {0xCAu, 0x1Cu, 0x00u};
      const std::uint8_t* body_begin = guest_ram_.data() + expected_lin + 8u;
      const std::uint8_t* body_end =
          guest_ram_.data() + expected_lin + kPalBig5ScanWindow + 2u;
      if (util::find_bytes(body_begin, body_end, kRetf1C) != body_end) {
        // Patch `push bp; mov bp, sp` (`55 8B EC`, 3 bytes) -> `int 0xF4; nop`
        // (`CD F4 90`). The trap performs `push bp; mov bp, sp` in C++, captures
        // the 15x15 Big5 glyph into GlyphLayer4x, and lets PAL's own 1x renderer
        // continue uninterrupted so VRAM stays 100% authentic.
        pal_glyph_fn_lin_ = expected_lin;
        guest_ram_[expected_lin + 0u] = 0xCDu;
        guest_ram_[expected_lin + 1u] = kTrapPalBig5Glyph;
        guest_ram_[expected_lin + 2u] = 0x90u;
        pal_glyph_hooked_ = true;
        if (hook_trace_enabled()) {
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
  const std::uint32_t push_lin = util::real_mode_linear(emu_->x86.R_SS, new_sp);
  if (push_lin + 2u <= guest_ram_.size()) {
    util::write_le16(guest_ram_.data() + push_lin, emu_->x86.R_BP);
  }
  emu_->x86.R_SP = new_sp;
  emu_->x86.R_BP = new_sp;

  // Read stack args (far call frame: [bp+0]=saved bp, [bp+2..5]=far ret):
  //   [bp+0x06] = dst_seg_ptr, [bp+0x0A] = shadow_flag,
  //   [bp+0x0E] = fg_color,    [bp+0x12] = style_mode,
  //   [bp+0x16] = glyph_ptr,   [bp+0x1A] = y, [bp+0x1E] = x
  const std::uint32_t ss_bp =
      util::real_mode_linear(emu_->x86.R_SS, emu_->x86.R_BP);
  if (ss_bp + 0x22u > guest_ram_.size()) {
    return;
  }
  auto read_u16 = [&](std::uint32_t lin) -> std::uint16_t {
    if (lin + 2u > guest_ram_.size()) {
      return 0u;
    }
    return util::read_le16(guest_ram_.data() + lin);
  };
  const std::uint32_t ds_base = static_cast<std::uint32_t>(emu_->x86.R_DS) << 4;
  auto deref_far_u16 = [&](std::uint16_t bp_off) -> std::uint16_t {
    const std::uint16_t off = read_u16(ss_bp + bp_off);
    const std::uint16_t seg = read_u16(ss_bp + bp_off + 2u);
    if (seg == 0u) {
      return read_u16(ds_base + off);
    }
    return read_u16(util::real_mode_linear(seg, off));
  };

  const std::uint16_t dst_seg = deref_far_u16(kArgOffDstSeg);
  const std::uint16_t fg_val = deref_far_u16(kArgOffFgColor);
  const std::uint16_t style_val = deref_far_u16(kArgOffStyle);
  const std::uint8_t style = static_cast<std::uint8_t>(style_val & 0x07u);
  const bool with_shadow = (style != 2u && style != 3u);
  const std::uint16_t glyph_off = read_u16(ss_bp + kArgOffGlyphPtr);
  const std::uint16_t glyph_seg = read_u16(ss_bp + kArgOffGlyphPtr + 2u);
  const auto y = static_cast<std::int16_t>(deref_far_u16(kArgOffY));
  const auto x = static_cast<std::int16_t>(deref_far_u16(kArgOffX));

  if (x < -16 || x >= VgaMode13Video::kWidth || y < -16 ||
      y >= VgaMode13Video::kHeight) {
    return;
  }
  const std::uint32_t glyph_lin = util::real_mode_linear(glyph_seg, glyph_off);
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
      const std::uint16_t cur = util::read_le16(guest_ram_.data() + lin);
      util::write_le16(guest_ram_.data() + lin,
                       static_cast<std::uint16_t>(cur + extra));
    }
  };
  add_u16(pal_tick_a_lin_);
  add_u16(pal_tick_b_lin_);
}

}  // namespace pal
