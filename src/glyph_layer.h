#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "video.h"

namespace pal {

// Real-time 4x High-DPI Big5 (`WOR16.FON` 15x15) and ASCII (`WOR16.ASC` 8x15)
// text overlay composited cleanly over the upscaled 1280x800 frame.
//
// Because each covered 1x logical pixel records the expected Mode 13h palette
// index (and live-recolors 4x subpixels against the current 256-color DAC),
// palette fades automatically fade 4x text and any dialog close / map scroll /
// sprite redraw immediately reconciles and removes occluded text without ghosting.
class GlyphLayer4x {
 public:
  static constexpr int kScale = 4;
  static constexpr int kWidth = VgaMode13Video::kWidth * kScale;    // 1280
  static constexpr int kHeight = VgaMode13Video::kHeight * kScale;  // 800
  static constexpr int kTilesX = VgaMode13Video::kTilesX;           // 20
  static constexpr int kTilesY = VgaMode13Video::kTilesY;           // 13
  static constexpr int kTileCount = VgaMode13Video::kTileCount;     // 260

  GlyphLayer4x();

  void reset();
  void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
  bool enabled() const noexcept { return enabled_; }

  // Called by the guest Big5 blitter hook (15x15 MSB-first, 30 bytes = 15 rows
  // * 2 bytes/row) or ASCII blitter (8x15, 15 bytes).
  // `dst_seg == 0xA000` draws directly to the visible front canvas; any other
  // segment stages into the offscreen back canvas (promoted on full blit).
  void on_big5_glyph_15x15(int x, int y,
                           std::span<const std::uint8_t> bitmap_30b,
                           std::uint8_t fg_color, bool with_shadow,
                           std::uint8_t style_mode, std::uint16_t dst_seg,
                           VgaMode13Video& video);

  void on_ascii_glyph_8x15(int x, int y,
                           std::span<const std::uint8_t> bitmap_15b,
                           std::uint8_t fg_color, bool with_shadow,
                           std::uint16_t dst_seg, VgaMode13Video& video);

  // Promotes offscreen staged glyphs (if any) onto the visible canvas (e.g.
  // when PAL!.EXE copies its offscreen buffer to 0xA000).
  void promote_offscreen_to_front(std::uint16_t src_seg, VgaMode13Video& video);
  void clear_offscreen(std::uint16_t seg);

  // Reconciles active 4x glyph tiles against the newly latched 320x200 VRAM
  // and live 256-entry ARGB palette, rebuilding only dirty 64x64 4x ARGB tiles.
  // Marks any changed tiles dirty on `video` so CPU/GPU compositing stays exact.
  void sync_and_latch(VgaMode13Video& video);

  bool has_active_glyphs() const noexcept { return latched_active_count_ > 0; }
  int active_tile_count() const noexcept { return latched_active_count_; }
  std::uint64_t generation() const noexcept { return latched_gen_; }

  const std::vector<std::uint32_t>& latched_argb() const noexcept {
    return latched_argb_;
  }
  const std::array<std::uint8_t, kTileCount>& latched_active_tiles()
      const noexcept {
    return latched_active_tiles_;
  }
  const std::array<std::uint64_t, kTileCount>& latched_tile_gen()
      const noexcept {
    return latched_tile_gen_;
  }

 private:
  struct LogicalCell {
    static constexpr std::uint8_t kFlagPrimary = 0x01u;
    static constexpr std::uint8_t kFlagShadow = 0x02u;

    std::uint8_t flags = 0u;
    std::uint8_t fg_idx = 0u;
    std::uint8_t expect_primary = 0u;
    std::uint8_t reserved = 0u;
  };

  struct Canvas {
    std::uint16_t seg = 0xA000u;
    // 1x logical metadata (320x200)
    std::array<LogicalCell, VgaMode13Video::kVisibleBytes> cells{};
    // 4x subpixel coverage (1280x800, lazily allocated):
    // low byte = fg_alpha, high byte = shadow_alpha.
    std::vector<std::uint16_t> cov;
    std::array<std::uint8_t, kTileCount> active_tiles{};
    std::array<std::uint8_t, kTileCount> dirty_tiles{};
    int active_tile_count = 0;
    bool has_dirty = false;

    Canvas() = default;
    void ensure_cov();
    void clear_tile(int tx, int ty) noexcept;
    void clear();
  };

  void stamp_padded_4x(int x, int y, int bw, int bh,
                       const std::uint8_t* pad1, std::uint8_t fg_color,
                       bool with_shadow, std::uint8_t style_mode,
                       std::uint16_t dst_seg, VgaMode13Video& video);
  void stamp_bitmap_4x(Canvas& dst, int x, int y, int bw, int bh,
                       const std::uint8_t* pad1, std::uint8_t fg_color,
                       bool with_shadow, std::uint8_t style_mode,
                       VgaMode13Video* mark_video = nullptr);
  void clear_logical_cell(Canvas& dst, int lx, int ly) noexcept;
  void rebuild_tile_argb(int tx, int ty,
                         const std::array<std::uint32_t, 256>& pal);

  bool enabled_ = true;
  Canvas front_{};
  Canvas back_{};

  std::vector<std::uint32_t> latched_argb_;
  std::array<std::uint8_t, kTileCount> latched_active_tiles_{};
  std::array<std::uint64_t, kTileCount> latched_tile_gen_{};
  std::uint64_t latched_gen_ = 0u;
  std::uint32_t last_palette_gen_ = 0u;
  const VgaMode13Video* last_video_ = nullptr;
  std::uint64_t last_vram_gen_ = 0u;
  std::array<std::uint64_t, kTileCount> last_vram_tile_gen_{};
  int latched_active_count_ = 0;
};

}  // namespace pal
