#include "host_keymap.h"
#include "sdl_host.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "util/png_io.h"
#include "util/string_util.h"

namespace pal {
namespace {

void split_sv(std::string_view s, char delim,
              std::vector<std::string_view>& out) {
  out.clear();
  std::size_t pos = 0;
  while (pos < s.size()) {
    const std::size_t next = s.find(delim, pos);
    const std::size_t end = (next == std::string_view::npos) ? s.size() : next;
    if (end > pos) {
      out.push_back(s.substr(pos, end - pos));
    }
    if (next == std::string_view::npos) {
      break;
    }
    pos = next + 1u;
  }
}

void split_sv_keep_empty(std::string_view s, char delim,
                         std::vector<std::string_view>& out) {
  out.clear();
  std::size_t pos = 0;
  while (true) {
    const std::size_t next = s.find(delim, pos);
    if (next == std::string_view::npos) {
      out.push_back(s.substr(pos));
      break;
    }
    out.push_back(s.substr(pos, next - pos));
    pos = next + 1u;
  }
}

std::string join_tail_with_colon(std::span<const std::string_view> parts,
                                 std::size_t start_idx) {
  std::string out(parts[start_idx]);
  for (std::size_t i = start_idx + 1u; i < parts.size(); ++i) {
    out.push_back(':');
    out.append(parts[i]);
  }
  return out;
}

}  // namespace

void SdlHost::step_headless_frames(int count, bool& running, bool& force_full) {
  FrameProfileRow* const row = profiler_.enabled() ? &profile_row_ : nullptr;
  for (int i = 0; i < count && running && !machine_.exited(); ++i) {
    process_sdl_events(running);
    session_.run_guest_frame(1.0 / 60.0, 0.015, row);
    render_and_present(force_full);
  }
}

bool SdlHost::execute_headless_command(std::string_view raw_cmd,
                                       std::span<const std::string_view> parts,
                                       bool& running, bool& force_full) {
  const std::string_view op = parts[0];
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
    const std::string spec = join_tail_with_colon(parts, 1u);
    AspectMode am = aspect_mode_;
    if (!parse_aspect_mode(spec, am)) {
      return false;
    }
    aspect_mode_ = am;
    present_.request_redraw();
    update_window_title_inline();
    return true;
  }
  if (op == "screenshot") {
    if (parts.size() < 2u) {
      return false;
    }
    const std::string path = join_tail_with_colon(parts, 1u);
    return png_io::save_argb_png(util::utf8_to_path(path),
                                 upscaler_.output_width(),
                                 upscaler_.output_height(),
                                 upscaler_.output_argb().data());
  }
  if (op == "warp") {
    std::vector<std::string_view> warp_parts;
    split_sv_keep_empty(raw_cmd, ':', warp_parts);
    if (warp_parts.size() < 2u || warp_parts[0] != "warp") {
      return false;
    }
    for (std::size_t i = 1u; i < warp_parts.size(); ++i) {
      if (util::trim_ascii(warp_parts[i]).empty()) {
        return false;
      }
    }
    if (!opts_.cheats.travel_enabled()) {
      std::cerr << "[pal] Headless 'warp' command requires --cheat-travel or "
                   "--cheat-warp\n";
      return false;
    }
    bool run_enter = false;
    std::size_t end_idx = warp_parts.size();
    if (end_idx > 2u && util::ascii_lower(warp_parts.back()) == "enter") {
      run_enter = true;
      --end_idx;
    }
    std::string spec(warp_parts[1]);
    for (std::size_t i = 2u; i < end_idx; ++i) {
      spec.push_back(':');
      spec.append(warp_parts[i]);
    }
    WarpRequest req{};
    if (!FastTravelCatalog::parse_warp_spec(spec, req)) {
      return false;
    }
    req.run_enter_script = run_enter;
    if (!machine_.request_warp(req)) {
      return false;
    }
    const std::uint32_t before_gen = machine_.warp_completed_gen();
    for (int i = 0; i < 120 && running && !machine_.exited(); ++i) {
      step_headless_frames(1, running, force_full);
      if (machine_.warp_completed_gen() != before_gen) {
        step_headless_frames(15, running, force_full);
        break;
      }
    }
    return true;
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
              << machine_.emu()->x86.R_IP << std::dec;
    if (machine_.audio().midi_active()) {
      std::cout << " midi_backend=" << machine_.audio().midi_backend_name()
                << " midi_events=" << machine_.audio().midi_event_count()
                << " midi_notes=" << machine_.audio().midi_note_on_count()
                << " midi_pb=" << machine_.audio().midi_pitch_bend_count();
    }
    if (machine_.pal_overworld_hooked()) {
      std::cout << " scene=" << machine_.current_scene()
                << " tile=" << static_cast<int>(machine_.current_tile_x())
                << "," << static_cast<int>(machine_.current_tile_y())
                << " warps=" << machine_.warp_completed_gen();
    }
    std::cout << "\n";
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
  std::vector<std::string_view> commands;
  std::vector<std::string_view> parts;
  split_sv(opts_.headless_script, ';', commands);
  for (std::string_view raw_cmd : commands) {
    if (!running || machine_.exited()) {
      break;
    }
    split_sv(raw_cmd, ':', parts);
    if (parts.empty()) {
      continue;
    }
    if (!execute_headless_command(raw_cmd, parts, running, force_full)) {
      std::cerr << "[pal] Invalid headless command: " << raw_cmd << "\n";
      return 2;
    }
  }
  return 0;
}

}  // namespace pal
