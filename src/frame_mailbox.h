#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

#include "frame_profiler.h"
#include "host_channel.h"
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
    UpscaleMode mode = UpscaleMode::Xbr4x;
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
  static constexpr std::uint32_t kIndexMask = 3u;
  static constexpr std::uint32_t kFresh = 4u;

  void mark_dirty_tiles(std::span<const UpscaleDirtyRect> dirty, int scale,
                        int w, int h);
  void copy_tiles(Slot& slot, const std::uint32_t* src);

  std::array<Slot, 3> slots_{};
  std::atomic<std::uint32_t> state_{1u};

  std::uint32_t write_ = 0;
  std::uint64_t gen_ = 0;
  int cur_w_ = 0;
  int cur_h_ = 0;
  UpscaleMode cur_mode_ = UpscaleMode::Xbr4x;
  std::array<std::uint64_t, kTileCount> master_tile_gen_{};
  ThreadPool* pool_ = nullptr;

  std::uint32_t read_ = 2;

  std::mutex wait_mu_;
  std::condition_variable wait_cv_;
  bool wake_ = false;
};

}  // namespace pal
