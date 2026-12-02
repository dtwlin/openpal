#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "audio.h"
#include "cheats.h"
#include "endings.h"
#include "dos/dos_kernel.h"
#include "dos/ems.h"
#include "dos/keyboard.h"
#include "dos/mouse.h"
#include "dos/vfs.h"
#include "dos/xms.h"
#include "glyph_layer.h"
#include "midi_synth.h"
#include "video.h"
#include "x86emu_clean.h"

namespace pal {

struct MachineConfig {
  std::filesystem::path game_dir;
  std::filesystem::path save_dir;
  std::shared_ptr<const EmbeddedGameVfs> embedded_vfs;
  std::string load_save_spec;  // Optional `--load-save <PATH|0..48>`
  std::string exe_name;        // Override executable (default: PAL!.EXE)
  bool skip_intro = false;
  bool mouse_warp = true;
  FontScaleMode font_scale_mode = FontScaleMode::Unscaled;
  MusicMode music_mode = MusicMode::Opl;
  std::filesystem::path soundfont_path;
  std::shared_ptr<MidiEventSink> midi_synth;
  int speed_multiplier = 1;  // 1, 2, or 4 (Tab overrides to 16 while held)
  int music_vol = 100;       // 0..100
  int sfx_vol = 100;         // 0..100
  bool deterministic = false;
  EndingsMode endings_mode = EndingsMode::Canonical;
  CheatConfig cheats{};
};

enum class GuestYieldReason : std::uint8_t {
  None = 0,
  Budget,
  Idle,
  Stalled,
  Exited,
};

constexpr const char* guest_yield_reason_name(GuestYieldReason r) {
  switch (r) {
    case GuestYieldReason::None:
      return "none";
    case GuestYieldReason::Budget:
      return "budget";
    case GuestYieldReason::Idle:
      return "idle";
    case GuestYieldReason::Stalled:
      return "stalled";
    case GuestYieldReason::Exited:
      return "exited";
  }
  return "none";
}

struct GuestFrameStats {
  std::uint64_t guest_instrs = 0;
  GuestYieldReason yield_reason = GuestYieldReason::None;
};

class X86Machine {
 public:
  static constexpr std::size_t kGuestRamBytes = 1048576u + 65536u;
  static constexpr double kPitBaseHz = 1193182.0;
  static constexpr double kDeterministicInstrsPerSec = 13.2e6;

  explicit X86Machine(const MachineConfig& cfg = {});
  ~X86Machine();

  X86Machine(const X86Machine&) = delete;
  X86Machine& operator=(const X86Machine&) = delete;

  bool boot(std::string_view program = "", std::string_view cmd_tail = "");

  void load_synthetic_code(std::uint16_t seg, std::uint16_t off,
                           std::span<const std::uint8_t> code,
                           std::uint16_t stack_seg = 0x1000u,
                           std::uint16_t stack_sp = 0xFFFEu);

  void run_frame(double dt_sec, double max_cpu_budget_sec = 0.008);

  void set_deterministic(bool enabled);
  bool deterministic() const { return deterministic_; }

  void step_instructions(std::uint64_t max_instructions);

  const GuestFrameStats& last_frame_stats() const { return last_frame_stats_; }

  bool exited() const { return dos_.program_exited(); }
  std::uint8_t exit_code() const { return dos_.exit_code(); }
  bool is_waiting_for_input() const { return yield_burst_now_; }

  // Speed multiplier controls (`F4` cycles 1x/2x/4x; Hold-`Tab` = 16x Turbo).
  void set_base_speed_multiplier(int mult);
  int base_speed_multiplier() const { return base_speed_mult_; }
  int cycle_base_speed_multiplier();
  void set_turbo_held(bool held) { turbo_held_ = held; }
  int effective_speed_multiplier() const {
    return (turbo_held_ || intro_skip_boosting_) ? 16 : base_speed_mult_;
  }

  // Host keyboard input routing (pushes 1-byte XT scancode for PAL's direct
  // INT 09h handler AND synchronizes BIOS shift flags).
  void inject_key_scancode(std::uint8_t scancode_7bit, bool pressed);
  void release_all_keys();

  // Returns true if PAL!.EXE has hooked IVT[0x09] away from our BIOS stub.
  bool guest_hooked_int09() const;

  x86emu_t* emu() { return emu_; }
  const x86emu_t* emu() const { return emu_; }
  std::uint8_t* guest_ram() { return guest_ram_.data(); }
  const std::uint8_t* guest_ram() const { return guest_ram_.data(); }

  VgaMode13Video& video() { return video_; }
  const VgaMode13Video& video() const { return video_; }
  GlyphLayer4x& glyph_layer() { return glyph_layer_; }
  const GlyphLayer4x& glyph_layer() const { return glyph_layer_; }
  MixedAudio& audio() { return audio_; }
  const MixedAudio& audio() const { return audio_; }
  Keyboard8042& keyboard() { return keyboard_; }
  const Keyboard8042& keyboard() const { return keyboard_; }
  MouseHle& mouse() { return mouse_; }
  const MouseHle& mouse() const { return mouse_; }
  DosKernel& dos() { return dos_; }
  const DosKernel& dos() const { return dos_; }
  XmsManager& xms() { return xms_; }
  const XmsManager& xms() const { return xms_; }
  EmsManager& ems() { return ems_; }
  const EmsManager& ems() const { return ems_; }
  CheatEngine& cheats() { return cheats_; }
  const CheatEngine& cheats() const { return cheats_; }
  CaseInsensitiveVfs& vfs() { return vfs_; }
  const CaseInsensitiveVfs& vfs() const { return vfs_; }

  bool pal_hooks_installed() const noexcept { return pal_ticks_found_; }
  bool pal_idle_hooks_installed() const noexcept {
    return pal_delay_loop_.valid() || pal_wait_frame_loop_.valid() ||
           pal_key_poll_hooked_;
  }
  bool pal_battle_exp_hooked() const noexcept { return pal_battle_exp_hooked_; }
  bool pal_mpu401_pb_hooked() const noexcept { return pal_mpu401_pb_hooked_; }
  bool pal_overworld_hooked() const noexcept { return pal_overworld_hooked_; }
  std::uint64_t irq0_count() const noexcept { return irq0_count_; }
  std::uint64_t irq1_count() const noexcept { return irq1_count_; }
  std::uint64_t irq7_count() const noexcept { return irq7_count_; }

  // Fast-travel catalog, warp queueing, and live overworld telemetry.
  std::shared_ptr<const FastTravelCatalog> build_travel_catalog();
  std::shared_ptr<const FastTravelCatalog> travel_catalog() const noexcept {
    return travel_catalog_;
  }
  bool request_warp(const WarpRequest& req);
  bool warp_pending() const noexcept { return pending_warp_.has_value(); }
  std::uint32_t warp_completed_gen() const noexcept {
    return warp_completed_gen_;
  }
  bool in_overworld() const noexcept {
    return pal_overworld_hooked_ && overworld_age_sec_ <= 0.25;
  }
  std::uint16_t current_scene() const noexcept { return current_scene_; }
  std::uint8_t current_tile_x() const noexcept { return current_tile_x_; }
  std::uint8_t current_tile_y() const noexcept { return current_tile_y_; }

 private:
  static constexpr std::uint16_t kBiosRomSeg = 0xF000u;
  static constexpr std::uint8_t kTrapBiosInt09 = 0xF3u;
  static constexpr std::uint8_t kTrapPalBig5Glyph = 0xF4u;
  static constexpr std::uint8_t kTrapPalSaveScreen = 0xF5u;
  static constexpr std::uint8_t kTrapPalRestoreScreen = 0xF6u;
  static constexpr std::uint8_t kTrapPalRleNum = 0xF7u;
  static constexpr std::uint8_t kTrapPalBattleExp = 0xF8u;
  static constexpr std::uint8_t kTrapPalKeyPoll = 0xF9u;
  static constexpr std::uint8_t kTrapPalMidiPitchBendMsb = 0xFAu;
  static constexpr std::uint8_t kTrapPalOverworldFrame = 0xFBu;

  struct LinearRange {
    std::uint32_t begin = 0u;
    std::uint32_t end = 0u;
    bool valid() const noexcept { return end > begin; }
    bool contains(std::uint32_t addr) const noexcept {
      return addr >= begin && addr < end;
    }
  };

  void install_bios_rom();
  void configure_overrides_for_target(std::string_view target);
  void scan_and_install_pal_hooks();
  bool is_in_pal_timer_wait_loop() const noexcept;
  void advance_pal_speed_counters();
  void step_intro_skip(double dt_sec);
  void handle_bios_int09_trap();
  void handle_pal_big5_glyph_trap();
  void handle_pal_save_screen_trap();
  void handle_pal_restore_screen_trap();
  void handle_pal_rle_num_trap();
  void handle_pal_battle_exp_trap();
  void handle_pal_key_poll_trap();
  void try_install_mpu401_pitch_bend_hook();
  void handle_pal_midi_pitch_bend_trap();
  void handle_pal_overworld_frame_trap();
  bool travel_hook_needed() const noexcept {
    return cheats_.config().travel_enabled() || travel_hook_requested_ ||
           pending_warp_.has_value();
  }
  void update_pit_period() noexcept;
  double current_pit_period_sec() const noexcept { return pit_period_sec_; }
  std::uint16_t current_pit_ch0_count() const;
  void on_bda_byte_read(std::uint32_t addr);
  void record_idle_poll(bool stop_emu_immediately);
  void vector_hardware_irq(std::uint8_t vec);
  bool try_dispatch_pending_irq(double pit_period);

  static unsigned memio_thunk(x86emu_t* emu, std::uint32_t addr,
                              std::uint32_t* val, unsigned type);
  static int intr_thunk(x86emu_t* emu, std::uint8_t num, unsigned type);

  unsigned on_memio(std::uint32_t addr, std::uint32_t* val, unsigned type);
#if defined(__GNUC__) || defined(__clang__)
  __attribute__((noinline))
#endif
  unsigned on_memio_slow(std::uint32_t addr, std::uint32_t* val, unsigned type);
  int on_interrupt(std::uint8_t num, unsigned type);
  std::uint8_t port_in8(std::uint16_t port);
  void port_out8(std::uint16_t port, std::uint8_t val);

  alignas(4096) std::vector<std::uint8_t> guest_ram_;
  x86emu_t* emu_ = nullptr;
  x86emu_memio_handler_t default_memio_ = nullptr;

  CaseInsensitiveVfs vfs_;
  EmsManager ems_;
  XmsManager xms_;
  VgaMode13Video video_;
  GlyphLayer4x glyph_layer_;
  MixedAudio audio_;
  Keyboard8042 keyboard_;
  MouseHle mouse_;
  DosKernel dos_;
  CheatEngine cheats_;

  std::string default_exe_;
  MusicMode configured_music_mode_ = MusicMode::Opl;
  EndingsMode endings_mode_ = EndingsMode::Canonical;
  bool endings_overrides_installed_ = false;
  bool skip_intro_ = false;
  bool intro_skip_sent_ = false;
  bool intro_skip_boosting_ = false;
  bool intro_skip_space_held_ = false;
  int intro_skip_countdown_ = 0;
  double intro_skip_accum_sec_ = 0.0;

  // 8253 PIT Channel 0 & 8259 PIC (IRQ 0 = PIT, IRQ 1 = KBD, IRQ 7 = SB)
  std::uint16_t pit_ch0_divisor_ = 0u;
  std::uint8_t pit_ch0_access_mode_ = 3u;
  bool pit_ch0_write_msb_ = false;
  bool pit_ch0_read_msb_ = false;
  bool pit_ch0_latched_ = false;
  std::uint16_t pit_ch0_latched_count_ = 0u;
  std::uint16_t pit_ch0_unlatched_snap_ = 0u;
  std::uint8_t pit_ch0_lo_ = 0u;
  double pit_period_sec_ = 65536.0 / kPitBaseHz;
  double pit_accum_sec_ = 0.0;
  double audio_accum_sec_ = 0.0;
  std::uint64_t pit_tsc_anchor_ = 0u;

  std::uint8_t pic_imr_ = 0x00u;
  std::uint8_t pic_isr_ = 0x00u;  // bit 0 = IRQ0, bit 1 = IRQ1, bit 7 = IRQ7
  bool irq7_pending_ = false;
  std::uint64_t irq_service_instrs_ = 0u;
  std::uint64_t irq0_count_ = 0u;
  std::uint64_t irq1_count_ = 0u;
  std::uint64_t irq7_count_ = 0u;

  // PAL!.EXE runtime hooks (discovered dynamically after PKLITE+EXEPACK unpack)
  bool pal_ticks_found_ = false;
  std::uint16_t pal_tick_seg_ = 0u;
  std::uint32_t pal_tick_a_lin_ = 0u;
  std::uint32_t pal_tick_b_lin_ = 0u;
  LinearRange pal_delay_loop_{};
  LinearRange pal_wait_frame_loop_{};
  bool pal_key_poll_hooked_ = false;
  std::uint16_t pal_key_poll_scanned_seg_ = 0u;
  bool pal_glyph_hooked_ = false;
  std::uint32_t pal_glyph_fn_lin_ = 0u;
  bool pal_screen_hooks_installed_ = false;
  bool pal_rle_num_hooked_ = false;
  std::uint16_t pal_rle_num_target_seg_ = 0u;
  std::uint16_t pal_rle_num_target_off_ = 0u;
  bool pal_battle_exp_hooked_ = false;
  bool pal_mpu401_pb_hooked_ = false;
  std::uint16_t pal_mpu401_drv_seg_ = 0u;
  static constexpr double kOverworldAgeSentinelSec = 1e9;

  bool pal_overworld_hooked_ = false;
  bool pal_overworld_scanned_ = false;
  std::uint8_t pal_overworld_layout_idx_ = 0u;
  bool travel_hook_requested_ = false;

  // Fast-travel catalog, pending warp request, and live overworld telemetry
  std::shared_ptr<const FastTravelCatalog> travel_catalog_;
  std::array<std::uint8_t, 1536> default_day_palette_{};
  std::uint16_t default_day_palette_bytes_ = 0u;
  bool has_default_day_palette_ = false;
  std::optional<WarpRequest> pending_warp_;
  std::uint32_t warp_completed_gen_ = 0u;
  double overworld_age_sec_ = kOverworldAgeSentinelSec;
  std::uint16_t current_scene_ = 0u;
  std::uint8_t current_tile_x_ = 0u;
  std::uint8_t current_tile_y_ = 0u;

  int base_speed_mult_ = 1;
  bool turbo_held_ = false;
  bool deterministic_ = false;

  int consecutive_idle_polls_ = 0;
  bool yield_burst_now_ = false;

  GuestFrameStats last_frame_stats_{};
};

}  // namespace pal
