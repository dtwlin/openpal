#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#include "upscale_types.h"
#include "video.h"

namespace pal {

// Lock-free 3-slot triple-buffer handoff with condition-variable sleep for
// single-producer (emulation thread) / single-consumer (UI/render thread)
// frame mailboxes.
template <typename Slot>
class TripleBufferState {
 public:
  TripleBufferState() = default;

  TripleBufferState(const TripleBufferState&) = delete;
  TripleBufferState& operator=(const TripleBufferState&) = delete;

  // Producer-only: slot currently owned for writing.
  Slot& write_slot() noexcept { return slots_[write_]; }

  // Producer-only: publishes the write slot and rotates to a fresh free slot.
  void commit_write() {
    write_ = state_.exchange(write_ | kFresh, std::memory_order_acq_rel) &
             kIndexMask;
    {
      std::lock_guard<std::mutex> lock(wait_mu_);
    }
    wait_cv_.notify_one();
  }

  // Consumer-only: acquires the latest published slot if fresh, else nullptr.
  const Slot* acquire() noexcept {
    if ((state_.load(std::memory_order_acquire) & kFresh) == 0u) {
      return nullptr;
    }
    read_ = state_.exchange(read_, std::memory_order_acq_rel) & kIndexMask;
    return &slots_[read_];
  }

  // Consumer-only: returns the most recently acquired slot if valid (gen > 0).
  const Slot* current_acquired() const noexcept {
    return (slots_[read_].gen > 0u) ? &slots_[read_] : nullptr;
  }

  // Consumer-only: sleeps until a fresh slot is published, notify_waiters()
  // is called, or `deadline` expires.
  bool wait_for_fresh_until(std::chrono::steady_clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(wait_mu_);
    wait_cv_.wait_until(lock, deadline, [this] {
      return wake_ || (state_.load(std::memory_order_acquire) & kFresh) != 0u;
    });
    wake_ = false;
    return (state_.load(std::memory_order_acquire) & kFresh) != 0u;
  }

  void notify_waiters() {
    {
      std::lock_guard<std::mutex> lock(wait_mu_);
      wake_ = true;
    }
    wait_cv_.notify_one();
  }

 private:
  static constexpr std::uint32_t kIndexMask = 3u;
  static constexpr std::uint32_t kFresh = 4u;

  std::array<Slot, 3> slots_{};
  std::atomic<std::uint32_t> state_{1u};
  std::uint32_t write_ = 0u;
  std::uint32_t read_ = 2u;

  std::mutex wait_mu_;
  std::condition_variable wait_cv_;
  bool wake_ = false;
};

// Merges dirty tiles (`tile_gen[t] > since_gen`) on a `kTilesX x kTilesY` grid
// into maximal horizontally- and vertically-merged disjoint rectangles without
// halo expansion. Returns total covered pixels.
inline std::uint64_t merge_changed_tile_rects_no_halo(
    const std::array<std::uint64_t, VgaMode13Video::kTileCount>& tile_gen,
    std::uint64_t since_gen, int tiles_x, int tiles_y, int tile_px, int w,
    int h, std::vector<UpscaleDirtyRect>& out) {
  out.clear();
  if (w <= 0 || h <= 0 || tile_px <= 0 || tiles_x <= 0 || tiles_y <= 0) {
    return 0;
  }
  constexpr int kTilesX = VgaMode13Video::kTilesX;
  constexpr int kTilesY = VgaMode13Video::kTilesY;
  const int tx_lim = std::min(kTilesX, tiles_x);
  const int ty_lim = std::min(kTilesY, tiles_y);

  std::array<std::size_t, kTilesX> above{};
  std::array<std::size_t, kTilesX> current{};
  std::size_t n_above = 0;
  std::uint64_t covered = 0;
  for (int ty = 0; ty < ty_lim; ++ty) {
    const std::uint64_t* row = tile_gen.data() + ty * kTilesX;
    const int y0 = ty * tile_px;
    const int y1 = std::min(h, y0 + tile_px);
    if (y0 >= y1) {
      break;
    }
    std::size_t n_current = 0;
    std::size_t ai = 0;
    int tx = 0;
    while (tx < tx_lim) {
      if (row[tx] <= since_gen) {
        ++tx;
        continue;
      }
      const int tx0 = tx;
      while (tx < tx_lim && row[tx] > since_gen) {
        ++tx;
      }
      const int x0 = tx0 * tile_px;
      const int x1 = std::min(w, tx * tile_px);
      if (x0 >= x1) {
        continue;
      }
      while (ai < n_above && out[above[ai]].x < x0) {
        ++ai;
      }
      if (ai < n_above && out[above[ai]].x == x0 &&
          out[above[ai]].w == x1 - x0 &&
          out[above[ai]].y + out[above[ai]].h == y0) {
        out[above[ai]].h += y1 - y0;
        current[n_current++] = above[ai++];
      } else {
        current[n_current++] = out.size();
        out.push_back(UpscaleDirtyRect{.has_changes = true,
                                       .resized = false,
                                       .x = x0,
                                       .y = y0,
                                       .w = x1 - x0,
                                       .h = y1 - y0});
      }
      covered += static_cast<std::uint64_t>(x1 - x0) *
                 static_cast<std::uint64_t>(y1 - y0);
    }
    above = current;
    n_above = n_current;
  }
  return covered;
}

}  // namespace pal
