#pragma once

#include <array>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "glyph_layer.h"
#include "util/function_ref.h"
#include "video.h"

namespace pal {

class ThreadPool;

enum class UpscaleMode : int {
  Nearest = 0,  // 320x200 (1x)
  Sharp2x = 1,  // 640x400 (2x integer + GPU linear downsample = Sharp-Bilinear)
  Scale2x = 2,  // 640x400 (2x EPX)
  Xbr2x = 3,    // 640x400 (2x dither/glyph-guarded xBR)
  Xbr4x = 4,    // 1280x800 (4x dither/glyph-guarded xBR + native 4x Big5 text)
};

struct UpscaleDirtyRect {
  bool has_changes = false;
  bool resized = false;
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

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
  // active) via AVX2 simd_blend over the exact re-rendered rects.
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
      const std::uint32_t* text_4x_argb = nullptr);

 private:
  struct SrcSpan {
    int x0 = 0;
    int x1 = 0;
    int y0 = 0;
    int y1 = 0;
  };
  static constexpr std::size_t kMaxSpans =
      static_cast<std::size_t>(VgaMode13Video::kTilesY) *
      ((VgaMode13Video::kTilesX + 1) / 2);

  void start_workers();
  void shutdown_workers() noexcept;
  void dispatch_rows(int sy0, int sy1, FunctionRef<void(int, int)> row_fn);
  void render_span_rows(
      int sy0, int sy1, const std::uint8_t* src,
      const std::array<std::uint32_t, 256>& pal,
      const std::array<std::uint8_t, VgaMode13Video::kTileCount>* glyph_tiles);
  void set_single_dirty_rect(const UpscaleDirtyRect& rect);
  void composite_text_rect(const std::uint32_t* text_4x_argb,
                           const UpscaleDirtyRect& r);
  void render_rows(
      int sy0, int sy1, int sx0, int sx1, const std::uint8_t* src,
      const std::array<std::uint32_t, 256>& pal,
      const std::array<std::uint8_t, VgaMode13Video::kTileCount>* glyph_tiles);
  void render_rows_nearest(int sy0, int sy1, int sx0, int sx1,
                           const std::uint8_t* src,
                           const std::array<std::uint32_t, 256>& pal);
  void render_rows_sharp2x(int sy0, int sy1, int sx0, int sx1,
                           const std::uint8_t* src,
                           const std::array<std::uint32_t, 256>& pal);
  void render_rows_scale2x(
      int sy0, int sy1, int sx0, int sx1, const std::uint8_t* src,
      const std::array<std::uint32_t, 256>& pal,
      const std::array<std::uint8_t, VgaMode13Video::kTileCount>* glyph_tiles);
  void render_rows_xbr(
      int sy0, int sy1, int sx0, int sx1, const std::uint8_t* src,
      const std::array<std::uint32_t, 256>& pal,
      const std::array<std::uint8_t, VgaMode13Video::kTileCount>* glyph_tiles,
      bool is_4x);

  UpscaleMode mode_ = UpscaleMode::Xbr4x;
  bool mode_dirty_ = true;
  bool canvas_enabled_ = true;
  int src_w_ = VgaMode13Video::kWidth;
  int src_h_ = VgaMode13Video::kHeight;
  int out_w_ = VgaMode13Video::kWidth * 4;
  int out_h_ = VgaMode13Video::kHeight * 4;
  std::vector<std::uint32_t> canvas_;

  UpscaleDirtyPolicy dirty_policy_ = UpscaleDirtyPolicy::BoundingBox;
  std::array<UpscaleDirtyRect, kMaxSpans> dirty_rects_{};
  std::size_t dirty_rect_count_ = 0;
  int last_dirty_tile_count_ = 0;
  std::array<SrcSpan, kMaxSpans> src_spans_{};
  std::array<int, VgaMode13Video::kTilesY + 1> span_row_begin_{};

  ThreadPool* pool_ = nullptr;

  int num_threads_ = 4;
  std::mutex pool_mu_;
  std::condition_variable cv_start_;
  std::condition_variable cv_done_;
  bool stop_pool_ = false;
  std::uint64_t job_epoch_ = 0;
  int active_workers_ = 0;
  int job_sy0_ = 0;
  int job_sy1_ = 0;
  const FunctionRef<void(int, int)>* job_fn_ = nullptr;
  std::exception_ptr job_exception_;
  std::vector<std::thread> workers_;
};

}  // namespace pal
