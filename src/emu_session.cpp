#include "emu_session.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace pal {

void discard_buffered_audio(MixedAudio& audio) {
  audio.set_output_enabled(false);
}

EmuSession::EmuSession(X86Machine& machine, PixelUpscaler& upscaler)
    : machine_(machine), upscaler_(upscaler) {}

void EmuSession::apply(const HostCmd& cmd) {
  switch (cmd.type) {
    case HostCmdType::KeyScancode:
      machine_.inject_key_scancode(static_cast<std::uint8_t>(cmd.a & 0x7Fu),
                                   cmd.b != 0);
      return;
    case HostCmdType::ReleaseAllKeys:
      machine_.release_all_keys();
      return;
    case HostCmdType::MousePos:
      machine_.mouse().set_screen_position(cmd.a, cmd.b);
      return;
    case HostCmdType::MouseButton:
      machine_.mouse().set_button(cmd.a, cmd.b != 0);
      return;
    case HostCmdType::SetTurbo:
      machine_.set_turbo_held(cmd.a != 0);
      return;
    case HostCmdType::CycleSpeed:
      machine_.cycle_base_speed_multiplier();
      return;
    case HostCmdType::MarkAllDirty:
      machine_.video().mark_all_dirty();
      return;
    case HostCmdType::CycleScale:
      upscaler_.cycle_mode();
      return;
    case HostCmdType::SetScale:
      upscaler_.set_mode(static_cast<UpscaleMode>(
          std::clamp(cmd.a, static_cast<int>(UpscaleMode::Nearest),
                     static_cast<int>(UpscaleMode::Xbr4x))));
      return;
    case HostCmdType::SetDrainAudio:
      drain_audio_ = (cmd.a != 0);
      machine_.audio().set_output_enabled(!drain_audio_);
      return;
    case HostCmdType::Quit:
      quit_ = true;
      return;
  }
}

void EmuSession::run_guest_frame(double dt_sec, double budget_sec,
                                 FrameProfileRow* row) {
  if (row == nullptr) {
    machine_.run_frame(dt_sec, budget_sec);
    return;
  }
  const auto t0 = FrameProfiler::Clock::now();
  machine_.run_frame(dt_sec, budget_sec);
  row->run_frame_ms = FrameProfiler::ms_between(t0, FrameProfiler::Clock::now());
  const GuestFrameStats& gs = machine_.last_frame_stats();
  row->guest_instrs = gs.guest_instrs;
  row->budget_capped = (gs.yield_reason == GuestYieldReason::Budget);
  row->yield_reason = guest_yield_reason_name(gs.yield_reason);
}

void EmuSession::produce_frame(bool& force_full, FrameProfileRow* row) {
  FrameProfiler::Clock::time_point t0;
  if (row != nullptr) {
    t0 = FrameProfiler::Clock::now();
  }
  upscaler_.upscale_from_video(machine_.video(), &machine_.glyph_layer(),
                               force_full);
  force_full = false;
  normalize_dirty_rects(upscaler_.dirty_rects(), upscaler_.output_width(),
                        upscaler_.output_height(), frame_rects_);
  if (row != nullptr) {
    row->upscale_ms = FrameProfiler::ms_between(t0, FrameProfiler::Clock::now());
    row->composite_ms = 0.0;
    row->dirty_tiles = upscaler_.last_dirty_tile_count();
  }
}

void EmuSession::produce_gpu_frame(bool& force_full, GpuFrameMailbox& mailbox,
                                   FrameProfileRow* row) {
  std::array<std::uint8_t, VgaMode13Video::kTileCount> dirty{};
  bool pal_changed = false;
  machine_.video().consume_dirty_tiles(dirty, pal_changed);
  int dirty_count = 0;
  if (force_full || pal_changed) {
    dirty_count = VgaMode13Video::kTileCount;
  } else {
    for (std::uint8_t v : dirty) {
      if (v != 0u) {
        ++dirty_count;
      }
    }
  }
  if (row != nullptr) {
    row->upscale_ms = 0.0;
    row->composite_ms = 0.0;
    row->dirty_tiles = dirty_count;
  }

  const VgaMode13Video& vid = machine_.video();
  const GlyphLayer4x& gl = machine_.glyph_layer();
  const GpuVideoInput gpu_vid{
      .src_w = VgaMode13Video::kWidth,
      .src_h = VgaMode13Video::kHeight,
      .mode = upscaler_.mode(),
      .vram = vid.latched_vram().data(),
      .vram_tile_gen = vid.latched_vram_tile_gen().data(),
      .palette_argb = &vid.latched_palette_argb(),
      .palette_gen = vid.palette_generation(),
      .glyph_tiles = vid.latched_glyph_tiles().data(),
      .glyph_tile_gen = vid.latched_glyph_tile_gen().data(),
      .glyph_gen = vid.latched_glyph_generation(),
  };
  const GpuTextInput gpu_txt{
      .active = gl.has_active_glyphs(),
      .text_4x_argb = gl.latched_argb().data(),
      .text_tile_gen = gl.latched_tile_gen().data(),
      .text_gen = gl.generation(),
  };
  mailbox.publish(gpu_vid, gpu_txt, force_full, status(),
                  row != nullptr ? *row : FrameProfileRow{});
  force_full = false;
}

HostStatus EmuSession::status() const {
  return HostStatus{
      .mode = upscaler_.mode(),
      .speed_multiplier = machine_.effective_speed_multiplier(),
      .exited = machine_.exited(),
      .active_w = VgaMode13Video::kWidth,
      .active_h = VgaMode13Video::kHeight,
  };
}

void EmuSession::run_loop(FrameMailbox& mailbox, HostCommandQueue& cmds,
                          const LoopOptions& opts) {
  const std::atomic<bool> never_stop{false};
  run_loop(mailbox, cmds, opts, never_stop);
}

void EmuSession::run_loop(FrameMailbox& mailbox, HostCommandQueue& cmds,
                          const LoopOptions& opts,
                          const std::atomic<bool>& stop) {
  using Clock = std::chrono::steady_clock;
  const auto tick = std::chrono::duration_cast<Clock::duration>(
      std::chrono::duration<double>(kFrameSec));
  const auto min_frame = std::chrono::duration_cast<Clock::duration>(
      std::chrono::duration<double>(kMinFrameSec));
  bool force_full = true;
  drain_audio_ = opts.drain_audio;
  if (drain_audio_) {
    discard_buffered_audio(machine_.audio());
  }
  std::vector<HostCmd> batch;
  auto prev = Clock::now();
  auto next_tick = prev + tick;

  while (true) {
    const auto start = Clock::now();
    const double dt = std::clamp(
        std::chrono::duration<double>(start - prev).count(), kMinFrameSec,
        kMaxFrameSec);
    prev = start;

    cmds.drain(batch);
    for (const HostCmd& cmd : batch) {
      apply(cmd);
    }
    if (stop.load(std::memory_order_acquire)) {
      quit_ = true;
    }
    if (quit_) {
      machine_.cheats().restore_noclip(machine_.guest_ram(),
                                       X86Machine::kGuestRamBytes);
      return;
    }

    FrameProfileRow row{};
    FrameProfileRow* const row_ptr = opts.profiling ? &row : nullptr;
    run_guest_frame(dt, opts.guest_budget_sec, row_ptr);
    produce_frame(force_full, row_ptr);
    mailbox.publish(upscaler_.output_argb(), upscaler_.output_width(),
                    upscaler_.output_height(), upscaler_.mode(), frame_rects_,
                    status(), row);
    if (machine_.exited()) {
      machine_.cheats().restore_noclip(machine_.guest_ram(),
                                       X86Machine::kGuestRamBytes);
      return;
    }

    const auto now = Clock::now();
    if (machine_.effective_speed_multiplier() > 1) {
      std::this_thread::sleep_until(start + min_frame);
      next_tick = Clock::now() + tick;
      continue;
    }
    if (now < next_tick) {
      std::this_thread::sleep_until(next_tick);
    }
    next_tick += tick;
    if (next_tick < now) {
      next_tick = now + tick;
    }
  }
}

void EmuSession::run_gpu_loop(GpuFrameMailbox& mailbox, HostCommandQueue& cmds,
                              const LoopOptions& opts) {
  const std::atomic<bool> never_stop{false};
  run_gpu_loop(mailbox, cmds, opts, never_stop);
}

void EmuSession::run_gpu_loop(GpuFrameMailbox& mailbox, HostCommandQueue& cmds,
                              const LoopOptions& opts,
                              const std::atomic<bool>& stop) {
  using Clock = std::chrono::steady_clock;
  const auto tick = std::chrono::duration_cast<Clock::duration>(
      std::chrono::duration<double>(kFrameSec));
  const auto min_frame = std::chrono::duration_cast<Clock::duration>(
      std::chrono::duration<double>(kMinFrameSec));
  bool force_full = true;
  drain_audio_ = opts.drain_audio;
  if (drain_audio_) {
    discard_buffered_audio(machine_.audio());
  }
  std::vector<HostCmd> batch;
  auto prev = Clock::now();
  auto next_tick = prev + tick;

  while (true) {
    const auto start = Clock::now();
    const double dt = std::clamp(
        std::chrono::duration<double>(start - prev).count(), kMinFrameSec,
        kMaxFrameSec);
    prev = start;

    cmds.drain(batch);
    for (const HostCmd& cmd : batch) {
      apply(cmd);
    }
    if (stop.load(std::memory_order_acquire)) {
      quit_ = true;
    }
    if (quit_) {
      machine_.cheats().restore_noclip(machine_.guest_ram(),
                                       X86Machine::kGuestRamBytes);
      return;
    }

    FrameProfileRow row{};
    FrameProfileRow* const row_ptr = opts.profiling ? &row : nullptr;
    run_guest_frame(dt, opts.guest_budget_sec, row_ptr);
    produce_gpu_frame(force_full, mailbox, row_ptr);
    if (machine_.exited()) {
      machine_.cheats().restore_noclip(machine_.guest_ram(),
                                       X86Machine::kGuestRamBytes);
      return;
    }

    const auto now = Clock::now();
    if (machine_.effective_speed_multiplier() > 1) {
      std::this_thread::sleep_until(start + min_frame);
      next_tick = Clock::now() + tick;
      continue;
    }
    if (now < next_tick) {
      std::this_thread::sleep_until(next_tick);
    }
    next_tick += tick;
    if (next_tick < now) {
      next_tick = now + tick;
    }
  }
}

EmuThread::~EmuThread() { shutdown(); }

void EmuThread::start(EmuSession& session, FrameMailbox& mailbox,
                      HostCommandQueue& cmds,
                      const EmuSession::LoopOptions& opts) {
  start(
      [&session, &mailbox, &cmds, opts](const std::atomic<bool>& stop) {
        session.run_loop(mailbox, cmds, opts, stop);
      },
      mailbox);
}

void EmuThread::start(EmuSession& session, GpuFrameMailbox& mailbox,
                      HostCommandQueue& cmds,
                      const EmuSession::LoopOptions& opts) {
  start(
      [&session, &mailbox, &cmds, opts](const std::atomic<bool>& stop) {
        session.run_gpu_loop(mailbox, cmds, opts, stop);
      },
      mailbox);
}

void EmuThread::start(Body body, FrameMailbox& mailbox) {
  shutdown();
  stop_requested_.store(false, std::memory_order_release);
  finished_.store(false, std::memory_order_release);
  error_ = nullptr;
  thread_ = std::thread([this, body = std::move(body), &mailbox] {
    try {
      body(stop_requested_);
    } catch (...) {
      error_ = std::current_exception();
    }
    finished_.store(true, std::memory_order_release);
    mailbox.notify_waiters();
  });
}

void EmuThread::start(Body body, GpuFrameMailbox& mailbox) {
  shutdown();
  stop_requested_.store(false, std::memory_order_release);
  finished_.store(false, std::memory_order_release);
  error_ = nullptr;
  thread_ = std::thread([this, body = std::move(body), &mailbox] {
    try {
      body(stop_requested_);
    } catch (...) {
      error_ = std::current_exception();
    }
    finished_.store(true, std::memory_order_release);
    mailbox.notify_waiters();
  });
}

void EmuThread::shutdown() noexcept {
  if (thread_.joinable()) {
    stop_requested_.store(true, std::memory_order_release);
    thread_.join();
  }
}

void EmuThread::stop() {
  shutdown();
  if (error_) {
    std::rethrow_exception(std::exchange(error_, nullptr));
  }
}

}  // namespace pal
