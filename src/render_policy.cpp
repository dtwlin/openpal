#include "render_policy.h"

#include <algorithm>
#include <array>
#include <cctype>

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

}  // namespace pal
