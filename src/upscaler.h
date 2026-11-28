#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "glyph_layer.h"
#include "upscale_types.h"
#include "util/function_ref.h"
#include "util/simd_blend.h"
#include "video.h"

namespace pal {

class ThreadPool;

enum class UpscaleDirtyPolicy : std::uint8_t {
  BoundingBox = 0,
  TileRowSpans = 1,
};

UpscaleDirtyRect normalize_dirty_rects(std::span<const UpscaleDirtyRect> rects,
                                       int w, int h,
                                       std::vector<UpscaleDirtyRect>& out);

class PixelUpscaler {
 public:
  explicit PixelUpscaler(int num_threads = 4);
  ~PixelUpscaler();

  PixelUpscaler(const PixelUpscaler&) = delete;
  PixelUpscaler& operator=(const PixelUpscaler&) = delete;

  void set_mode(UpscaleMode mode);
  UpscaleMode mode() const noexcept { return mode_; }
  UpscaleMode cycle_mode();

  void set_canvas_enabled(bool enabled);
  bool canvas_enabled() const noexcept { return canvas_enabled_; }

  static int scale_factor_for(UpscaleMode mode) noexcept;
  static const char* mode_name(UpscaleMode mode) noexcept;
  static bool parse_mode(std::string_view text, UpscaleMode& out_mode);

  int output_width() const noexcept { return out_w_; }
  int output_height() const noexcept { return out_h_; }
  int scale_factor() const noexcept { return scale_factor_for(mode_); }
  const std::vector<std::uint32_t>& output_argb() const noexcept {
    return canvas_;
  }
  std::vector<std::uint32_t>& mutable_output_argb() noexcept { return canvas_; }

  // Upscales only the dirty tile region (+2px halo) from video's latched
  // 320x200 256-color frame into canvas_, and composites `glyph_layer` (if
  // active) via AVX2 simd_blend in-pass over the exact re-rendered spans.
  UpscaleDirtyRect upscale_from_video(
      VgaMode13Video& video, const GlyphLayer4x* glyph_layer = nullptr,
      bool force_full = false);

  std::span<const UpscaleDirtyRect> dirty_rects() const noexcept {
    return {dirty_rects_.data(), dirty_rect_count_};
  }
  int last_dirty_tile_count() const noexcept { return last_dirty_tile_count_; }

  void set_dirty_policy(UpscaleDirtyPolicy policy) noexcept {
    dirty_policy_ = policy;
  }
  UpscaleDirtyPolicy dirty_policy() const noexcept { return dirty_policy_; }

  void set_thread_pool(ThreadPool* pool);

  // Direct stateless entry point for synthetic unit/benchmark/parity tests.
  void upscale_full_buffer(
      const std::uint8_t* src_indices,
      const std::array<std::uint32_t, 256>& palette_argb,
      const std::array<std::uint8_t, VgaMode13Video::kTileCount>* glyph_tiles,
      const std::uint32_t* text_4x_argb = nullptr,
      const std::uint8_t* glyph_mask = nullptr);

 private:
  struct SrcSpan {
    int x0 = 0;
    int x1 = 0;
    int y0 = 0;
    int y1 = 0;
  };
  struct TextCompositeCtx {
    const std::uint32_t* text_4x_argb = nullptr;
    const std::uint8_t* active_tiles = nullptr;
    simd::SimdLevel simd_level = simd::SimdLevel::Scalar;
  };
  struct GlyphMaskCtx {
    const std::uint8_t* mask = nullptr;        // 320x200 per-pixel mask
    const std::uint8_t* halo_tiles = nullptr;  // kTileCount dilated by 1 tile
  };
  static constexpr std::size_t kMaxSpans =
      static_cast<std::size_t>(VgaMode13Video::kTilesY) *
      ((VgaMode13Video::kTilesX + 1) / 2);

  GlyphMaskCtx prepare_glyph_mask(
      const std::array<std::uint8_t, VgaMode13Video::kTileCount>* glyph_tiles,
      const std::uint8_t* glyph_mask);
  void ensure_dist_lut(const std::array<std::uint32_t, 256>& pal);
  void dispatch_rows(int sy0, int sy1, int est_src_px, bool has_text,
                     FunctionRef<void(int, int)> row_fn);
  void render_span_rows(int sy0, int sy1, const std::uint8_t* src,
                        const std::array<std::uint32_t, 256>& pal,
                        const GlyphMaskCtx& glyph_ctx,
                        const TextCompositeCtx& text_ctx);
  void set_single_dirty_rect(const UpscaleDirtyRect& rect);
  void composite_text_band(int sy0, int sy1, int sx0, int sx1,
                           const TextCompositeCtx& text_ctx);
  void render_rows_and_composite(int sy0, int sy1, int sx0, int sx1,
                                 const std::uint8_t* src,
                                 const std::array<std::uint32_t, 256>& pal,
                                 const GlyphMaskCtx& glyph_ctx,
                                 const TextCompositeCtx& text_ctx);
  void render_rows_nearest(int sy0, int sy1, int sx0, int sx1,
                           const std::uint8_t* src,
                           const std::array<std::uint32_t, 256>& pal);
  void render_rows_sharp2x(int sy0, int sy1, int sx0, int sx1,
                           const std::uint8_t* src,
                           const std::array<std::uint32_t, 256>& pal);
  void render_rows_sharp4x(int sy0, int sy1, int sx0, int sx1,
                           const std::uint8_t* src,
                           const std::array<std::uint32_t, 256>& pal);
  void render_rows_scale2x(int sy0, int sy1, int sx0, int sx1,
                           const std::uint8_t* src,
                           const std::array<std::uint32_t, 256>& pal,
                           const GlyphMaskCtx& glyph_ctx);
  template <bool kIs4x>
  void render_rows_xbr(int sy0, int sy1, int sx0, int sx1,
                       const std::uint8_t* src,
                       const std::array<std::uint32_t, 256>& pal,
                       const GlyphMaskCtx& glyph_ctx,
                       simd::SimdLevel simd_level);

  UpscaleMode mode_ = UpscaleMode::Sharp4x;
  bool mode_dirty_ = true;
  bool canvas_enabled_ = true;
  int src_w_ = VgaMode13Video::kWidth;
  int src_h_ = VgaMode13Video::kHeight;
  int out_w_ = VgaMode13Video::kWidth * 4;
  int out_h_ = VgaMode13Video::kHeight * 4;
  std::vector<std::uint32_t> canvas_;

  // Lazily allocated 256x256 palette color-distance LUT for Xbr2x/Xbr4x.
  std::vector<int> dist_lut_;
  std::array<std::uint32_t, 256> dist_lut_pal_{};
  bool dist_lut_valid_ = false;
  std::array<std::uint8_t, VgaMode13Video::kTileCount> glyph_halo_tiles_{};
  std::vector<std::uint8_t> expanded_glyph_mask_;

  UpscaleDirtyPolicy dirty_policy_ = UpscaleDirtyPolicy::BoundingBox;
  std::array<UpscaleDirtyRect, kMaxSpans> dirty_rects_{};
  std::size_t dirty_rect_count_ = 0;
  int last_dirty_tile_count_ = 0;
  std::array<SrcSpan, kMaxSpans> src_spans_{};
  std::array<int, VgaMode13Video::kTilesY + 1> span_row_begin_{};

  ThreadPool* pool_ = nullptr;
  std::unique_ptr<ThreadPool> owned_pool_;
  int num_threads_ = 4;
};

}  // namespace pal
