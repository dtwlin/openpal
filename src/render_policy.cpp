#include "render_policy.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>

#include "util/string_util.h"

namespace pal {
namespace {

bool contains_ci(std::string_view haystack, std::string_view needle) {
  const auto it = std::search(
      haystack.begin(), haystack.end(), needle.begin(), needle.end(),
      [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) ==
               std::tolower(static_cast<unsigned char>(b));
      });
  return it != haystack.end();
}

}  // namespace

bool parse_renderer_preference(std::string_view text, RendererPreference& out) {
  const std::string lower = util::ascii_lower(text);
  if (lower == "auto") {
    out = RendererPreference::Auto;
  } else if (lower == "gpu") {
    out = RendererPreference::Gpu;
  } else if (lower == "cpu") {
    out = RendererPreference::Cpu;
  } else {
    return false;
  }
  return true;
}

bool parse_aspect_mode(std::string_view text, AspectMode& out) {
  const std::string lower = util::ascii_lower(text);
  if (lower == "4:3" || lower == "4x3" || lower == "crt") {
    out = AspectMode::Crt4x3;
    return true;
  }
  if (lower == "16:10" || lower == "16x10" || lower == "square" ||
      lower == "raw") {
    out = AspectMode::Square16x10;
    return true;
  }
  return false;
}

const char* render_profile_name(RenderProfile profile) noexcept {
  return profile == RenderProfile::Software ? "sw" : "hw";
}

const char* render_backend_name(RenderBackendKind backend) noexcept {
  return backend == RenderBackendKind::OpenGL33 ? "opengl33" : "sdl";
}

const char* aspect_mode_name(AspectMode aspect) noexcept {
  return aspect == AspectMode::Square16x10 ? "16:10" : "4:3";
}

bool is_software_gl_renderer(std::string_view gl_renderer) {
  static constexpr std::array<std::string_view, 9> kCpuRasterizers = {
      "llvmpipe",
      "softpipe",
      "swrast",
      "SVGA3D",
      "lavapipe",
      "SwiftShader",
      "GDI Generic",
      "Microsoft Basic Render Driver",
      "WARP",
  };
  return std::any_of(
      kCpuRasterizers.begin(), kCpuRasterizers.end(),
      [&](std::string_view name) { return contains_ci(gl_renderer, name); });
}

bool should_probe_opengl(RendererPreference pref, bool headless) noexcept {
  return !headless && pref != RendererPreference::Cpu;
}

RenderBackendKind select_render_backend(RendererPreference pref,
                                        const GlCapabilities& caps) noexcept {
  if (pref == RendererPreference::Cpu || !caps.context_ok || !caps.procs_ok) {
    return RenderBackendKind::SdlRenderer;
  }
  if (caps.major_version < 3 ||
      (caps.major_version == 3 && caps.minor_version < 3)) {
    return RenderBackendKind::SdlRenderer;
  }
  if (caps.max_texture_size < kMinOpenGlTextureSize) {
    return RenderBackendKind::SdlRenderer;
  }
  if (pref == RendererPreference::Auto &&
      is_software_gl_renderer(caps.gl_renderer)) {
    return RenderBackendKind::SdlRenderer;
  }
  return RenderBackendKind::OpenGL33;
}

RenderProfile select_render_profile(RendererPreference pref,
                                    std::string_view driver_name,
                                    std::string_view gl_renderer) {
  if (pref == RendererPreference::Gpu) {
    return RenderProfile::Hardware;
  }
  if (pref == RendererPreference::Cpu) {
    return RenderProfile::Software;
  }
  if (driver_name == "software" || is_software_gl_renderer(gl_renderer)) {
    return RenderProfile::Software;
  }
  return RenderProfile::Hardware;
}

bool select_vsync(RenderProfile profile, int refresh_hz) noexcept {
  return profile == RenderProfile::Hardware && refresh_hz >= kMinVsyncRefreshHz;
}

bool use_dummy_video_driver(bool headless, const char* sdl_videodriver_env) {
  return headless &&
         (sdl_videodriver_env == nullptr || sdl_videodriver_env[0] == '\0');
}

const char* preferred_render_driver(bool is_windows) noexcept {
  return is_windows ? "direct3d11" : "opengles2";
}

ViewportRect compute_aspect_viewport(int drawable_w, int drawable_h,
                                     AspectMode aspect) noexcept {
  if (drawable_w <= 0 || drawable_h <= 0) {
    return ViewportRect{};
  }
  const int num = (aspect == AspectMode::Square16x10) ? 16 : 4;
  const int den = (aspect == AspectMode::Square16x10) ? 10 : 3;

  int vp_w = drawable_w;
  int vp_h = drawable_h;
  if (static_cast<std::int64_t>(drawable_w) * den >
      static_cast<std::int64_t>(drawable_h) * num) {
    vp_h = drawable_h;
    vp_w = std::max(1, static_cast<int>(
                           (static_cast<std::int64_t>(drawable_h) * num) / den));
  } else {
    vp_w = drawable_w;
    vp_h = std::max(1, static_cast<int>(
                           (static_cast<std::int64_t>(drawable_w) * den) / num));
  }
  return ViewportRect{
      .x = (drawable_w - vp_w) / 2,
      .y = (drawable_h - vp_h) / 2,
      .w = vp_w,
      .h = vp_h,
  };
}

ViewportRect clamp_initial_window_size(int win_w, int win_h, int usable_w,
                                       int usable_h,
                                       AspectMode aspect) noexcept {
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

void map_window_to_screen(int wx, int wy, int ww, int wh, int rw, int rh,
                          int screen_w, int screen_h, AspectMode aspect,
                          int& out_sx, int& out_sy) noexcept {
  const int kW = std::max(1, screen_w);
  const int kH = std::max(1, screen_h);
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

void map_screen_to_window(int sx, int sy, int ww, int wh, int rw, int rh,
                          int screen_w, int screen_h, AspectMode aspect,
                          int& out_wx, int& out_wy) noexcept {
  const int kW = std::max(1, screen_w);
  const int kH = std::max(1, screen_h);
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

}  // namespace pal
