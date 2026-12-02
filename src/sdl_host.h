#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "emu_session.h"
#include "fast_travel_overlay.h"
#include "frame_mailbox.h"
#include "frame_profiler.h"
#include "gpu/gpu_frame_mailbox.h"
#include "host_channel.h"
#include "host_options.h"
#include "machine.h"
#include "palette_smoother.h"
#include "present_tracker.h"
#include "render_policy.h"
#include "upscaler.h"

struct SDL_Window;
struct SDL_Renderer;
struct SDL_Texture;
struct SDL_Cursor;
struct SDL_KeyboardEvent;
struct _SDL_GameController;
using SDL_GameController = struct _SDL_GameController;
using SDL_AudioDeviceID = std::uint32_t;

namespace pal {

class ThreadPool;
namespace gpu {
class GlRenderer;
}

class SdlHost {
 public:
  explicit SdlHost(const HostOptions& opts);
  ~SdlHost();

  SdlHost(const SdlHost&) = delete;
  SdlHost& operator=(const SdlHost&) = delete;

  int run();

 private:
  bool init_sdl();
  bool try_init_opengl_backend(const char* title, int win_w, int win_h,
                               std::uint32_t base_win_flags, bool verbose_log);
  bool create_interactive_renderer(bool verbose_log = true);
  bool create_headless_renderer();
  bool recreate_renderer_after_reset();
  void log_render_backend(std::string_view driver,
                          std::string_view gl_renderer) const;
  bool get_drawable_size(int& out_w, int& out_h) const;
  void refresh_display_hz();
  void open_audio_device(bool verbose_log, bool start_paused = false);
  void handle_audio_device_removed(SDL_AudioDeviceID which);
  void handle_audio_device_added();
  void open_first_gamepad();
  void close_gamepad();
  void shutdown_sdl();
  bool recreate_frame_texture(int w, int h, UpscaleMode mode);
  void update_window_title(const HostStatus& status);
  void update_window_title_inline();
  void rebuild_hardware_cursor();

  static ViewportRect clamp_initial_window_size(int win_w, int win_h,
                                                int usable_w, int usable_h,
                                                AspectMode aspect);
  static void map_window_to_screen(int wx, int wy, int ww, int wh, int rw,
                                   int rh, AspectMode aspect, int& out_sx,
                                   int& out_sy);
  static void map_screen_to_window(int sx, int sy, int ww, int wh, int rw,
                                   int rh, AspectMode aspect, int& out_wx,
                                   int& out_wy);
  ViewportRect compute_window_viewport() const;
  ViewportRect compute_renderer_viewport() const;
  void window_to_screen_coords(int wx, int wy, int& out_sx, int& out_sy) const;
  void warp_host_mouse(int screen_x, int screen_y);

  void send(HostCmd cmd);
  void drain_host_events();
  void process_sdl_events(bool& running);
  void handle_render_reset(bool device_reset = false);
  void handle_keydown(const SDL_KeyboardEvent& ev);
  void handle_keyup(const SDL_KeyboardEvent& ev);
  void handle_gamepad_axis(std::uint8_t axis, std::int16_t value);
  void handle_gamepad_button(std::uint8_t button, bool pressed);
  void set_gamepad_dir(int dir_idx, bool down);
  void toggle_travel_overlay();
  void close_travel_overlay(bool unpause);
  void handle_travel_overlay_keydown(const SDL_KeyboardEvent& ev);
  void sync_travel_overlay_texture();

  std::uint64_t upload_rects(const std::uint32_t* argb,
                             std::span<const UpscaleDirtyRect> rects);
  void present_texture();
  void present_gpu_texture();
  void render_and_present(bool& force_full_upscale);
  bool present_slot(const FrameMailbox::Slot& slot);
  bool present_gpu_slot(const GpuFrameMailbox::Slot& slot);
  bool step_gpu_palette_fade();
  bool use_gpu_palette_smoother() const noexcept;
  void configure_palette_smoothing();
  void step_headless_frames(int count, bool& running, bool& force_full);
  bool execute_headless_command(std::string_view raw_cmd,
                                std::span<const std::string_view> parts,
                                bool& running, bool& force_full);
  int run_headless_script();
  int run_interactive();
  void report_profile();

  static void sdl_audio_callback(void* userdata, std::uint8_t* stream, int len);

  HostOptions opts_;
  std::unique_ptr<ThreadPool> pool_;
  X86Machine machine_;
  PixelUpscaler upscaler_;
  EmuSession session_;

  FrameMailbox mailbox_;
  GpuFrameMailbox gpu_mailbox_;
  HostCommandQueue cmd_queue_;
  HostEventQueue event_queue_;
  std::vector<HostEvent> host_events_;
  EmuThread emu_thread_;

  std::uint32_t sdl_init_subsystems_ = 0;
  SDL_Window* window_ = nullptr;
  SDL_Renderer* renderer_ = nullptr;
  SDL_Texture* texture_ = nullptr;
  SDL_Texture* overlay_texture_ = nullptr;
  FastTravelOverlay travel_overlay_{};
  void* gl_context_ = nullptr;
  std::unique_ptr<gpu::GlRenderer> gl_renderer_;
  RenderBackendKind render_backend_ = RenderBackendKind::SdlRenderer;
  SDL_Cursor* color_cursor_ = nullptr;
  SDL_AudioDeviceID audio_dev_ = 0;
  SDL_GameController* gamepad_ = nullptr;
  std::array<bool, 4> gamepad_dirs_{};       // 0=Up, 1=Down, 2=Left, 3=Right
  std::array<bool, 4> gamepad_axis_dirs_{};  // Analog stick contribution
  std::array<bool, 4> gamepad_dpad_dirs_{};  // D-Pad contribution
  std::array<bool, 128> gamepad_held_scancodes_{};  // Held non-dir buttons
  std::array<std::uint8_t, 512> pressed_xt_scancodes_{};  // By SDL_Scancode

  int tex_w_ = 0;
  int tex_h_ = 0;
  UpscaleMode tex_mode_ = UpscaleMode::Sharp4x;
  AspectMode aspect_mode_ = AspectMode::Crt4x3;
  PresentTracker present_;
  std::vector<UpscaleDirtyRect> upload_rects_;
  bool fullscreen_ = false;
  bool has_vsync_ = false;
  int display_refresh_hz_ = 60;
  RenderProfile render_profile_ = RenderProfile::Hardware;
  HostStatus view_status_{};
  bool title_initialized_ = false;
  UpscaleMode title_mode_ = UpscaleMode::Sharp4x;
  int title_speed_multiplier_ = 1;
  AspectMode title_aspect_mode_ = AspectMode::Crt4x3;

  PaletteSmoother gpu_palette_smoother_{};
  PaletteSmoother::Palette gpu_smoothed_pal_{};
  std::uint64_t gpu_last_slot_gen_ = 0u;
  std::chrono::steady_clock::time_point host_clock_epoch_{};

  DosCursorShape cached_cursor_shape_{};
  bool cached_cursor_visible_ = false;
  int cached_cursor_scale_ = 0;

  std::uint64_t presented_frames_ = 0;
  FrameProfiler profiler_;
  FrameProfileRow profile_row_{};

  friend struct SdlHostTestPeer;
};

}  // namespace pal
