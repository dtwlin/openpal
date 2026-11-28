#include "sdl_host.h"

#include <SDL2/SDL.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "util/png_io.h"
#include "util/simd_blend.h"
#include "util/string_util.h"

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
  cfg.high_dpi_font = opts.high_dpi_font;
  cfg.speed_multiplier = opts.speed_multiplier;
  cfg.music_vol = opts.music_vol;
  cfg.sfx_vol = opts.sfx_vol;
  cfg.deterministic = opts.deterministic;
  cfg.cheats = opts.cheats;
  return cfg;
}

std::string query_gl_renderer(std::string_view driver_name) {
  if (!driver_name.starts_with("opengl")) {
    return {};
  }
  using GlGetStringFn = const unsigned char* (*)(unsigned int);
  const auto gl_get_string =
      reinterpret_cast<GlGetStringFn>(SDL_GL_GetProcAddress("glGetString"));
  if (gl_get_string == nullptr) {
    return {};
  }
  constexpr unsigned int kGlRenderer = 0x1F01u;
  const unsigned char* name = gl_get_string(kGlRenderer);
  return name != nullptr ? std::string(reinterpret_cast<const char*>(name))
                         : std::string();
}

int find_render_driver_index(std::string_view name) {
  const int n = SDL_GetNumRenderDrivers();
  for (int i = 0; i < n; ++i) {
    SDL_RendererInfo info{};
    if (SDL_GetRenderDriverInfo(i, &info) == 0 && info.name != nullptr &&
        name == info.name) {
      return i;
    }
  }
  return -1;
}

std::vector<std::string> split_tokens(const std::string& s, char delim) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, delim)) {
    if (!item.empty()) {
      out.push_back(item);
    }
  }
  return out;
}

// Translates an SDL keycode into a 1-byte XT Set 1 scancode (`0x01..0x58`).
std::uint8_t sdlk_to_xt_scancode(SDL_Keycode sym, bool wasd_movement,
                                 Uint16 mod) {
  if (wasd_movement && (mod & (KMOD_CTRL | KMOD_ALT)) == 0) {
    if (sym == SDLK_w) return 0x48u;
    if (sym == SDLK_a) return 0x4Bu;
    if (sym == SDLK_s) return 0x50u;
    if (sym == SDLK_d) return 0x4Du;
  }
  switch (sym) {
    case SDLK_ESCAPE: return 0x01u;
    case SDLK_1: return 0x02u;
    case SDLK_2: return 0x03u;
    case SDLK_3: return 0x04u;
    case SDLK_4: return 0x05u;
    case SDLK_5: return 0x06u;
    case SDLK_6: return 0x07u;
    case SDLK_7: return 0x08u;
    case SDLK_8: return 0x09u;
    case SDLK_9: return 0x0Au;
    case SDLK_0: return 0x0Bu;
    case SDLK_MINUS: return 0x0Cu;
    case SDLK_EQUALS: return 0x0Du;
    case SDLK_BACKSPACE: return 0x0Eu;
    case SDLK_q: return 0x10u;
    case SDLK_w: return 0x11u;
    case SDLK_e: return 0x12u;
    case SDLK_r: return 0x13u;
    case SDLK_t: return 0x14u;
    case SDLK_y: return 0x15u;
    case SDLK_u: return 0x16u;
    case SDLK_i: return 0x17u;
    case SDLK_o: return 0x18u;
    case SDLK_p: return 0x19u;
    case SDLK_LEFTBRACKET: return 0x1Au;
    case SDLK_RIGHTBRACKET: return 0x1Bu;
    case SDLK_RETURN:
    case SDLK_KP_ENTER: return 0x1Cu;
    case SDLK_LCTRL:
    case SDLK_RCTRL: return 0x1Du;
    case SDLK_a: return 0x1Eu;
    case SDLK_s: return 0x1Fu;
    case SDLK_d: return 0x20u;
    case SDLK_f: return 0x21u;
    case SDLK_g: return 0x22u;
    case SDLK_h: return 0x23u;
    case SDLK_j: return 0x24u;
    case SDLK_k: return 0x25u;
    case SDLK_l: return 0x26u;
    case SDLK_SEMICOLON: return 0x27u;
    case SDLK_QUOTE: return 0x28u;
    case SDLK_BACKQUOTE: return 0x29u;
    case SDLK_LSHIFT: return 0x2Au;
    case SDLK_BACKSLASH: return 0x2Bu;
    case SDLK_z: return 0x2Cu;
    case SDLK_x: return 0x2Du;
    case SDLK_c: return 0x2Eu;
    case SDLK_v: return 0x2Fu;
    case SDLK_b: return 0x30u;
    case SDLK_n: return 0x31u;
    case SDLK_m: return 0x32u;
    case SDLK_COMMA: return 0x33u;
    case SDLK_PERIOD: return 0x34u;
    case SDLK_SLASH: return 0x35u;
    case SDLK_RSHIFT: return 0x36u;
    case SDLK_LALT:
    case SDLK_RALT: return 0x38u;
    case SDLK_SPACE: return 0x39u;
    case SDLK_F1: return 0x3Bu;
    case SDLK_F2: return 0x3Cu;
    case SDLK_F3: return 0x3Du;
    case SDLK_F6: return 0x40u;
    case SDLK_F8: return 0x42u;
    case SDLK_F9: return 0x43u;
    case SDLK_F10: return 0x44u;
    case SDLK_HOME:
    case SDLK_KP_7: return 0x47u;
    case SDLK_UP:
    case SDLK_KP_8: return 0x48u;
    case SDLK_PAGEUP:
    case SDLK_KP_9: return 0x49u;
    case SDLK_LEFT:
    case SDLK_KP_4: return 0x4Bu;
    case SDLK_RIGHT:
    case SDLK_KP_6: return 0x4Du;
    case SDLK_END:
    case SDLK_KP_1: return 0x4Fu;
    case SDLK_DOWN:
    case SDLK_KP_2: return 0x50u;
    case SDLK_PAGEDOWN:
    case SDLK_KP_3: return 0x51u;
    default: return 0x00u;
  }
}

std::uint8_t headless_key_name_to_scancode(std::string_view raw) {
  const std::string k = util::ascii_lower(raw);
  if (k == "enter" || k == "return") return 0x1Cu;
  if (k == "esc" || k == "escape") return 0x01u;
  if (k == "space") return 0x39u;
  if (k == "up") return 0x48u;
  if (k == "down") return 0x50u;
  if (k == "left") return 0x4Bu;
  if (k == "right") return 0x4Du;
  if (k == "pgup") return 0x49u;
  if (k == "pgdn") return 0x51u;
  if (k == "home") return 0x47u;
  if (k == "end") return 0x4Fu;
  if (k == "lshift" || k == "shift") return 0x2Au;
  if (k == "rshift") return 0x36u;
  if (k == "ctrl") return 0x1Du;
  if (k == "alt") return 0x38u;
  if (k == "backspace") return 0x0Eu;
  if (k.size() == 1u) {
    return sdlk_to_xt_scancode(static_cast<SDL_Keycode>(k[0]), false, 0u);
  }
  return 0x00u;
}

constexpr std::uint8_t kDirScancodes[4] = {0x48u, 0x50u, 0x4Bu, 0x4Du};

}  // namespace

SdlHost::SdlHost(const HostOptions& opts)
    : opts_(opts),
      pool_(std::make_unique<ThreadPool>(opts.threads)),
      machine_(make_machine_config(opts)),
      upscaler_(4),
      session_(machine_, upscaler_),
      aspect_mode_(opts.aspect_mode),
      fullscreen_(opts.fullscreen) {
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
          rebuild_hardware_cursor();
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

    if (opts_.headless_script.empty()) {
      if (!create_interactive_renderer(true)) {
        return false;
      }
    } else {
      render_backend_ = RenderBackendKind::SdlRenderer;
      upscaler_.set_canvas_enabled(true);
      renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_ACCELERATED);
      if (!renderer_) {
        renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_SOFTWARE);
      }
      if (!renderer_) {
        std::cerr << "[pal] SDL_CreateRenderer failed: " << SDL_GetError()
                  << "\n";
        return false;
      }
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
    open_audio_device(true, false);
    open_first_gamepad();
  }
  if (audio_dev_ == 0) {
    machine_.audio().set_output_enabled(false);
    machine_.audio().drain_consumer();
  }

  rebuild_hardware_cursor();
  update_window_title_inline();
  guard.committed = true;
  return true;
}

void SdlHost::open_first_gamepad() {
  if (gamepad_ != nullptr ||
      (sdl_init_subsystems_ & SDL_INIT_GAMECONTROLLER) == 0u) {
    return;
  }
  const int n = SDL_NumJoysticks();
  for (int i = 0; i < n; ++i) {
    if (SDL_IsGameController(i)) {
      gamepad_ = SDL_GameControllerOpen(i);
      if (gamepad_ != nullptr) {
        break;
      }
    }
  }
}

void SdlHost::close_gamepad() {
  if (gamepad_ != nullptr) {
    SDL_GameControllerClose(gamepad_);
    gamepad_ = nullptr;
  }
  gamepad_axis_dirs_.fill(false);
  gamepad_dpad_dirs_.fill(false);
  for (int d = 0; d < 4; ++d) {
    set_gamepad_dir(d, false);
  }
  for (std::size_t sc = 1u; sc < gamepad_held_scancodes_.size(); ++sc) {
    if (gamepad_held_scancodes_[sc]) {
      gamepad_held_scancodes_[sc] = false;
      send(HostCmd::key_scancode(static_cast<std::uint8_t>(sc), false));
    }
  }
}

void SdlHost::open_audio_device(bool verbose_log, bool start_paused) {
  if (audio_dev_ != 0) {
    return;
  }
  const char* env_driver = SDL_getenv("SDL_AUDIODRIVER");
  const bool has_explicit_driver =
      (env_driver != nullptr && *env_driver != '\0');
  if ((sdl_init_subsystems_ & SDL_INIT_AUDIO) == 0u) {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
      if (verbose_log) {
        std::cout << "[pal-audio] unavailable: " << SDL_GetError() << "\n";
      }
      return;
    }
    sdl_init_subsystems_ |= SDL_INIT_AUDIO;
  } else if (SDL_GetCurrentAudioDriver() == nullptr) {
    if (SDL_AudioInit(has_explicit_driver ? env_driver : nullptr) != 0) {
      if (verbose_log) {
        std::cout << "[pal-audio] unavailable: " << SDL_GetError() << "\n";
      }
      return;
    }
  }

  SDL_AudioSpec want{};
  SDL_AudioSpec have{};
  want.freq = MixedAudio::kSampleRate;
  want.format = AUDIO_S16SYS;
  want.channels = 2;
  want.samples = 1024;
  want.callback = &SdlHost::sdl_audio_callback;
  want.userdata = this;
  audio_dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
  if (audio_dev_ == 0 && !has_explicit_driver) {
    const std::string first_error = SDL_GetError();
    const char* failed = SDL_GetCurrentAudioDriver();
    const std::string failed_driver = failed != nullptr ? failed : "";
    const int num_drivers = SDL_GetNumAudioDrivers();
    for (int i = 0; i < num_drivers && audio_dev_ == 0; ++i) {
      const char* name = SDL_GetAudioDriver(i);
      if (name == nullptr || failed_driver == name ||
          std::strcmp(name, "disk") == 0 || std::strcmp(name, "dummy") == 0) {
        continue;
      }
      SDL_AudioQuit();
      if (SDL_AudioInit(name) == 0) {
        audio_dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
      }
    }
    if (audio_dev_ == 0) {
      if (!failed_driver.empty()) {
        const char* cur = SDL_GetCurrentAudioDriver();
        if (cur == nullptr || failed_driver != cur) {
          SDL_AudioQuit();
          SDL_AudioInit(failed_driver.c_str());
        }
      }
      SDL_SetError("%s", first_error.c_str());
    }
  }
  SDL_FlushEvent(SDL_AUDIODEVICEADDED);

  if (audio_dev_ != 0) {
    if (!start_paused) {
      SDL_PauseAudioDevice(audio_dev_, 0);
    }
    if (verbose_log) {
      const char* audio_driver = SDL_GetCurrentAudioDriver();
      std::cout << "[pal-audio] driver="
                << (audio_driver != nullptr ? audio_driver : "unknown")
                << " freq=" << have.freq
                << " channels=" << static_cast<int>(have.channels)
                << " samples=" << have.samples << "\n";
    }
  } else if (verbose_log) {
    std::cout << "[pal-audio] unavailable: " << SDL_GetError() << "\n";
  }
}

bool SdlHost::try_init_opengl_backend(const char* title, int win_w, int win_h,
                                      std::uint32_t base_win_flags,
                                      bool verbose_log) {
  auto cleanup_failed_gl = [&](std::string_view reason) {
    if (verbose_log && opts_.renderer == RendererPreference::Gpu) {
      std::cerr << "[pal-render] OpenGL 3.3 unavailable (" << reason
                << "); falling back to SDL renderer\n";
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
    if (window_ != nullptr) {
      SDL_DestroyWindow(window_);
      window_ = nullptr;
    }
    render_backend_ = RenderBackendKind::SdlRenderer;
    SDL_GL_ResetAttributes();
    return false;
  };

  SDL_GL_ResetAttributes();
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
  SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
  SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
  SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);

  const Uint32 gl_win_flags =
      (base_win_flags &
       ~static_cast<Uint32>(SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN_DESKTOP)) |
      SDL_WINDOW_HIDDEN | SDL_WINDOW_OPENGL;
  window_ = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED,
                             SDL_WINDOWPOS_CENTERED, win_w, win_h,
                             gl_win_flags);
  if (!window_) {
    return cleanup_failed_gl(SDL_GetError());
  }

  gl_context_ = SDL_GL_CreateContext(window_);
  if (gl_context_ == nullptr) {
    return cleanup_failed_gl(SDL_GetError());
  }
  if (SDL_GL_MakeCurrent(window_, gl_context_) != 0) {
    return cleanup_failed_gl(SDL_GetError());
  }

  gpu::GlProcs procs{};
  std::string missing_sym;
  const bool procs_ok = procs.load(
      +[](const char* name) -> void* { return SDL_GL_GetProcAddress(name); },
      &missing_sym);

  std::string gl_renderer_str;
  std::string gl_version_str;
  if (procs.GetString != nullptr) {
    if (const auto* r = procs.GetString(gpu::kGlRenderer)) {
      gl_renderer_str = reinterpret_cast<const char*>(r);
    }
    if (const auto* v = procs.GetString(gpu::kGlVersion)) {
      gl_version_str = reinterpret_cast<const char*>(v);
    }
  }

  GlCapabilities caps{};
  caps.context_ok = true;
  caps.procs_ok = procs_ok;
  if (procs.GetIntegerv != nullptr) {
    gpu::GLint maj = 0;
    gpu::GLint min = 0;
    gpu::GLint max_tex = 0;
    procs.GetIntegerv(gpu::kGlMajorVersion, &maj);
    procs.GetIntegerv(gpu::kGlMinorVersion, &min);
    procs.GetIntegerv(gpu::kGlMaxTextureSize, &max_tex);
    if (procs.GetError != nullptr) {
      while (procs.GetError() != gpu::kGlNoError) {
      }
    }
    caps.major_version = static_cast<int>(maj);
    caps.minor_version = static_cast<int>(min);
    caps.max_texture_size = static_cast<int>(max_tex);
  }
  if (caps.major_version == 0 && !gl_version_str.empty()) {
    gpu::parse_gl_version(gl_version_str, caps.major_version,
                          caps.minor_version);
  }
  caps.gl_renderer = gl_renderer_str;

  if (select_render_backend(opts_.renderer, caps) !=
      RenderBackendKind::OpenGL33) {
    const std::string why =
        !procs_ok
            ? ("missing " + missing_sym)
            : ("GL='" + gl_version_str + "' renderer='" + gl_renderer_str +
               "' max_tex=" + std::to_string(caps.max_texture_size));
    return cleanup_failed_gl(why);
  }

  gl_renderer_ = std::make_unique<gpu::GlRenderer>();
  std::string gl_err;
  if (!gl_renderer_->init(procs, &gl_err)) {
    return cleanup_failed_gl(gl_err);
  }

  render_backend_ = RenderBackendKind::OpenGL33;
  render_profile_ =
      select_render_profile(opts_.renderer, "opengl", gl_renderer_str);
  SDL_ShowWindow(window_);
  if (fullscreen_) {
    SDL_SetWindowFullscreen(window_, SDL_WINDOW_FULLSCREEN_DESKTOP);
  }

  SDL_DisplayMode display_mode{};
  const int refresh_hz = (SDL_GetWindowDisplayMode(window_, &display_mode) == 0)
                             ? display_mode.refresh_rate
                             : 0;
  has_vsync_ = select_vsync(render_profile_, refresh_hz) &&
               (SDL_GL_SetSwapInterval(1) == 0);
  if (!has_vsync_) {
    SDL_GL_SetSwapInterval(0);
  }

  upscaler_.set_canvas_enabled(false);
  present_.texture_replaced();

  if (verbose_log) {
    const UpscaleMode active_mode =
        emu_thread_.running() ? view_status_.mode : upscaler_.mode();
    std::cout << "[pal-render] backend="
              << render_backend_name(render_backend_) << " driver=opengl"
              << " gl_renderer="
              << (gl_renderer_str.empty() ? "none" : gl_renderer_str)
              << " profile=" << render_profile_name(render_profile_)
              << " vsync=" << (has_vsync_ ? 1 : 0)
              << " scale=" << PixelUpscaler::mode_name(active_mode)
              << " aspect=" << aspect_mode_name(aspect_mode_)
              << " simd=" << simd::level_name(simd::active_level()) << "\n";
  }
  return true;
}

bool SdlHost::create_interactive_renderer(bool verbose_log) {
  render_backend_ = RenderBackendKind::SdlRenderer;
  upscaler_.set_canvas_enabled(true);
#ifdef _WIN32
  constexpr bool kIsWindows = true;
#else
  constexpr bool kIsWindows = false;
#endif
  const int pref_index =
      find_render_driver_index(preferred_render_driver(kIsWindows));
  if (pref_index >= 0) {
    renderer_ =
        SDL_CreateRenderer(window_, pref_index, SDL_RENDERER_ACCELERATED);
  }
  if (!renderer_) {
    renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_ACCELERATED);
  }
  if (!renderer_) {
    renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_SOFTWARE);
  }
  if (!renderer_) {
    std::cerr << "[pal] SDL_CreateRenderer failed: " << SDL_GetError() << "\n";
    return false;
  }

  SDL_RendererInfo rinfo{};
  const std::string driver =
      (SDL_GetRendererInfo(renderer_, &rinfo) == 0 && rinfo.name != nullptr)
          ? std::string(rinfo.name)
          : std::string();
  const std::string gl_renderer = query_gl_renderer(driver);
  render_profile_ = select_render_profile(opts_.renderer, driver, gl_renderer);

  SDL_DisplayMode display_mode{};
  const int refresh_hz = (SDL_GetWindowDisplayMode(window_, &display_mode) == 0)
                             ? display_mode.refresh_rate
                             : 0;
#if SDL_VERSION_ATLEAST(2, 0, 18)
  has_vsync_ = select_vsync(render_profile_, refresh_hz) &&
               SDL_RenderSetVSync(renderer_, 1) == 0;
#else
  (void)refresh_hz;
  has_vsync_ = false;
#endif

  if (verbose_log) {
    const UpscaleMode active_mode =
        emu_thread_.running() ? view_status_.mode : upscaler_.mode();
    std::cout << "[pal-render] backend="
              << render_backend_name(render_backend_)
              << " driver=" << (driver.empty() ? "unknown" : driver)
              << " gl_renderer=" << (gl_renderer.empty() ? "none" : gl_renderer)
              << " profile=" << render_profile_name(render_profile_)
              << " vsync=" << (has_vsync_ ? 1 : 0)
              << " scale=" << PixelUpscaler::mode_name(active_mode)
              << " aspect=" << aspect_mode_name(aspect_mode_)
              << " simd=" << simd::level_name(simd::active_level()) << "\n";
  }
  return true;
}

bool SdlHost::recreate_renderer_after_reset() {
  if (window_ == nullptr) {
    return false;
  }
  if (render_backend_ == RenderBackendKind::OpenGL33) {
    if (gl_renderer_) {
      gl_renderer_->reset_tracking();
    }
    return gl_renderer_ != nullptr;
  }
  if (texture_ != nullptr) {
    SDL_DestroyTexture(texture_);
    texture_ = nullptr;
  }
  tex_w_ = 0;
  tex_h_ = 0;
  if (renderer_ != nullptr) {
    SDL_DestroyRenderer(renderer_);
    renderer_ = nullptr;
  }
  if (opts_.headless_script.empty()) {
    return create_interactive_renderer(false);
  }
  renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_ACCELERATED);
  if (!renderer_) {
    renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_SOFTWARE);
  }
  return renderer_ != nullptr;
}

bool SdlHost::get_drawable_size(int& out_w, int& out_h) const {
  if (render_backend_ == RenderBackendKind::OpenGL33) {
    if (window_ == nullptr) {
      return false;
    }
    SDL_GL_GetDrawableSize(window_, &out_w, &out_h);
    return out_w > 0 && out_h > 0;
  }
  if (renderer_ == nullptr) {
    return false;
  }
  return SDL_GetRendererOutputSize(renderer_, &out_w, &out_h) == 0 &&
         out_w > 0 && out_h > 0;
}

void SdlHost::shutdown_sdl() {
  close_gamepad();
  if (audio_dev_ != 0) {
    SDL_CloseAudioDevice(audio_dev_);
    audio_dev_ = 0;
  }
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
  if (sdl_init_subsystems_ != 0u) {
    SDL_QuitSubSystem(sdl_init_subsystems_);
    SDL_Quit();
    sdl_init_subsystems_ = 0u;
  }
}

void SdlHost::sdl_audio_callback(void* userdata, std::uint8_t* stream,
                                 int len) {
  if (len <= 0 || stream == nullptr || userdata == nullptr) {
    return;
  }
  auto* self = static_cast<SdlHost*>(userdata);
  constexpr std::size_t kBytesPerFrame = 2u * sizeof(std::int16_t);
  constexpr std::uint32_t kChunkFrames = 1024u;
  alignas(std::int16_t) std::int16_t chunk[kChunkFrames * 2u];

  std::size_t remaining_bytes = static_cast<std::size_t>(len);
  std::uint8_t* dst = stream;
  while (remaining_bytes >= kBytesPerFrame) {
    const auto avail_frames =
        static_cast<std::uint32_t>(remaining_bytes / kBytesPerFrame);
    const std::uint32_t pull_n = std::min(avail_frames, kChunkFrames);
    self->machine_.audio().pull_stereo_s16(chunk, pull_n);
    const std::size_t copy_bytes =
        static_cast<std::size_t>(pull_n) * kBytesPerFrame;
    std::memcpy(dst, chunk, copy_bytes);
    dst += copy_bytes;
    remaining_bytes -= copy_bytes;
  }
  if (remaining_bytes > 0u) {
    std::memset(dst, 0, remaining_bytes);
  }
}

bool SdlHost::recreate_frame_texture(int w, int h, UpscaleMode mode) {
  if (texture_) {
    SDL_DestroyTexture(texture_);
    texture_ = nullptr;
  }
  tex_w_ = 0;
  tex_h_ = 0;
  if (!renderer_ || w <= 0 || h <= 0) {
    return false;
  }
  SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY,
              (mode == UpscaleMode::Nearest) ? "0" : "1");
  texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_ARGB8888,
                               SDL_TEXTUREACCESS_STREAMING, w, h);
  if (!texture_) {
    std::cerr << "[pal] SDL_CreateTexture failed: " << SDL_GetError() << "\n";
    return false;
  }
#if SDL_VERSION_ATLEAST(2, 0, 12)
  SDL_SetTextureScaleMode(texture_, (mode == UpscaleMode::Nearest)
                                        ? SDL_ScaleModeNearest
                                        : SDL_ScaleModeLinear);
#endif
  tex_w_ = w;
  tex_h_ = h;
  tex_mode_ = mode;
  return true;
}

void SdlHost::update_window_title(const HostStatus& status) {
  view_status_ = status;
  if (!window_) {
    return;
  }
  std::ostringstream oss;
#ifdef _WIN32
  oss << "OpenPal Native Windows — ";
#else
  oss << "OpenPal Native Linux — ";
#endif
  oss << PixelUpscaler::mode_name(status.mode) << " | "
      << aspect_mode_name(aspect_mode_) << " | " << status.speed_multiplier
      << "x";
  SDL_SetWindowTitle(window_, oss.str().c_str());
}

void SdlHost::update_window_title_inline() {
  if (!emu_thread_.running()) {
    update_window_title(session_.status());
  } else {
    update_window_title(view_status_);
  }
}

ViewportRect SdlHost::clamp_initial_window_size(int win_w, int win_h,
                                                int usable_w, int usable_h,
                                                AspectMode aspect) {
  if (usable_w <= 0 || usable_h <= 0) {
    return ViewportRect{0, 0, win_w, win_h};
  }
  const int max_w = std::max(640, usable_w - 32);
  const int max_h = std::max(400, usable_h - 64);
  if (win_w <= max_w && win_h <= max_h) {
    return ViewportRect{0, 0, win_w, win_h};
  }
  const ViewportRect fitted = compute_aspect_viewport(max_w, max_h, aspect);
  return ViewportRect{0, 0, std::max(640, fitted.w), std::max(400, fitted.h)};
}

void SdlHost::map_window_to_screen(int wx, int wy, int ww, int wh, int rw,
                                   int rh, AspectMode aspect, int& out_sx,
                                   int& out_sy) {
  constexpr int kW = VgaMode13Video::kWidth;
  constexpr int kH = VgaMode13Video::kHeight;
  if (ww <= 0 || wh <= 0 || rw <= 0 || rh <= 0) {
    const ViewportRect vp =
        compute_aspect_viewport(ww > 0 ? ww : kW, wh > 0 ? wh : kH, aspect);
    const std::int64_t rel_x = static_cast<std::int64_t>(wx) - vp.x;
    const std::int64_t rel_y = static_cast<std::int64_t>(wy) - vp.y;
    out_sx = static_cast<int>(
        std::clamp<std::int64_t>((rel_x * kW) / std::max(1, vp.w), 0, kW - 1));
    out_sy = static_cast<int>(
        std::clamp<std::int64_t>((rel_y * kH) / std::max(1, vp.h), 0, kH - 1));
    return;
  }

  const ViewportRect rvp = compute_aspect_viewport(rw, rh, aspect);
  const double rx = ((static_cast<double>(wx) + 0.5) * static_cast<double>(rw)) /
                    static_cast<double>(ww);
  const double ry = ((static_cast<double>(wy) + 0.5) * static_cast<double>(rh)) /
                    static_cast<double>(wh);
  const double sx_f =
      ((rx - static_cast<double>(rvp.x)) * static_cast<double>(kW)) /
      static_cast<double>(std::max(1, rvp.w));
  const double sy_f =
      ((ry - static_cast<double>(rvp.y)) * static_cast<double>(kH)) /
      static_cast<double>(std::max(1, rvp.h));
  out_sx = std::clamp(static_cast<int>(std::floor(sx_f)), 0, kW - 1);
  out_sy = std::clamp(static_cast<int>(std::floor(sy_f)), 0, kH - 1);
}

void SdlHost::map_screen_to_window(int sx, int sy, int ww, int wh, int rw,
                                   int rh, AspectMode aspect, int& out_wx,
                                   int& out_wy) {
  constexpr int kW = VgaMode13Video::kWidth;
  constexpr int kH = VgaMode13Video::kHeight;
  if (ww <= 0 || wh <= 0 || rw <= 0 || rh <= 0) {
    const ViewportRect vp =
        compute_aspect_viewport(ww > 0 ? ww : kW, wh > 0 ? wh : kH, aspect);
    out_wx = static_cast<int>(
        vp.x + ((static_cast<std::int64_t>(sx) * vp.w + vp.w / 2) / kW));
    out_wy = static_cast<int>(
        vp.y + ((static_cast<std::int64_t>(sy) * vp.h + vp.h / 2) / kH));
    return;
  }
  const ViewportRect rvp = compute_aspect_viewport(rw, rh, aspect);
  const double rx =
      static_cast<double>(rvp.x) +
      ((static_cast<double>(sx) + 0.5) * static_cast<double>(rvp.w)) /
          static_cast<double>(kW);
  const double ry =
      static_cast<double>(rvp.y) +
      ((static_cast<double>(sy) + 0.5) * static_cast<double>(rvp.h)) /
          static_cast<double>(kH);
  out_wx = std::clamp(
      static_cast<int>(std::floor((rx * static_cast<double>(ww)) /
                                  static_cast<double>(rw))),
      0, ww - 1);
  out_wy = std::clamp(
      static_cast<int>(std::floor((ry * static_cast<double>(wh)) /
                                  static_cast<double>(rh))),
      0, wh - 1);
}

ViewportRect SdlHost::compute_window_viewport() const {
  int ww = VgaMode13Video::kWidth;
  int wh = VgaMode13Video::kHeight;
  if (window_) {
    SDL_GetWindowSize(window_, &ww, &wh);
  }
  return compute_aspect_viewport(ww, wh, aspect_mode_);
}

ViewportRect SdlHost::compute_renderer_viewport() const {
  int rw = VgaMode13Video::kWidth;
  int rh = VgaMode13Video::kHeight;
  if (!get_drawable_size(rw, rh) && window_) {
    SDL_GetWindowSize(window_, &rw, &rh);
  }
  return compute_aspect_viewport(rw, rh, aspect_mode_);
}

void SdlHost::window_to_screen_coords(int wx, int wy, int& out_sx,
                                      int& out_sy) const {
  int ww = 0, wh = 0, rw = 0, rh = 0;
  if (window_) {
    SDL_GetWindowSize(window_, &ww, &wh);
  }
  if (!get_drawable_size(rw, rh)) {
    rw = 0;
    rh = 0;
  }
  map_window_to_screen(wx, wy, ww, wh, rw, rh, aspect_mode_, out_sx, out_sy);
}

void SdlHost::warp_host_mouse(int screen_x, int screen_y) {
  if (!window_ || !opts_.mouse_warp || !opts_.headless_script.empty()) {
    return;
  }
  int ww = 0, wh = 0, rw = 0, rh = 0;
  SDL_GetWindowSize(window_, &ww, &wh);
  if (!get_drawable_size(rw, rh)) {
    rw = 0;
    rh = 0;
  }
  int wx = 0, wy = 0;
  map_screen_to_window(screen_x, screen_y, ww, wh, rw, rh, aspect_mode_, wx,
                       wy);
  SDL_WarpMouseInWindow(window_, wx, wy);
}

void SdlHost::send(HostCmd cmd) {
  if (emu_thread_.running()) {
    cmd_queue_.push(cmd);
  } else {
    session_.apply(cmd);
  }
}

void SdlHost::drain_host_events() {
  event_queue_.drain(host_events_);
  bool cursor_changed = false;
  for (const HostEvent& ev : host_events_) {
    if (ev.type == HostEvent::Type::Warp) {
      warp_host_mouse(ev.x, ev.y);
    } else {
      cached_cursor_shape_ = ev.shape;
      cached_cursor_visible_ = ev.visible;
      cursor_changed = true;
    }
  }
  if (cursor_changed) {
    rebuild_hardware_cursor();
  }
}

void SdlHost::rebuild_hardware_cursor() {
  if (!window_) {
    return;
  }
  const ViewportRect vp = compute_window_viewport();
  const int scale = std::clamp(
      (vp.h + VgaMode13Video::kHeight / 2) / VgaMode13Video::kHeight, 1, 4);
  const int cw = 16 * scale;
  const int ch = 16 * scale;

  SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormat(0, cw, ch, 32,
                                                     SDL_PIXELFORMAT_ARGB8888);
  if (surf) {
    SDL_LockSurface(surf);
    for (int y = 0; y < ch; ++y) {
      auto* dst_row = reinterpret_cast<std::uint32_t*>(
          static_cast<std::uint8_t*>(surf->pixels) + y * surf->pitch);
      const int sy = y / scale;
      for (int x = 0; x < cw; ++x) {
        const int sx = x / scale;
        dst_row[x] = cached_cursor_shape_.argb[static_cast<std::size_t>(
            sy * 16 + sx)];
      }
    }
    SDL_UnlockSurface(surf);

    SDL_Cursor* next_cursor = SDL_CreateColorCursor(
        surf, std::clamp(cached_cursor_shape_.hot_x * scale, 0, cw - 1),
        std::clamp(cached_cursor_shape_.hot_y * scale, 0, ch - 1));
    SDL_FreeSurface(surf);

    if (next_cursor) {
      SDL_SetCursor(next_cursor);
      if (color_cursor_) {
        SDL_FreeCursor(color_cursor_);
      }
      color_cursor_ = next_cursor;
      cached_cursor_scale_ = scale;
    }
  }
  SDL_ShowCursor(cached_cursor_visible_ ? SDL_ENABLE : SDL_DISABLE);
}

void SdlHost::handle_keydown(const SDL_KeyboardEvent& ev) {
  const SDL_Keycode sym = ev.keysym.sym;
  const Uint16 mod = ev.keysym.mod;

  // Engine QoL hotkeys ONLY (strictly no cheat hotkeys or overlay UI).
  if (sym == SDLK_TAB) {
    if (!ev.repeat) {
      send(HostCmd::set_turbo(true));
      update_window_title_inline();
    }
    return;
  }
  if (sym == SDLK_F4 && !ev.repeat) {
    send(HostCmd::simple(HostCmdType::CycleSpeed));
    update_window_title_inline();
    return;
  }
  if (sym == SDLK_F5 && !ev.repeat) {
    send(HostCmd::simple(HostCmdType::CycleScale));
    update_window_title_inline();
    return;
  }
  if (sym == SDLK_F7 && !ev.repeat) {
    aspect_mode_ = (aspect_mode_ == AspectMode::Crt4x3)
                       ? AspectMode::Square16x10
                       : AspectMode::Crt4x3;
    present_.request_redraw();
    update_window_title_inline();
    return;
  }
  if ((sym == SDLK_F11 || (sym == SDLK_RETURN && (mod & KMOD_ALT))) &&
      !ev.repeat) {
    const bool next_fs = !fullscreen_;
    if (SDL_SetWindowFullscreen(
            window_, next_fs ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) == 0) {
      fullscreen_ = next_fs;
    }
    rebuild_hardware_cursor();
    present_.request_redraw();
    return;
  }

  if (ev.repeat) {
    return;  // PAL's INT 09h tracks continuous hold from make/break state
  }
  const std::uint8_t sc = sdlk_to_xt_scancode(sym, opts_.wasd_movement, mod);
  if (sc != 0u) {
    const SDL_Scancode sdl_sc = (ev.keysym.scancode != SDL_SCANCODE_UNKNOWN)
                                    ? ev.keysym.scancode
                                    : SDL_GetScancodeFromKey(sym);
    const auto idx = static_cast<std::size_t>(sdl_sc);
    if (sdl_sc > SDL_SCANCODE_UNKNOWN && idx < pressed_xt_scancodes_.size()) {
      pressed_xt_scancodes_[idx] = sc;
    }
    send(HostCmd::key_scancode(sc, true));
  }
}

void SdlHost::handle_keyup(const SDL_KeyboardEvent& ev) {
  const SDL_Keycode sym = ev.keysym.sym;
  if (sym == SDLK_TAB) {
    send(HostCmd::set_turbo(false));
    update_window_title_inline();
    return;
  }
  std::uint8_t sc = 0u;
  const SDL_Scancode sdl_sc = (ev.keysym.scancode != SDL_SCANCODE_UNKNOWN)
                                  ? ev.keysym.scancode
                                  : SDL_GetScancodeFromKey(sym);
  const auto idx = static_cast<std::size_t>(sdl_sc);
  if (sdl_sc > SDL_SCANCODE_UNKNOWN && idx < pressed_xt_scancodes_.size() &&
      pressed_xt_scancodes_[idx] != 0u) {
    sc = pressed_xt_scancodes_[idx];
    pressed_xt_scancodes_[idx] = 0u;
  } else {
    sc = sdlk_to_xt_scancode(sym, opts_.wasd_movement, ev.keysym.mod);
  }
  if (sc != 0u) {
    send(HostCmd::key_scancode(sc, false));
  }
}

void SdlHost::set_gamepad_dir(int dir_idx, bool down) {
  if (dir_idx < 0 || dir_idx >= 4) {
    return;
  }
  if (gamepad_dirs_[static_cast<std::size_t>(dir_idx)] == down) {
    return;
  }
  gamepad_dirs_[static_cast<std::size_t>(dir_idx)] = down;
  send(HostCmd::key_scancode(kDirScancodes[dir_idx], down));
}

void SdlHost::handle_gamepad_axis(std::uint8_t axis, std::int16_t value) {
  constexpr int kDeadzone = 12000;
  if (axis == SDL_CONTROLLER_AXIS_LEFTX) {
    gamepad_axis_dirs_[2] = (value < -kDeadzone);
    gamepad_axis_dirs_[3] = (value > kDeadzone);
    set_gamepad_dir(2, gamepad_axis_dirs_[2] || gamepad_dpad_dirs_[2]);
    set_gamepad_dir(3, gamepad_axis_dirs_[3] || gamepad_dpad_dirs_[3]);
  } else if (axis == SDL_CONTROLLER_AXIS_LEFTY) {
    gamepad_axis_dirs_[0] = (value < -kDeadzone);
    gamepad_axis_dirs_[1] = (value > kDeadzone);
    set_gamepad_dir(0, gamepad_axis_dirs_[0] || gamepad_dpad_dirs_[0]);
    set_gamepad_dir(1, gamepad_axis_dirs_[1] || gamepad_dpad_dirs_[1]);
  }
}

void SdlHost::handle_gamepad_button(std::uint8_t button, bool pressed) {
  auto send_button_key = [&](std::uint8_t sc) {
    if (sc < gamepad_held_scancodes_.size()) {
      gamepad_held_scancodes_[sc] = pressed;
    }
    send(HostCmd::key_scancode(sc, pressed));
  };
  switch (button) {
    case SDL_CONTROLLER_BUTTON_DPAD_UP:
      gamepad_dpad_dirs_[0] = pressed;
      set_gamepad_dir(0, gamepad_axis_dirs_[0] || gamepad_dpad_dirs_[0]);
      return;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
      gamepad_dpad_dirs_[1] = pressed;
      set_gamepad_dir(1, gamepad_axis_dirs_[1] || gamepad_dpad_dirs_[1]);
      return;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
      gamepad_dpad_dirs_[2] = pressed;
      set_gamepad_dir(2, gamepad_axis_dirs_[2] || gamepad_dpad_dirs_[2]);
      return;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
      gamepad_dpad_dirs_[3] = pressed;
      set_gamepad_dir(3, gamepad_axis_dirs_[3] || gamepad_dpad_dirs_[3]);
      return;
    case SDL_CONTROLLER_BUTTON_A:
      send_button_key(0x39u);  // Space (Confirm/Search)
      return;
    case SDL_CONTROLLER_BUTTON_B:
      send_button_key(0x01u);  // Esc (Menu/Cancel)
      return;
    case SDL_CONTROLLER_BUTTON_X:
      send_button_key(0x13u);  // R (Repeat battle)
      return;
    case SDL_CONTROLLER_BUTTON_Y:
      send_button_key(0x12u);  // E (Use item)
      return;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
      send_button_key(0x1Eu);  // A (Auto-battle)
      return;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
      send_button_key(0x21u);  // F (Flee / Throw)
      return;
    case SDL_CONTROLLER_BUTTON_START:
      send_button_key(0x1Cu);  // Enter
      return;
    case SDL_CONTROLLER_BUTTON_BACK:
      if (pressed) {
        send(HostCmd::simple(HostCmdType::CycleSpeed));
        update_window_title_inline();
      }
      return;
    default:
      return;
  }
}

void SdlHost::handle_render_reset(bool device_reset) {
  if (render_backend_ == RenderBackendKind::OpenGL33) {
    if (gl_renderer_) {
      gl_renderer_->reset_tracking();
    }
    present_.texture_replaced();
    return;
  }
  int target_w = tex_w_;
  int target_h = tex_h_;
  UpscaleMode target_mode = tex_mode_;
  if (target_w <= 0 || target_h <= 0) {
    if (emu_thread_.running()) {
      if (const auto* cur = mailbox_.current_acquired(); cur != nullptr) {
        target_w = cur->w;
        target_h = cur->h;
        target_mode = cur->mode;
      }
    } else {
      target_w = upscaler_.output_width();
      target_h = upscaler_.output_height();
      target_mode = upscaler_.mode();
    }
  }
  if (target_w > 0 && target_h > 0) {
    if (!recreate_frame_texture(target_w, target_h, target_mode) &&
        device_reset) {
      if (recreate_renderer_after_reset()) {
        recreate_frame_texture(target_w, target_h, target_mode);
      }
    }
  } else if (device_reset) {
    recreate_renderer_after_reset();
  }
  present_.texture_replaced();
}

void SdlHost::process_sdl_events(bool& running) {
  if (!emu_thread_.running()) {
    view_status_ = session_.status();
  }
  const bool headless = !opts_.headless_script.empty();
  SDL_Event ev;
  while (SDL_PollEvent(&ev)) {
    if (ev.type == SDL_RENDER_TARGETS_RESET ||
        ev.type == SDL_RENDER_DEVICE_RESET) {
      handle_render_reset(ev.type == SDL_RENDER_DEVICE_RESET);
      continue;
    }
    if (headless) {
      if (ev.type == SDL_WINDOWEVENT) {
        present_.request_redraw();
      }
      continue;
    }
    switch (ev.type) {
      case SDL_QUIT:
        running = false;
        break;

      case SDL_WINDOWEVENT:
        present_.request_redraw();
        if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
            ev.window.event == SDL_WINDOWEVENT_RESIZED ||
            ev.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED) {
          const ViewportRect vp = compute_window_viewport();
          const int next_scale = std::clamp(
              (vp.h + VgaMode13Video::kHeight / 2) / VgaMode13Video::kHeight, 1,
              4);
          if (next_scale != cached_cursor_scale_) {
            rebuild_hardware_cursor();
          }
        } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
          pressed_xt_scancodes_.fill(0u);
          gamepad_axis_dirs_.fill(false);
          gamepad_dpad_dirs_.fill(false);
          gamepad_dirs_.fill(false);
          gamepad_held_scancodes_.fill(false);
          send(HostCmd::set_turbo(false));
          send(HostCmd::simple(HostCmdType::ReleaseAllKeys));
          for (int btn = 0; btn < 3; ++btn) {
            send(HostCmd::mouse_button(btn, false));
          }
          update_window_title_inline();
        }
        break;

      case SDL_AUDIODEVICEREMOVED:
        if (ev.adevice.iscapture == 0 && audio_dev_ != 0 &&
            ev.adevice.which == audio_dev_) {
          SDL_CloseAudioDevice(audio_dev_);
          audio_dev_ = 0;
          machine_.audio().set_output_enabled(false);
          machine_.audio().drain_consumer();
        }
        break;

      case SDL_AUDIODEVICEADDED:
        if (ev.adevice.iscapture == 0 && audio_dev_ == 0 &&
            opts_.headless_script.empty()) {
          open_audio_device(false, /*start_paused=*/true);
          if (audio_dev_ != 0) {
            machine_.audio().drain_consumer();
            machine_.audio().set_output_enabled(true);
            SDL_PauseAudioDevice(audio_dev_, 0);
          }
        }
        break;

      case SDL_CONTROLLERDEVICEADDED:
        open_first_gamepad();
        break;

      case SDL_CONTROLLERDEVICEREMOVED:
        if (gamepad_ != nullptr) {
          const SDL_Joystick* joy = SDL_GameControllerGetJoystick(gamepad_);
          if (joy != nullptr &&
              SDL_JoystickInstanceID(const_cast<SDL_Joystick*>(joy)) ==
                  ev.cdevice.which) {
            close_gamepad();
            open_first_gamepad();
          }
        }
        break;

      case SDL_CONTROLLERAXISMOTION:
        handle_gamepad_axis(ev.caxis.axis, ev.caxis.value);
        break;

      case SDL_CONTROLLERBUTTONDOWN:
      case SDL_CONTROLLERBUTTONUP:
        handle_gamepad_button(ev.cbutton.button,
                              ev.type == SDL_CONTROLLERBUTTONDOWN);
        break;

      case SDL_MOUSEMOTION: {
        int sx = 0, sy = 0;
        window_to_screen_coords(ev.motion.x, ev.motion.y, sx, sy);
        send(HostCmd::mouse_pos(sx, sy));
        break;
      }

      case SDL_MOUSEBUTTONDOWN:
      case SDL_MOUSEBUTTONUP: {
        const bool pressed = (ev.type == SDL_MOUSEBUTTONDOWN);
        int sx = 0, sy = 0;
        window_to_screen_coords(ev.button.x, ev.button.y, sx, sy);
        send(HostCmd::mouse_pos(sx, sy));
        if (ev.button.button == SDL_BUTTON_LEFT) {
          send(HostCmd::mouse_button(0, pressed));
        } else if (ev.button.button == SDL_BUTTON_RIGHT) {
          send(HostCmd::mouse_button(1, pressed));
        } else if (ev.button.button == SDL_BUTTON_MIDDLE) {
          send(HostCmd::mouse_button(2, pressed));
        }
        break;
      }

      case SDL_KEYDOWN:
        handle_keydown(ev.key);
        break;

      case SDL_KEYUP:
        handle_keyup(ev.key);
        break;

      default:
        break;
    }
  }
}

std::uint64_t SdlHost::upload_rects(const std::uint32_t* argb,
                                    std::span<const UpscaleDirtyRect> rects) {
  if (texture_ == nullptr || rects.empty() || tex_w_ <= 0 || tex_h_ <= 0) {
    return 0;
  }
  const int pitch = tex_w_ * static_cast<int>(sizeof(std::uint32_t));
  std::uint64_t covered = 0;
  for (const UpscaleDirtyRect& r : rects) {
    covered +=
        static_cast<std::uint64_t>(r.w) * static_cast<std::uint64_t>(r.h);
  }
  const std::uint64_t frame_px =
      static_cast<std::uint64_t>(tex_w_) * static_cast<std::uint64_t>(tex_h_);
  if (covered * 10u > frame_px * 6u) {
    SDL_UpdateTexture(texture_, nullptr, argb, pitch);
    return frame_px;
  }
  for (const UpscaleDirtyRect& r : rects) {
    const SDL_Rect rect{r.x, r.y, r.w, r.h};
    SDL_UpdateTexture(texture_, &rect,
                      argb + static_cast<std::size_t>(r.y) *
                                 static_cast<std::size_t>(tex_w_) +
                          static_cast<std::size_t>(r.x),
                      pitch);
  }
  return covered;
}

void SdlHost::present_texture() {
  const ViewportRect rvp = compute_renderer_viewport();
  SDL_Rect dst{rvp.x, rvp.y, rvp.w, rvp.h};
  SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
  SDL_RenderClear(renderer_);
  if (texture_) {
    SDL_RenderCopy(renderer_, texture_, nullptr, &dst);
  }
  SDL_RenderPresent(renderer_);
}

void SdlHost::present_gpu_texture() {
  if (!gl_renderer_ || !window_) {
    return;
  }
  int dw = VgaMode13Video::kWidth;
  int dh = VgaMode13Video::kHeight;
  if (!get_drawable_size(dw, dh)) {
    SDL_GetWindowSize(window_, &dw, &dh);
  }
  const ViewportRect rvp = compute_aspect_viewport(dw, dh, aspect_mode_);
  gl_renderer_->present(dw, dh, rvp.x, rvp.y, rvp.w, rvp.h);
  SDL_GL_SwapWindow(window_);
}

void SdlHost::render_and_present(bool& force_full_upscale) {
  const bool profiling = profiler_.enabled();
  session_.produce_frame(force_full_upscale,
                         profiling ? &profile_row_ : nullptr);

  FrameProfiler::Clock::time_point t_upload0;
  FrameProfiler::Clock::time_point t_present0;
  if (profiling) {
    t_upload0 = FrameProfiler::Clock::now();
  }
  if (PresentTracker::needs_new_texture(
          texture_ != nullptr, tex_w_, tex_h_, tex_mode_,
          upscaler_.output_width(), upscaler_.output_height(),
          upscaler_.mode())) {
    if (!recreate_frame_texture(upscaler_.output_width(),
                                upscaler_.output_height(), upscaler_.mode()) &&
        upscaler_.mode() != UpscaleMode::Nearest) {
      upscaler_.set_mode(UpscaleMode::Nearest);
      session_.produce_frame(force_full_upscale, nullptr);
      recreate_frame_texture(upscaler_.output_width(),
                             upscaler_.output_height(), upscaler_.mode());
      update_window_title_inline();
    }
    present_.texture_replaced();
  }
  const UpscaleDirtyRect whole{
      .has_changes = true, .x = 0, .y = 0, .w = tex_w_, .h = tex_h_};
  const std::uint64_t uploaded_px = upload_rects(
      upscaler_.output_argb().data(),
      present_.uploaded_gen() == 0u
          ? std::span<const UpscaleDirtyRect>(&whole, 1u)
          : session_.frame_rects());
  present_.finish_upload(presented_frames_ + 1u, uploaded_px);

  if (profiling) {
    t_present0 = FrameProfiler::Clock::now();
  }
  present_texture();
  present_.presented();

  if (profiling) {
    const auto t_end = FrameProfiler::Clock::now();
    profile_row_.frame = presented_frames_;
    profile_row_.upload_ms = FrameProfiler::ms_between(t_upload0, t_present0);
    profile_row_.present_ms = FrameProfiler::ms_between(t_present0, t_end);
    profile_row_.dirty_px = uploaded_px;
    profiler_.write(profile_row_);
    profile_row_ = FrameProfileRow{};
  }
  ++presented_frames_;
}

bool SdlHost::present_slot(const FrameMailbox::Slot& slot) {
  const bool profiling = profiler_.enabled();
  FrameProfiler::Clock::time_point t_upload0;
  FrameProfiler::Clock::time_point t_present0;
  if (profiling) {
    t_upload0 = FrameProfiler::Clock::now();
  }
  if (PresentTracker::needs_new_texture(texture_ != nullptr, tex_w_, tex_h_,
                                        tex_mode_, slot.w, slot.h, slot.mode)) {
    if (!recreate_frame_texture(slot.w, slot.h, slot.mode)) {
      if (recreate_renderer_after_reset() &&
          recreate_frame_texture(slot.w, slot.h, slot.mode)) {
        present_.texture_replaced();
      } else {
        if (present_.take_scale_fallback(slot.mode)) {
          send(HostCmd::set_scale(UpscaleMode::Nearest));
        }
        return false;
      }
    } else {
      present_.texture_replaced();
    }
  }
  FrameMailbox::changed_rects(slot, present_.uploaded_gen(), upload_rects_);
  const std::uint64_t uploaded_px =
      upload_rects(slot.argb.data(), upload_rects_);
  const bool present = present_.finish_upload(slot.gen, uploaded_px);
  if (slot.status != view_status_) {
    update_window_title(slot.status);
  }

  if (profiling) {
    t_present0 = FrameProfiler::Clock::now();
  }
  if (present) {
    present_texture();
    present_.presented();
    ++presented_frames_;
  }

  if (profiling) {
    FrameProfileRow row = slot.profile;
    row.frame = slot.gen - 1u;
    row.upload_ms = FrameProfiler::ms_between(t_upload0, t_present0);
    row.present_ms =
        present ? FrameProfiler::ms_between(t_present0,
                                            FrameProfiler::Clock::now())
                : 0.0;
    row.dirty_px = uploaded_px;
    profiler_.write(row);
  }
  return present;
}

bool SdlHost::present_gpu_slot(const GpuFrameMailbox::Slot& slot) {
  if (!gl_renderer_ || !window_) {
    return false;
  }
  const bool profiling = profiler_.enabled();
  FrameProfiler::Clock::time_point t_upload0;
  FrameProfiler::Clock::time_point t_present0;
  if (profiling) {
    t_upload0 = FrameProfiler::Clock::now();
  }

  const gpu::GlRenderer::UploadResult up =
      gl_renderer_->upload_and_compose(slot);
  if (!up.ok) {
    if (present_.take_scale_fallback(slot.mode)) {
      send(HostCmd::set_scale(UpscaleMode::Nearest));
    }
    return false;
  }

  const std::uint64_t dirty_work =
      up.recomposed ? std::max<std::uint64_t>(1u, up.uploaded_texels) : 0u;
  const bool present = present_.finish_upload(slot.gen, dirty_work);
  if (slot.status != view_status_) {
    update_window_title(slot.status);
  }

  if (profiling) {
    t_present0 = FrameProfiler::Clock::now();
  }
  if (present) {
    present_gpu_texture();
    present_.presented();
    ++presented_frames_;
  }

  if (profiling) {
    FrameProfileRow row = slot.profile;
    row.frame = slot.gen - 1u;
    row.upload_ms = FrameProfiler::ms_between(t_upload0, t_present0);
    row.present_ms =
        present ? FrameProfiler::ms_between(t_present0,
                                            FrameProfiler::Clock::now())
                : 0.0;
    row.dirty_px = up.uploaded_texels;
    profiler_.write(row);
  }
  return present;
}

void SdlHost::step_headless_frames(int count, bool& running, bool& force_full) {
  FrameProfileRow* const row = profiler_.enabled() ? &profile_row_ : nullptr;
  for (int i = 0; i < count && running && !machine_.exited(); ++i) {
    process_sdl_events(running);
    session_.run_guest_frame(1.0 / 60.0, 0.015, row);
    render_and_present(force_full);
  }
}

bool SdlHost::execute_headless_command(const std::vector<std::string>& parts,
                                       bool& running, bool& force_full) {
  const std::string& op = parts[0];
  if (op == "frames") {
    int count = 0;
    if (parts.size() != 2u ||
        !util::parse_int_strict(parts[1], 1, 1000000, count)) {
      return false;
    }
    step_headless_frames(count, running, force_full);
    return true;
  }
  if (op == "wait_idle") {
    int max_frames = 300;
    if (parts.size() > 2u ||
        (parts.size() == 2u &&
         !util::parse_int_strict(parts[1], 1, 1000000, max_frames))) {
      return false;
    }
    int idle_streak = 0;
    for (int i = 0; i < max_frames && running && !machine_.exited(); ++i) {
      step_headless_frames(1, running, force_full);
      if (machine_.is_waiting_for_input()) {
        if (++idle_streak >= 3) {
          break;
        }
      } else {
        idle_streak = 0;
      }
    }
    return true;
  }
  if (op == "wait_ms") {
    int ms = 0;
    if (parts.size() != 2u ||
        !util::parse_int_strict(parts[1], 0, 3600000, ms)) {
      return false;
    }
    const std::int64_t frames64 = std::max<std::int64_t>(
        1, (static_cast<std::int64_t>(ms) * 60 + 999) / 1000);
    step_headless_frames(static_cast<int>(frames64), running, force_full);
    return true;
  }
  if (op == "key") {
    if (parts.size() != 2u || parts[1].empty()) {
      return false;
    }
    const std::uint8_t sc = headless_key_name_to_scancode(parts[1]);
    if (sc == 0u) {
      return false;
    }
    machine_.inject_key_scancode(sc, true);
    step_headless_frames(3, running, force_full);
    machine_.inject_key_scancode(sc, false);
    step_headless_frames(3, running, force_full);
    return true;
  }
  if (op == "hold") {
    int hold_frames = 0;
    if (parts.size() != 3u ||
        !util::parse_int_strict(parts[2], 1, 10000, hold_frames)) {
      return false;
    }
    const std::uint8_t sc = headless_key_name_to_scancode(parts[1]);
    if (sc == 0u) {
      return false;
    }
    machine_.inject_key_scancode(sc, true);
    step_headless_frames(hold_frames, running, force_full);
    machine_.inject_key_scancode(sc, false);
    step_headless_frames(2, running, force_full);
    return true;
  }
  if (op == "keydown" || op == "keyup") {
    if (parts.size() != 2u || parts[1].empty()) {
      return false;
    }
    const std::uint8_t sc = headless_key_name_to_scancode(parts[1]);
    if (sc == 0u) {
      return false;
    }
    machine_.inject_key_scancode(sc, op == "keydown");
    step_headless_frames(1, running, force_full);
    return true;
  }
  if (op == "move") {
    int sx = 0, sy = 0;
    if (parts.size() != 3u ||
        !util::parse_int_strict(parts[1], -10000, 10000, sx) ||
        !util::parse_int_strict(parts[2], -10000, 10000, sy)) {
      return false;
    }
    machine_.mouse().set_screen_position(sx, sy);
    step_headless_frames(1, running, force_full);
    return true;
  }
  if (op == "click" || op == "rclick") {
    int sx = 0, sy = 0;
    if (parts.size() != 3u ||
        !util::parse_int_strict(parts[1], -10000, 10000, sx) ||
        !util::parse_int_strict(parts[2], -10000, 10000, sy)) {
      return false;
    }
    const int btn = (op == "rclick") ? 1 : 0;
    machine_.mouse().set_screen_position(sx, sy);
    machine_.mouse().set_button(btn, true);
    step_headless_frames(3, running, force_full);
    machine_.mouse().set_button(btn, false);
    step_headless_frames(3, running, force_full);
    return true;
  }
  if (op == "speed") {
    int mult = 1;
    if (parts.size() != 2u || !util::parse_int_strict(parts[1], 1, 4, mult) ||
        (mult != 1 && mult != 2 && mult != 4)) {
      return false;
    }
    machine_.set_base_speed_multiplier(mult);
    update_window_title_inline();
    return true;
  }
  if (op == "scale") {
    UpscaleMode m = upscaler_.mode();
    if (parts.size() != 2u || !PixelUpscaler::parse_mode(parts[1], m)) {
      return false;
    }
    upscaler_.set_mode(m);
    force_full = true;
    step_headless_frames(1, running, force_full);
    update_window_title_inline();
    return true;
  }
  if (op == "aspect") {
    if (parts.size() < 2u) {
      return false;
    }
    std::string spec = parts[1];
    for (std::size_t i = 2; i < parts.size(); ++i) {
      spec += ":" + parts[i];
    }
    AspectMode am = aspect_mode_;
    if (!parse_aspect_mode(spec, am)) {
      return false;
    }
    aspect_mode_ = am;
    update_window_title_inline();
    return true;
  }
  if (op == "screenshot") {
    if (parts.size() < 2u) {
      return false;
    }
    std::string path = parts[1];
    for (std::size_t i = 2; i < parts.size(); ++i) {
      path += ":" + parts[i];
    }
    return png_io::save_argb_png(util::utf8_to_path(path),
                                 upscaler_.output_width(),
                                 upscaler_.output_height(),
                                 upscaler_.output_argb().data());
  }
  if (op == "reset_audio_peak") {
    if (parts.size() != 1u) {
      return false;
    }
    machine_.audio().reset_peak_samples();
    return true;
  }
  if (op == "stats") {
    if (parts.size() != 1u) {
      return false;
    }
    std::cout << "[pal-stats] frames=" << presented_frames_
              << " mode=0x" << std::hex << machine_.video().current_mode()
              << std::dec << " out=" << upscaler_.output_width() << "x"
              << upscaler_.output_height()
              << " scale=" << PixelUpscaler::mode_name(upscaler_.mode())
              << " aspect=" << aspect_mode_name(aspect_mode_)
              << " speed=" << machine_.effective_speed_multiplier() << "x"
              << " audio_frames=" << machine_.audio().total_rendered_frames()
              << " audio_peak=" << machine_.audio().peak_abs_sample()
              << " music_peak=" << machine_.audio().peak_music_sample()
              << " sfx_peak=" << machine_.audio().peak_sfx_sample()
              << " sb_irqs=" << machine_.audio().sb_irq_count()
              << " irq0=" << machine_.irq0_count()
              << " irq1=" << machine_.irq1_count()
              << " irq7=" << machine_.irq7_count()
              << " glyph_tiles=" << machine_.glyph_layer().active_tile_count()
              << " pal_hooks=" << (machine_.pal_hooks_installed() ? 1 : 0)
              << " cheats_anchored=" << (machine_.cheats().anchored() ? 1 : 0)
              << " xms_free_kb=" << machine_.xms().free_kb()
              << " cs:ip=0x" << std::hex << machine_.emu()->x86.R_CS << ":0x"
              << machine_.emu()->x86.R_IP << std::dec << "\n";
    return true;
  }
  if (op == "quit") {
    if (parts.size() != 1u) {
      return false;
    }
    running = false;
    return true;
  }
  return false;
}

int SdlHost::run_headless_script() {
  bool running = true;
  bool force_full = true;
  for (const std::string& raw_cmd : split_tokens(opts_.headless_script, ';')) {
    if (!running || machine_.exited()) {
      break;
    }
    const auto parts = split_tokens(raw_cmd, ':');
    if (parts.empty()) {
      continue;
    }
    if (!execute_headless_command(parts, running, force_full)) {
      std::cerr << "[pal] Invalid headless command: " << raw_cmd << "\n";
      return 2;
    }
  }
  return 0;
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

  const EmuSession::LoopOptions loop_opts{
      .guest_budget_sec = 0.012,
      .drain_audio = false,
      .profiling = profiler_.enabled(),
  };
  const bool use_gpu = (render_backend_ == RenderBackendKind::OpenGL33);
  if (use_gpu) {
    emu_thread_.start(session_, gpu_mailbox_, cmd_queue_, loop_opts);
  } else {
    emu_thread_.start(session_, mailbox_, cmd_queue_, loop_opts);
  }

  bool running = true;
  while (running) {
    process_sdl_events(running);
    if (!running || emu_thread_.finished()) {
      break;
    }
    drain_host_events();

    const auto present_start = Clock::now();
    bool presented = false;
    if (use_gpu) {
      if (const GpuFrameMailbox::Slot* slot = gpu_mailbox_.acquire()) {
        presented = present_gpu_slot(*slot);
      } else if (present_.needs_redraw()) {
        if (present_.uploaded_gen() == 0u || !gl_renderer_ ||
            gl_renderer_->composed_width() <= 0) {
          if (const GpuFrameMailbox::Slot* cur =
                  gpu_mailbox_.current_acquired()) {
            presented = present_gpu_slot(*cur);
          }
        } else {
          present_gpu_texture();
          present_.presented();
          presented = true;
        }
      }
    } else {
      if (const FrameMailbox::Slot* slot = mailbox_.acquire()) {
        presented = present_slot(*slot);
      } else if (present_.needs_redraw()) {
        if (present_.uploaded_gen() == 0u || texture_ == nullptr) {
          if (const FrameMailbox::Slot* cur = mailbox_.current_acquired()) {
            presented = present_slot(*cur);
          }
        } else if (present_.uploaded_gen() > 0u && texture_ != nullptr) {
          present_texture();
          present_.presented();
          presented = true;
        }
      }
    }
    if (presented && !has_vsync_) {
      std::this_thread::sleep_until(present_start + kMinPresentInterval);
    }
    if (use_gpu) {
      gpu_mailbox_.wait_for_fresh_until(Clock::now() + kEventPollInterval);
    } else {
      mailbox_.wait_for_fresh_until(Clock::now() + kEventPollInterval);
    }
  }

  emu_thread_.stop();
  return 0;
}

}  // namespace pal
