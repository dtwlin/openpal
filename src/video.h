#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <span>

typedef struct x86emu_s x86emu_t;

namespace pal {

// VGA Mode 13h (320x200, 256-color linear framebuffer at 0xA0000) hardware
// emulation with 16x16 dirty tile tracking, CRTC 0x3D4 start-address screen
// shake support, 256-entry 6-bit DAC, CLI-safe 0x3DA VSync status, and
// 32-bit fast paths for PAL!.EXE's `rep movsd` / `rep stosd` frame blits.
class VgaMode13Video {
 public:
  static constexpr int kWidth = 320;
  static constexpr int kHeight = 200;
  static constexpr int kVisibleBytes = kWidth * kHeight;  // 64000
  static constexpr int kVramBytes = 65536;
  static constexpr int kTileSize = 16;
  static constexpr int kTilesX = kWidth / kTileSize;  // 20
  static constexpr int kTilesY =
      (kHeight + kTileSize - 1) / kTileSize;          // 13
  static constexpr int kTileCount = kTilesX * kTilesY;  // 260
  static constexpr int kPaletteEntries = 256;

  VgaMode13Video();

  void reset_mode(std::uint16_t mode, bool clear_vram = true);
  std::uint16_t current_mode() const noexcept { return current_mode_; }
  std::uint16_t crtc_start_address() const noexcept { return crtc_start_addr_; }

  // Linear Mode 13h VRAM MMIO for 0xA0000..0xAFFFF.
  inline std::uint8_t vram_read8(std::uint32_t offset) const noexcept {
    return vram_[offset & 0xFFFFu];
  }
  inline std::uint16_t vram_read16(std::uint32_t offset) const noexcept {
    const std::uint32_t o0 = offset & 0xFFFFu;
    if (o0 < 0xFFFFu) [[likely]] {
      std::uint16_t v = 0u;
      std::memcpy(&v, vram_.data() + o0, sizeof(v));
      return v;
    }
    return static_cast<std::uint16_t>(vram_[0xFFFFu]) |
           (static_cast<std::uint16_t>(vram_[0u]) << 8);
  }
  inline std::uint32_t vram_read32(std::uint32_t offset) const noexcept {
    const std::uint32_t o0 = offset & 0xFFFFu;
    if (o0 <= 0xFFFCu) [[likely]] {
      std::uint32_t v = 0u;
      std::memcpy(&v, vram_.data() + o0, sizeof(v));
      return v;
    }
    return static_cast<std::uint32_t>(vram_read16(offset)) |
           (static_cast<std::uint32_t>(vram_read16(offset + 2u)) << 16);
  }

  inline void vram_write8(std::uint32_t offset, std::uint8_t val) noexcept {
    const std::uint32_t off = offset & 0xFFFFu;
    if (vram_[off] != val) {
      vram_[off] = val;
      mark_pixel_dirty(off);
    }
    ++vram_activity_;
  }
  inline void vram_write16(std::uint32_t offset, std::uint16_t val) noexcept {
    const std::uint32_t off = offset & 0xFFFFu;
    if (off < 0xFFFFu) [[likely]] {
      std::uint16_t prev = 0u;
      std::memcpy(&prev, vram_.data() + off, sizeof(prev));
      if (prev != val) {
        std::memcpy(vram_.data() + off, &val, sizeof(val));
        mark_span_dirty(off, 1u);
      }
      ++vram_activity_;
      return;
    }
    vram_write8(off, static_cast<std::uint8_t>(val & 0xFFu));
    vram_write8(0u, static_cast<std::uint8_t>((val >> 8) & 0xFFu));
  }
  inline void vram_write32(std::uint32_t offset, std::uint32_t val) noexcept {
    const std::uint32_t off = offset & 0xFFFFu;
    if (off <= 0xFFFCu) [[likely]] {
      std::uint32_t prev = 0u;
      std::memcpy(&prev, vram_.data() + off, sizeof(prev));
      if (prev != val) {
        std::memcpy(vram_.data() + off, &val, sizeof(val));
        mark_span_dirty(off, 3u);
      }
      ++vram_activity_;
      return;
    }
    vram_write16(off, static_cast<std::uint16_t>(val & 0xFFFFu));
    vram_write16(off + 2u, static_cast<std::uint16_t>((val >> 16) & 0xFFFFu));
  }

  // Byte-granular VGA I/O port handlers (0x3BA, 0x3C0..0x3DF).
  constexpr bool handles_port(std::uint16_t port) const noexcept {
    return (port >= 0x03C0u && port <= 0x03DFu) || port == 0x03BAu;
  }
  std::uint8_t port_in8(std::uint16_t port) noexcept;
  void port_out8(std::uint16_t port, std::uint8_t val) noexcept;

  // INT 10h BIOS handler (Mode 13h / Mode 03h, DAC blocks, ROM font pointer).
  void handle_int10(std::uint16_t& ax, std::uint16_t& bx, std::uint16_t& cx,
                    std::uint16_t& dx, std::uint16_t& es, std::uint16_t& bp,
                    std::uint16_t di, std::span<std::uint8_t> guest_ram,
                    std::uint16_t rom_font_seg, std::uint16_t rom_font_off,
                    x86emu_t* emu = nullptr);

  // Glyph crispness mask management (tracks exact 1x font/number pixels and
  // coarse 16x16 active glyph tiles so xBR / Scale2x upscalers leave fonts
  // razor-sharp and unscaled).
  void mark_glyph_rect(int x, int y, int w, int h) noexcept;
  void clear_glyph_rect(int x, int y, int w, int h) noexcept;
  void set_glyph_tile_mask(int tx, int ty,
                           std::span<const std::uint8_t> tile_mask_16x16,
                           bool any_nonzero) noexcept;
  void clear_all_glyphs() noexcept;
  void sync_latched_glyph_tiles() noexcept;
  void mark_all_dirty() noexcept;

  // Sync-point frame latch: copies live Mode 13h VRAM & 256-entry ARGB palette
  // into latched front state for tear-free CPU/GPU upscaling.
  void latch_frame();

  const std::array<std::uint8_t, kVramBytes>& raw_vram() const noexcept {
    return vram_;
  }
  const std::array<std::uint8_t, kVisibleBytes>& latched_vram() const noexcept {
    return latched_vram_;
  }
  const std::array<std::uint32_t, kPaletteEntries>& live_palette_argb()
      const noexcept {
    return live_palette_argb_;
  }
  const std::array<std::uint32_t, kPaletteEntries>& latched_palette_argb()
      const noexcept {
    return latched_palette_argb_;
  }
  const std::array<std::uint32_t, kPaletteEntries>& display_palette_argb()
      const noexcept {
    return display_palette_override_active_ ? display_palette_override_
                                            : latched_palette_argb_;
  }
  bool set_display_palette_override(
      const std::array<std::uint32_t, kPaletteEntries>& pal) noexcept;
  bool clear_display_palette_override() noexcept;
  bool has_display_palette_override() const noexcept {
    return display_palette_override_active_;
  }
  int last_latched_vram_dirty_tiles() const noexcept {
    return last_latched_vram_dirty_tiles_;
  }
  const std::array<std::uint8_t, kTileCount>& live_glyph_tiles() const noexcept {
    return live_glyph_tiles_;
  }
  const std::array<std::uint8_t, kTileCount>& latched_glyph_tiles()
      const noexcept {
    return latched_glyph_tiles_;
  }
  const std::array<std::uint8_t, kVisibleBytes>& live_glyph_mask()
      const noexcept {
    return live_glyph_mask_;
  }
  const std::array<std::uint8_t, kVisibleBytes>& latched_glyph_mask()
      const noexcept {
    return latched_glyph_mask_;
  }
  bool latched_has_glyph_mask() const noexcept {
    return latched_has_glyph_mask_;
  }
  const std::array<std::uint64_t, kTileCount>& latched_vram_tile_gen()
      const noexcept {
    return latched_vram_tile_gen_;
  }
  const std::array<std::uint64_t, kTileCount>& latched_glyph_tile_gen()
      const noexcept {
    return latched_glyph_tile_gen_;
  }
  std::uint64_t latched_glyph_generation() const noexcept {
    return latched_glyph_gen_;
  }
  std::uint32_t palette_generation() const noexcept {
    return latched_palette_gen_;
  }
  std::uint32_t display_palette_generation() const noexcept {
    return display_palette_gen_;
  }
  std::uint64_t vram_generation() const noexcept { return live_vram_gen_; }

  bool consume_dirty_tiles(std::array<std::uint8_t, kTileCount>& out_dirty,
                           bool& out_palette_changed) noexcept;
  void mark_upscale_tiles_dirty(
      const std::array<std::uint8_t, kTileCount>& tiles) noexcept;

  std::uint64_t consume_vram_activity() noexcept {
    const std::uint64_t v = vram_activity_;
    vram_activity_ = 0u;
    return v;
  }
  bool consume_vsync_edge() noexcept {
    const bool v = vsync_edge_;
    vsync_edge_ = false;
    return v;
  }

  // Clean-room 8x16 VGA ROM font (256 glyphs * 16 bytes = 4096 bytes).
  static std::span<const std::uint8_t> builtin_font_8x16();

 private:
  void init_default_mode13_dac() noexcept;
  void rebuild_live_palette() noexcept;
  void update_palette_entry(std::uint8_t reg) noexcept;
  void set_glyph_rect(int x, int y, int w, int h, std::uint8_t val) noexcept;

  inline void mark_vis_off_dirty(std::uint32_t vis_off) noexcept {
    if (vis_off >= static_cast<std::uint32_t>(kVisibleBytes)) {
      return;
    }
    const std::uint32_t b = vis_off >> 4;
    // Exact floor(b / 20) for all b in [0, 3999].
    const std::uint32_t y = (b * 3277u) >> 16;
    const std::uint32_t tx = b - y * static_cast<std::uint32_t>(kTilesX);
    live_dirty_tiles_[static_cast<std::size_t>((y >> 4) * kTilesX + tx)] = 1u;
    live_vram_dirty_ = true;
  }
  inline void mark_pixel_dirty(std::uint32_t offset) noexcept {
    const std::uint32_t vis_off =
        (crtc_start_addr_ == 0u) ? offset : ((offset - crtc_start_byte_) & 0xFFFFu);
    mark_vis_off_dirty(vis_off);
  }
  inline void mark_span_dirty(std::uint32_t offset,
                              std::uint32_t last_delta) noexcept {
    const std::uint32_t vis0 =
        (crtc_start_addr_ == 0u) ? offset : ((offset - crtc_start_byte_) & 0xFFFFu);
    mark_vis_off_dirty(vis0);
    if ((vis0 & 15u) + last_delta >= 16u) {
      mark_vis_off_dirty((vis0 + last_delta) & 0xFFFFu);
    }
  }

  static constexpr std::uint8_t expand_6bit(std::uint8_t v6) noexcept {
    v6 &= 0x3Fu;
    return static_cast<std::uint8_t>((v6 << 2) | (v6 >> 4));
  }
  static constexpr std::uint32_t pack_dac_argb(
      const std::array<std::uint8_t, 3>& rgb6) noexcept {
    return 0xFF000000u |
           (static_cast<std::uint32_t>(expand_6bit(rgb6[0])) << 16) |
           (static_cast<std::uint32_t>(expand_6bit(rgb6[1])) << 8) |
           static_cast<std::uint32_t>(expand_6bit(rgb6[2]));
  }

  std::uint16_t current_mode_ = 0x0013u;
  std::array<std::uint8_t, kVramBytes> vram_{};
  std::array<std::uint8_t, kVisibleBytes> latched_vram_{};

  // VGA registers
  std::uint8_t seq_index_ = 0u;
  std::array<std::uint8_t, 8> seq_regs_{};
  std::uint8_t gc_index_ = 0u;
  std::array<std::uint8_t, 16> gc_regs_{};
  std::uint8_t crtc_index_ = 0u;
  std::array<std::uint8_t, 32> crtc_regs_{};
  std::uint16_t crtc_start_addr_ = 0u;
  std::uint32_t crtc_start_byte_ = 0u;
  std::uint16_t latched_crtc_start_addr_ = 0u;

  bool attr_flipflop_data_ = false;
  std::uint8_t attr_index_ = 0u;
  std::array<std::uint8_t, 32> attr_regs_{};

  // 256-entry 6-bit VGA DAC
  std::uint8_t dac_write_index_ = 0u;
  std::uint8_t dac_write_comp_ = 0u;
  std::uint8_t dac_read_index_ = 0u;
  std::uint8_t dac_read_comp_ = 0u;
  std::uint8_t pel_mask_ = 0xFFu;
  std::array<std::array<std::uint8_t, 3>, kPaletteEntries> dac_6bit_{};

  // Two-phase CLI-safe 0x3DA Input Status Register 1 state
  std::uint32_t status_polls_ = 0u;
  bool in_vretrace_ = false;
  bool vsync_edge_ = false;

  // Tile dirty & generation tracking
  std::array<std::uint8_t, kTileCount> live_dirty_tiles_{};
  std::array<std::uint8_t, kTileCount> upscale_dirty_tiles_{};
  std::array<std::uint8_t, kTileCount> live_glyph_tiles_{};
  std::array<std::uint8_t, kTileCount> latched_glyph_tiles_{};
  std::array<std::uint8_t, kVisibleBytes> live_glyph_mask_{};
  std::array<std::uint8_t, kVisibleBytes> latched_glyph_mask_{};
  bool latched_has_glyph_mask_ = false;
  bool live_vram_dirty_ = false;
  std::uint64_t live_vram_gen_ = 0u;
  std::array<std::uint64_t, kTileCount> latched_vram_tile_gen_{};
  std::uint64_t live_glyph_gen_ = 0u;
  std::uint64_t latched_glyph_gen_ = 0u;
  std::array<std::uint64_t, kTileCount> live_glyph_tile_gen_{};
  std::array<std::uint64_t, kTileCount> latched_glyph_tile_gen_{};

  std::array<std::uint32_t, kPaletteEntries> live_palette_argb_{};
  std::array<std::uint32_t, kPaletteEntries> latched_palette_argb_{};
  std::array<std::uint32_t, kPaletteEntries> display_palette_override_{};
  bool display_palette_override_active_ = false;
  std::uint32_t live_palette_gen_ = 1u;
  std::uint32_t latched_palette_gen_ = 0u;
  std::uint32_t display_palette_gen_ = 0u;
  int last_latched_vram_dirty_tiles_ = 0;
  bool upscale_palette_changed_ = true;

  std::uint64_t vram_activity_ = 0u;
};

}  // namespace pal
