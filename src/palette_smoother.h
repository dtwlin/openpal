#pragma once

#include <array>
#include <cstdint>

namespace pal {

// Pure temporal 24-bit VGA palette crossfader.
//
// Smoothly interpolates stepped 6-bit DOS VGA DAC fade ramps (~10–18 Hz) into
// continuous 24-bit RGB transitions at native display refresh rate (60–144+ Hz
// on OpenGL 3.3 Core; 60 Hz on CPU fallback and `--hd-font` mode) while
// snapping immediately on hard scene cuts, instant flashes, turbo fast-forward,
// and `[0xF0..0xFF]` water/sparkle palette cycling.
class PaletteSmoother {
 public:
  using Palette = std::array<std::uint32_t, 256>;

  static constexpr int kSceneCutTileThreshold = 130;
  static constexpr int kMaxCycleEntries = 24;
  static constexpr int kCycleRangeStart = 0xF0;
  static constexpr int kMaxFadeStepDelta = 64;
  static constexpr int kHardCutDelta = 24;
  static constexpr int kTurboSnapSpeed = 16;

  static constexpr double kDefaultStepSec = 0.055;
  static constexpr double kMinMeasuredStepSec = 0.014;
  static constexpr double kMaxMeasuredStepSec = 0.200;
  static constexpr double kCadenceResetSec = 0.250;
  static constexpr double kMinCadenceSec = 0.020;
  static constexpr double kMaxCadenceSec = 0.140;
  static constexpr double kMinDurationSec = 0.016;
  static constexpr double kMaxDurationSec = 0.120;

  void set_enabled(bool enabled) noexcept;
  bool enabled() const noexcept { return enabled_; }

  void reset() noexcept;

  bool initialized() const noexcept { return initialized_; }
  bool is_animating() const noexcept { return enabled_ && animating_; }
  double step_cadence_sec() const noexcept { return step_cadence_ema_sec_; }
  const Palette& displayed_palette() const noexcept { return displayed_argb_; }
  const Palette& target_palette() const noexcept { return target_guest_; }

  // Observes the latest latched guest palette and VRAM tile-diff count.
  void on_guest_frame(const Palette& guest_pal, std::uint64_t palette_gen,
                      int vram_changed_tiles, double now_sec,
                      int speed_multiplier = 1) noexcept;

  // Samples the interpolated 24-bit palette at `now_sec` into `out_argb`.
  // Returns true if `out_argb` changed compared to its incoming contents.
  bool sample(double now_sec, Palette& out_argb) noexcept;

 private:
  static bool is_all_black(const Palette& pal) noexcept;
  void snap_to(const Palette& pal, std::uint64_t gen, double now_sec) noexcept;
  void evaluate_at(double now_sec) noexcept;

  bool enabled_ = true;
  bool initialized_ = false;
  bool animating_ = false;
  bool target_is_all_black_ = false;
  bool has_fade_step_ = false;

  std::uint64_t last_guest_gen_ = 0u;
  double last_fade_step_time_sec_ = 0.0;
  double start_time_sec_ = 0.0;
  double last_eval_time_sec_ = 0.0;
  double duration_sec_ = 0.0;
  double step_cadence_ema_sec_ = kDefaultStepSec;

  Palette target_guest_{};
  Palette from_argb_{};
  Palette displayed_argb_{};
};

}  // namespace pal
