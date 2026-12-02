#include "sdl_host.h"

#include <SDL2/SDL.h>

#include <algorithm>
#include <iostream>
#include <string>
#include <string_view>

#include "gpu/gl_renderer.h"
#include "util/simd_blend.h"

namespace pal {
namespace {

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

int query_window_refresh_hz(SDL_Window* window) {
  if (window == nullptr) {
    return 0;
  }
  SDL_DisplayMode display_mode{};
  const int display_idx = SDL_GetWindowDisplayIndex(window);
  if (display_idx >= 0) {
    if (SDL_GetCurrentDisplayMode(display_idx, &display_mode) == 0 &&
        display_mode.refresh_rate > 0) {
      return display_mode.refresh_rate;
    }
    if (SDL_GetDesktopDisplayMode(display_idx, &display_mode) == 0 &&
        display_mode.refresh_rate > 0) {
      return display_mode.refresh_rate;
    }
  }
  if (SDL_GetWindowDisplayMode(window, &display_mode) == 0 &&
      display_mode.refresh_rate > 0) {
    return display_mode.refresh_rate;
  }
  return 0;
}

}  // namespace

void SdlHost::refresh_display_hz() {
  const int refresh_hz = query_window_refresh_hz(window_);
  display_refresh_hz_ = (refresh_hz > 0) ? refresh_hz : 60;
}

void SdlHost::log_render_backend(std::string_view driver,
                                 std::string_view gl_renderer) const {
  const UpscaleMode active_mode =
      emu_thread_.running() ? view_status_.mode : upscaler_.mode();
  std::cout << "[pal-render] backend="
            << render_backend_name(render_backend_)
            << " driver=" << (driver.empty() ? "unknown" : driver)
            << " gl_renderer=" << (gl_renderer.empty() ? "none" : gl_renderer)
            << " profile=" << render_profile_name(render_profile_)
            << " vsync=" << (has_vsync_ ? 1 : 0)
            << " scale=" << PixelUpscaler::mode_name(active_mode)
            << " font=" << font_scale_mode_name(opts_.font_scale_mode)
            << " aspect=" << aspect_mode_name(aspect_mode_)
            << " smooth_fade="
            << ((opts_.smooth_fade && !opts_.deterministic) ? 1 : 0)
            << " simd=" << simd::level_name(simd::active_level()) << "\n";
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

  const int refresh_hz = query_window_refresh_hz(window_);
  display_refresh_hz_ = (refresh_hz > 0) ? refresh_hz : 60;
  has_vsync_ = select_vsync(render_profile_, refresh_hz) &&
               (SDL_GL_SetSwapInterval(1) == 0);
  if (!has_vsync_) {
    SDL_GL_SetSwapInterval(0);
  }

  upscaler_.set_canvas_enabled(false);
  present_.texture_replaced();

  if (verbose_log) {
    log_render_backend("opengl", gl_renderer_str);
  }
  return true;
}

bool SdlHost::create_headless_renderer() {
  render_backend_ = RenderBackendKind::SdlRenderer;
  upscaler_.set_canvas_enabled(true);
  renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_ACCELERATED);
  if (!renderer_) {
    renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_SOFTWARE);
  }
  if (!renderer_) {
    std::cerr << "[pal] SDL_CreateRenderer failed: " << SDL_GetError() << "\n";
    return false;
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

  const int refresh_hz = query_window_refresh_hz(window_);
  display_refresh_hz_ = (refresh_hz > 0) ? refresh_hz : 60;
#if SDL_VERSION_ATLEAST(2, 0, 18)
  has_vsync_ = select_vsync(render_profile_, refresh_hz) &&
               SDL_RenderSetVSync(renderer_, 1) == 0;
#else
  (void)refresh_hz;
  has_vsync_ = false;
#endif

  if (verbose_log) {
    log_render_backend(driver, gl_renderer);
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
    travel_overlay_.mark_dirty();
    return gl_renderer_ != nullptr;
  }
  if (overlay_texture_ != nullptr) {
    SDL_DestroyTexture(overlay_texture_);
    overlay_texture_ = nullptr;
  }
  travel_overlay_.mark_dirty();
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
  return opts_.headless_script.empty() ? create_interactive_renderer(false)
                                       : create_headless_renderer();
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

ViewportRect SdlHost::clamp_initial_window_size(int win_w, int win_h,
                                                int usable_w, int usable_h,
                                                AspectMode aspect) {
  return pal::clamp_initial_window_size(win_w, win_h, usable_w, usable_h,
                                        aspect);
}

void SdlHost::map_window_to_screen(int wx, int wy, int ww, int wh, int rw,
                                   int rh, AspectMode aspect, int& out_sx,
                                   int& out_sy) {
  pal::map_window_to_screen(wx, wy, ww, wh, rw, rh, VgaMode13Video::kWidth,
                            VgaMode13Video::kHeight, aspect, out_sx, out_sy);
}

void SdlHost::map_screen_to_window(int sx, int sy, int ww, int wh, int rw,
                                   int rh, AspectMode aspect, int& out_wx,
                                   int& out_wy) {
  pal::map_screen_to_window(sx, sy, ww, wh, rw, rh, VgaMode13Video::kWidth,
                            VgaMode13Video::kHeight, aspect, out_wx, out_wy);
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

void SdlHost::handle_render_reset(bool device_reset) {
  if (render_backend_ == RenderBackendKind::OpenGL33) {
    if (gl_renderer_) {
      gl_renderer_->reset_tracking();
    }
    travel_overlay_.mark_dirty();
    gpu_palette_smoother_.reset();
    gpu_last_slot_gen_ = 0u;
    present_.texture_replaced();
    return;
  }
  if (overlay_texture_ != nullptr) {
    SDL_DestroyTexture(overlay_texture_);
    overlay_texture_ = nullptr;
  }
  travel_overlay_.mark_dirty();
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

void SdlHost::sync_travel_overlay_texture() {
  if (render_backend_ == RenderBackendKind::OpenGL33) {
    if (!gl_renderer_) {
      return;
    }
    if (!travel_overlay_.visible()) {
      gl_renderer_->set_overlay_visible(false);
      return;
    }
    const bool was_dirty = travel_overlay_.dirty();
    const auto& px = travel_overlay_.pixels();
    if (was_dirty || !gl_renderer_->overlay_visible()) {
      if (gl_renderer_->upload_overlay(px.data(), FastTravelOverlay::kWidth,
                                       FastTravelOverlay::kHeight)) {
        gl_renderer_->set_overlay_visible(true);
      } else {
        travel_overlay_.mark_dirty();
      }
    }
    return;
  }
  if (!travel_overlay_.visible() || renderer_ == nullptr) {
    return;
  }
  bool recreated = false;
  if (overlay_texture_ == nullptr) {
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    overlay_texture_ = SDL_CreateTexture(
        renderer_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
        FastTravelOverlay::kWidth, FastTravelOverlay::kHeight);
    if (overlay_texture_ == nullptr) {
      return;
    }
    SDL_SetTextureBlendMode(overlay_texture_, SDL_BLENDMODE_BLEND);
#if SDL_VERSION_ATLEAST(2, 0, 12)
    SDL_SetTextureScaleMode(overlay_texture_, SDL_ScaleModeLinear);
#endif
    recreated = true;
  }
  if (recreated || travel_overlay_.dirty()) {
    const auto& px = travel_overlay_.pixels();
    if (SDL_UpdateTexture(overlay_texture_, nullptr, px.data(),
                          FastTravelOverlay::kWidth *
                              static_cast<int>(sizeof(std::uint32_t))) != 0) {
      travel_overlay_.mark_dirty();
    }
  }
}

void SdlHost::present_texture() {
  if (renderer_ == nullptr) {
    return;
  }
  sync_travel_overlay_texture();
  const ViewportRect rvp = compute_renderer_viewport();
  SDL_Rect dst{rvp.x, rvp.y, rvp.w, rvp.h};
  SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
  SDL_RenderClear(renderer_);
  if (texture_) {
    SDL_RenderCopy(renderer_, texture_, nullptr, &dst);
  }
  if (travel_overlay_.visible() && overlay_texture_ != nullptr) {
    SDL_RenderCopy(renderer_, overlay_texture_, nullptr, &dst);
  }
  SDL_RenderPresent(renderer_);
}

void SdlHost::present_gpu_texture() {
  if (!gl_renderer_ || !window_) {
    return;
  }
  sync_travel_overlay_texture();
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
  const bool do_present =
      present_.finish_upload(presented_frames_ + 1u, uploaded_px);

  if (profiling) {
    t_present0 = FrameProfiler::Clock::now();
  }
  if (do_present) {
    present_texture();
    present_.presented();
  }

  if (profiling) {
    profile_row_.frame = presented_frames_;
    profile_row_.upload_ms = FrameProfiler::ms_between(t_upload0, t_present0);
    profile_row_.present_ms =
        do_present
            ? FrameProfiler::ms_between(t_present0,
                                        FrameProfiler::Clock::now())
            : 0.0;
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

bool SdlHost::step_gpu_palette_fade() {
  if (!gpu_palette_smoother_.is_animating() || !gl_renderer_ || !window_) {
    return false;
  }
  const double now_sec =
      std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                    host_clock_epoch_)
          .count();
  if (!gpu_palette_smoother_.sample(now_sec, gpu_smoothed_pal_)) {
    return false;
  }
  if (!gl_renderer_->recompose_with_palette(gpu_smoothed_pal_)) {
    return false;
  }
  present_gpu_texture();
  present_.presented();
  ++presented_frames_;
  return true;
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

  int vram_changed_tiles = 0;
  if (gpu_last_slot_gen_ != 0u) {
    for (std::uint64_t g : slot.vram_tile_gen) {
      if (g > gpu_last_slot_gen_) {
        ++vram_changed_tiles;
      }
    }
  }
  gpu_last_slot_gen_ = slot.gen;

  const std::array<std::uint32_t, 256>* pal_override = nullptr;
  if (gpu_palette_smoother_.enabled()) {
    const double now_sec =
        std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                      host_clock_epoch_)
            .count();
    gpu_palette_smoother_.on_guest_frame(slot.palette_argb, slot.palette_gen,
                                         vram_changed_tiles, now_sec,
                                         slot.status.speed_multiplier);
    gpu_palette_smoother_.sample(now_sec, gpu_smoothed_pal_);
    pal_override = &gpu_smoothed_pal_;
  }

  const gpu::GlRenderer::UploadResult up =
      gl_renderer_->upload_and_compose(slot, pal_override);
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

}  // namespace pal
