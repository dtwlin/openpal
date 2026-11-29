#include "palette_smoother.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace pal {

void PaletteSmoother::set_enabled(bool enabled) noexcept {
  if (enabled_ == enabled) {
    return;
  }
  enabled_ = enabled;
  if (!enabled_ && initialized_) {
    displayed_argb_ = target_guest_;
    from_argb_ = target_guest_;
    animating_ = false;
    has_fade_step_ = false;
  }
}

void PaletteSmoother::reset() noexcept {
  initialized_ = false;
  animating_ = false;
  target_is_all_black_ = false;
  has_fade_step_ = false;
  last_guest_gen_ = 0u;
  last_fade_step_time_sec_ = 0.0;
  start_time_sec_ = 0.0;
  last_eval_time_sec_ = 0.0;
  duration_sec_ = 0.0;
  step_cadence_ema_sec_ = kDefaultStepSec;
  target_guest_.fill(0xFF000000u);
  from_argb_.fill(0xFF000000u);
  displayed_argb_.fill(0xFF000000u);
}

bool PaletteSmoother::is_all_black(const Palette& pal) noexcept {
  for (std::uint32_t c : pal) {
    if ((c & 0x00FFFFFFu) != 0u) {
      return false;
    }
  }
  return true;
}

void PaletteSmoother::snap_to(const Palette& pal, std::uint64_t gen,
                              double now_sec) noexcept {
  const double safe_now =
      std::isfinite(now_sec) ? now_sec : last_eval_time_sec_;
  initialized_ = true;
  animating_ = false;
  has_fade_step_ = false;
  target_is_all_black_ = is_all_black(pal);
  last_guest_gen_ = gen;
  start_time_sec_ = safe_now;
  last_eval_time_sec_ = safe_now;
  duration_sec_ = 0.0;
  target_guest_ = pal;
  from_argb_ = pal;
  displayed_argb_ = pal;
}

void PaletteSmoother::evaluate_at(double now_sec) noexcept {
  if (!animating_ || !std::isfinite(now_sec)) {
    return;
  }
  const double eval_sec = std::max(now_sec, last_eval_time_sec_);
  last_eval_time_sec_ = eval_sec;
  const double elapsed = std::max(0.0, eval_sec - start_time_sec_);
  if (duration_sec_ <= 1e-6 || elapsed >= duration_sec_) {
    displayed_argb_ = target_guest_;
    animating_ = false;
    return;
  }
  const double t = std::clamp(elapsed / duration_sec_, 0.0, 1.0);
  const auto w = static_cast<std::uint32_t>(
      std::clamp<long>(std::lround(t * 256.0), 0L, 256L));
  const std::uint32_t inv_w = 256u - w;

  for (std::size_t i = 0; i < displayed_argb_.size(); ++i) {
    const std::uint32_t a = from_argb_[i];
    const std::uint32_t b = target_guest_[i];
    if (a == b) {
      displayed_argb_[i] = b;
      continue;
    }
    const std::uint32_t ar = (a >> 16) & 0xFFu;
    const std::uint32_t ag = (a >> 8) & 0xFFu;
    const std::uint32_t ab = a & 0xFFu;
    const std::uint32_t br = (b >> 16) & 0xFFu;
    const std::uint32_t bg = (b >> 8) & 0xFFu;
    const std::uint32_t bb = b & 0xFFu;
    const std::uint32_t r = (ar * inv_w + br * w + 128u) >> 8;
    const std::uint32_t g = (ag * inv_w + bg * w + 128u) >> 8;
    const std::uint32_t bl = (ab * inv_w + bb * w + 128u) >> 8;
    displayed_argb_[i] = 0xFF000000u | (r << 16) | (g << 8) | bl;
  }
}

void PaletteSmoother::on_guest_frame(const Palette& guest_pal,
                                     std::uint64_t palette_gen,
                                     int vram_changed_tiles, double now_sec,
                                     int speed_multiplier) noexcept {
  if (!enabled_ || !initialized_ || !std::isfinite(now_sec)) {
    snap_to(guest_pal, palette_gen, now_sec);
    return;
  }

  if (palette_gen == last_guest_gen_ || guest_pal == target_guest_) {
    last_guest_gen_ = palette_gen;
    if (animating_ && target_is_all_black_ &&
        vram_changed_tiles >= kSceneCutTileThreshold) {
      snap_to(target_guest_, palette_gen, now_sec);
    }
    return;
  }

  evaluate_at(now_sec);

  int changed_count = 0;
  bool only_cycle_range = true;
  int max_channel_delta = 0;
  for (int i = 0; i < 256; ++i) {
    const std::uint32_t prev = target_guest_[static_cast<std::size_t>(i)];
    const std::uint32_t cur = guest_pal[static_cast<std::size_t>(i)];
    if (prev == cur) {
      continue;
    }
    ++changed_count;
    if (i < kCycleRangeStart) {
      only_cycle_range = false;
    }
    const int dr = std::abs(static_cast<int>((cur >> 16) & 0xFFu) -
                            static_cast<int>((prev >> 16) & 0xFFu));
    const int dg = std::abs(static_cast<int>((cur >> 8) & 0xFFu) -
                            static_cast<int>((prev >> 8) & 0xFFu));
    const int db = std::abs(static_cast<int>(cur & 0xFFu) -
                            static_cast<int>(prev & 0xFFu));
    max_channel_delta = std::max(max_channel_delta, std::max({dr, dg, db}));
  }

  const double dt_step =
      has_fade_step_ ? (now_sec - last_fade_step_time_sec_) : -1.0;
  const bool recently_fading =
      has_fade_step_ && dt_step >= 0.0 && dt_step <= kCadenceResetSec;

  const bool guest_black = is_all_black(guest_pal);
  const bool is_cycle_only =
      only_cycle_range && changed_count <= kMaxCycleEntries;
  const bool is_hard_vram_cut =
      vram_changed_tiles >= kSceneCutTileThreshold &&
      (guest_black || (!recently_fading && max_channel_delta > kHardCutDelta));

  if (speed_multiplier >= kTurboSnapSpeed ||
      max_channel_delta > kMaxFadeStepDelta || is_hard_vram_cut) {
    snap_to(guest_pal, palette_gen, now_sec);
    return;
  }

  if (is_cycle_only) {
    if (!animating_) {
      snap_to(guest_pal, palette_gen, now_sec);
      return;
    }
    for (int i = kCycleRangeStart; i < 256; ++i) {
      const auto idx = static_cast<std::size_t>(i);
      from_argb_[idx] = guest_pal[idx];
      target_guest_[idx] = guest_pal[idx];
      displayed_argb_[idx] = guest_pal[idx];
    }
    target_is_all_black_ = guest_black;
    last_guest_gen_ = palette_gen;
    animating_ = (from_argb_ != target_guest_);
    return;
  }

  const double eff_speed = static_cast<double>(std::max(1, speed_multiplier));
  if (!recently_fading) {
    step_cadence_ema_sec_ = kDefaultStepSec;
  } else {
    const double dt_norm = dt_step * eff_speed;
    if (dt_norm >= kMinMeasuredStepSec && dt_norm <= kMaxMeasuredStepSec) {
      step_cadence_ema_sec_ =
          std::clamp(0.7 * step_cadence_ema_sec_ + 0.3 * dt_norm,
                     kMinCadenceSec, kMaxCadenceSec);
    }
  }

  has_fade_step_ = true;
  last_fade_step_time_sec_ = now_sec;
  from_argb_ = displayed_argb_;
  target_guest_ = guest_pal;
  target_is_all_black_ = guest_black;
  last_guest_gen_ = palette_gen;
  start_time_sec_ = now_sec;
  last_eval_time_sec_ = now_sec;
  duration_sec_ = std::clamp(step_cadence_ema_sec_ / eff_speed, kMinDurationSec,
                             kMaxDurationSec);
  animating_ = (from_argb_ != target_guest_);
}

bool PaletteSmoother::sample(double now_sec, Palette& out_argb) noexcept {
  if (!initialized_) {
    return false;
  }
  if (animating_) {
    evaluate_at(now_sec);
  }
  const bool changed = (out_argb != displayed_argb_);
  out_argb = displayed_argb_;
  return changed;
}

}  // namespace pal
