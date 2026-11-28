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

// PAL!.EXE unpacked screen backup (0xA000 -> offscreen) and restore/blit
// (offscreen -> 0xA000) signatures.
constexpr std::uint8_t kPalSaveScreenSig[24] = {
    0x55u, 0x8Bu, 0xECu, 0x1Eu, 0x06u, 0x56u, 0x57u, 0xFCu,
    0xB8u, 0x00u, 0xA0u, 0x8Eu, 0xD8u, 0x33u, 0xF6u, 0xC4u,
    0x7Eu, 0x06u, 0xB9u, 0x80u, 0x3Eu, 0xF3u, 0x66u, 0xA5u,
};
constexpr std::uint8_t kPalRestoreScreenSig[24] = {
    0x55u, 0x8Bu, 0xECu, 0x1Eu, 0x06u, 0x56u, 0x57u, 0xFCu,
    0xB8u, 0x00u, 0xA0u, 0x8Eu, 0xC0u, 0x33u, 0xFFu, 0xC5u,
    0x76u, 0x06u, 0x8Cu, 0xDAu, 0x8Bu, 0xC6u, 0xC1u, 0xE8u,
};

// PAL!.EXE unpacked RLE digit blitter call-site prefix & suffix
// (`PAL_DrawLongNumber` and `PAL_DrawShortNumber`): 19-byte arg setup,
// 5-byte `lcall target_seg:target_off`, and `subw $6, -0x1a(%bp)`.
constexpr std::uint8_t kPalRleNumPrefix[19] = {
    0xD1u, 0xE0u, 0x8Bu, 0xD8u, 0x03u, 0x5Cu, 0x0Au, 0x8Eu, 0x44u, 0x02u,
    0x06u, 0x53u, 0xBBu, 0xFEu, 0x0Du, 0x1Eu, 0x07u, 0x06u, 0x53u,
};
constexpr std::uint8_t kPalRleNumSuffix[4] = {0x83u, 0x6Eu, 0xE6u, 0x06u};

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
  //    `push bp; mov bp, sp; ... lret 0x1C`) when font tracking is enabled
  //    (both `Unscaled` crisp font protection and `Hd4x` overlay).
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

  // 3. Hook PAL!.EXE's offscreen screen backup/restore routines once the
  //    unpacked executable is live (`pal_ticks_found_`) so text & numbers drawn
  //    to offscreen menu buffers stay tracked when blitted to 0xA000 and
  //    saved/restored across submenus.
  if (!pal_screen_hooks_installed_ && pal_ticks_found_ && pal_glyph_hooked_ &&
      glyph_layer_.enabled()) {
    const std::uint8_t* const img_begin = guest_ram_.data() + start_lin;
    const std::uint8_t* const img_end = guest_ram_.data() + kConvMemEndLin;
    bool hooked_save = false;
    bool hooked_restore = false;
    if (const auto* hit = util::find_bytes(img_begin, img_end, kPalSaveScreenSig);
        hit != img_end) {
      const auto lin = static_cast<std::uint32_t>(hit - guest_ram_.data());
      guest_ram_[lin + 0u] = 0xCDu;
      guest_ram_[lin + 1u] = kTrapPalSaveScreen;
      guest_ram_[lin + 2u] = 0x90u;
      hooked_save = true;
      if (hook_trace_enabled()) {
        std::cerr << "[pal-hook] hooked save_screen at 0x" << std::hex << lin
                  << std::dec << "\n";
      }
    }
    if (const auto* hit =
            util::find_bytes(img_begin, img_end, kPalRestoreScreenSig);
        hit != img_end) {
      const auto lin = static_cast<std::uint32_t>(hit - guest_ram_.data());
      guest_ram_[lin + 0u] = 0xCDu;
      guest_ram_[lin + 1u] = kTrapPalRestoreScreen;
      guest_ram_[lin + 2u] = 0x90u;
      hooked_restore = true;
      if (hook_trace_enabled()) {
        std::cerr << "[pal-hook] hooked restore_screen at 0x" << std::hex << lin
                  << std::dec << "\n";
      }
    }
    if (hooked_save || hooked_restore) {
      pal_screen_hooks_installed_ = true;
    }
  }

  // 4. Hook PAL!.EXE's RLE digit call sites (`PAL_DrawLongNumber` &
  //    `PAL_DrawShortNumber`) strictly AFTER PKLITE+EXEPACK unpacking and MZ
  //    segment relocations have completed (`pal_ticks_found_`) so the patched
  //    `lcall seg:off` target segment is final and will never be relocated over.
  if (!pal_rle_num_hooked_ && pal_ticks_found_ && pal_glyph_hooked_ &&
      glyph_layer_.enabled()) {
    const std::uint8_t* scan = guest_ram_.data() + start_lin;
    const std::uint8_t* const img_end = guest_ram_.data() + kConvMemEndLin;
    int patched = 0;
    while (scan < img_end) {
      const auto* hit = util::find_bytes(scan, img_end, kPalRleNumPrefix);
      if (hit == img_end) {
        break;
      }
      const auto call_lin =
          static_cast<std::uint32_t>((hit - guest_ram_.data()) +
                                     sizeof(kPalRleNumPrefix));
      if (call_lin + 5u + sizeof(kPalRleNumSuffix) <= kConvMemEndLin &&
          guest_ram_[call_lin] == 0x9Au &&
          std::equal(std::begin(kPalRleNumSuffix), std::end(kPalRleNumSuffix),
                     guest_ram_.data() + call_lin + 5u)) {
        const std::uint16_t off =
            util::read_le16(guest_ram_.data() + call_lin + 1u);
        const std::uint16_t seg =
            util::read_le16(guest_ram_.data() + call_lin + 3u);
        if (seg >= load_seg &&
            (patched == 0 || (off == pal_rle_num_target_off_ &&
                              seg == pal_rle_num_target_seg_))) {
          pal_rle_num_target_off_ = off;
          pal_rle_num_target_seg_ = seg;
          guest_ram_[call_lin + 0u] = 0xCDu;
          guest_ram_[call_lin + 1u] = kTrapPalRleNum;
          guest_ram_[call_lin + 2u] = 0x90u;
          guest_ram_[call_lin + 3u] = 0x90u;
          guest_ram_[call_lin + 4u] = 0x90u;
          ++patched;
          if (hook_trace_enabled()) {
            std::cerr << "[pal-hook] hooked RLE number call at 0x" << std::hex
                      << call_lin << " -> " << seg << ":" << off << std::dec
                      << "\n";
          }
        }
      }
      scan = hit + 1;
    }
    if (patched > 0) {
      pal_rle_num_hooked_ = true;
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

  const std::uint8_t* dst_surface = nullptr;
  if (style == 2u) {
    if (dst_seg == 0xA000u) {
      dst_surface = video_.raw_vram().data();
    } else {
      const std::uint32_t surf_lin = static_cast<std::uint32_t>(dst_seg) << 4;
      if (surf_lin + VgaMode13Video::kVisibleBytes <= guest_ram_.size()) {
        dst_surface = guest_ram_.data() + surf_lin;
      }
    }
  }

  glyph_layer_.on_big5_glyph_15x15(
      x, y, std::span<const std::uint8_t>(guest_ram_.data() + glyph_lin, 30u),
      static_cast<std::uint8_t>(fg_val & 0xFFu), with_shadow, style, dst_seg,
      video_, dst_surface);
}

void X86Machine::handle_pal_save_screen_trap() {
  const std::uint16_t new_sp = static_cast<std::uint16_t>(emu_->x86.R_SP - 2u);
  const std::uint32_t push_lin = util::real_mode_linear(emu_->x86.R_SS, new_sp);
  if (push_lin + 2u <= guest_ram_.size()) {
    util::write_le16(guest_ram_.data() + push_lin, emu_->x86.R_BP);
  }
  emu_->x86.R_SP = new_sp;
  emu_->x86.R_BP = new_sp;

  const std::uint32_t ss_bp =
      util::real_mode_linear(emu_->x86.R_SS, emu_->x86.R_BP);
  if (ss_bp + 0x0Au > guest_ram_.size()) {
    return;
  }
  const std::uint16_t off = util::read_le16(guest_ram_.data() + ss_bp + 0x06u);
  const std::uint16_t seg = util::read_le16(guest_ram_.data() + ss_bp + 0x08u);
  const auto dst_seg = static_cast<std::uint16_t>(seg + (off >> 4));
  glyph_layer_.save_front_to_offscreen(dst_seg, video_);
}

void X86Machine::handle_pal_restore_screen_trap() {
  const std::uint16_t new_sp = static_cast<std::uint16_t>(emu_->x86.R_SP - 2u);
  const std::uint32_t push_lin = util::real_mode_linear(emu_->x86.R_SS, new_sp);
  if (push_lin + 2u <= guest_ram_.size()) {
    util::write_le16(guest_ram_.data() + push_lin, emu_->x86.R_BP);
  }
  emu_->x86.R_SP = new_sp;
  emu_->x86.R_BP = new_sp;

  const std::uint32_t ss_bp =
      util::real_mode_linear(emu_->x86.R_SS, emu_->x86.R_BP);
  if (ss_bp + 0x0Au > guest_ram_.size()) {
    return;
  }
  const std::uint16_t off = util::read_le16(guest_ram_.data() + ss_bp + 0x06u);
  const std::uint16_t seg = util::read_le16(guest_ram_.data() + ss_bp + 0x08u);
  const auto src_seg = static_cast<std::uint16_t>(seg + (off >> 4));
  glyph_layer_.promote_offscreen_to_front(src_seg, video_);
}

void X86Machine::handle_pal_rle_num_trap() {
  // Trap replaced a 5-byte `lcall target_seg:target_off` with `cd f7 90 90 90`.
  // At entry, R_IP points to the first `90`, and the 4 far-pointer args are on
  // the stack at [sp+0x00]=dst_seg_ptr, [sp+0x04]=rle_ptr, [sp+0x08]=y_ptr,
  // [sp+0x0C]=x_ptr.
  const std::uint32_t ss_sp =
      util::real_mode_linear(emu_->x86.R_SS, emu_->x86.R_SP);
  if (ss_sp + 0x10u <= guest_ram_.size()) {
    auto read_u16 = [&](std::uint32_t lin) -> std::uint16_t {
      if (lin + 2u > guest_ram_.size()) {
        return 0u;
      }
      return util::read_le16(guest_ram_.data() + lin);
    };
    const std::uint32_t ds_base =
        static_cast<std::uint32_t>(emu_->x86.R_DS) << 4;
    auto deref_far_u16 = [&](std::uint16_t sp_off) -> std::uint16_t {
      const std::uint16_t off = read_u16(ss_sp + sp_off);
      const std::uint16_t seg = read_u16(ss_sp + sp_off + 2u);
      if (seg == 0u) {
        return read_u16(ds_base + off);
      }
      return read_u16(util::real_mode_linear(seg, off));
    };

    const std::uint16_t dst_seg = deref_far_u16(0x00u);
    const std::uint16_t rle_off = read_u16(ss_sp + 0x04u);
    const std::uint16_t rle_seg = read_u16(ss_sp + 0x06u);
    const auto y = static_cast<std::int16_t>(deref_far_u16(0x08u));
    const auto x = static_cast<std::int16_t>(deref_far_u16(0x0Cu));
    const std::uint32_t rle_lin = util::real_mode_linear(rle_seg, rle_off);
    if (rle_lin + 5u <= guest_ram_.size() && x >= -32 &&
        x < VgaMode13Video::kWidth && y >= -32 && y < VgaMode13Video::kHeight) {
      const std::size_t avail = std::min<std::size_t>(
          2048u, guest_ram_.size() - static_cast<std::size_t>(rle_lin));
      glyph_layer_.on_rle_glyph(
          x, y,
          std::span<const std::uint8_t>(guest_ram_.data() + rle_lin, avail),
          dst_seg, video_);
    }
  }

  // Emulate the replaced 5-byte `lcall pal_rle_num_target_seg_:target_off_`.
  const std::uint16_t ret_cs = emu_->x86.R_CS;
  const std::uint16_t ret_ip = static_cast<std::uint16_t>(emu_->x86.R_IP + 3u);
  const std::uint16_t sp_cs = static_cast<std::uint16_t>(emu_->x86.R_SP - 2u);
  const std::uint16_t sp_ip = static_cast<std::uint16_t>(emu_->x86.R_SP - 4u);
  const std::uint32_t lin_cs = util::real_mode_linear(emu_->x86.R_SS, sp_cs);
  const std::uint32_t lin_ip = util::real_mode_linear(emu_->x86.R_SS, sp_ip);
  if (lin_cs + 2u <= guest_ram_.size()) {
    util::write_le16(guest_ram_.data() + lin_cs, ret_cs);
  }
  if (lin_ip + 2u <= guest_ram_.size()) {
    util::write_le16(guest_ram_.data() + lin_ip, ret_ip);
  }
  emu_->x86.R_SP = sp_ip;
  x86emu_set_seg_register(emu_, emu_->x86.R_CS_SEL, pal_rle_num_target_seg_);
  emu_->x86.R_IP = pal_rle_num_target_off_;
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
