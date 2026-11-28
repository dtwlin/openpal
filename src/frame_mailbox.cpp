#include "frame_mailbox.h"

#include <algorithm>
#include <cstring>

#include "util/thread_pool.h"

namespace pal {

FrameMailbox::FrameMailbox() = default;

UpscaleDirtyRect FrameMailbox::tile_output_rect(int tile, int scale, int w,
                                                int h) {
  UpscaleDirtyRect r{};
  if (tile < 0 || tile >= kTileCount || scale <= 0) {
    return r;
  }
  const int block = kTileSize * scale;
  const int x0 = (tile % kTilesX) * block;
  const int y0 = (tile / kTilesX) * block;
  const int x1 = std::min(w, x0 + block);
  const int y1 = std::min(h, y0 + block);
  if (x0 >= x1 || y0 >= y1) {
    return r;
  }
  r.has_changes = true;
  r.x = x0;
  r.y = y0;
  r.w = x1 - x0;
  r.h = y1 - y0;
  return r;
}

std::uint64_t FrameMailbox::changed_rects(const Slot& slot,
                                          std::uint64_t since_gen,
                                          std::vector<UpscaleDirtyRect>& out) {
  if (slot.w <= 0 || slot.h <= 0 || slot.scale <= 0) {
    out.clear();
    return 0;
  }
  const int block = kTileSize * slot.scale;
  const int tiles_x = std::min(kTilesX, (slot.w + block - 1) / block);
  const int tiles_y = std::min(kTilesY, (slot.h + block - 1) / block);
  return merge_changed_tile_rects_no_halo(slot.tile_gen, since_gen, tiles_x,
                                          tiles_y, block, slot.w, slot.h, out);
}

void FrameMailbox::mark_dirty_tiles(std::span<const UpscaleDirtyRect> dirty,
                                    int scale, int w, int h) {
  const int block = kTileSize * scale;
  if (block <= 0 || w <= 0 || h <= 0) {
    return;
  }
  const int max_w = std::min(w, kTilesX * block);
  const int max_h = std::min(h, kTilesY * block);
  for (const UpscaleDirtyRect& r : dirty) {
    if (!r.has_changes || r.w <= 0 || r.h <= 0) {
      continue;
    }
    const std::int64_t rx1 = static_cast<std::int64_t>(r.x) + r.w;
    const std::int64_t ry1 = static_cast<std::int64_t>(r.y) + r.h;
    if (r.x >= max_w || r.y >= max_h || rx1 <= 0 || ry1 <= 0) {
      continue;
    }
    const int x0 = std::max(0, r.x);
    const int y0 = std::max(0, r.y);
    const int x1 = static_cast<int>(std::min<std::int64_t>(rx1, max_w));
    const int y1 = static_cast<int>(std::min<std::int64_t>(ry1, max_h));
    if (x0 >= x1 || y0 >= y1) {
      continue;
    }
    const int tx0 = x0 / block;
    const int ty0 = y0 / block;
    const int tx1 = std::min(kTilesX - 1, (x1 - 1) / block);
    const int ty1 = std::min(kTilesY - 1, (y1 - 1) / block);
    if (tx0 > tx1 || ty0 > ty1) {
      continue;
    }
    for (int ty = ty0; ty <= ty1; ++ty) {
      std::fill(master_tile_gen_.begin() + ty * kTilesX + tx0,
                master_tile_gen_.begin() + ty * kTilesX + tx1 + 1, gen_);
    }
  }
}

void FrameMailbox::copy_tiles(Slot& slot, const std::uint32_t* src) {
  const int block = kTileSize * slot.scale;
  const int tiles_x = std::min(kTilesX, (slot.w + block - 1) / block);
  const int tiles_y = std::min(kTilesY, (slot.h + block - 1) / block);

  int first_dirty_ty = tiles_y;
  int last_dirty_ty = -1;
  int dirty_tiles = 0;
  for (int ty = 0; ty < tiles_y; ++ty) {
    const std::uint64_t* master = master_tile_gen_.data() + ty * kTilesX;
    const std::uint64_t* have = slot.tile_gen.data() + ty * kTilesX;
    int row_dirty = 0;
    for (int tx = 0; tx < tiles_x; ++tx) {
      if (master[tx] > have[tx]) {
        ++row_dirty;
      }
    }
    if (row_dirty > 0) {
      if (ty < first_dirty_ty) first_dirty_ty = ty;
      last_dirty_ty = ty;
      dirty_tiles += row_dirty;
    }
  }
  if (dirty_tiles == 0) {
    return;
  }

  const auto stride = static_cast<std::size_t>(slot.w);
  std::uint32_t* const dst = slot.argb.data();
  auto copy_rows = [&](int ty_begin, int ty_end) {
    for (int ty = ty_begin; ty < ty_end; ++ty) {
      const std::uint64_t* master = master_tile_gen_.data() + ty * kTilesX;
      const std::uint64_t* have = slot.tile_gen.data() + ty * kTilesX;
      const int y0 = ty * block;
      const int y1 = std::min(slot.h, y0 + block);
      int tx = 0;
      while (tx < tiles_x) {
        if (master[tx] <= have[tx]) {
          ++tx;
          continue;
        }
        const int tx0 = tx;
        while (tx < tiles_x && master[tx] > have[tx]) {
          ++tx;
        }
        const auto x0 = static_cast<std::size_t>(tx0 * block);
        const auto x1 = static_cast<std::size_t>(std::min(slot.w, tx * block));
        if (x0 == 0u && x1 == stride) {
          const std::size_t off = static_cast<std::size_t>(y0) * stride;
          std::memcpy(dst + off, src + off,
                      static_cast<std::size_t>(y1 - y0) * stride *
                          sizeof(std::uint32_t));
        } else {
          const std::size_t n = x1 - x0;
          for (int y = y0; y < y1; ++y) {
            const std::size_t off = static_cast<std::size_t>(y) * stride + x0;
            std::memcpy(dst + off, src + off, n * sizeof(std::uint32_t));
          }
        }
      }
    }
  };

  constexpr std::size_t kMinParallelBytes = 256u * 1024u;
  const std::size_t dirty_bytes = static_cast<std::size_t>(dirty_tiles) *
                                  static_cast<std::size_t>(block) *
                                  static_cast<std::size_t>(block) *
                                  sizeof(std::uint32_t);
  const int dirty_rows = last_dirty_ty - first_dirty_ty + 1;
  if (pool_ != nullptr && pool_->size() > 1u &&
      dirty_bytes >= kMinParallelBytes && dirty_rows > 1) {
    const int workers = static_cast<int>(pool_->size());
    const int grain = std::max(1, (dirty_rows + workers - 1) / workers);
    pool_->parallel_for(first_dirty_ty, last_dirty_ty + 1, grain, copy_rows);
  } else {
    copy_rows(first_dirty_ty, last_dirty_ty + 1);
  }
}

void FrameMailbox::publish(std::span<const std::uint32_t> argb, int w, int h,
                           UpscaleMode mode,
                           std::span<const UpscaleDirtyRect> dirty,
                           const HostStatus& status,
                           const FrameProfileRow& profile) {
  if (w <= 0 || h <= 0 ||
      argb.size() < static_cast<std::size_t>(w) * static_cast<std::size_t>(h)) {
    return;
  }
  const int scale = PixelUpscaler::scale_factor_for(mode);
  ++gen_;
  if (w != cur_w_ || h != cur_h_ || mode != cur_mode_) {
    cur_w_ = w;
    cur_h_ = h;
    cur_mode_ = mode;
    master_tile_gen_.fill(gen_);
  } else {
    mark_dirty_tiles(dirty, scale, w, h);
  }

  Slot& slot = tb_.write_slot();
  if (slot.w != w || slot.h != h || slot.mode != mode) {
    slot.w = w;
    slot.h = h;
    slot.mode = mode;
    slot.scale = scale;
    slot.argb.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
    slot.tile_gen.fill(0u);
  }
  copy_tiles(slot, argb.data());
  slot.tile_gen = master_tile_gen_;
  slot.gen = gen_;
  slot.status = status;
  slot.profile = profile;

  tb_.commit_write();
}

const FrameMailbox::Slot* FrameMailbox::acquire() { return tb_.acquire(); }

const FrameMailbox::Slot* FrameMailbox::current_acquired() const noexcept {
  return tb_.current_acquired();
}

bool FrameMailbox::wait_for_fresh_until(
    std::chrono::steady_clock::time_point deadline) {
  return tb_.wait_for_fresh_until(deadline);
}

void FrameMailbox::notify_waiters() { tb_.notify_waiters(); }

}  // namespace pal
