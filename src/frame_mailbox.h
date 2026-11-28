#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <vector>

#include "frame_profiler.h"
#include "host_channel.h"
#include "triple_buffer.h"
#include "upscaler.h"
#include "video.h"

namespace pal {

class ThreadPool;

class FrameMailbox {
 public:
  static constexpr int kTileSize = VgaMode13Video::kTileSize;
  static constexpr int kTilesX = VgaMode13Video::kTilesX;
  static constexpr int kTilesY = VgaMode13Video::kTilesY;
  static constexpr int kTileCount = VgaMode13Video::kTileCount;

  struct Slot {
    int w = 0;
    int h = 0;
    UpscaleMode mode = UpscaleMode::Sharp4x;
    int scale = 4;
    std::vector<std::uint32_t> argb;
    std::array<std::uint64_t, kTileCount> tile_gen{};
    std::uint64_t gen = 0;
    HostStatus status{};
    FrameProfileRow profile{};
  };

  FrameMailbox();

  FrameMailbox(const FrameMailbox&) = delete;
  FrameMailbox& operator=(const FrameMailbox&) = delete;

  void set_thread_pool(ThreadPool* pool) noexcept { pool_ = pool; }

  void publish(std::span<const std::uint32_t> argb, int w, int h,
               UpscaleMode mode, std::span<const UpscaleDirtyRect> dirty,
               const HostStatus& status, const FrameProfileRow& profile);

  std::uint64_t published_gen() const noexcept { return gen_; }

  const Slot* acquire();
  const Slot* current_acquired() const noexcept;

  bool wait_for_fresh_until(std::chrono::steady_clock::time_point deadline);
  void notify_waiters();

  static UpscaleDirtyRect tile_output_rect(int tile, int scale, int w, int h);
  static std::uint64_t changed_rects(const Slot& slot, std::uint64_t since_gen,
                                     std::vector<UpscaleDirtyRect>& out);

 private:
  void mark_dirty_tiles(std::span<const UpscaleDirtyRect> dirty, int scale,
                        int w, int h);
  void copy_tiles(Slot& slot, const std::uint32_t* src);

  TripleBufferState<Slot> tb_{};

  std::uint64_t gen_ = 0;
  int cur_w_ = 0;
  int cur_h_ = 0;
  UpscaleMode cur_mode_ = UpscaleMode::Sharp4x;
  std::array<std::uint64_t, kTileCount> master_tile_gen_{};
  ThreadPool* pool_ = nullptr;
};

}  // namespace pal
