#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <vector>

#include "frame_profiler.h"
#include "glyph_layer.h"
#include "host_channel.h"
#include "triple_buffer.h"
#include "upscaler.h"
#include "video.h"

namespace pal {

class ThreadPool;

struct GpuVideoInput {
  int src_w = VgaMode13Video::kWidth;
  int src_h = VgaMode13Video::kHeight;
  UpscaleMode mode = UpscaleMode::Sharp4x;
  const std::uint8_t* vram = nullptr;            // 320x200
  const std::uint64_t* vram_tile_gen = nullptr;  // kTileCount
  const std::array<std::uint32_t, 256>* palette_argb = nullptr;
  std::uint64_t palette_gen = 0;
  const std::uint8_t* glyph_tiles = nullptr;      // kTileCount
  const std::uint64_t* glyph_tile_gen = nullptr;  // kTileCount
  std::uint64_t glyph_gen = 0;
  const std::uint8_t* glyph_mask = nullptr;       // 320x200 per-pixel mask
  bool glyph_active = false;
};

struct GpuTextInput {
  bool active = false;
  const std::uint32_t* text_4x_argb = nullptr;  // 1280x800 when active
  const std::uint64_t* text_tile_gen = nullptr;  // kTileCount
  std::uint64_t text_gen = 0;
};

class GpuFrameMailbox {
 public:
  static constexpr int kTileSize = VgaMode13Video::kTileSize;
  static constexpr int kTilesX = VgaMode13Video::kTilesX;
  static constexpr int kTilesY = VgaMode13Video::kTilesY;
  static constexpr int kTileCount = VgaMode13Video::kTileCount;
  static constexpr int kTextScale = GlyphLayer4x::kScale;
  static constexpr int kTextCanvasW = GlyphLayer4x::kWidth;
  static constexpr int kTextCanvasH = GlyphLayer4x::kHeight;

  struct Slot {
    int src_w = VgaMode13Video::kWidth;
    int src_h = VgaMode13Video::kHeight;
    int out_w = VgaMode13Video::kWidth * 4;
    int out_h = VgaMode13Video::kHeight * 4;
    UpscaleMode mode = UpscaleMode::Sharp4x;
    int scale = 4;

    std::array<std::uint8_t, VgaMode13Video::kVisibleBytes> vram{};
    std::array<std::uint64_t, kTileCount> vram_tile_gen{};

    std::array<std::uint32_t, 256> palette_argb{};
    std::uint64_t palette_gen = 0;

    bool glyph_active = false;
    std::array<std::uint8_t, kTileCount> glyph_tiles{};
    std::array<std::uint8_t, VgaMode13Video::kVisibleBytes> glyph_mask{};
    std::array<std::uint64_t, kTileCount> glyph_tile_gen{};
    std::uint64_t glyph_gen = 0;

    bool text_active = false;
    std::vector<std::uint32_t> text_4x_argb;  // Lazily sized to 1280*800
    std::array<std::uint64_t, kTileCount> text_tile_gen{};
    std::uint64_t text_epoch = 0;

    std::array<std::uint64_t, kTileCount> compose_tile_gen{};
    std::uint64_t full_recompose_gen = 0;

    std::uint64_t gen = 0;
    HostStatus status{};
    FrameProfileRow profile{};
  };

  GpuFrameMailbox() = default;

  GpuFrameMailbox(const GpuFrameMailbox&) = delete;
  GpuFrameMailbox& operator=(const GpuFrameMailbox&) = delete;

  void set_thread_pool(ThreadPool* pool) noexcept { pool_ = pool; }

  void publish(const GpuVideoInput& video, const GpuTextInput& text,
               bool force_full, const HostStatus& status,
               const FrameProfileRow& profile);

  std::uint64_t published_gen() const noexcept { return gen_; }

  const Slot* acquire();
  const Slot* current_acquired() const noexcept;

  bool wait_for_fresh_until(std::chrono::steady_clock::time_point deadline);
  void notify_waiters();

  static std::uint64_t changed_tile_rects(
      const std::array<std::uint64_t, kTileCount>& tile_gen,
      std::uint64_t since_gen, int tiles_x, int tiles_y, int tile_px, int w,
      int h, int halo_px, std::vector<UpscaleDirtyRect>& out);

 private:
  void copy_vram_tiles(Slot& slot, const std::uint8_t* src_vram);
  void copy_glyph_mask_tiles(Slot& slot, const std::uint8_t* src_mask,
                             const std::uint8_t* src_tiles);
  void copy_text_tiles(Slot& slot, const std::uint32_t* src_text);

  TripleBufferState<Slot> tb_{};

  std::uint64_t gen_ = 0;
  int cur_src_w_ = 0;
  int cur_src_h_ = 0;
  UpscaleMode cur_mode_ = UpscaleMode::Sharp4x;
  bool cur_glyph_active_ = false;
  bool cur_text_active_ = false;
  std::uint64_t text_epoch_ = 1;

  std::array<std::uint64_t, kTileCount> seen_src_vram_gen_{};
  std::array<std::uint64_t, kTileCount> seen_src_glyph_tile_gen_{};
  std::uint64_t seen_src_palette_gen_ = 0;
  std::uint64_t seen_src_glyph_gen_ = 0;
  std::array<std::uint64_t, kTileCount> seen_src_text_gen_{};

  std::array<std::uint64_t, kTileCount> master_vram_tile_gen_{};
  std::uint64_t master_palette_gen_ = 0;
  std::array<std::uint64_t, kTileCount> master_glyph_tile_gen_{};
  std::uint64_t master_glyph_gen_ = 0;
  std::array<std::uint64_t, kTileCount> master_text_tile_gen_{};
  std::array<std::uint64_t, kTileCount> master_compose_tile_gen_{};
  std::uint64_t master_full_recompose_gen_ = 0;

  ThreadPool* pool_ = nullptr;
};

}  // namespace pal
