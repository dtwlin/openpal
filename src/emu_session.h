#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <functional>
#include <span>
#include <thread>
#include <vector>

#include "host_channel.h"
#include "palette_smoother.h"
#include "upscale_types.h"
#include "util/function_ref.h"

namespace pal {

class FrameMailbox;
struct FrameProfileRow;
class GpuFrameMailbox;
class MixedAudio;
class PixelUpscaler;
class X86Machine;

void discard_buffered_audio(MixedAudio& audio);

class EmuSession {
 public:
  struct LoopOptions {
    double guest_budget_sec = 0.012;
    bool drain_audio = false;
    bool profiling = false;
  };

  static constexpr double kFrameSec = 1.0 / 60.0;
  static constexpr double kMinFrameSec = 1.0 / 240.0;
  static constexpr double kMaxFrameSec = 0.050;

  EmuSession(X86Machine& machine, PixelUpscaler& upscaler);

  EmuSession(const EmuSession&) = delete;
  EmuSession& operator=(const EmuSession&) = delete;

  void apply(const HostCmd& cmd);
  bool quit_requested() const noexcept { return quit_; }
  bool drain_audio() const noexcept { return drain_audio_; }
  bool paused() const noexcept { return paused_; }
  void set_smooth_fade(bool enabled);
  bool smooth_fade_enabled() const noexcept {
    return palette_smoother_.enabled();
  }

  void run_guest_frame(double dt_sec, double budget_sec, FrameProfileRow* row);
  void produce_frame(bool& force_full, FrameProfileRow* row);
  void produce_gpu_frame(bool& force_full, GpuFrameMailbox& mailbox,
                         FrameProfileRow* row);
  std::span<const UpscaleDirtyRect> frame_rects() const noexcept {
    return frame_rects_;
  }

  HostStatus status() const;

  void run_loop(FrameMailbox& mailbox, HostCommandQueue& cmds,
                const LoopOptions& opts);
  void run_loop(FrameMailbox& mailbox, HostCommandQueue& cmds,
                const LoopOptions& opts, const std::atomic<bool>& stop);

  void run_gpu_loop(GpuFrameMailbox& mailbox, HostCommandQueue& cmds,
                    const LoopOptions& opts);
  void run_gpu_loop(GpuFrameMailbox& mailbox, HostCommandQueue& cmds,
                    const LoopOptions& opts, const std::atomic<bool>& stop);

 private:
  void run_loop_impl(HostCommandQueue& cmds, const LoopOptions& opts,
                     const std::atomic<bool>& stop,
                     FunctionRef<void(bool&, FrameProfileRow*)> publish_frame);

  X86Machine& machine_;
  PixelUpscaler& upscaler_;
  bool drain_audio_ = false;
  bool paused_ = false;
  bool quit_ = false;
  PaletteSmoother palette_smoother_{};
  PaletteSmoother::Palette smoothed_pal_{};
  double smooth_clock_sec_ = 0.0;
  std::vector<UpscaleDirtyRect> frame_rects_;
};

class EmuThread {
 public:
  using Body = std::function<void(const std::atomic<bool>& stop)>;

  EmuThread() = default;
  ~EmuThread();

  EmuThread(const EmuThread&) = delete;
  EmuThread& operator=(const EmuThread&) = delete;

  void start(EmuSession& session, FrameMailbox& mailbox, HostCommandQueue& cmds,
             const EmuSession::LoopOptions& opts);
  void start(EmuSession& session, GpuFrameMailbox& mailbox,
             HostCommandQueue& cmds, const EmuSession::LoopOptions& opts);
  void start(Body body, FrameMailbox& mailbox);
  void start(Body body, GpuFrameMailbox& mailbox);
  bool running() const { return thread_.joinable(); }
  bool finished() const { return finished_.load(std::memory_order_acquire); }
  void shutdown() noexcept;
  void stop();

 private:
  template <typename MailboxT>
  void start_with_mailbox(Body body, MailboxT& mailbox);

  std::thread thread_;
  std::atomic<bool> stop_requested_{false};
  std::atomic<bool> finished_{false};
  std::exception_ptr error_;
};

}  // namespace pal
