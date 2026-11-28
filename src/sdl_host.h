#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "cheats.h"
#include "emu_session.h"
#include "frame_mailbox.h"
#include "frame_profiler.h"
#include "gpu/gl_renderer.h"
#include "gpu/gpu_frame_mailbox.h"
#include "host_channel.h"
#include "machine.h"
#include "present_tracker.h"
#include "render_policy.h"
#include "upscaler.h"
#include "util/thread_pool.h"

struct SDL_Window;
struct SDL_Renderer;
struct SDL_Texture;
struct SDL_Cursor;
struct SDL_KeyboardEvent;
struct _SDL_GameController;
using SDL_GameController = struct _SDL_GameController;
using SDL_AudioDeviceID = std::uint32_t;

namespace pal {

struct HostOptions {
  std::filesystem::path game_dir;
  std::filesystem::path save_dir;
  std::shared_ptr<const EmbeddedGameVfs> embedded_vfs;
  std::string load_save_spec;
  std::string exe_name;
  UpscaleMode upscale_mode = UpscaleMode::Xbr4x;
  AspectMode aspect_mode = AspectMode::Crt4x3;
  RendererPreference renderer = RendererPreference::Auto;
  int window_scale = 4;  // 4x -> 1280x960 (4:3) or 1280x800 (16:10)
  bool fullscreen = false;
  bool skip_intro = false;
  bool mouse_warp = true;
  bool high_dpi_font = true;
  bool wasd_movement = false;  // Opt-in; default preserves PAL's native A/W/S/E/R/F/Q
  int speed_multiplier = 1;
  int music_vol = 100;
  int sfx_vol = 100;
  CheatConfig cheats{};
  std::string headless_script;
  std::filesystem::path profile_frames_path;
  unsigned threads = 0;
  bool deterministic = false;
};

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
  bool recreate_renderer_after_reset();
  bool get_drawable_size(int& out_w, int& out_h) const;
  void open_audio_device(bool verbose_log, bool start_paused = false);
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

  std::uint64_t upload_rects(const std::uint32_t* argb,
                             std::span<const UpscaleDirtyRect> rects);
  void present_texture();
  void present_gpu_texture();
  void render_and_present(bool& force_full_upscale);
  bool present_slot(const FrameMailbox::Slot& slot);
  bool present_gpu_slot(const GpuFrameMailbox::Slot& slot);
  void step_headless_frames(int count, bool& running, bool& force_full);
  bool execute_headless_command(const std::vector<std::string>& parts,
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
  UpscaleMode tex_mode_ = UpscaleMode::Xbr4x;
  AspectMode aspect_mode_ = AspectMode::Crt4x3;
  PresentTracker present_;
  std::vector<UpscaleDirtyRect> upload_rects_;
  bool fullscreen_ = false;
  bool has_vsync_ = false;
  RenderProfile render_profile_ = RenderProfile::Hardware;
  HostStatus view_status_{};

  DosCursorShape cached_cursor_shape_{};
  bool cached_cursor_visible_ = false;
  int cached_cursor_scale_ = 0;

  std::uint64_t presented_frames_ = 0;
  FrameProfiler profiler_;
  FrameProfileRow profile_row_{};

  friend struct SdlHostTestPeer;
};

}  // namespace pal
