#include "machine.h"

#include <algorithm>
#include <array>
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
// PAL!.EXE unpacked timer busy-wait loops in the INT 08h segment:
//   PAL_Delay     (+0x1417): cmp ax, cs:[1599h]; jg -7
//   PAL_WaitFrame (+0x1438): cmp cx, cs:[1599h]; ja -7
constexpr std::uint32_t kPalDelaySpinOff = 0x1417u;
constexpr std::uint32_t kPalWaitFrameSpinOff = 0x1438u;
constexpr std::uint8_t kPalDelaySpinSig[7] = {
    0x2Eu, 0x3Bu, 0x06u, 0x99u, 0x15u, 0x7Fu, 0xF9u,
};
constexpr std::uint8_t kPalWaitFrameSpinSig[7] = {
    0x2Eu, 0x3Bu, 0x0Eu, 0x99u, 0x15u, 0x77u, 0xF9u,
};
// PAL!.EXE unpacked `PAL_UpdateKeyState` in the INT 09h segment (wildcards the
// 2-byte `mov si, <key_table_off>` operand so all manifest EXE variants match):
//   push bp; mov bp, sp; push ds; push es; push si; push di; cld;
//   les di, [bp+6]; push cs; pop ds; mov si, <imm16>;
//   movsw; mov cx, 0x6C; cli; lodsw; mov dx, es:[di]; or al, al
constexpr std::uint8_t kPalKeyPollHead[14] = {
    0x55u, 0x8Bu, 0xECu, 0x1Eu, 0x06u, 0x56u, 0x57u,
    0xFCu, 0xC4u, 0x7Eu, 0x06u, 0x0Eu, 0x1Fu, 0xBEu,
};
constexpr std::uint8_t kPalKeyPollTail[11] = {
    0xA5u, 0xB9u, 0x6Cu, 0x00u, 0xFAu, 0xADu, 0x26u, 0x8Bu, 0x15u, 0x0Au, 0xC0u,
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

// PAL!.EXE unpacked `PAL_AwardBattleExp(int16_t* pExpGained)` entry signature
// (`0x10587` in unpacked image): QuickBASIC frame setup (`mov cx, 0x38;
// mov bx, 1; lcall <seg>:0x1C97`) followed by the victory EXP dialog geometry
// constants (`x=0x4C, y=0x3C, w=8, -1`). The 2-byte segment after `9A 97 1C`
// is relocated by the DOS loader and wildcarded during matching.
constexpr std::uint8_t kPalBattleExpHead[9] = {
    0xB9u, 0x38u, 0x00u, 0xBBu, 0x01u, 0x00u, 0x9Au, 0x97u, 0x1Cu,
};
constexpr std::uint8_t kPalBattleExpTail[20] = {
    0xC7u, 0x46u, 0xECu, 0x4Cu, 0x00u, 0xC7u, 0x46u, 0xEAu, 0x3Cu, 0x00u,
    0xC7u, 0x46u, 0xE8u, 0x08u, 0x00u, 0xC7u, 0x46u, 0xE6u, 0xFFu, 0xFFu,
};
constexpr std::uint16_t kPalBattleExpPrologueCx = 0x0038u;

// PAL!.EXE QuickBASIC DGROUP offsets used by `handle_pal_battle_exp_trap()`.
constexpr std::uint16_t kDgroupPartyDescOff = 0x049Cu;
constexpr std::uint16_t kDgroupExpDescOff = 0x0862u;
constexpr std::uint16_t kDgroupRolesDescOff = 0x0976u;
constexpr std::uint16_t kDgroupMaxPartyIdxOff = 0x0E2Cu;
constexpr std::uint16_t kQbDescSegOff = 0x02u;
constexpr std::uint16_t kQbDescAdjOff = 0x0Au;
constexpr std::uint16_t kQbDescDim0StrideOff = 0x12u;

// Per-EXE QuickBASIC DGROUP layout & unique 22-byte overworld main-loop tail
// signature (zero relocated bytes):
//   mov ax, [wFrameToggle]; xor ax, 1; mov [wFrameToggle], ax;
//   cmpw [wReloadFlags], 0; jne +3; jmp frame_loop; jmp PAL_LoadResources
// The 5-byte `cmpw [wReloadFlags], 0` at +9 is patched to `int 0xFB; nop*3`.
struct PalDgroupLayout {
  std::array<std::uint8_t, 22> overworld_sig;
  std::uint16_t party_desc_off;
  std::uint16_t trail_desc_off;
  std::uint16_t palette_desc_off;
  std::uint16_t screen_faded_out_off;
  std::uint16_t viewport_x_off;
  std::uint16_t viewport_y_off;
  std::uint16_t num_scene_off;
  std::uint16_t next_scene_off;
  std::uint16_t palette_offset_off;
  std::uint16_t party_x_off;
  std::uint16_t party_y_off;
  std::uint16_t party_screen_x_off;
  std::uint16_t party_screen_y_off;
  std::uint16_t num_music_off;
  std::uint16_t party_world_x_off;
  std::uint16_t party_world_y_off;
  std::uint16_t layer_off;
  std::uint16_t in_battle_off;
  std::uint16_t reload_flags_off;
};

constexpr std::array<PalDgroupLayout, 2> kPalDgroupLayouts = {{
    // Layout 0: PAL!.EXE / PAL.EXE
    {
        {0xA1u, 0xAEu, 0x0Du, 0x35u, 0x01u, 0x00u, 0xA3u, 0xAEu,
         0x0Du, 0x83u, 0x3Eu, 0x4Eu, 0x0Eu, 0x00u, 0x75u, 0x03u,
         0xE9u, 0x58u, 0xFFu, 0xE9u, 0x50u, 0xFFu},
        0x049Cu, 0x04F8u, 0x0CB2u,
        0x0DB0u, 0x0DC0u, 0x0DC2u, 0x0DC6u, 0x0DC8u, 0x0DCAu,
        0x0DD2u, 0x0DD4u, 0x0DD6u, 0x0DD8u, 0x0DDAu, 0x0DE4u,
        0x0DE6u, 0x0DE8u, 0x0E4Cu, 0x0E4Eu,
    },
    // Layout 1: PALS!.EXE / PALS.EXE (QB descriptors +0x50, DGROUP vars +0x4C)
    {
        {0xA1u, 0xFAu, 0x0Du, 0x35u, 0x01u, 0x00u, 0xA3u, 0xFAu,
         0x0Du, 0x83u, 0x3Eu, 0x9Au, 0x0Eu, 0x00u, 0x75u, 0x03u,
         0xE9u, 0x58u, 0xFFu, 0xE9u, 0x50u, 0xFFu},
        0x04ECu, 0x0548u, 0x0D02u,
        0x0DFCu, 0x0E0Cu, 0x0E0Eu, 0x0E12u, 0x0E14u, 0x0E16u,
        0x0E1Eu, 0x0E20u, 0x0E22u, 0x0E24u, 0x0E26u, 0x0E30u,
        0x0E32u, 0x0E34u, 0x0E98u, 0x0E9Au,
    },
}};
constexpr std::size_t kPalOverworldPatchOff = 9u;

// `--skip-intro` synthetic Space tap countdowns (XT Set 1 scancode 0x39).
constexpr std::uint8_t kXtScancodeSpace = 0x39u;

// SoftStar `MPU401.DRV` 50-byte file header (`0x0000..0x0031`) and 9-byte
// pitch-bend handler (`0x0476..0x047E`: `call 0x4fd; lodsb; call 0x4fd; lodsb;
// ret`, where the final `call 0x4fd` to transmit pitch-bend MSB was omitted).
constexpr std::uint8_t kMpu401DrvBanner[50] = {
    'S',  'o', 'f', 't', 'S', 't', 'a', 'r', ' ', 'M', 'M', 'S', '-',
    'M',  'i', 'd', 'i', ' ', 'D', 'r', 'i', 'v', 'e', 'r', ' ', 'W',
    'r',  'i', 't', 'e', 'n', ' ', 'B', 'y', ' ', 'P', 'e', 'i', '-',
    'C',  'h', 'e', 'n', 'g', ' ', 'T', 'o', 'n', 'g', 0x1Au,
};
constexpr std::uint32_t kMpu401PitchBendOff = 0x0476u;
constexpr std::uint32_t kMpu401PitchBendPatchOff = 0x047Du;
constexpr std::uint16_t kMpu401StatusPortFieldOff = 0x0170u;
constexpr std::uint8_t kMpu401PitchBendSig[9] = {
    0xE8u, 0x84u, 0x00u, 0xACu, 0xE8u, 0x80u, 0x00u, 0xACu, 0xC3u,
};

bool hook_trace_enabled() {
  static const bool enabled = (std::getenv("PAL_TRACE") != nullptr);
  return enabled;
}

}  // namespace

void X86Machine::step_intro_skip(double dt_sec) {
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
  // Pace countdown at 60 Hz wall-clock cadence (`1/60 s` per step) so
  // interactive 500 Hz idle-yielding frames cover the full 7.5 s timeline
  // while headless `--deterministic` (`dt_sec = 1/60`) steps identically once
  // per frame.
  constexpr double kIntroSkipTickSec = 1.0 / 60.0;
  intro_skip_accum_sec_ += dt_sec;
  while (intro_skip_accum_sec_ + 1e-9 >= kIntroSkipTickSec &&
         intro_skip_countdown_ > 0) {
    intro_skip_accum_sec_ =
        std::max(0.0, intro_skip_accum_sec_ - kIntroSkipTickSec);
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
      auto anchor_timer_segment = [&](std::uint16_t seg) {
        const std::uint32_t seg_lin = static_cast<std::uint32_t>(seg) << 4;
        const std::uint32_t seg_end =
            std::min<std::uint32_t>(seg_lin + kPalTickEndOff, kConvMemEndLin);
        const std::uint8_t* const begin = guest_ram_.data() + seg_lin;
        const std::uint8_t* const end = guest_ram_.data() + seg_end;
        pal_tick_seg_ = seg;
        pal_tick_a_lin_ = seg_lin + kPalTickAOff;
        pal_tick_b_lin_ = seg_lin + kPalTickBOff;
        pal_ticks_found_ = true;
        if (const auto* d_hit = util::find_bytes(begin, end, kPalDelaySpinSig);
            d_hit != end) {
          const auto lin =
              static_cast<std::uint32_t>(d_hit - guest_ram_.data());
          pal_delay_loop_ = {
              lin, lin + static_cast<std::uint32_t>(sizeof(kPalDelaySpinSig))};
        }
        if (const auto* w_hit =
                util::find_bytes(begin, end, kPalWaitFrameSpinSig);
            w_hit != end) {
          const auto lin =
              static_cast<std::uint32_t>(w_hit - guest_ram_.data());
          pal_wait_frame_loop_ = {
              lin,
              lin + static_cast<std::uint32_t>(sizeof(kPalWaitFrameSpinSig))};
        }
        if (hook_trace_enabled()) {
          std::cerr << "[pal-hook] anchored INT 08h tick counters at 0x"
                    << std::hex << pal_tick_a_lin_ << " / 0x" << pal_tick_b_lin_
                    << " (seg=0x" << pal_tick_seg_ << ") delay=0x"
                    << pal_delay_loop_.begin << " wait=0x"
                    << pal_wait_frame_loop_.begin << std::dec << "\n";
        }
      };

      // Fast path: IVT[0x08] points directly to the timer segment (OPL2 mode,
      // PALS!.EXE, and synthetic tests). Require `kPalTickSig` to lie before
      // `cs:[0x1599]` inside `ivt08_seg` itself so a lower chained MIDI ISR
      // segment (`0x27cc` / `0x27f6`) never claims a later segment's match.
      const std::uint32_t ivt_lin = static_cast<std::uint32_t>(ivt08_seg) << 4;
      if (ivt_lin + kPalTickEndOff <= kConvMemEndLin) {
        const std::uint8_t* const isr_begin = guest_ram_.data() + ivt_lin;
        const std::uint8_t* const isr_end =
            guest_ram_.data() + ivt_lin + kPalTickAOff;
        if (util::find_bytes(isr_begin, isr_end, kPalTickSig) != isr_end) {
          anchor_timer_segment(ivt08_seg);
        }
      }

      // Chained-ISR fallback: in `--music midi`, PAL!.EXE / PALS.EXE chains a
      // MIDI wrapper onto IVT[0x08] (`0x27cc` / `0x27f6`) after installing its
      // core timer segment (`0x315b` / `0x313c`). Locate the paragraph-aligned
      // timer segment via its verified `PAL_Delay` (+0x1417), `PAL_WaitFrame`
      // (+0x1438), and `kPalTickSig` (+0x1400..0x1599) layout.
      if (!pal_ticks_found_) {
        const std::uint8_t* scan = guest_ram_.data() + start_lin;
        const std::uint8_t* const img_end = guest_ram_.data() + kConvMemEndLin;
        while (scan < img_end) {
          const auto* d_hit =
              util::find_bytes(scan, img_end, kPalDelaySpinSig);
          if (d_hit == img_end) {
            break;
          }
          const auto d_lin =
              static_cast<std::uint32_t>(d_hit - guest_ram_.data());
          if (d_lin >= start_lin + kPalDelaySpinOff &&
              ((d_lin - kPalDelaySpinOff) & 0x0Fu) == 0u) {
            const std::uint32_t seg_lin = d_lin - kPalDelaySpinOff;
            const std::uint32_t w_lin = seg_lin + kPalWaitFrameSpinOff;
            if (seg_lin + kPalTickEndOff <= kConvMemEndLin &&
                std::equal(std::begin(kPalWaitFrameSpinSig),
                           std::end(kPalWaitFrameSpinSig),
                           guest_ram_.data() + w_lin)) {
              const std::uint8_t* const tick_begin =
                  guest_ram_.data() + seg_lin + 0x1400u;
              const std::uint8_t* const tick_end =
                  guest_ram_.data() + seg_lin + kPalTickAOff;
              if (util::find_bytes(tick_begin, tick_end, kPalTickSig) !=
                  tick_end) {
                anchor_timer_segment(static_cast<std::uint16_t>(seg_lin >> 4));
                break;
              }
            }
          }
          scan = d_hit + 1;
        }
      }
    }
  }

  // 1b. Discover & hook PAL!.EXE's direct keyboard poll (`PAL_UpdateKeyState`)
  //     inside the guest INT 09h segment for quiescent menu/dialogue yielding.
  if (!pal_key_poll_hooked_ && guest_hooked_int09()) {
    const std::uint16_t ivt09_seg =
        util::read_le16(guest_ram_.data() + 0x09u * 4u + 2u);
    if (ivt09_seg != kBiosRomSeg && ivt09_seg >= load_seg &&
        ivt09_seg != pal_key_poll_scanned_seg_) {
      pal_key_poll_scanned_seg_ = ivt09_seg;
      const std::uint32_t cs_lin = static_cast<std::uint32_t>(ivt09_seg) << 4;
      if (cs_lin < kConvMemEndLin) {
        const std::uint32_t seg_end =
            std::min<std::uint32_t>(cs_lin + 0x10000u, kConvMemEndLin);
        constexpr std::size_t kKeySigLen =
            sizeof(kPalKeyPollHead) + 2u + sizeof(kPalKeyPollTail);
        const std::uint8_t* scan = guest_ram_.data() + cs_lin;
        const std::uint8_t* const end = guest_ram_.data() + seg_end;
        while (scan < end) {
          const auto* hit = util::find_bytes(scan, end, kPalKeyPollHead);
          if (hit == end) {
            break;
          }
          const auto fn_lin =
              static_cast<std::uint32_t>(hit - guest_ram_.data());
          if (fn_lin + kKeySigLen <= seg_end &&
              std::equal(std::begin(kPalKeyPollTail), std::end(kPalKeyPollTail),
                         guest_ram_.data() + fn_lin + sizeof(kPalKeyPollHead) +
                             2u)) {
            guest_ram_[fn_lin + 0u] = 0xCDu;
            guest_ram_[fn_lin + 1u] = kTrapPalKeyPoll;
            guest_ram_[fn_lin + 2u] = 0x90u;
            pal_key_poll_hooked_ = true;
            if (hook_trace_enabled()) {
              std::cerr << "[pal-hook] hooked PAL_UpdateKeyState at 0x"
                        << std::hex << fn_lin << std::dec << "\n";
            }
            break;
          }
          scan = hit + 1;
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

  // 5. Hook PAL!.EXE's `PAL_AwardBattleExp(int16_t* pExpGained)` entry when
  //    `--cheat-xp-mult` > 1 so battle EXP is multiplied BEFORE the victory
  //    dialog displays it, BEFORE primary & secondary stat EXP are awarded,
  //    and BEFORE the native level-up loop immediately consumes ExpTable[lv].
  if (!pal_battle_exp_hooked_ && pal_ticks_found_ &&
      cheats_.config().xp_mult > 1) {
    const std::uint8_t* scan = guest_ram_.data() + start_lin;
    const std::uint8_t* const img_end = guest_ram_.data() + kConvMemEndLin;
    constexpr std::size_t kSigLen =
        sizeof(kPalBattleExpHead) + 2u + sizeof(kPalBattleExpTail);
    while (scan < img_end) {
      const auto* hit = util::find_bytes(scan, img_end, kPalBattleExpHead);
      if (hit == img_end) {
        break;
      }
      const auto fn_lin = static_cast<std::uint32_t>(hit - guest_ram_.data());
      if (fn_lin + kSigLen <= kConvMemEndLin &&
          std::equal(std::begin(kPalBattleExpTail), std::end(kPalBattleExpTail),
                     guest_ram_.data() + fn_lin + sizeof(kPalBattleExpHead) +
                         2u)) {
        // Patch `mov cx, 0x0038` (`B9 38 00`, zero relocations) ->
        // `int 0xF8; nop` (`CD F8 90`).
        guest_ram_[fn_lin + 0u] = 0xCDu;
        guest_ram_[fn_lin + 1u] = kTrapPalBattleExp;
        guest_ram_[fn_lin + 2u] = 0x90u;
        pal_battle_exp_hooked_ = true;
        cheats_.set_battle_exp_hooked(true);
        if (hook_trace_enabled()) {
          std::cerr << "[pal-hook] hooked PAL_AwardBattleExp at 0x" << std::hex
                    << fn_lin << std::dec
                    << " (xp_mult=" << cheats_.config().xp_mult << ")\n";
        }
        break;
      }
      scan = hit + 1;
    }
  }

  // 6. Hook PAL!.EXE / PALS!.EXE overworld frame-end `cmpw [wReloadFlags], 0`
  //    check when fast-travel is enabled (`--cheat-travel` / `--cheat-warp` /
  //    headless `warp:`), giving a guaranteed safe point outside title/battle/
  //    menus. Guarded by one-shot `pal_overworld_scanned_` so non-matching EXEs
  //    never rescan conventional RAM on subsequent frames.
  if (!pal_overworld_hooked_ && !pal_overworld_scanned_ && pal_ticks_found_ &&
      travel_hook_needed()) {
    pal_overworld_scanned_ = true;
    const std::uint8_t* const img_begin = guest_ram_.data() + start_lin;
    const std::uint8_t* const img_end = guest_ram_.data() + kConvMemEndLin;
    for (std::size_t idx = 0u; idx < kPalDgroupLayouts.size(); ++idx) {
      const auto& sig = kPalDgroupLayouts[idx].overworld_sig;
      if (const auto* hit = util::find_bytes(img_begin, img_end, sig);
          hit != img_end) {
        const auto patch_lin = static_cast<std::uint32_t>(
            (hit - guest_ram_.data()) + kPalOverworldPatchOff);
        guest_ram_[patch_lin + 0u] = 0xCDu;
        guest_ram_[patch_lin + 1u] = kTrapPalOverworldFrame;
        guest_ram_[patch_lin + 2u] = 0x90u;
        guest_ram_[patch_lin + 3u] = 0x90u;
        guest_ram_[patch_lin + 4u] = 0x90u;
        pal_overworld_layout_idx_ = static_cast<std::uint8_t>(idx);
        pal_overworld_hooked_ = true;
        if (hook_trace_enabled()) {
          std::cerr << "[pal-hook] hooked overworld safe-point at 0x" << std::hex
                    << patch_lin << std::dec << " (layout=" << idx << ")\n";
        }
        break;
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

void X86Machine::handle_pal_battle_exp_trap() {
  // Emulate the replaced 3-byte entry instruction `mov cx, 0x0038` (no flags).
  emu_->x86.R_CX = kPalBattleExpPrologueCx;

  const int mult = cheats_.config().xp_mult;
  if (mult <= 1) {
    return;
  }

  // Far-call entry stack before QuickBASIC B$ENFA runs:
  //   SS:[SP+0] = ret IP, SS:[SP+2] = ret CS, SS:[SP+4] = DS-near &wExpGained.
  const std::uint32_t ss_sp =
      util::real_mode_linear(emu_->x86.R_SS, emu_->x86.R_SP);
  if (ss_sp + 6u > guest_ram_.size()) {
    return;
  }
  const std::uint16_t arg_off = util::read_le16(guest_ram_.data() + ss_sp + 4u);
  const std::uint32_t ds_base = static_cast<std::uint32_t>(emu_->x86.R_DS) << 4;
  const std::uint32_t exp_arg_lin = ds_base + arg_off;
  if (exp_arg_lin + 2u > guest_ram_.size()) {
    return;
  }

  const auto raw_exp = static_cast<std::int16_t>(
      util::read_le16(guest_ram_.data() + exp_arg_lin));
  if (raw_exp <= 0) {
    return;
  }

  constexpr std::uint64_t kMaxBoostedBattleExp = 10000000u;
  constexpr std::uint64_t kMaxInt16Exp = 32767u;
  const std::uint64_t boosted = std::min<std::uint64_t>(
      static_cast<std::uint64_t>(raw_exp) * static_cast<std::uint64_t>(mult),
      kMaxBoostedBattleExp);
  const std::uint16_t arg_exp =
      static_cast<std::uint16_t>(std::min<std::uint64_t>(boosted, kMaxInt16Exp));
  util::write_le16(guest_ram_.data() + exp_arg_lin, arg_exp);

  // `PAL_AwardBattleExp` sign-extends `*pExpGained` (`int16_t`), so values
  // above 32767 cannot fit in `*pExpGained` without going negative. Pre-add
  // the overflow (`boosted - 32767`) directly into each living party member's
  // 32-bit `AllExperience[stat][hero].dwExp` so `PAL_AwardBattleExp` still
  // awards the full multiplied EXP and triggers all earned level-ups natively.
  if (boosted > kMaxInt16Exp &&
      ds_base + kDgroupMaxPartyIdxOff + 2u <= kConvMemEndLin) {
    const std::uint64_t overflow = boosted - kMaxInt16Exp;
    const auto max_party_idx = static_cast<std::int16_t>(
        util::read_le16(guest_ram_.data() + ds_base + kDgroupMaxPartyIdxOff));
    const std::uint16_t party_seg = util::read_le16(
        guest_ram_.data() + ds_base + kDgroupPartyDescOff + kQbDescSegOff);
    const std::uint16_t party_off = util::read_le16(
        guest_ram_.data() + ds_base + kDgroupPartyDescOff + kQbDescAdjOff);
    const std::uint16_t roles_seg = util::read_le16(
        guest_ram_.data() + ds_base + kDgroupRolesDescOff + kQbDescSegOff);
    const std::uint16_t roles_off = util::read_le16(
        guest_ram_.data() + ds_base + kDgroupRolesDescOff + kQbDescAdjOff);
    const std::uint16_t roles_stride = util::read_le16(
        guest_ram_.data() + ds_base + kDgroupRolesDescOff + kQbDescDim0StrideOff);
    const std::uint16_t exp_seg = util::read_le16(
        guest_ram_.data() + ds_base + kDgroupExpDescOff + kQbDescSegOff);
    const std::uint16_t exp_off = util::read_le16(
        guest_ram_.data() + ds_base + kDgroupExpDescOff + kQbDescAdjOff);
    const std::uint16_t exp_stride = util::read_le16(
        guest_ram_.data() + ds_base + kDgroupExpDescOff + kQbDescDim0StrideOff);

    if (max_party_idx >= 0 && max_party_idx <= 4 && party_seg != 0u &&
        roles_seg != 0u && exp_seg != 0u && roles_stride == 6u &&
        exp_stride == 6u) {
      auto exp_entry_lin = [&](int stat, int hero) -> std::uint32_t {
        const auto disp = static_cast<std::uint16_t>(
            (stat * static_cast<int>(exp_stride) + hero) * 8);
        return util::real_mode_linear(
            exp_seg, static_cast<std::uint16_t>(exp_off + disp));
      };
      auto add_dw_exp = [&](std::uint32_t entry_lin, std::uint64_t extra) {
        if (entry_lin + 8u <= kConvMemEndLin) {
          const auto cur = static_cast<std::int32_t>(
              util::read_le32(guest_ram_.data() + entry_lin));
          const std::int64_t next = std::min<std::int64_t>(
              static_cast<std::int64_t>(cur) + static_cast<std::int64_t>(extra),
              1000000000LL);
          util::write_le32(guest_ram_.data() + entry_lin,
                           static_cast<std::uint32_t>(next));
        }
      };

      for (int p = 0; p <= static_cast<int>(max_party_idx); ++p) {
        const std::uint32_t party_lin = util::real_mode_linear(
            party_seg,
            static_cast<std::uint16_t>(party_off + static_cast<std::uint16_t>(p * 10)));
        if (party_lin + 2u > kConvMemEndLin) {
          continue;
        }
        const auto hero = static_cast<std::int16_t>(
            util::read_le16(guest_ram_.data() + party_lin));
        if (hero < 0 || hero >= CheatEngine::kMaxHeroes) {
          continue;
        }
        // Living-member check: `PlayerRoles.rgwHP[hero] > 0` (field 9).
        const auto hp_disp = static_cast<std::uint16_t>(
            (9 * static_cast<int>(roles_stride) + static_cast<int>(hero)) * 2);
        const std::uint32_t hp_lin = util::real_mode_linear(
            roles_seg, static_cast<std::uint16_t>(roles_off + hp_disp));
        if (hp_lin + 2u > kConvMemEndLin) {
          continue;
        }
        const auto hp = static_cast<std::int16_t>(
            util::read_le16(guest_ram_.data() + hp_lin));
        if (hp <= 0) {
          continue;
        }

        add_dw_exp(exp_entry_lin(0, hero), overflow);

        std::int64_t total_count = 0;
        for (int s = 1; s <= 7; ++s) {
          const std::uint32_t lin = exp_entry_lin(s, hero);
          if (lin + 8u <= kConvMemEndLin) {
            total_count += static_cast<std::int16_t>(
                util::read_le16(guest_ram_.data() + lin + 6u));
          }
        }
        if (total_count <= 0) {
          total_count = 1;
        }
        for (int s = 1; s <= 7; ++s) {
          const std::uint32_t lin = exp_entry_lin(s, hero);
          if (lin + 8u <= kConvMemEndLin) {
            const auto count = static_cast<std::int16_t>(
                util::read_le16(guest_ram_.data() + lin + 6u));
            if (count > 0) {
              const std::uint64_t sec_extra =
                  (overflow * 2u * static_cast<std::uint64_t>(count)) /
                  static_cast<std::uint64_t>(total_count);
              add_dw_exp(lin, sec_extra);
            }
          }
        }
      }
    }
  }

  if (hook_trace_enabled()) {
    std::cerr << "[pal-hook] PAL_AwardBattleExp raw=" << raw_exp << " x" << mult
              << " -> boosted=" << boosted << " (arg=" << arg_exp << ")\n";
  }
}

void X86Machine::handle_pal_key_poll_trap() {
  // Emulate the replaced 3-byte prologue: `push bp; mov bp, sp`.
  // Route through `x86emu_write_word` so stack writes match libx86emu's
  // `push_word`/`pop_word` and honor `on_memio` A20/ROM/EMS boundaries.
  const std::uint16_t new_sp = static_cast<std::uint16_t>(emu_->x86.R_SP - 2u);
  const std::uint32_t push_lin = util::real_mode_linear(emu_->x86.R_SS, new_sp);
  x86emu_write_word(emu_, push_lin, emu_->x86.R_BP);
  emu_->x86.R_SP = new_sp;
  emu_->x86.R_BP = new_sp;

  if (deterministic_) {
    return;
  }
  if (pic_isr_ != 0u || (emu_->x86.R_EFLG & FB_IF) == 0u ||
      keyboard_.has_pending_scancode() || keyboard_.any_key_down() ||
      mouse_.any_button_down() || audio_.sb_dma_short_probe()) {
    consecutive_idle_polls_ = 0;
    yield_burst_now_ = false;
    return;
  }
  if (video_.consume_vram_activity() == 0u &&
      dos_.consume_file_activity() == 0u &&
      audio_.consume_io_activity() == 0u) {
    if (++consecutive_idle_polls_ >= 2) {
      // Stop right here at function entry (`IF == 1`, before `0x1B8`'s `cli`)
      // so `run_frame()` yields immediately instead of rolling slice boundaries
      // across `PAL_UpdateKeyState`'s long `cli..sti` copy loop.
      yield_burst_now_ = true;
      x86emu_stop(emu_);
    }
  } else {
    consecutive_idle_polls_ = 0;
    yield_burst_now_ = false;
  }
}

bool X86Machine::is_in_pal_timer_wait_loop() const noexcept {
  if (!pal_ticks_found_ || emu_ == nullptr ||
      emu_->x86.R_CS != pal_tick_seg_ ||
      pal_tick_a_lin_ + 2u > guest_ram_.size()) {
    return false;
  }
  const std::uint32_t pc_lin =
      util::real_mode_linear(emu_->x86.R_CS, emu_->x86.R_IP);
  const std::uint16_t tick_a =
      util::read_le16(guest_ram_.data() + pal_tick_a_lin_);
  if (pal_delay_loop_.contains(pc_lin)) {
    return static_cast<std::int16_t>(emu_->x86.R_AX) >
           static_cast<std::int16_t>(tick_a);
  }
  if (pal_wait_frame_loop_.contains(pc_lin)) {
    return emu_->x86.R_CX > tick_a;
  }
  return false;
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

void X86Machine::try_install_mpu401_pitch_bend_hook() {
  if (emu_ == nullptr) {
    return;
  }
  const std::uint16_t cs = emu_->x86.R_CS;
  const std::uint32_t drv_lin = static_cast<std::uint32_t>(cs) << 4;
  if (drv_lin + kMpu401PitchBendOff + sizeof(kMpu401PitchBendSig) >
      kConvMemEndLin) {
    return;
  }
  if (!std::equal(std::begin(kMpu401DrvBanner), std::end(kMpu401DrvBanner),
                  guest_ram_.data() + drv_lin)) {
    return;
  }
  const std::uint8_t* pb_ptr = guest_ram_.data() + drv_lin + kMpu401PitchBendOff;
  const bool unpatched_match = std::equal(
      std::begin(kMpu401PitchBendSig), std::end(kMpu401PitchBendSig), pb_ptr);
  const bool already_patched =
      std::equal(std::begin(kMpu401PitchBendSig),
                 std::begin(kMpu401PitchBendSig) + 7, pb_ptr) &&
      pb_ptr[7] == 0xCDu && pb_ptr[8] == kTrapPalMidiPitchBendMsb;
  if (!unpatched_match && !already_patched) {
    return;
  }
  if (unpatched_match) {
    // Replace `lodsb; ret` (`AC C3`, 2 bytes) at `CS:0x047D` with `int 0xFA`
    // (`CD FA`) so the omitted pitch-bend MSB byte is transmitted to `0x0330`.
    guest_ram_[drv_lin + kMpu401PitchBendPatchOff + 0u] = 0xCDu;
    guest_ram_[drv_lin + kMpu401PitchBendPatchOff + 1u] =
        kTrapPalMidiPitchBendMsb;
    if (hook_trace_enabled()) {
      std::cerr << "[pal-hook] hooked MPU401.DRV pitch-bend MSB at 0x"
                << std::hex << (drv_lin + kMpu401PitchBendPatchOff) << std::dec
                << "\n";
    }
  }
  pal_mpu401_pb_hooked_ = true;
  pal_mpu401_drv_seg_ = cs;
}

void X86Machine::handle_pal_midi_pitch_bend_trap() {
  if (!pal_mpu401_pb_hooked_ || emu_ == nullptr ||
      emu_->x86.R_CS != pal_mpu401_drv_seg_) {
    return;
  }
  // 1. Emulate `lodsb` (`AC`): AL = DS:[SI], SI += (DF ? -1 : +1).
  const std::uint16_t si = emu_->x86.R_SI;
  const std::uint32_t src_lin = util::real_mode_linear(emu_->x86.R_DS, si);
  const auto msb =
      static_cast<std::uint8_t>(x86emu_read_byte_noperm(emu_, src_lin));
  emu_->x86.R_AL = msb;
  emu_->x86.R_SI = static_cast<std::uint16_t>(
      ((emu_->x86.R_EFLG & FB_DF) != 0u) ? (si - 1u) : (si + 1u));

  // 2. Transmit the pitch-bend MSB byte to the configured MPU-401 data port
  //    (`CS:[0x0170] - 1` == `0x0330`).
  const std::uint32_t status_port_lin =
      util::real_mode_linear(emu_->x86.R_CS, kMpu401StatusPortFieldOff);
  const auto status_port =
      static_cast<std::uint16_t>(x86emu_read_word(emu_, status_port_lin));
  if (status_port == Mpu401Device::kStatusPort) {
    audio_.port_out8(Mpu401Device::kDataPort, msb,
                     /*count_activity=*/pic_isr_ == 0u);
  }

  // 3. Emulate near `ret` (`C3`) with real-mode 16-bit `SP == 0xFFFF` wrap.
  const std::uint16_t sp = emu_->x86.R_SP;
  const std::uint32_t ss_base =
      static_cast<std::uint32_t>(emu_->x86.R_SS) << 4;
  std::uint16_t ret_ip = 0u;
  if (sp == 0xFFFFu) {
    const auto lo = static_cast<std::uint16_t>(
        x86emu_read_byte_noperm(emu_, ss_base + 0xFFFFu));
    const auto hi = static_cast<std::uint16_t>(
        x86emu_read_byte_noperm(emu_, ss_base + 0x0000u));
    ret_ip = static_cast<std::uint16_t>(lo | (hi << 8));
  } else {
    ret_ip = static_cast<std::uint16_t>(x86emu_read_word(emu_, ss_base + sp));
  }
  emu_->x86.R_SP = static_cast<std::uint16_t>(sp + 2u);
  emu_->x86.R_EIP = ret_ip;
}

std::shared_ptr<const FastTravelCatalog> X86Machine::build_travel_catalog() {
  std::vector<std::uint8_t> sss_bytes;
  if (vfs_.read_all_bytes("SSS.MKF", sss_bytes)) {
    travel_catalog_ = FastTravelCatalog::build_from_sss(sss_bytes);
  } else {
    travel_catalog_ = std::make_shared<FastTravelCatalog>();
  }

  has_default_day_palette_ = false;
  default_day_palette_bytes_ = 0u;
  std::vector<std::uint8_t> pat_bytes;
  if (vfs_.read_all_bytes("PAT.MKF", pat_bytes) && pat_bytes.size() >= 8u) {
    const std::uint32_t p0 = util::read_le32(pat_bytes.data() + 0u);
    const std::uint32_t p1 = util::read_le32(pat_bytes.data() + 4u);
    if (p0 >= 8u && p0 < p1 && p1 <= pat_bytes.size()) {
      const std::uint32_t chunk_len = p1 - p0;
      if (chunk_len >= 1536u) {
        std::copy_n(pat_bytes.data() + p0, 1536u, default_day_palette_.data());
        default_day_palette_bytes_ = 1536u;
        has_default_day_palette_ = true;
      } else if (chunk_len >= 768u) {
        std::copy_n(pat_bytes.data() + p0, 768u, default_day_palette_.data());
        default_day_palette_bytes_ = 768u;
        has_default_day_palette_ = true;
      }
    }
  }
  return travel_catalog_;
}

bool X86Machine::request_warp(const WarpRequest& req) {
  if (!req.valid()) {
    return false;
  }
  travel_hook_requested_ = true;
  if (!travel_catalog_) {
    build_travel_catalog();
  }
  if (!travel_catalog_->is_valid_scene(req.scene_id)) {
    return false;
  }
  pending_warp_ = req;
  return true;
}

void X86Machine::handle_pal_overworld_frame_trap() {
  if (emu_ == nullptr) {
    return;
  }
  const PalDgroupLayout& layout =
      kPalDgroupLayouts[(pal_overworld_layout_idx_ < kPalDgroupLayouts.size())
                            ? pal_overworld_layout_idx_
                            : 0u];
  const std::uint32_t ds_base =
      util::real_mode_linear(emu_->x86.R_DS, 0u);
  if (ds_base + layout.reload_flags_off + 2u > guest_ram_.size()) {
    return;
  }

  auto read_ds16 = [&](std::uint16_t off) noexcept -> std::uint16_t {
    return util::read_le16(guest_ram_.data() + ds_base + off);
  };
  auto write_ds16 = [&](std::uint16_t off, std::uint16_t val) noexcept {
    util::write_le16(guest_ram_.data() + ds_base + off, val);
  };

  // Update live overworld telemetry every frame.
  const std::uint16_t cur_scene = read_ds16(layout.num_scene_off);
  const std::uint16_t cur_px = read_ds16(layout.party_world_x_off);
  const std::uint16_t cur_py = read_ds16(layout.party_world_y_off);
  std::uint8_t cur_h = 0u;
  FastTravelCatalog::world_pixels_to_tile(cur_px, cur_py, current_tile_x_,
                                          current_tile_y_, cur_h);
  current_scene_ = cur_scene;

  const bool in_battle = (read_ds16(layout.in_battle_off) != 0u);
  if (!in_battle) {
    overworld_age_sec_ = 0.0;
  }

  // Consume any queued warp strictly outside battle (`fInBattle == 0`) and
  // when no reload (`wReloadFlags`) is already in flight so Load Game, reset,
  // or search-trigger reloads complete cleanly first.
  if (pending_warp_.has_value() && !in_battle &&
      read_ds16(layout.reload_flags_off) == 0u) {
    const WarpRequest req = *pending_warp_;
    pending_warp_.reset();
    if (!travel_catalog_) {
      build_travel_catalog();
    }
    if (travel_catalog_ && travel_catalog_->is_valid_scene(req.scene_id)) {
      const ResolvedSceneSpawn sp = travel_catalog_->resolve_scene(req.scene_id);
      const std::uint8_t tx = req.has_explicit_pos ? req.tile_x : sp.tile_x;
      const std::uint8_t ty = req.has_explicit_pos ? req.tile_y : sp.tile_y;
      const std::uint8_t th = req.has_explicit_pos ? req.half_h : sp.half_h;

      std::uint16_t px = 0u;
      std::uint16_t py = 0u;
      FastTravelCatalog::tile_to_safe_world_pixels(tx, ty, th, px, py);
      const auto vx = static_cast<std::uint16_t>(px - 160u);
      const auto vy = static_cast<std::uint16_t>(py - 112u);

      write_ds16(layout.next_scene_off, req.scene_id);
      write_ds16(
          layout.layer_off,
          static_cast<std::uint16_t>(static_cast<std::uint16_t>(req.layer) * 8u));
      write_ds16(layout.viewport_x_off, vx);
      write_ds16(layout.viewport_y_off, vy);
      write_ds16(layout.party_x_off, px);
      write_ds16(layout.party_y_off, py);
      write_ds16(layout.party_screen_x_off, 160u);
      write_ds16(layout.party_screen_y_off, 112u);
      write_ds16(layout.party_world_x_off, px);
      write_ds16(layout.party_world_y_off, py);

      // Update rgParty[0..4] (stride 10: +2=screenX, +4=screenY) and
      // rgTrail[0..4] (stride 6: +0=worldX, +2=worldY, +4=dir).
      const std::uint16_t party_seg =
          read_ds16(static_cast<std::uint16_t>(layout.party_desc_off + kQbDescSegOff));
      const std::uint16_t party_adj =
          read_ds16(static_cast<std::uint16_t>(layout.party_desc_off + kQbDescAdjOff));
      if (party_seg != 0u) {
        const std::uint32_t party_lin =
            util::real_mode_linear(party_seg, party_adj);
        if (party_lin + 5u * 10u <= kConvMemEndLin) {
          for (std::uint32_t i = 0u; i < 5u; ++i) {
            util::write_le16(guest_ram_.data() + party_lin + i * 10u + 2u,
                             160u);
            util::write_le16(guest_ram_.data() + party_lin + i * 10u + 4u,
                             112u);
          }
        }
      }

      const std::uint16_t trail_seg =
          read_ds16(static_cast<std::uint16_t>(layout.trail_desc_off + kQbDescSegOff));
      const std::uint16_t trail_adj =
          read_ds16(static_cast<std::uint16_t>(layout.trail_desc_off + kQbDescAdjOff));
      if (trail_seg != 0u) {
        const std::uint32_t trail_lin =
            util::real_mode_linear(trail_seg, trail_adj);
        if (trail_lin + 5u * 6u <= kConvMemEndLin) {
          for (std::uint32_t i = 0u; i < 5u; ++i) {
            util::write_le16(guest_ram_.data() + trail_lin + i * 6u + 0u, px);
            util::write_le16(guest_ram_.data() + trail_lin + i * 6u + 2u, py);
            util::write_le16(guest_ram_.data() + trail_lin + i * 6u + 4u, 0u);
          }
        }
      }

      const bool same_scene = (req.scene_id == cur_scene);
      std::uint16_t reload_flags = 0u;
      if (req.run_enter_script) {
        // Omit Bit 2 (0x04) on same-scene relocations so PAL_LoadResources
        // does not overwrite unsaved scene event objects from XMS.
        reload_flags = same_scene ? 0x0009u : 0x000Du;
      } else {
        reload_flags = same_scene ? 0x0001u : 0x0005u;
      }

      if (!same_scene) {
        // Restore daylight PAT[0] (full 1536B day+night into guest RAM when
        // available, 768B daylight into VGA DAC) and clear palette offset /
        // screen fade on ALL cross-scene warps; scenes whose EnterScript calls
        // 0x008B SetPalette will override it cleanly inside PAL_LoadResources.
        const std::uint16_t prev_pal_off = read_ds16(layout.palette_offset_off);
        write_ds16(layout.palette_offset_off, 0u);
        if (read_ds16(layout.screen_faded_out_off) != 0u) {
          write_ds16(layout.screen_faded_out_off, 0u);
        }

        const std::uint16_t pal_seg = read_ds16(
            static_cast<std::uint16_t>(layout.palette_desc_off + kQbDescSegOff));
        const std::uint16_t pal_adj = read_ds16(
            static_cast<std::uint16_t>(layout.palette_desc_off + kQbDescAdjOff));
        const std::uint32_t pal_lin =
            (pal_seg != 0u) ? util::real_mode_linear(pal_seg, pal_adj) : 0u;

        if (has_default_day_palette_ && default_day_palette_bytes_ >= 768u) {
          if (pal_lin != 0u) {
            if (pal_lin + default_day_palette_bytes_ <= kConvMemEndLin) {
              std::copy_n(default_day_palette_.data(),
                          default_day_palette_bytes_,
                          guest_ram_.data() + pal_lin);
            } else if (pal_lin + 768u <= kConvMemEndLin) {
              std::copy_n(default_day_palette_.data(), 768u,
                          guest_ram_.data() + pal_lin);
            }
          }
          video_.port_out8(0x03C8u, 0u);
          for (std::size_t i = 0u; i < 768u; ++i) {
            video_.port_out8(0x03C9u, default_day_palette_[i]);
          }
        } else if (prev_pal_off != 0u && pal_lin != 0u &&
                   pal_lin + 768u <= kConvMemEndLin) {
          video_.port_out8(0x03C8u, 0u);
          for (std::uint32_t i = 0u; i < 768u; ++i) {
            video_.port_out8(0x03C9u, guest_ram_[pal_lin + i]);
          }
        }

        if (!req.run_enter_script && sp.music_id != 0u &&
            sp.music_id != read_ds16(layout.num_music_off)) {
          write_ds16(layout.num_music_off, sp.music_id);
          reload_flags |= 0x0002u;
        }
      }

      write_ds16(layout.reload_flags_off, reload_flags);
      current_scene_ = req.scene_id;
      FastTravelCatalog::world_pixels_to_tile(px, py, current_tile_x_,
                                              current_tile_y_, cur_h);
      ++warp_completed_gen_;
    }
  }

  // Emulate the replaced 5-byte `cmpw $0x0000, DS:[wReloadFlags]`.
  const std::uint16_t flags_val = read_ds16(layout.reload_flags_off);
  unsigned eflg = emu_->x86.R_EFLG;
  eflg &= ~static_cast<unsigned>(FB_CF | FB_OF | FB_AF | FB_ZF | FB_SF | FB_PF);
  if (flags_val == 0u) {
    eflg |= FB_ZF;
  }
  if ((flags_val & 0x8000u) != 0u) {
    eflg |= FB_SF;
  }
  std::uint8_t lo = static_cast<std::uint8_t>(flags_val & 0xFFu);
  lo ^= static_cast<std::uint8_t>(lo >> 4);
  lo ^= static_cast<std::uint8_t>(lo >> 2);
  lo ^= static_cast<std::uint8_t>(lo >> 1);
  if ((lo & 1u) == 0u) {
    eflg |= FB_PF;
  }
  emu_->x86.R_EFLG = eflg;
}

}  // namespace pal
