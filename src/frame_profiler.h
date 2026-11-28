#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>

namespace pal {

// One `--profile-frames` TSV row.
//
// Headless: one row per presented frame, `frame` = presented frame index.
// Interactive (emulation thread): one row per published frame the main
// thread acquired. `frame` is the emulator frame index, so gaps mark frames
// superseded before the main thread picked them up (their changes are still
// uploaded). `guest_instrs` .. `composite_ms` and `dirty_tiles` are that
// frame's emulation-thread values; `upload_ms`, `present_ms` and `dirty_px`
// are main-thread values, with `present_ms = 0` when nothing changed and the
// present was skipped.
struct FrameProfileRow {
  std::uint64_t frame = 0;
  std::uint64_t guest_instrs = 0;
  double run_frame_ms = 0.0;
  bool budget_capped = false;
  const char* yield_reason = "none";
  double upscale_ms = 0.0;
  double composite_ms = 0.0;
  double upload_ms = 0.0;
  double present_ms = 0.0;
  int dirty_tiles = 0;
  std::uint64_t dirty_px = 0;
};

// Per-frame timing TSV writer backed by a 64 KiB buffered C FILE*.
// Callers guard all timing work behind enabled(), so a disabled profiler
// costs one branch per stage and zero heap memory.
class FrameProfiler {
 public:
  using Clock = std::chrono::steady_clock;

  FrameProfiler() = default;
  ~FrameProfiler();

  FrameProfiler(const FrameProfiler&) = delete;
  FrameProfiler& operator=(const FrameProfiler&) = delete;

  static double ms_between(Clock::time_point a, Clock::time_point b) noexcept {
    return std::chrono::duration<double, std::milli>(b - a).count();
  }

  // Opens `path` for writing and emits the header row.
  bool open(const std::filesystem::path& path);

  bool enabled() const noexcept { return fp_ != nullptr; }

  void write(const FrameProfileRow& r);

  void flush();

  void close() noexcept;

 private:
  std::unique_ptr<char[]> buf_;
  std::FILE* fp_ = nullptr;
};

}  // namespace pal
