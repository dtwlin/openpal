#pragma once

#include <filesystem>
#include <memory>
#include <string>

#include "cheats.h"
#include "endings.h"
#include "midi_synth.h"
#include "render_policy.h"
#include "upscale_types.h"

namespace pal {

class EmbeddedGameVfs;

struct HostOptions {
  std::filesystem::path game_dir;
  std::filesystem::path save_dir;
  std::shared_ptr<const EmbeddedGameVfs> embedded_vfs;
  std::string load_save_spec;
  std::string exe_name;
  UpscaleMode upscale_mode = UpscaleMode::Sharp4x;
  AspectMode aspect_mode = AspectMode::Crt4x3;
  RendererPreference renderer = RendererPreference::Auto;
  int window_scale = 4;  // 4x -> 1280x960 (4:3) or 1280x800 (16:10)
  bool fullscreen = false;
  bool skip_intro = false;
  bool mouse_warp = true;
  FontScaleMode font_scale_mode = FontScaleMode::Unscaled;
  bool smooth_fade = true;     // 60-144 Hz 24-bit VGA palette crossfades
  bool wasd_movement = false;  // Opt-in; default preserves PAL's native A/W/S/E/R/F/Q
  int speed_multiplier = 1;
  MusicMode music_mode = MusicMode::Opl;
  std::filesystem::path soundfont_path;
  std::shared_ptr<MidiEventSink> midi_synth;
  int music_vol = 100;
  int sfx_vol = 100;
  EndingsMode endings_mode = EndingsMode::Canonical;
  CheatConfig cheats{};
  std::string headless_script;
  std::filesystem::path profile_frames_path;
  unsigned threads = 0;
  bool deterministic = false;
};

}  // namespace pal
