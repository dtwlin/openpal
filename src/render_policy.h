#pragma once

#include <cstdint>
#include <string_view>

#include "upscale_types.h"

namespace pal {

enum class RendererPreference : std::uint8_t {
  Auto = 0,
  Gpu,
  Cpu,
};

enum class RenderProfile : std::uint8_t {
  Hardware = 0,
  Software,
};

enum class RenderBackendKind : std::uint8_t {
  SdlRenderer = 0,
  OpenGL33 = 1,
};

// Display aspect ratio: authentic 4:3 CRT (1.2x vertical stretch of 320x200)
// vs 16:10 square pixels (toggled via F7 or --aspect).
enum class AspectMode : std::uint8_t {
  Crt4x3 = 0,
  Square16x10 = 1,
};

struct GlCapabilities {
  bool context_ok = false;
  bool procs_ok = false;
  int major_version = 0;
  int minor_version = 0;
  int max_texture_size = 0;
  std::string_view gl_renderer;
};

struct ViewportRect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

inline constexpr int kMinOpenGlTextureSize = 2048;
inline constexpr int kMinVsyncRefreshHz = 55;

bool parse_renderer_preference(std::string_view text, RendererPreference& out);
bool parse_aspect_mode(std::string_view text, AspectMode& out);
const char* render_profile_name(RenderProfile profile) noexcept;
const char* render_backend_name(RenderBackendKind backend) noexcept;
const char* aspect_mode_name(AspectMode aspect) noexcept;

bool is_software_gl_renderer(std::string_view gl_renderer);
bool should_probe_opengl(RendererPreference pref, bool headless) noexcept;
RenderBackendKind select_render_backend(RendererPreference pref,
                                        const GlCapabilities& caps) noexcept;
RenderProfile select_render_profile(RendererPreference pref,
                                    std::string_view driver_name,
                                    std::string_view gl_renderer);
bool select_vsync(RenderProfile profile, int refresh_hz) noexcept;
bool use_dummy_video_driver(bool headless, const char* sdl_videodriver_env);
const char* preferred_render_driver(bool is_windows) noexcept;

// Computes centered letterboxed/pillarboxed viewport matching `aspect` inside
// `drawable_w x drawable_h`.
ViewportRect compute_aspect_viewport(int drawable_w, int drawable_h,
                                     AspectMode aspect) noexcept;

// Clamps requested initial window size to fit within display usable bounds
// while preserving `aspect`.
ViewportRect clamp_initial_window_size(int win_w, int win_h, int usable_w,
                                       int usable_h,
                                       AspectMode aspect) noexcept;

// Maps host window coordinates `(wx, wy)` (window size `ww x wh`, drawable size
// `rw x rh`) into logical Mode 13h screen coordinates `0..screen_w-1` /
// `0..screen_h-1`.
void map_window_to_screen(int wx, int wy, int ww, int wh, int rw, int rh,
                          int screen_w, int screen_h, AspectMode aspect,
                          int& out_sx, int& out_sy) noexcept;

// Maps logical Mode 13h screen coordinates `(sx, sy)` into host window
// coordinates `(out_wx, out_wy)`.
void map_screen_to_window(int sx, int sy, int ww, int wh, int rw, int rh,
                          int screen_w, int screen_h, AspectMode aspect,
                          int& out_wx, int& out_wy) noexcept;

}  // namespace pal
