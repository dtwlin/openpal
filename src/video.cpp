#include "video.h"

#include <algorithm>
#include <cstring>

#include "x86emu_clean.h"

namespace pal {
namespace {

alignas(16) constexpr std::uint8_t kBuiltinFont8x16[4096] = {
#include "vga_font_8x16.inc"
};

// Standard IBM VGA Mode 13h default palette (indices 0..15 CGA, 16..31 gray).
constexpr std::uint8_t kVga16Rgb6[16][3] = {
    {0, 0, 0},    {0, 0, 42},   {0, 42, 0},   {0, 42, 42},
    {42, 0, 0},   {42, 0, 42},  {42, 21, 0},  {42, 42, 42},
    {21, 21, 21}, {21, 21, 63}, {21, 63, 21}, {21, 63, 63},
    {63, 21, 21}, {63, 21, 63}, {63, 63, 21}, {63, 63, 63},
};

constexpr std::uint8_t kVgaGray16[16] = {
    0, 5, 8, 11, 14, 17, 20, 24, 28, 32, 36, 40, 45, 50, 56, 63,
};

// 24-step hue wheel (0..23) in 0..63 normalized units for IBM VGA palette
// entries 32..247 (3 brightness levels x 3 saturation levels x 24 hues).
constexpr std::uint8_t kHueWheel24[24][3] = {
    {0, 0, 63},  {16, 0, 63}, {31, 0, 63}, {47, 0, 63}, {63, 0, 63},
    {63, 0, 47}, {63, 0, 31}, {63, 0, 16}, {63, 0, 0},  {63, 16, 0},
    {63, 31, 0}, {63, 47, 0}, {63, 63, 0}, {47, 63, 0}, {31, 63, 0},
    {16, 63, 0}, {0, 63, 0},  {0, 63, 16}, {0, 63, 31}, {0, 63, 47},
    {0, 63, 63}, {0, 47, 63}, {0, 31, 63}, {0, 16, 63},
};

}  // namespace

VgaMode13Video::VgaMode13Video() {
  reset_mode(0x0013u, true);
  latch_frame();
}

void VgaMode13Video::init_default_mode13_dac() noexcept {
  for (auto& rgb : dac_6bit_) {
    rgb = {0u, 0u, 0u};
  }
  for (int i = 0; i < 16; ++i) {
    dac_6bit_[i][0] = kVga16Rgb6[i][0];
    dac_6bit_[i][1] = kVga16Rgb6[i][1];
    dac_6bit_[i][2] = kVga16Rgb6[i][2];
  }
  for (int i = 0; i < 16; ++i) {
    const std::uint8_t g = kVgaGray16[i];
    dac_6bit_[16 + i] = {g, g, g};
  }
  // Standard IBM VGA 3 brightness * 3 saturation * 24 hues (indices 32..247).
  constexpr int kHi[3] = {63, 28, 16};
  constexpr int kSatNum[3] = {0, 32, 46};  // blend toward kHi
  int idx = 32;
  for (int b = 0; b < 3; ++b) {
    for (int s = 0; s < 3; ++s) {
      for (int h = 0; h < 24; ++h) {
        for (int c = 0; c < 3; ++c) {
          const int base = (kHueWheel24[h][c] * kHi[b] + 31) / 63;
          const int val = base + ((kHi[b] - base) * kSatNum[s] + 31) / 63;
          dac_6bit_[idx][c] = static_cast<std::uint8_t>(std::clamp(val, 0, 63));
        }
        ++idx;
      }
    }
  }
}

void VgaMode13Video::reset_mode(std::uint16_t mode, bool clear_vram) {
  current_mode_ = static_cast<std::uint16_t>(mode & 0x7Fu);
  if (clear_vram) {
    vram_.fill(0u);
  }

  seq_index_ = 0u;
  seq_regs_.fill(0u);
  seq_regs_[2] = 0x0Fu;
  seq_regs_[4] = 0x0Eu;

  gc_index_ = 0u;
  gc_regs_.fill(0u);
  gc_regs_[5] = 0x40u;  // 256-color shift mode
  gc_regs_[6] = 0x05u;  // A0000h-AFFFFh

  crtc_index_ = 0u;
  crtc_regs_.fill(0u);
  crtc_start_addr_ = 0u;
  crtc_start_byte_ = 0u;

  attr_flipflop_data_ = false;
  attr_index_ = 0u;
  attr_regs_.fill(0u);
  for (int i = 0; i < 16; ++i) {
    attr_regs_[i] = static_cast<std::uint8_t>(i);
  }

  dac_write_index_ = 0u;
  dac_write_comp_ = 0u;
  dac_read_index_ = 0u;
  dac_read_comp_ = 0u;
  pel_mask_ = 0xFFu;
  init_default_mode13_dac();

  live_glyph_tiles_.fill(0u);
  live_glyph_mask_.fill(0u);
  ++live_glyph_gen_;
  live_glyph_tile_gen_.fill(live_glyph_gen_);
  clear_display_palette_override();
  rebuild_live_palette();
  ++live_palette_gen_;
  mark_all_dirty();
  ++vram_activity_;
}

std::uint8_t VgaMode13Video::port_in8(std::uint16_t port) noexcept {
  switch (port) {
    case 0x03C0u:
      return attr_index_;
    case 0x03C1u:
      return attr_regs_[attr_index_ & 0x1Fu];
    case 0x03C4u:
      return seq_index_;
    case 0x03C5u:
      return seq_regs_[seq_index_ & 7u];
    case 0x03C6u:
      return pel_mask_;
    case 0x03C7u:
      return 0x03u;  // DAC state: read mode ready
    case 0x03C8u:
      return dac_write_index_;
    case 0x03C9u: {
      const std::uint8_t v = dac_6bit_[dac_read_index_][dac_read_comp_];
      if (++dac_read_comp_ >= 3u) {
        dac_read_comp_ = 0u;
        ++dac_read_index_;
      }
      return v;
    }
    case 0x03CEu:
      return gc_index_;
    case 0x03CFu:
      return gc_regs_[gc_index_ & 0x0Fu];
    case 0x03D4u:
      return crtc_index_;
    case 0x03D5u:
      return crtc_regs_[crtc_index_ & 0x1Fu];
    case 0x03BAu:
    case 0x03DAu: {
      // Two-phase CLI-safe VSync status: guaranteed to progress through both
      // display and retrace phases even inside PAL's `INT 08h` ISR (`IF=0`).
      attr_flipflop_data_ = false;
      ++status_polls_;
      const bool prev_vret = in_vretrace_;
      in_vretrace_ = ((status_polls_ & 0x03u) == 0u);
      if (!prev_vret && in_vretrace_) {
        vsync_edge_ = true;
      }
      const std::uint8_t hret = (status_polls_ & 1u) ? 0x01u : 0x00u;
      const std::uint8_t vret = in_vretrace_ ? 0x08u : 0x00u;
      return static_cast<std::uint8_t>(hret | vret);
    }
    default:
      return 0x00u;
  }
}

void VgaMode13Video::port_out8(std::uint16_t port, std::uint8_t val) noexcept {
  switch (port) {
    case 0x03C0u:
      if (!attr_flipflop_data_) {
        attr_index_ = val & 0x1Fu;
        attr_flipflop_data_ = true;
      } else {
        attr_regs_[attr_index_ & 0x1Fu] = val;
        attr_flipflop_data_ = false;
      }
      break;
    case 0x03C4u:
      seq_index_ = val & 7u;
      break;
    case 0x03C5u:
      seq_regs_[seq_index_ & 7u] = val;
      break;
    case 0x03C6u:
      if (pel_mask_ != val) {
        pel_mask_ = val;
        rebuild_live_palette();
      }
      break;
    case 0x03C7u:
      dac_read_index_ = val;
      dac_read_comp_ = 0u;
      break;
    case 0x03C8u:
      dac_write_index_ = val;
      dac_write_comp_ = 0u;
      break;
    case 0x03C9u: {
      const std::uint8_t c6 = val & 0x3Fu;
      const std::uint8_t reg = dac_write_index_;
      dac_6bit_[reg][dac_write_comp_] = c6;
      if (dac_write_comp_ < 2u) {
        ++dac_write_comp_;
      } else {
        dac_write_comp_ = 0u;
        ++dac_write_index_;
        update_palette_entry(reg);
      }
      break;
    }
    case 0x03CEu:
      gc_index_ = val & 0x0Fu;
      break;
    case 0x03CFu:
      gc_regs_[gc_index_ & 0x0Fu] = val;
      break;
    case 0x03D4u:
      crtc_index_ = val & 0x1Fu;
      break;
    case 0x03D5u: {
      const std::uint8_t idx = crtc_index_ & 0x1Fu;
      crtc_regs_[idx] = val;
      if (idx == 0x0Cu || idx == 0x0Du) {
        const auto next_start = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(crtc_regs_[0x0Cu]) << 8) |
            crtc_regs_[0x0Du]);
        if (next_start != crtc_start_addr_) {
          crtc_start_addr_ = next_start;
          crtc_start_byte_ =
              (static_cast<std::uint32_t>(crtc_start_addr_) * 4u) & 0xFFFFu;
          mark_all_dirty();
          ++vram_activity_;
        }
      }
      break;
    }
    default:
      break;
  }
}

void VgaMode13Video::handle_int10(std::uint16_t& ax, std::uint16_t& bx,
                                  std::uint16_t& cx, std::uint16_t& dx,
                                  std::uint16_t& es, std::uint16_t& bp,
                                  std::uint16_t /*di*/,
                                  std::span<std::uint8_t> guest_ram,
                                  std::uint16_t rom_font_seg,
                                  std::uint16_t rom_font_off,
                                  x86emu_t* emu) {
  auto write_guest_block = [&](std::size_t dst, const std::uint8_t* src,
                               std::size_t len) {
    if (len == 0u || dst >= guest_ram.size()) {
      return;
    }
    const std::size_t avail = std::min<std::size_t>(len, guest_ram.size() - dst);
    if (dst >= 0x00400u && (dst + avail) <= 0xA0000u) {
      std::memcpy(guest_ram.data() + dst, src, avail);
      return;
    }
    if (emu != nullptr) {
      for (std::size_t i = 0u; i < avail; ++i) {
        x86emu_write_byte(emu, static_cast<std::uint32_t>(dst + i), src[i]);
      }
    }
  };

  auto read_guest_block = [&](std::size_t src, std::uint8_t* dst,
                              std::size_t len) {
    if (len == 0u) {
      return;
    }
    if (src >= guest_ram.size()) {
      std::memset(dst, 0xFF, len);
      return;
    }
    const std::size_t avail = std::min<std::size_t>(len, guest_ram.size() - src);
    if (src >= 0x00400u && (src + avail) <= 0xA0000u) {
      std::memcpy(dst, guest_ram.data() + src, avail);
    } else if (emu != nullptr) {
      for (std::size_t i = 0u; i < avail; ++i) {
        dst[i] = x86emu_read_byte(emu, static_cast<std::uint32_t>(src + i));
      }
    } else {
      std::memcpy(dst, guest_ram.data() + src, avail);
    }
    if (avail < len) {
      std::memset(dst + avail, 0xFF, len - avail);
    }
  };

  const std::uint8_t ah = static_cast<std::uint8_t>((ax >> 8) & 0xFFu);
  const std::uint8_t al = static_cast<std::uint8_t>(ax & 0xFFu);

  switch (ah) {
    case 0x00u: {  // Set Video Mode
      const bool clear_vram = (al & 0x80u) == 0u;
      reset_mode(al & 0x7Fu, clear_vram);
      if (guest_ram.size() >= 0x0500u) {
        guest_ram[0x0449u] = static_cast<std::uint8_t>(current_mode_ & 0xFFu);
        const std::uint16_t cols = (current_mode_ == 0x13u) ? 40u : 80u;
        guest_ram[0x044Au] = static_cast<std::uint8_t>(cols & 0xFFu);
        guest_ram[0x044Bu] = static_cast<std::uint8_t>(cols >> 8);
        guest_ram[0x0484u] = 24u;
      }
      break;
    }

    case 0x03u:  // Get Cursor Position
      cx = 0x0607u;
      dx = 0x0000u;
      break;

    case 0x0Fu:  // Get Current Video Mode
      ax = static_cast<std::uint16_t>(
          (((current_mode_ == 0x13u) ? 40u : 80u) << 8) |
          (current_mode_ & 0xFFu));
      bx &= 0x00FFu;
      break;

    case 0x10u: {  // Palette / DAC control
      if (al == 0x10u) {  // Set single DAC register
        const std::uint8_t idx = static_cast<std::uint8_t>(bx & 0xFFu);
        dac_6bit_[idx][0] = static_cast<std::uint8_t>((dx >> 8) & 0x3Fu);
        dac_6bit_[idx][1] = static_cast<std::uint8_t>((cx >> 8) & 0x3Fu);
        dac_6bit_[idx][2] = static_cast<std::uint8_t>(cx & 0x3Fu);
        update_palette_entry(idx);
      } else if (al == 0x12u) {  // Set block of DAC registers (ES:DX)
        const std::size_t src = (static_cast<std::size_t>(es) << 4) + dx;
        const std::uint16_t start = bx & 0xFFu;
        const std::uint16_t count =
            std::min<std::uint16_t>(cx, static_cast<std::uint16_t>(256u - start));
        std::array<std::uint8_t, 768> tmp{};
        read_guest_block(src, tmp.data(), static_cast<std::size_t>(count) * 3u);
        bool changed = false;
        for (std::uint16_t i = 0; i < count; ++i) {
          const std::uint8_t reg = static_cast<std::uint8_t>(start + i);
          dac_6bit_[reg][0] = tmp[i * 3u + 0u] & 0x3Fu;
          dac_6bit_[reg][1] = tmp[i * 3u + 1u] & 0x3Fu;
          dac_6bit_[reg][2] = tmp[i * 3u + 2u] & 0x3Fu;
          if (pel_mask_ == 0xFFu) {
            const std::uint32_t argb = pack_dac_argb(dac_6bit_[reg]);
            if (live_palette_argb_[reg] != argb) {
              live_palette_argb_[reg] = argb;
              changed = true;
            }
          }
        }
        if (pel_mask_ != 0xFFu) {
          rebuild_live_palette();
        } else if (changed) {
          ++live_palette_gen_;
          ++vram_activity_;
        }
      } else if (al == 0x15u) {  // Read single DAC register
        const std::uint8_t idx = static_cast<std::uint8_t>(bx & 0xFFu);
        dx = static_cast<std::uint16_t>(
            (dx & 0x00FFu) |
            (static_cast<std::uint16_t>(dac_6bit_[idx][0]) << 8));
        cx = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(dac_6bit_[idx][1]) << 8) |
            dac_6bit_[idx][2]);
      } else if (al == 0x17u) {  // Read block of DAC registers (ES:DX)
        const std::size_t dst = (static_cast<std::size_t>(es) << 4) + dx;
        const std::uint16_t start = bx & 0xFFu;
        const std::uint16_t count =
            std::min<std::uint16_t>(cx, static_cast<std::uint16_t>(256u - start));
        std::array<std::uint8_t, 768> tmp{};
        for (std::uint16_t i = 0; i < count; ++i) {
          const std::uint8_t reg = static_cast<std::uint8_t>(start + i);
          tmp[i * 3u + 0u] = dac_6bit_[reg][0];
          tmp[i * 3u + 1u] = dac_6bit_[reg][1];
          tmp[i * 3u + 2u] = dac_6bit_[reg][2];
        }
        write_guest_block(dst, tmp.data(), static_cast<std::size_t>(count) * 3u);
      } else if (al == 0x00u) {
        attr_regs_[bx & 0x0Fu] = static_cast<std::uint8_t>((bx >> 8) & 0x3Fu);
      } else if (al == 0x07u) {
        bx = static_cast<std::uint16_t>(
            (bx & 0x00FFu) |
            (static_cast<std::uint16_t>(attr_regs_[bx & 0x0Fu]) << 8));
      }
      break;
    }

    case 0x11u:  // Character Generator
      if (al == 0x30u) {
        es = rom_font_seg;
        bp = rom_font_off;
        cx = 16u;
        dx = static_cast<std::uint16_t>((dx & 0xFF00u) | 24u);
      }
      break;

    case 0x12u:  // Alternate Function Select
      if ((bx & 0xFFu) == 0x10u) {
        bx = 0x0003u;  // Color mode, 256 KB VGA memory
        cx = 0x0009u;
      }
      break;

    case 0x1Au:  // Get/Set Display Combination Code
      if (al == 0x00u) {
        ax = 0x001Au;
        bx = 0x0008u;  // VGA with color analog display
      }
      break;

    default:
      break;
  }
}

void VgaMode13Video::update_palette_entry(std::uint8_t reg) noexcept {
  if (pel_mask_ != 0xFFu) {
    rebuild_live_palette();
    return;
  }
  const std::uint32_t argb = pack_dac_argb(dac_6bit_[reg]);
  if (live_palette_argb_[reg] != argb) {
    live_palette_argb_[reg] = argb;
    ++live_palette_gen_;
    ++vram_activity_;
  }
}

void VgaMode13Video::rebuild_live_palette() noexcept {
  bool changed = false;
  for (int i = 0; i < kPaletteEntries; ++i) {
    const std::uint8_t masked =
        static_cast<std::uint8_t>(static_cast<std::uint8_t>(i) & pel_mask_);
    const std::uint32_t argb = pack_dac_argb(dac_6bit_[masked]);
    if (live_palette_argb_[static_cast<std::size_t>(i)] != argb) {
      live_palette_argb_[static_cast<std::size_t>(i)] = argb;
      changed = true;
    }
  }
  if (changed) {
    ++live_palette_gen_;
    ++vram_activity_;
  }
}

void VgaMode13Video::set_glyph_rect(int x, int y, int w, int h,
                                    std::uint8_t val) noexcept {
  if (w <= 0 || h <= 0) {
    return;
  }
  const std::int64_t rx1 = static_cast<std::int64_t>(x) + w - 1;
  const std::int64_t ry1 = static_cast<std::int64_t>(y) + h - 1;
  if (x >= kWidth || y >= kHeight || rx1 < 0 || ry1 < 0) {
    return;
  }
  const int x0 = std::max(0, x);
  const int y0 = std::max(0, y);
  const int x1 = static_cast<int>(
      std::min<std::int64_t>(rx1, static_cast<std::int64_t>(kWidth - 1)));
  const int y1 = static_cast<int>(
      std::min<std::int64_t>(ry1, static_cast<std::int64_t>(kHeight - 1)));
  const int tx0 = x0 >> 4;
  const int ty0 = y0 >> 4;
  const int tx1 = x1 >> 4;
  const int ty1 = y1 >> 4;
  bool any = false;
  for (int ty = ty0; ty <= ty1; ++ty) {
    const int py0 = std::max(y0, ty * kTileSize);
    const int py1 = std::min(y1, std::min(kHeight, (ty + 1) * kTileSize) - 1);
    for (int tx = tx0; tx <= tx1; ++tx) {
      const int px0 = std::max(x0, tx * kTileSize);
      const int px1 = std::min(x1, std::min(kWidth, (tx + 1) * kTileSize) - 1);
      bool tile_changed = false;
      for (int py = py0; py <= py1; ++py) {
        std::uint8_t* const row = live_glyph_mask_.data() + py * kWidth;
        for (int px = px0; px <= px1; ++px) {
          if (row[px] != val) {
            row[px] = val;
            tile_changed = true;
          }
        }
      }
      const std::size_t idx = static_cast<std::size_t>(ty * kTilesX + tx);
      std::uint8_t new_tile_flag = val;
      if (val == 0u && tile_changed) {
        const int ty_y0 = ty * kTileSize;
        const int ty_y1 = std::min(kHeight, ty_y0 + kTileSize);
        const int tx_x0 = tx * kTileSize;
        const int tx_x1 = std::min(kWidth, tx_x0 + kTileSize);
        for (int py = ty_y0; py < ty_y1 && new_tile_flag == 0u; ++py) {
          const std::uint8_t* const row = live_glyph_mask_.data() + py * kWidth;
          for (int px = tx_x0; px < tx_x1; ++px) {
            if (row[px] != 0u) {
              new_tile_flag = 1u;
              break;
            }
          }
        }
      }
      if (live_glyph_tiles_[idx] != new_tile_flag) {
        live_glyph_tiles_[idx] = new_tile_flag;
        tile_changed = true;
      }
      if (tile_changed) {
        live_dirty_tiles_[idx] = 1u;
        live_vram_dirty_ = true;
        any = true;
      }
    }
  }
  if (any) {
    ++live_glyph_gen_;
    for (int ty = ty0; ty <= ty1; ++ty) {
      for (int tx = tx0; tx <= tx1; ++tx) {
        live_glyph_tile_gen_[static_cast<std::size_t>(ty * kTilesX + tx)] =
            live_glyph_gen_;
      }
    }
  }
}

void VgaMode13Video::mark_glyph_rect(int x, int y, int w, int h) noexcept {
  set_glyph_rect(x, y, w, h, 1u);
}

void VgaMode13Video::clear_glyph_rect(int x, int y, int w, int h) noexcept {
  set_glyph_rect(x, y, w, h, 0u);
}

void VgaMode13Video::set_glyph_tile_mask(
    int tx, int ty, std::span<const std::uint8_t> tile_mask_16x16,
    bool any_nonzero) noexcept {
  if (tx < 0 || tx >= kTilesX || ty < 0 || ty >= kTilesY ||
      tile_mask_16x16.size() < static_cast<std::size_t>(kTileSize * kTileSize)) {
    return;
  }
  const int x0 = tx * kTileSize;
  const int y0 = ty * kTileSize;
  const int x1 = std::min(kWidth, x0 + kTileSize);
  const int y1 = std::min(kHeight, y0 + kTileSize);
  const std::size_t span = static_cast<std::size_t>(x1 - x0);
  bool changed = false;
  for (int ly = y0; ly < y1; ++ly) {
    const std::uint8_t* const src =
        tile_mask_16x16.data() + static_cast<std::size_t>((ly - y0) * kTileSize);
    std::uint8_t* const dst =
        live_glyph_mask_.data() + static_cast<std::size_t>(ly * kWidth + x0);
    if (std::memcmp(dst, src, span) != 0) {
      std::memcpy(dst, src, span);
      changed = true;
    }
  }
  const std::size_t idx = static_cast<std::size_t>(ty * kTilesX + tx);
  const std::uint8_t flag = any_nonzero ? 1u : 0u;
  if (live_glyph_tiles_[idx] != flag) {
    live_glyph_tiles_[idx] = flag;
    changed = true;
  }
  if (changed) {
    ++live_glyph_gen_;
    live_glyph_tile_gen_[idx] = live_glyph_gen_;
    upscale_dirty_tiles_[idx] = 1u;
  }
}

void VgaMode13Video::clear_all_glyphs() noexcept {
  bool any = false;
  for (int ty = 0; ty < kTilesY; ++ty) {
    const int y0 = ty * kTileSize;
    const int y1 = std::min(kHeight, y0 + kTileSize);
    for (int tx = 0; tx < kTilesX; ++tx) {
      const std::size_t idx = static_cast<std::size_t>(ty * kTilesX + tx);
      if (live_glyph_tiles_[idx] != 0u) {
        const int x0 = tx * kTileSize;
        const std::size_t span =
            static_cast<std::size_t>(std::min(kWidth, x0 + kTileSize) - x0);
        for (int y = y0; y < y1; ++y) {
          std::memset(
              live_glyph_mask_.data() + static_cast<std::size_t>(y * kWidth + x0),
              0, span);
        }
        live_glyph_tiles_[idx] = 0u;
        live_dirty_tiles_[idx] = 1u;
        live_vram_dirty_ = true;
        any = true;
      }
    }
  }
  if (any) {
    ++live_glyph_gen_;
    live_glyph_tile_gen_.fill(live_glyph_gen_);
  }
}

void VgaMode13Video::sync_latched_glyph_tiles() noexcept {
  if (latched_glyph_gen_ == live_glyph_gen_) {
    return;
  }
  bool any_active = false;
  for (int ty = 0; ty < kTilesY; ++ty) {
    const int y0 = ty * kTileSize;
    const int y1 = std::min(kHeight, y0 + kTileSize);
    for (int tx = 0; tx < kTilesX; ++tx) {
      const std::size_t i = static_cast<std::size_t>(ty * kTilesX + tx);
      if (latched_glyph_tile_gen_[i] != live_glyph_tile_gen_[i] ||
          latched_glyph_tiles_[i] != live_glyph_tiles_[i]) {
        const int x0 = tx * kTileSize;
        const std::size_t span =
            static_cast<std::size_t>(std::min(kWidth, x0 + kTileSize) - x0);
        for (int y = y0; y < y1; ++y) {
          const std::size_t off = static_cast<std::size_t>(y * kWidth + x0);
          std::memcpy(latched_glyph_mask_.data() + off,
                      live_glyph_mask_.data() + off, span);
        }
        upscale_dirty_tiles_[i] = 1u;
      }
      if (live_glyph_tiles_[i] != 0u) {
        any_active = true;
      }
    }
  }
  latched_glyph_tiles_ = live_glyph_tiles_;
  latched_glyph_tile_gen_ = live_glyph_tile_gen_;
  latched_glyph_gen_ = live_glyph_gen_;
  latched_has_glyph_mask_ = any_active;
}

void VgaMode13Video::mark_all_dirty() noexcept {
  live_dirty_tiles_.fill(1u);
  live_vram_dirty_ = true;
  upscale_dirty_tiles_.fill(1u);
  upscale_palette_changed_ = true;
}

bool VgaMode13Video::set_display_palette_override(
    const std::array<std::uint32_t, kPaletteEntries>& pal) noexcept {
  const auto& prev = display_palette_override_active_ ? display_palette_override_
                                                      : latched_palette_argb_;
  const bool changed = (prev != pal);
  display_palette_override_ = pal;
  display_palette_override_active_ = true;
  if (changed) {
    ++display_palette_gen_;
    upscale_palette_changed_ = true;
  }
  return changed;
}

bool VgaMode13Video::clear_display_palette_override() noexcept {
  if (!display_palette_override_active_) {
    return false;
  }
  const bool changed = (display_palette_override_ != latched_palette_argb_);
  display_palette_override_active_ = false;
  if (changed) {
    ++display_palette_gen_;
    upscale_palette_changed_ = true;
  }
  return changed;
}

void VgaMode13Video::latch_frame() {
  const bool crtc_changed = (crtc_start_addr_ != latched_crtc_start_addr_);
  latched_crtc_start_addr_ = crtc_start_addr_;
  int latched_dirty_tiles = 0;

  if (crtc_changed || live_vram_dirty_) {
    live_vram_dirty_ = false;
    ++live_vram_gen_;
    if (crtc_start_addr_ == 0u) {
      if (crtc_changed) {
        std::memcpy(latched_vram_.data(), vram_.data(), kVisibleBytes);
        live_dirty_tiles_.fill(0u);
        upscale_dirty_tiles_.fill(1u);
        latched_vram_tile_gen_.fill(live_vram_gen_);
        latched_dirty_tiles = kTileCount;
      } else {
        for (int ty = 0; ty < kTilesY; ++ty) {
          std::uint8_t* const drow = live_dirty_tiles_.data() + ty * kTilesX;
          const int y0 = ty * kTileSize;
          const int y1 = std::min(kHeight, y0 + kTileSize);
          int tx = 0;
          while (tx < kTilesX) {
            if (drow[tx] == 0u) {
              ++tx;
              continue;
            }
            const int tx0 = tx;
            while (tx < kTilesX && drow[tx] != 0u) {
              const std::size_t tidx =
                  static_cast<std::size_t>(ty * kTilesX + tx);
              live_dirty_tiles_[tidx] = 0u;
              upscale_dirty_tiles_[tidx] = 1u;
              latched_vram_tile_gen_[tidx] = live_vram_gen_;
              ++latched_dirty_tiles;
              ++tx;
            }
            if (tx0 == 0 && tx == kTilesX) {
              const std::size_t off = static_cast<std::size_t>(y0 * kWidth);
              std::memcpy(latched_vram_.data() + off, vram_.data() + off,
                          static_cast<std::size_t>((y1 - y0) * kWidth));
            } else {
              const std::size_t x0 = static_cast<std::size_t>(tx0 * kTileSize);
              const std::size_t n =
                  static_cast<std::size_t>((tx - tx0) * kTileSize);
              for (int y = y0; y < y1; ++y) {
                const std::size_t row =
                    static_cast<std::size_t>(y * kWidth) + x0;
                std::memcpy(latched_vram_.data() + row, vram_.data() + row, n);
              }
            }
          }
        }
      }
    } else {
      // VGA Mode 13h CRTC start address shifts display start by start_addr * 4
      // bytes (used by PAL!.EXE at 0x286BD for earthquake / hit screen shake).
      const std::uint32_t first = std::min<std::uint32_t>(
          static_cast<std::uint32_t>(kVisibleBytes),
          static_cast<std::uint32_t>(kVramBytes) - crtc_start_byte_);
      std::memcpy(latched_vram_.data(), vram_.data() + crtc_start_byte_, first);
      if (first < static_cast<std::uint32_t>(kVisibleBytes)) {
        std::memcpy(latched_vram_.data() + first, vram_.data(),
                    static_cast<std::uint32_t>(kVisibleBytes) - first);
      }
      live_dirty_tiles_.fill(0u);
      upscale_dirty_tiles_.fill(1u);
      latched_vram_tile_gen_.fill(live_vram_gen_);
      latched_dirty_tiles = kTileCount;
    }
  }
  last_latched_vram_dirty_tiles_ = latched_dirty_tiles;

  if (latched_glyph_gen_ != live_glyph_gen_) {
    sync_latched_glyph_tiles();
  }

  if (latched_palette_gen_ != live_palette_gen_) {
    latched_palette_argb_ = live_palette_argb_;
    latched_palette_gen_ = live_palette_gen_;
    if (!display_palette_override_active_) {
      ++display_palette_gen_;
      upscale_palette_changed_ = true;
    }
  }
}

bool VgaMode13Video::consume_dirty_tiles(
    std::array<std::uint8_t, kTileCount>& out_dirty,
    bool& out_palette_changed) noexcept {
  out_dirty = upscale_dirty_tiles_;
  out_palette_changed = upscale_palette_changed_;
  bool any = upscale_palette_changed_;
  if (!any) {
    for (std::uint8_t v : upscale_dirty_tiles_) {
      if (v != 0u) {
        any = true;
        break;
      }
    }
  }
  upscale_dirty_tiles_.fill(0u);
  upscale_palette_changed_ = false;
  return any;
}

void VgaMode13Video::mark_upscale_tiles_dirty(
    const std::array<std::uint8_t, kTileCount>& tiles) noexcept {
  for (std::size_t i = 0; i < kTileCount; ++i) {
    if (tiles[i] != 0u) {
      upscale_dirty_tiles_[i] = 1u;
    }
  }
}

std::span<const std::uint8_t> VgaMode13Video::builtin_font_8x16() {
  return std::span<const std::uint8_t>(kBuiltinFont8x16,
                                       sizeof(kBuiltinFont8x16));
}

}  // namespace pal
