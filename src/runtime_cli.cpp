#include "runtime_cli.h"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <memory>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>

#include "dos/embedded_vfs.h"
#include "endings.h"
#include "game_manifest.h"
#include "midi_synth.h"
#include "render_policy.h"
#include "sdl_host.h"
#include "upscaler.h"
#include "util/string_util.h"
#include "util/win32_platform.h"

namespace pal {
namespace {

struct ScopedHeadlessSaveDir {
  std::filesystem::path path;
  ~ScopedHeadlessSaveDir() {
    if (!path.empty()) {
      std::error_code rm_ec;
      std::filesystem::remove_all(path, rm_ec);
    }
  }
};

void report_cli_error(std::ostream& err_stream, bool show_dialogs,
                      std::string_view msg,
                      std::string_view dialog_title = "OpenPal Native Runtime") {
  err_stream << msg;
  if (show_dialogs) {
    win32_platform::show_error_dialog(dialog_title, msg);
  }
}

bool resolve_game_source(ParsedRuntimeCli& parsed,
                         const std::filesystem::path& exe_path,
                         const char* prog_name, bool verify_manifest,
                         const EmbeddedPackedArchive* embedded_archive_override,
                         bool show_dialogs, std::ostream& err_stream,
                         std::filesystem::path& resolved_game_dir) {
  if (parsed.cli_game_dir.empty() && embedded_archive_override != nullptr) {
    std::string embed_err;
    auto embedded =
        EmbeddedGameVfs::from_packed(*embedded_archive_override, &embed_err);
    if (!embedded) {
      report_cli_error(err_stream, show_dialogs,
                       "[pal] Embedded game archive verification failed: " +
                           embed_err + "\n");
      return false;
    }
    parsed.opts.embedded_vfs = std::move(embedded);
    return true;
  }

  if (!verify_manifest) {
    resolved_game_dir = util::utf8_to_path(parsed.cli_game_dir);
    return true;
  }

  const ManifestCheckResult check =
      resolve_and_verify_game_dir(parsed.cli_game_dir, exe_path);
  if (!check.ok) {
    std::ostringstream oss;
    oss << "[pal] Game data verification failed (Bring-Your-Own-Game required).\n";
    if (!check.resolved_dir.empty()) {
      oss << "      Checked directory: "
          << util::path_to_utf8(check.resolved_dir) << "\n";
    }
    const std::size_t show_n = std::min<std::size_t>(check.errors.size(), 8u);
    for (std::size_t i = 0; i < show_n; ++i) {
      oss << "      - " << check.errors[i] << "\n";
    }
    if (check.errors.size() > show_n) {
      oss << "      ... and " << (check.errors.size() - show_n)
          << " more issue(s).\n";
    }
    oss << "\nPlace your copy of the Traditional Chinese DOS PAL directory in\n"
        << "a 'pal' folder next to this executable, or run:\n"
        << "  " << prog_name << " --game-dir /path/to/pal\n"
        << "or set the PAL_GAME_DIR environment variable.\n";
    report_cli_error(err_stream, show_dialogs, oss.str());
    return false;
  }

  resolved_game_dir = check.resolved_dir;
  if (parsed.opts.exe_name.empty() && !check.default_exe.empty()) {
    parsed.opts.exe_name = check.default_exe;
  }
  return true;
}

bool resolve_save_dir(HostOptions& opts, const std::filesystem::path& exe_dir,
                      const std::filesystem::path& resolved_game_dir,
                      bool show_dialogs, std::ostream& err_stream,
                      ScopedHeadlessSaveDir& scoped_headless_saves) {
  // Always isolate saves away from --game-dir by default so original DOS game
  // files stay 100% untouched unless the user explicitly points --save-dir there.
  if (opts.save_dir.empty()) {
    if (opts.headless_script.empty()) {
      std::filesystem::path user_saves =
          win32_platform::select_user_save_dir(exe_dir, resolved_game_dir);
      if (!user_saves.empty()) {
        opts.save_dir = std::move(user_saves);
        return true;
      }
      report_cli_error(
          err_stream, true,
          "[pal] Failed to create writable user save directory. Pass "
          "--save-dir <DIR>.\n");
      return false;
    }

    std::filesystem::path tmp_saves =
        win32_platform::create_temp_directory("pal_hl_saves_");
    if (!tmp_saves.empty()) {
      scoped_headless_saves.path = tmp_saves;
      opts.save_dir = std::move(tmp_saves);
      return true;
    }
    err_stream << "[pal] Failed to create isolated temporary headless save "
                  "directory. Pass --save-dir <DIR>.\n";
    return false;
  }

  std::error_code ec;
  std::filesystem::create_directories(opts.save_dir, ec);
  if (ec || !win32_platform::is_directory_writable(opts.save_dir)) {
    report_cli_error(err_stream, show_dialogs,
                     "[pal] Save directory is not writable: " +
                         util::path_to_utf8(opts.save_dir) + "\n");
    return false;
  }
  return true;
}

}  // namespace

void print_runtime_usage(std::ostream& out, const char* prog) {
  out << "Usage: " << (prog != nullptr ? prog : "pal-linux") << " [options]\n\n"
      << "Clean-room native runtime for The Legend of Sword and Fairy / Chinese Paladin (DOS 1995).\n"
      << "Requires a user-supplied copy of the original DOS game files (BYOG).\n\n"
      << "General Options:\n"
      << "  --game-dir <DIR>       Path to original DOS PAL game directory (or $PAL_GAME_DIR)\n"
      << "  --save-dir <DIR>       Directory for 1.RPG..5.RPG writes (default: user data dir)\n"
      << "  --load-save <PATH|N>   Stage a bookmark save (e.g. 15 -> SAVES/15.rpg) as virtual 1.RPG\n"
      << "  --exe <NAME>           Launch specific DOS EXE (default: PAL!.EXE)\n"
      << "  --skip-intro           Skip intro splash screens cleanly to the title screen\n"
      << "  --scale <MODE>         Upscaler: nearest | sharp2x | sharp4x (default) | scale2x | xbr2x | xbr4x\n"
      << "  --aspect <4:3|16:10>   Display aspect ratio (default: 4:3 CRT)\n"
      << "  --no-scale-font        Keep fonts crisp & unscaled over upscaled graphics (default)\n"
      << "  --scale-font           Allow the active --scale upscaler to scale font pixels\n"
      << "  --hd-font              Enable 4x EPX/anti-aliased Big5 high-DPI font overlay\n"
      << "  --no-hd-font           Alias for --no-scale-font (disable 4x Big5 font overlay)\n"
      << "  --smooth-fade          Enable 60-144 Hz 24-bit VGA palette crossfades (default)\n"
      << "  --no-smooth-fade       Disable 24-bit palette smoothing (use raw stepped 6-bit DAC)\n"
      << "  --window-scale <1..8>  Initial window multiplier (default: 4 -> 1280x960 4:3)\n"
      << "  --speed <1|2|4>        Initial gameplay speed multiplier (default: 1)\n"
      << "  --music <opl|midi>     Music engine: opl (YM3812 FM default) | midi (General MIDI)\n"
      << "  --soundfont <PATH>     SoundFont 2 (.sf2) for General MIDI (or $PAL_SOUNDFONT; implies --music midi)\n"
      << "  --music-vol <0..100>   Music volume percent (OPL2/MIDI, default: 100)\n"
      << "  --sfx-vol <0..100>     Sound Blaster VOC SFX volume percent (default: 100)\n"
      << "  --endings <MODE>       Endings: canonical (default) | branching | golden | linger | yueru | anu\n"
      << "  --wasd                 Map W/A/S/D to directional arrows (default preserves PAL keys)\n"
      << "  --fullscreen           Start in borderless desktop fullscreen\n"
      << "  --windowed             Start in windowed mode (default)\n"
      << "  --no-mouse-warp        Disable host cursor auto-snap on DOS INT 33h AX=0004h\n"
      << "  --renderer <MODE>      Renderer: auto (OpenGL 3.3 GPU if available) | gpu | cpu\n"
      << "  --threads <0..64>      Worker threads for upscaling/compositing (default 0 = auto)\n"
      << "  --headless-script <S>  Run deterministic automation commands and exit\n"
      << "  --deterministic        With --headless-script: deterministic instruction/clock replay\n"
      << "  --profile-frames <TSV> Write per-frame timings to TSV\n"
      << "  -h, --help             Show this help message\n\n"
      << "CLI Cheats & Hacks:\n"
      << "  --cheat-preset <NAME>  Preset bundle: story | god | rich | all\n"
      << "  --cheat-god            Full HP/MP every frame + immune to poison/status ailments\n"
      << "  --cheat-inf-hp         Keep party HP refilled to MaxHP\n"
      << "  --cheat-inf-mp         Keep party MP refilled to MaxMP\n"
      << "  --cheat-one-hit        One-hit-kill active battle enemies\n"
      << "  --cheat-cash <N>       Inject starting cash (0..9999999)\n"
      << "  --cheat-inf-cash       Keep cash topped up to 9,999,999\n"
      << "  --cheat-max-stats      Max Attack/Magic/Defense/Dexterity/Flee + Lv99\n"
      << "  --cheat-all-items      Stock inventory with 99 of key consumables & items\n"
      << "  --cheat-inf-items      Keep owned item quantities >= 99\n"
      << "  --cheat-all-spells     Unlock full spellbooks for all party heroes\n"
      << "  --cheat-no-encounters  Zero overworld enemy chase range (avoid battles)\n"
      << "  --cheat-noclip         Walk through walls/obstacles ONLY while holding Left Shift\n"
      << "  --cheat-travel         Unlock F8 in-game fast-travel overlay (any town/dungeon/scene)\n"
      << "  --cheat-warp <DEST>    Warp on first overworld frame: <place|1..293>[:x,y[,h]] (implies --cheat-travel)\n"
      << "  --cheat-warp-enter     Execute target scene EnterScript for --cheat-warp (default: safe explore)\n"
      << "  --cheat-xp-mult <N>    Multiply battle EXP gains (1..100)\n"
      << "  --cheat-gold-mult <N>  Multiply gold gains (1..100)\n\n"
      << "In-Game Hotkeys:\n"
      << "  F4                     Cycle gameplay speed (1x / 2x / 4x, OPL2/MIDI music stays 1.0x)\n"
      << "  Hold Tab               16x Turbo fast-forward while held\n"
      << "  F5                     Cycle upscaler (nearest / sharp2x / sharp4x / scale2x / xbr2x / xbr4x)\n"
      << "  F7                     Toggle display aspect ratio (4:3 CRT / 16:10 square)\n"
      << "  F8                     Open Fast-Travel destination picker (only with --cheat-travel)\n"
      << "  F11 / Alt+Enter        Toggle borderless fullscreen\n";
}

int parse_runtime_cli(const std::vector<std::string>& utf8_args,
                      const char* fallback_prog_name,
                      ParsedRuntimeCli& out,
                      std::ostream& out_stream,
                      std::ostream& err_stream) {
  out = ParsedRuntimeCli{};
  const char* prog_name =
      !utf8_args.empty()
          ? utf8_args[0].c_str()
          : (fallback_prog_name != nullptr ? fallback_prog_name : "pal-linux");

  struct BoolFlag {
    std::string_view name;
    bool* target;
    bool value;
  };
  const BoolFlag bool_flags[] = {
      {"--wasd", &out.opts.wasd_movement, true},
      {"--skip-intro", &out.opts.skip_intro, true},
      {"--smooth-fade", &out.opts.smooth_fade, true},
      {"--no-smooth-fade", &out.opts.smooth_fade, false},
      {"--fullscreen", &out.opts.fullscreen, true},
      {"--windowed", &out.opts.fullscreen, false},
      {"--no-mouse-warp", &out.opts.mouse_warp, false},
      {"--deterministic", &out.opts.deterministic, true},
      {"--cheat-god", &out.opts.cheats.god_mode, true},
      {"--cheat-inf-hp", &out.opts.cheats.inf_hp, true},
      {"--cheat-inf-mp", &out.opts.cheats.inf_mp, true},
      {"--cheat-one-hit", &out.opts.cheats.one_hit_kill, true},
      {"--cheat-inf-cash", &out.opts.cheats.inf_cash, true},
      {"--cheat-max-stats", &out.opts.cheats.max_stats, true},
      {"--cheat-all-items", &out.opts.cheats.all_items, true},
      {"--cheat-inf-items", &out.opts.cheats.inf_items, true},
      {"--cheat-all-spells", &out.opts.cheats.all_spells, true},
      {"--cheat-no-encounters", &out.opts.cheats.no_encounters, true},
      {"--cheat-noclip", &out.opts.cheats.noclip, true},
      {"--cheat-travel", &out.opts.cheats.travel, true},
      {"--cheat-warp-enter", &out.opts.cheats.warp_run_enter_script, true},
  };

  for (std::size_t i = 1; i < utf8_args.size(); ++i) {
    const std::string_view arg(utf8_args[i]);
    if (arg == "-h" || arg == "--help") {
      print_runtime_usage(out_stream, prog_name);
      out.show_help = true;
      return 0;
    }
    if (arg == "--no-scale-font" || arg == "--no-hd-font") {
      out.opts.font_scale_mode = FontScaleMode::Unscaled;
      continue;
    }
    if (arg == "--scale-font") {
      out.opts.font_scale_mode = FontScaleMode::Scaled;
      continue;
    }
    if (arg == "--hd-font") {
      out.opts.font_scale_mode = FontScaleMode::Hd4x;
      continue;
    }

    bool matched_bool = false;
    for (const BoolFlag& bf : bool_flags) {
      if (arg == bf.name) {
        *bf.target = bf.value;
        matched_bool = true;
        break;
      }
    }
    if (matched_bool) {
      continue;
    }

    std::string opt_val;
    auto match_value_flag = [&](std::string_view flag) -> int {
      if (arg == flag) {
        if (i + 1u >= utf8_args.size() || utf8_args[i + 1u].empty()) {
          if (i + 1u < utf8_args.size()) {
            ++i;
          }
          err_stream << "[pal] Missing argument for " << flag << "\n";
          return -1;
        }
        opt_val = utf8_args[++i];
        return 1;
      }
      if (arg.size() > flag.size() && arg.starts_with(flag) &&
          arg[flag.size()] == '=') {
        opt_val = std::string(arg.substr(flag.size() + 1u));
        if (opt_val.empty()) {
          err_stream << "[pal] Missing argument for " << flag << "\n";
          return -1;
        }
        return 1;
      }
      return 0;
    };

    auto parse_int_flag = [&](std::string_view flag, int min_v, int max_v,
                              std::string_view expected_hint,
                              int& parsed_val) -> int {
      const int m = match_value_flag(flag);
      if (m <= 0) {
        return m;
      }
      if (!util::parse_int_strict(opt_val, min_v, max_v, parsed_val)) {
        err_stream << "[pal] Invalid " << flag << ": " << opt_val
                   << " (expected " << expected_hint << ")\n";
        return -1;
      }
      return 1;
    };

    int m = 0;
    int parsed_int = 0;
    if ((m = match_value_flag("--game-dir")) != 0) {
      if (m < 0) return 2;
      out.cli_game_dir = opt_val;
    } else if ((m = match_value_flag("--save-dir")) != 0) {
      if (m < 0) return 2;
      out.opts.save_dir = util::utf8_to_path(opt_val);
    } else if ((m = match_value_flag("--load-save")) != 0) {
      if (m < 0) return 2;
      out.opts.load_save_spec = opt_val;
    } else if ((m = match_value_flag("--exe")) != 0) {
      if (m < 0) return 2;
      out.opts.exe_name = opt_val;
    } else if ((m = match_value_flag("--scale")) != 0) {
      if (m < 0) return 2;
      if (!PixelUpscaler::parse_mode(opt_val, out.opts.upscale_mode)) {
        err_stream << "[pal] Unknown --scale mode: " << opt_val
                   << " (expected nearest, sharp2x, sharp4x, scale2x, xbr2x, or xbr4x)\n";
        return 2;
      }
      out.explicit_scale = true;
    } else if ((m = match_value_flag("--aspect")) != 0) {
      if (m < 0) return 2;
      if (!parse_aspect_mode(opt_val, out.opts.aspect_mode)) {
        err_stream << "[pal] Unknown --aspect: " << opt_val
                   << " (expected 4:3 or 16:10)\n";
        return 2;
      }
    } else if ((m = parse_int_flag("--window-scale", 1, 8, "integer in 1..8",
                                   parsed_int)) != 0) {
      if (m < 0) return 2;
      out.opts.window_scale = parsed_int;
    } else if ((m = match_value_flag("--speed")) != 0) {
      if (m < 0) return 2;
      if (!util::parse_int_strict(opt_val, 1, 4, parsed_int) ||
          (parsed_int != 1 && parsed_int != 2 && parsed_int != 4)) {
        err_stream << "[pal] Invalid --speed: " << opt_val
                   << " (expected 1, 2, or 4)\n";
        return 2;
      }
      out.opts.speed_multiplier = parsed_int;
    } else if ((m = match_value_flag("--music")) != 0) {
      if (m < 0) return 2;
      if (!parse_music_mode(opt_val, out.opts.music_mode)) {
        err_stream << "[pal] Unknown --music mode: " << opt_val
                   << " (expected opl or midi)\n";
        return 2;
      }
      out.explicit_music = true;
    } else if ((m = match_value_flag("--soundfont")) != 0) {
      if (m < 0) return 2;
      out.opts.soundfont_path = util::utf8_to_path(opt_val);
    } else if ((m = parse_int_flag("--music-vol", 0, 100, "0..100",
                                   parsed_int)) != 0) {
      if (m < 0) return 2;
      out.opts.music_vol = parsed_int;
    } else if ((m = parse_int_flag("--sfx-vol", 0, 100, "0..100",
                                   parsed_int)) != 0) {
      if (m < 0) return 2;
      out.opts.sfx_vol = parsed_int;
    } else if ((m = match_value_flag("--endings")) != 0) {
      if (m < 0) return 2;
      if (!parse_endings_mode(opt_val, out.opts.endings_mode)) {
        err_stream << "[pal] Unknown --endings mode: " << opt_val
                   << " (expected canonical, branching, golden, linger, yueru, or anu)\n";
        return 2;
      }
    } else if ((m = match_value_flag("--headless-script")) != 0) {
      if (m < 0) return 2;
      out.opts.headless_script = opt_val;
    } else if ((m = match_value_flag("--renderer")) != 0) {
      if (m < 0) return 2;
      if (!parse_renderer_preference(opt_val, out.opts.renderer)) {
        err_stream << "[pal] Unknown --renderer: " << opt_val
                   << " (expected auto, gpu, or cpu)\n";
        return 2;
      }
    } else if ((m = match_value_flag("--profile-frames")) != 0) {
      if (m < 0) return 2;
      out.opts.profile_frames_path = util::utf8_to_path(opt_val);
    } else if ((m = parse_int_flag("--threads", 0, 64, "0..64, 0 = auto",
                                   parsed_int)) != 0) {
      if (m < 0) return 2;
      out.opts.threads = static_cast<unsigned>(parsed_int);
    } else if ((m = match_value_flag("--cheat-preset")) != 0) {
      if (m < 0) return 2;
      if (!out.opts.cheats.apply_preset(opt_val)) {
        err_stream << "[pal] Unknown --cheat-preset: " << opt_val
                   << " (expected story, god, rich, or all)\n";
        return 2;
      }
    } else if ((m = match_value_flag("--cheat-warp")) != 0) {
      if (m < 0) return 2;
      WarpRequest req{};
      std::string warp_err;
      if (!FastTravelCatalog::parse_warp_spec(opt_val, req, &warp_err)) {
        err_stream << "[pal] Invalid --cheat-warp: " << warp_err << "\n";
        return 2;
      }
      out.opts.cheats.initial_warp = req;
      out.opts.cheats.travel = true;
    } else if ((m = parse_int_flag("--cheat-cash", 0, 9999999, "0..9999999",
                                   parsed_int)) != 0) {
      if (m < 0) return 2;
      out.opts.cheats.start_cash = static_cast<std::uint32_t>(parsed_int);
    } else if ((m = parse_int_flag("--cheat-xp-mult", 1, 100, "1..100",
                                   parsed_int)) != 0) {
      if (m < 0) return 2;
      out.opts.cheats.xp_mult = parsed_int;
    } else if ((m = parse_int_flag("--cheat-gold-mult", 1, 100, "1..100",
                                   parsed_int)) != 0) {
      if (m < 0) return 2;
      out.opts.cheats.gold_mult = parsed_int;
    } else {
      err_stream << "[pal] Unknown option: " << arg << " (try --help)\n";
      return 2;
    }
  }

  if (out.opts.cheats.warp_run_enter_script &&
      !out.opts.cheats.initial_warp.has_value()) {
    err_stream << "[pal] --cheat-warp-enter requires --cheat-warp\n";
    return 2;
  }
  if (out.opts.cheats.initial_warp.has_value() &&
      out.opts.cheats.warp_run_enter_script) {
    out.opts.cheats.initial_warp->run_enter_script = true;
  }

  if (!out.opts.soundfont_path.empty() && !out.explicit_music) {
    out.opts.music_mode = MusicMode::Midi;
  }

  if (out.opts.deterministic && out.opts.headless_script.empty()) {
    err_stream << "[pal] --deterministic requires --headless-script\n";
    return 2;
  }
  return 0;
}

int run_runtime_cli(const std::vector<std::string>& utf8_args,
                    const char* fallback_prog_name,
                    const std::filesystem::path& exe_path_override,
                    std::ostream& out_stream,
                    std::ostream& err_stream,
                    bool verify_manifest) {
  return run_runtime_cli(utf8_args, fallback_prog_name, exe_path_override,
                         out_stream, err_stream, verify_manifest,
                         builtin_embedded_game_archive());
}

int run_runtime_cli(const std::vector<std::string>& utf8_args,
                    const char* fallback_prog_name,
                    const std::filesystem::path& exe_path_override,
                    std::ostream& out_stream,
                    std::ostream& err_stream,
                    bool verify_manifest,
                    const EmbeddedPackedArchive* embedded_archive_override) {
  bool show_dialogs = true;
  try {
    ParsedRuntimeCli parsed;
    const int parse_rc = parse_runtime_cli(utf8_args, fallback_prog_name,
                                           parsed, out_stream, err_stream);
    if (parse_rc != 0 || parsed.show_help) {
      return parse_rc;
    }
    show_dialogs = parsed.opts.headless_script.empty();

    const char* prog_name =
        !utf8_args.empty()
            ? utf8_args[0].c_str()
            : (fallback_prog_name != nullptr ? fallback_prog_name
                                             : "pal-linux");

    std::filesystem::path exe_path =
        !exe_path_override.empty()
            ? exe_path_override
            : win32_platform::get_executable_path(prog_name);
    if (exe_path.empty()) {
      std::error_code cwd_ec;
      const auto cwd = std::filesystem::current_path(cwd_ec);
      exe_path = (!cwd_ec && !cwd.empty()) ? (cwd / "pal-linux")
                                           : std::filesystem::path("pal-linux");
    }

    std::filesystem::path resolved_game_dir;
    if (!resolve_game_source(parsed, exe_path, prog_name, verify_manifest,
                             embedded_archive_override, show_dialogs,
                             err_stream, resolved_game_dir)) {
      return 1;
    }

    ScopedHeadlessSaveDir scoped_headless_saves;
    HostOptions& opts = parsed.opts;
    std::error_code ec;
    const std::filesystem::path exe_dir =
        std::filesystem::weakly_canonical(exe_path, ec).parent_path();

    if (!resolve_save_dir(opts, exe_dir, resolved_game_dir, show_dialogs,
                          err_stream, scoped_headless_saves)) {
      return 1;
    }

    opts.game_dir = resolved_game_dir;

    if (opts.music_mode == MusicMode::Midi && opts.midi_synth == nullptr) {
      if (!opts.soundfont_path.empty()) {
        std::string sf_err;
        auto synth = TsfMidiSynth::create_from_file(
            opts.soundfont_path, MixedAudio::kSampleRate, &sf_err);
        if (!synth) {
          report_cli_error(err_stream, show_dialogs, "[pal] " + sf_err + "\n");
          return 1;
        }
        opts.midi_synth = std::move(synth);
        out_stream << "[pal-midi] backend=TinySoundFont soundfont="
                   << util::path_to_utf8(opts.soundfont_path.filename())
                   << "\n";
      } else {
        const SoundFontSearchResult sf = resolve_soundfont_path(
            {}, exe_dir, resolved_game_dir, /*allow_system_paths=*/true);
        if (!sf.warning.empty()) {
          err_stream << "[pal-midi] warning: " << sf.warning << "\n";
        }
        for (const std::filesystem::path& cand : sf.candidates) {
          std::string sf_err;
          if (auto synth = TsfMidiSynth::create_from_file(
                  cand, MixedAudio::kSampleRate, &sf_err)) {
            opts.soundfont_path = cand;
            opts.midi_synth = std::move(synth);
            out_stream << "[pal-midi] backend=TinySoundFont soundfont="
                       << util::path_to_utf8(cand.filename()) << "\n";
            break;
          }
          err_stream << "[pal-midi] warning: " << sf_err << "\n";
        }
        if (opts.midi_synth == nullptr && opts.headless_script.empty()) {
          if (auto winmm = try_create_winmm_midi_synth()) {
            opts.midi_synth = std::move(winmm);
            out_stream << "[pal-midi] backend=WinMM (MIDI_MAPPER)\n";
          }
        }
        if (opts.midi_synth == nullptr) {
          err_stream
              << "[pal-midi] No .sf2 SoundFont found; falling back to OPL2 FM "
                 "music. Pass --soundfont <FILE.sf2> or set PAL_SOUNDFONT.\n";
          opts.music_mode = MusicMode::Opl;
        }
      }
    }

    auto host = std::make_unique<SdlHost>(opts);
    return host->run();
  } catch (const std::exception& ex) {
    report_cli_error(err_stream, show_dialogs,
                     std::string("[pal] Fatal error: ") + ex.what() + "\n",
                     "OpenPal Native Runtime - Fatal Error");
  } catch (...) {
    report_cli_error(err_stream, show_dialogs,
                     "[pal] Fatal error: unknown exception\n",
                     "OpenPal Native Runtime - Fatal Error");
  }
  return 1;
}

}  // namespace pal
