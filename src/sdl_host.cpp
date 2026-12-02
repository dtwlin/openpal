#include "sdl_host.h"

#include <SDL2/SDL.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

#include "gpu/gl_renderer.h"
#include "util/string_util.h"
#include "util/thread_pool.h"

namespace pal {
namespace {

MachineConfig make_machine_config(const HostOptions& opts) {
  MachineConfig cfg;
  cfg.game_dir = opts.game_dir;
  cfg.save_dir = opts.save_dir;
  cfg.embedded_vfs = opts.embedded_vfs;
  cfg.load_save_spec = opts.load_save_spec;
  cfg.exe_name = opts.exe_name;
  cfg.skip_intro = opts.skip_intro;
  cfg.mouse_warp = opts.mouse_warp;
  cfg.font_scale_mode = opts.font_scale_mode;
  cfg.music_mode = opts.music_mode;
  cfg.soundfont_path = opts.soundfont_path;
  cfg.midi_synth = opts.midi_synth;
  cfg.speed_multiplier = opts.speed_multiplier;
  cfg.music_vol = opts.music_vol;
  cfg.sfx_vol = opts.sfx_vol;
  cfg.deterministic = opts.deterministic;
  cfg.endings_mode = opts.endings_mode;
  cfg.cheats = opts.cheats;
  return cfg;
}

}  // namespace

SdlHost::SdlHost(const HostOptions& opts)
    : opts_(opts),
      pool_(std::make_unique<ThreadPool>(opts.threads)),
      machine_(make_machine_config(opts)),
      upscaler_(4),
      session_(machine_, upscaler_),
      aspect_mode_(opts.aspect_mode),
      fullscreen_(opts.fullscreen),
      host_clock_epoch_(std::chrono::steady_clock::now()) {
  gpu_palette_smoother_.set_enabled(false);
  upscaler_.set_mode(opts.upscale_mode);
  upscaler_.set_thread_pool(pool_.get());
  upscaler_.set_dirty_policy(UpscaleDirtyPolicy::TileRowSpans);
  mailbox_.set_thread_pool(pool_.get());
  gpu_mailbox_.set_thread_pool(pool_.get());
  cached_cursor_shape_ = machine_.mouse().cursor_shape();
  cached_cursor_visible_ = machine_.mouse().cursor_visible();

  if (!opts_.headless_script.empty()) {
    machine_.mouse().set_cursor_callback(
        [this](const DosCursorShape& shape, bool visible) {
          cached_cursor_shape_ = shape;
          cached_cursor_visible_ = visible;
        });
    return;
  }

  machine_.mouse().set_warp_callback([this](int dx, int dy) {
    HostEvent ev;
    ev.type = HostEvent::Type::Warp;
    ev.x = dx;
    ev.y = dy;
    event_queue_.push(std::move(ev));
  });
  machine_.mouse().set_cursor_callback(
      [this](const DosCursorShape& shape, bool visible) {
        HostEvent ev;
        ev.type = HostEvent::Type::Cursor;
        ev.shape = shape;
        ev.visible = visible;
        event_queue_.push(std::move(ev));
      });
}

SdlHost::~SdlHost() {
  emu_thread_.shutdown();
  shutdown_sdl();
}

bool SdlHost::init_sdl() {
  struct InitCleanupGuard {
    SdlHost* self = nullptr;
    bool committed = false;
    ~InitCleanupGuard() {
      if (!committed && self != nullptr) {
        self->shutdown_sdl();
      }
    }
  } guard{this, false};

  SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
  SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
  const bool headless = !opts_.headless_script.empty();
  if (headless) {
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
  }
  if (use_dummy_video_driver(headless, std::getenv("SDL_VIDEODRIVER"))) {
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "dummy");
  }

  SDL_SetMainReady();
  const std::uint32_t init_flags =
      SDL_INIT_VIDEO | SDL_INIT_TIMER |
      (headless ? 0u : static_cast<std::uint32_t>(SDL_INIT_GAMECONTROLLER));
  if (SDL_Init(init_flags) != 0) {
    if (headless) {
      SDL_SetHintWithPriority(SDL_HINT_VIDEODRIVER, "dummy", SDL_HINT_OVERRIDE);
      if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        std::cerr << "[pal] SDL video init failed: " << SDL_GetError() << "\n";
        return false;
      }
      sdl_init_subsystems_ |= (SDL_INIT_VIDEO | SDL_INIT_TIMER);
    } else if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
      std::cerr << "[pal] SDL video init failed: " << SDL_GetError() << "\n";
      return false;
    } else {
      sdl_init_subsystems_ |= (SDL_INIT_VIDEO | SDL_INIT_TIMER);
    }
  } else {
    sdl_init_subsystems_ |= init_flags;
  }

  const int scale = std::clamp(opts_.window_scale, 1, 8);
  int win_w = VgaMode13Video::kWidth * scale;
  int win_h = (aspect_mode_ == AspectMode::Crt4x3)
                  ? ((VgaMode13Video::kWidth * 3) / 4) * scale
                  : VgaMode13Video::kHeight * scale;
  if (!headless && !fullscreen_) {
    SDL_Rect usable{};
    if (SDL_GetDisplayUsableBounds(0, &usable) == 0 && usable.w > 0 &&
        usable.h > 0) {
      const ViewportRect clamped = clamp_initial_window_size(
          win_w, win_h, usable.w, usable.h, aspect_mode_);
      win_w = clamped.w;
      win_h = clamped.h;
    }
  }
  Uint32 win_flags =
      SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
  if (fullscreen_) {
    win_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
  }

#ifdef _WIN32
  constexpr const char* kWindowTitleBase = "OpenPal Native Windows";
#else
  constexpr const char* kWindowTitleBase = "OpenPal Native Linux";
#endif

  if (!should_probe_opengl(opts_.renderer, headless) ||
      !try_init_opengl_backend(kWindowTitleBase, win_w, win_h, win_flags,
                               true)) {
    window_ = SDL_CreateWindow(kWindowTitleBase, SDL_WINDOWPOS_CENTERED,
                               SDL_WINDOWPOS_CENTERED, win_w, win_h, win_flags);
    if (!window_) {
      std::cerr << "[pal] SDL_CreateWindow failed: " << SDL_GetError() << "\n";
      return false;
    }

    const bool renderer_ok = headless ? create_headless_renderer()
                                      : create_interactive_renderer(true);
    if (!renderer_ok) {
      return false;
    }

    if (!recreate_frame_texture(upscaler_.output_width(),
                                upscaler_.output_height(), upscaler_.mode())) {
      if (upscaler_.mode() != UpscaleMode::Nearest) {
        upscaler_.set_mode(UpscaleMode::Nearest);
        if (!recreate_frame_texture(upscaler_.output_width(),
                                    upscaler_.output_height(),
                                    upscaler_.mode())) {
          return false;
        }
      } else {
        return false;
      }
    }
  }

  if (!headless) {
    open_audio_device(true, /*start_paused=*/true);
    open_first_gamepad();
    rebuild_hardware_cursor();
  }
  if (audio_dev_ == 0) {
    machine_.audio().set_output_enabled(false);
    machine_.audio().drain_consumer();
  }

  configure_palette_smoothing();
  update_window_title_inline();
  guard.committed = true;
  return true;
}

bool SdlHost::use_gpu_palette_smoother() const noexcept {
  return render_backend_ == RenderBackendKind::OpenGL33 && opts_.smooth_fade &&
         !opts_.deterministic && opts_.font_scale_mode != FontScaleMode::Hd4x;
}

void SdlHost::configure_palette_smoothing() {
  const bool smooth_allowed = opts_.smooth_fade && !opts_.deterministic;
  const bool gpu_smooth = use_gpu_palette_smoother();
  gpu_palette_smoother_.reset();
  gpu_palette_smoother_.set_enabled(gpu_smooth);
  gpu_last_slot_gen_ = 0u;
  session_.set_smooth_fade(smooth_allowed && !gpu_smooth);
}

void SdlHost::shutdown_sdl() {
  close_gamepad();
  if (audio_dev_ != 0) {
    SDL_CloseAudioDevice(audio_dev_);
    audio_dev_ = 0;
  }
  machine_.audio().set_output_enabled(false);
  machine_.audio().reset_midi();
  if (color_cursor_) {
    SDL_Cursor* def_cur = SDL_GetDefaultCursor();
    if (def_cur) {
      SDL_SetCursor(def_cur);
    }
    SDL_FreeCursor(color_cursor_);
    color_cursor_ = nullptr;
  }
  if (gl_renderer_) {
    if (window_ != nullptr && gl_context_ != nullptr) {
      SDL_GL_MakeCurrent(window_, gl_context_);
    }
    gl_renderer_->shutdown();
    gl_renderer_.reset();
  }
  if (gl_context_ != nullptr) {
    SDL_GL_DeleteContext(gl_context_);
    gl_context_ = nullptr;
  }
  render_backend_ = RenderBackendKind::SdlRenderer;
  gpu_palette_smoother_.reset();
  gpu_last_slot_gen_ = 0u;
  if (overlay_texture_) {
    SDL_DestroyTexture(overlay_texture_);
    overlay_texture_ = nullptr;
  }
  if (texture_) {
    SDL_DestroyTexture(texture_);
    texture_ = nullptr;
  }
  tex_w_ = 0;
  tex_h_ = 0;
  if (renderer_) {
    SDL_DestroyRenderer(renderer_);
    renderer_ = nullptr;
  }
  if (window_) {
    SDL_DestroyWindow(window_);
    window_ = nullptr;
  }
  title_initialized_ = false;
  if (sdl_init_subsystems_ != 0u) {
    SDL_QuitSubSystem(sdl_init_subsystems_);
    SDL_Quit();
    sdl_init_subsystems_ = 0u;
  }
}

void SdlHost::update_window_title(const HostStatus& status) {
  view_status_ = status;
  travel_overlay_.update_status(status);
  if (travel_overlay_.visible() && travel_overlay_.dirty()) {
    present_.request_redraw();
  }
  if (!window_) {
    return;
  }
  if (title_initialized_ && status.mode == title_mode_ &&
      status.speed_multiplier == title_speed_multiplier_ &&
      aspect_mode_ == title_aspect_mode_) {
    return;
  }
  title_initialized_ = true;
  title_mode_ = status.mode;
  title_speed_multiplier_ = status.speed_multiplier;
  title_aspect_mode_ = aspect_mode_;
  char title[160];
#ifdef _WIN32
  constexpr const char* kPrefix = "OpenPal Native Windows \xE2\x80\x94 ";
#else
  constexpr const char* kPrefix = "OpenPal Native Linux \xE2\x80\x94 ";
#endif
  std::snprintf(title, sizeof(title), "%s%s | %s | %dx", kPrefix,
                PixelUpscaler::mode_name(status.mode),
                aspect_mode_name(aspect_mode_), status.speed_multiplier);
  SDL_SetWindowTitle(window_, title);
}

void SdlHost::update_window_title_inline() {
  if (!emu_thread_.running()) {
    update_window_title(session_.status());
  } else {
    update_window_title(view_status_);
  }
}

void SdlHost::send(HostCmd cmd) {
  if (emu_thread_.running()) {
    cmd_queue_.push(cmd);
  } else {
    session_.apply(cmd);
  }
}

int SdlHost::run() {
  if (!opts_.profile_frames_path.empty()) {
    if (!profiler_.open(opts_.profile_frames_path)) {
      std::cerr << "[pal] Cannot write --profile-frames file: "
                << util::path_to_utf8(opts_.profile_frames_path) << "\n";
      return 1;
    }
  }
  if (!init_sdl()) {
    return 1;
  }
  if (!machine_.boot(opts_.exe_name)) {
    const std::string src_desc =
        !opts_.game_dir.empty()
            ? util::path_to_utf8(opts_.game_dir)
            : (opts_.embedded_vfs ? std::string("<embedded-vfs>")
                                  : std::string("<empty>"));
    std::cerr << "[pal] Failed to boot executable from " << src_desc << "\n";
    return 1;
  }

  if (opts_.cheats.travel_enabled() && opts_.headless_script.empty()) {
    auto cat = machine_.travel_catalog();
    if (!cat) {
      cat = machine_.build_travel_catalog();
    }
    travel_overlay_.set_catalog(std::move(cat));
  }

  int rc = 0;
  try {
    rc = opts_.headless_script.empty() ? run_interactive()
                                       : run_headless_script();
  } catch (...) {
    report_profile();
    throw;
  }
  report_profile();
  return rc;
}

void SdlHost::report_profile() {
  if (profiler_.enabled()) {
    profiler_.flush();
  }
}

int SdlHost::run_interactive() {
  using Clock = std::chrono::steady_clock;
  constexpr auto kMinPresentInterval =
      std::chrono::duration_cast<Clock::duration>(
          std::chrono::duration<double>(0.9 / 60.0));
  constexpr auto kEventPollInterval = std::chrono::milliseconds(8);
  auto compute_fade_interval = [this](int max_hz) {
    const int hz = std::clamp(display_refresh_hz_, 60, max_hz);
    return std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(0.9 / static_cast<double>(hz)));
  };

  host_clock_epoch_ = Clock::now();
  const EmuSession::LoopOptions loop_opts{
      .guest_budget_sec = 0.012,
      .drain_audio = false,
      .profiling = profiler_.enabled(),
  };
  if (audio_dev_ != 0) {
    machine_.audio().prefill_silence(2048u);
  }
  const bool use_gpu = (render_backend_ == RenderBackendKind::OpenGL33);
  if (use_gpu) {
    emu_thread_.start(session_, gpu_mailbox_, cmd_queue_, loop_opts);
  } else {
    emu_thread_.start(session_, mailbox_, cmd_queue_, loop_opts);
  }
  if (audio_dev_ != 0) {
    SDL_PauseAudioDevice(audio_dev_, 0);
  }

  auto step_frame = [&](auto& mailbox, auto&& present_fn, auto&& fade_fn,
                        auto&& can_redraw_fn, auto&& redraw_fn) -> bool {
    if (const auto* slot = mailbox.acquire()) {
      return present_fn(*slot);
    }
    if (fade_fn()) {
      return true;
    }
    if (travel_overlay_.visible() && travel_overlay_.dirty()) {
      present_.request_redraw();
    }
    if (present_.needs_redraw()) {
      if (present_.uploaded_gen() == 0u || !can_redraw_fn()) {
        if (const auto* cur = mailbox.current_acquired()) {
          if (present_fn(*cur)) {
            return true;
          }
        }
        if (travel_overlay_.visible()) {
          redraw_fn();
          present_.presented();
          return true;
        }
      } else {
        redraw_fn();
        present_.presented();
        return true;
      }
    }
    return false;
  };

  auto next_present_allowed = Clock::time_point::min();
  auto next_fade_step_allowed = Clock::time_point::min();
  bool running = true;
  while (running) {
    process_sdl_events(running);
    if (!running || emu_thread_.finished()) {
      break;
    }
    drain_host_events();

    const auto now = Clock::now();
    const auto min_fade_interval = compute_fade_interval(240);
    const auto novsync_fade_interval = compute_fade_interval(144);
    bool presented = false;
    if (has_vsync_ || now >= next_present_allowed) {
      auto try_fade_step = [&]() -> bool {
        if (travel_overlay_.visible() || !gpu_palette_smoother_.is_animating()) {
          return false;
        }
        if (has_vsync_ && now < next_fade_step_allowed) {
          return false;
        }
        const bool did_present = step_gpu_palette_fade();
        if (has_vsync_) {
          next_fade_step_allowed = now + min_fade_interval;
        }
        return did_present;
      };
      presented =
          use_gpu
              ? step_frame(
                    gpu_mailbox_,
                    [this, now, min_fade_interval,
                     &next_fade_step_allowed](const GpuFrameMailbox::Slot& s) {
                      const bool ok = present_gpu_slot(s);
                      if (has_vsync_ &&
                          (ok || gpu_palette_smoother_.is_animating())) {
                        next_fade_step_allowed = now + min_fade_interval;
                      }
                      return ok;
                    },
                    try_fade_step,
                    [this]() {
                      return gl_renderer_ &&
                             gl_renderer_->composed_width() > 0;
                    },
                    [this]() { present_gpu_texture(); })
              : step_frame(
                    mailbox_,
                    [this](const FrameMailbox::Slot& s) {
                      return present_slot(s);
                    },
                    []() { return false; },
                    [this]() { return texture_ != nullptr; },
                    [this]() { present_texture(); });
    }
    const bool fade_animating = use_gpu && !travel_overlay_.visible() &&
                                gpu_palette_smoother_.is_animating();
    if (!has_vsync_) {
      if (presented) {
        next_present_allowed =
            now + (fade_animating ? novsync_fade_interval : kMinPresentInterval);
      } else if (fade_animating && now >= next_present_allowed) {
        next_present_allowed = now + novsync_fade_interval;
      }
    }

    const auto after = Clock::now();
    const auto poll_deadline = after + kEventPollInterval;
    if (fade_animating) {
      if (has_vsync_) {
        const auto wait_until =
            std::min(next_fade_step_allowed, poll_deadline);
        if (after < wait_until) {
          gpu_mailbox_.wait_for_fresh_until(wait_until);
        }
      } else if (after < next_present_allowed) {
        std::this_thread::sleep_until(
            std::min(next_present_allowed, poll_deadline));
      }
    } else if (!has_vsync_ && after < next_present_allowed) {
      std::this_thread::sleep_until(
          std::min(next_present_allowed, poll_deadline));
    } else if (use_gpu) {
      gpu_mailbox_.wait_for_fresh_until(poll_deadline);
    } else {
      mailbox_.wait_for_fresh_until(poll_deadline);
    }
  }

  emu_thread_.stop();
  return 0;
}

}  // namespace pal
