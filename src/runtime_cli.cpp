#include "runtime_cli.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>

#include "game_manifest.h"
#include "render_policy.h"
#include "upscaler.h"
#include "util/string_util.h"
#include "util/win32_platform.h"

namespace pal {

void print_runtime_usage(std::ostream& out, const char* prog) {
  out << "Usage: " << (prog != nullptr ? prog : "pal-linux") << " [options]\n\n"
      << "Clean-room native runtime for The Legend of Sword and Fairy / Chinese Paladin (DOS 1995).\n"
      << "Requires a user-supplied copy of the original DOS game files (BYOG).\n\n"
      << "General Options:\n"
      << "  --game-dir <DIR>       Path to original DOS PAL game directory\n"
      << "  --save-dir <DIR>       Directory for 1.RPG..5.RPG writes (default: user data dir)\n"
      << "  --load-save <PATH|N>   Stage a bookmark save (e.g. 15 -> SAVES/15.rpg) as virtual 1.RPG\n"
      << "  --exe <NAME>           Launch specific DOS EXE (default: PAL!.EXE)\n"
      << "  --skip-intro           Skip intro splash screens cleanly to the title screen\n"
      << "  --scale <MODE>         Upscaler: nearest | sharp2x | scale2x | xbr2x | xbr4x (default)\n"
      << "  --aspect <4:3|16:10>   Display aspect ratio (default: 4:3 CRT)\n"
      << "  --no-hd-font           Disable 4x Big5 high-DPI font hook (use classic 1x font)\n"
      << "  --window-scale <1..8>  Initial window multiplier (default: 4 -> 1280x960 4:3)\n"
      << "  --speed <1|2|4>        Initial gameplay speed multiplier (default: 1)\n"
      << "  --music-vol <0..100>   OPL2 RIX music volume percent (default: 100)\n"
      << "  --sfx-vol <0..100>     Sound Blaster VOC SFX volume percent (default: 100)\n"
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
      << "CLI Cheats & Hacks (launch-time only, no in-game cheat UI):\n"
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
      << "  --cheat-xp-mult <N>    Multiply battle EXP gains (1..100)\n"
      << "  --cheat-gold-mult <N>  Multiply gold gains (1..100)\n\n"
      << "In-Game Hotkeys:\n"
      << "  F4                     Cycle gameplay speed (1x / 2x / 4x, OPL2 music stays 1.0x)\n"
      << "  Hold Tab               16x Turbo fast-forward while held\n"
      << "  F5                     Cycle upscaler (nearest / sharp2x / scale2x / xbr2x / xbr4x)\n"
      << "  F7                     Toggle display aspect ratio (4:3 CRT / 16:10 square)\n"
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

  for (std::size_t i = 1; i < utf8_args.size(); ++i) {
    const std::string_view arg(utf8_args[i]);
    std::string opt_val;
    auto match_value_flag = [&](std::string_view flag) -> int {
      if (arg == flag) {
        if (i + 1u >= utf8_args.size()) {
          err_stream << "[pal] Missing argument for " << flag << "\n";
          return -1;
        }
        opt_val = utf8_args[++i];
        if (opt_val.empty()) {
          err_stream << "[pal] Missing argument for " << flag << "\n";
          return -1;
        }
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

    int m = 0;
    if (arg == "-h" || arg == "--help") {
      print_runtime_usage(out_stream, prog_name);
      out.show_help = true;
      return 0;
    } else if ((m = match_value_flag("--game-dir")) != 0) {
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
                   << " (expected nearest, sharp2x, scale2x, xbr2x, or xbr4x)\n";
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
    } else if (arg == "--no-hd-font") {
      out.opts.high_dpi_font = false;
    } else if ((m = match_value_flag("--window-scale")) != 0) {
      if (m < 0) return 2;
      int ws = 0;
      if (!util::parse_int_strict(opt_val, 1, 8, ws)) {
        err_stream << "[pal] Invalid --window-scale: " << opt_val
                   << " (expected integer in 1..8)\n";
        return 2;
      }
      out.opts.window_scale = ws;
    } else if ((m = match_value_flag("--speed")) != 0) {
      if (m < 0) return 2;
      int sp = 0;
      if (!util::parse_int_strict(opt_val, 1, 4, sp) ||
          (sp != 1 && sp != 2 && sp != 4)) {
        err_stream << "[pal] Invalid --speed: " << opt_val
                   << " (expected 1, 2, or 4)\n";
        return 2;
      }
      out.opts.speed_multiplier = sp;
    } else if ((m = match_value_flag("--music-vol")) != 0) {
      if (m < 0) return 2;
      int v = 100;
      if (!util::parse_int_strict(opt_val, 0, 100, v)) {
        err_stream << "[pal] Invalid --music-vol: " << opt_val
                   << " (expected 0..100)\n";
        return 2;
      }
      out.opts.music_vol = v;
    } else if ((m = match_value_flag("--sfx-vol")) != 0) {
      if (m < 0) return 2;
      int v = 100;
      if (!util::parse_int_strict(opt_val, 0, 100, v)) {
        err_stream << "[pal] Invalid --sfx-vol: " << opt_val
                   << " (expected 0..100)\n";
        return 2;
      }
      out.opts.sfx_vol = v;
    } else if (arg == "--wasd") {
      out.opts.wasd_movement = true;
    } else if (arg == "--skip-intro") {
      out.opts.skip_intro = true;
    } else if (arg == "--fullscreen") {
      out.opts.fullscreen = true;
    } else if (arg == "--windowed") {
      out.opts.fullscreen = false;
    } else if (arg == "--no-mouse-warp") {
      out.opts.mouse_warp = false;
    } else if ((m = match_value_flag("--headless-script")) != 0) {
      if (m < 0) return 2;
      out.opts.headless_script = opt_val;
    } else if (arg == "--deterministic") {
      out.opts.deterministic = true;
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
    } else if ((m = match_value_flag("--threads")) != 0) {
      if (m < 0) return 2;
      int threads = 0;
      if (!util::parse_int_strict(opt_val, 0, 64, threads)) {
        err_stream << "[pal] Invalid --threads: " << opt_val
                   << " (expected 0..64, 0 = auto)\n";
        return 2;
      }
      out.opts.threads = static_cast<unsigned>(threads);
    } else if ((m = match_value_flag("--cheat-preset")) != 0) {
      if (m < 0) return 2;
      if (!out.opts.cheats.apply_preset(opt_val)) {
        err_stream << "[pal] Unknown --cheat-preset: " << opt_val
                   << " (expected story, god, rich, or all)\n";
        return 2;
      }
    } else if (arg == "--cheat-god") {
      out.opts.cheats.god_mode = true;
    } else if (arg == "--cheat-inf-hp") {
      out.opts.cheats.inf_hp = true;
    } else if (arg == "--cheat-inf-mp") {
      out.opts.cheats.inf_mp = true;
    } else if (arg == "--cheat-one-hit") {
      out.opts.cheats.one_hit_kill = true;
    } else if ((m = match_value_flag("--cheat-cash")) != 0) {
      if (m < 0) return 2;
      int cash = 0;
      if (!util::parse_int_strict(opt_val, 0, 9999999, cash)) {
        err_stream << "[pal] Invalid --cheat-cash: " << opt_val
                   << " (expected 0..9999999)\n";
        return 2;
      }
      out.opts.cheats.start_cash = static_cast<std::uint32_t>(cash);
    } else if (arg == "--cheat-inf-cash") {
      out.opts.cheats.inf_cash = true;
    } else if (arg == "--cheat-max-stats") {
      out.opts.cheats.max_stats = true;
    } else if (arg == "--cheat-all-items") {
      out.opts.cheats.all_items = true;
    } else if (arg == "--cheat-inf-items") {
      out.opts.cheats.inf_items = true;
    } else if (arg == "--cheat-all-spells") {
      out.opts.cheats.all_spells = true;
    } else if (arg == "--cheat-no-encounters") {
      out.opts.cheats.no_encounters = true;
    } else if (arg == "--cheat-noclip") {
      out.opts.cheats.noclip = true;
    } else if ((m = match_value_flag("--cheat-xp-mult")) != 0) {
      if (m < 0) return 2;
      int mult = 1;
      if (!util::parse_int_strict(opt_val, 1, 100, mult)) {
        err_stream << "[pal] Invalid --cheat-xp-mult: " << opt_val
                   << " (expected 1..100)\n";
        return 2;
      }
      out.opts.cheats.xp_mult = mult;
    } else if ((m = match_value_flag("--cheat-gold-mult")) != 0) {
      if (m < 0) return 2;
      int mult = 1;
      if (!util::parse_int_strict(opt_val, 1, 100, mult)) {
        err_stream << "[pal] Invalid --cheat-gold-mult: " << opt_val
                   << " (expected 1..100)\n";
        return 2;
      }
      out.opts.cheats.gold_mult = mult;
    } else {
      err_stream << "[pal] Unknown option: " << arg << " (try --help)\n";
      return 2;
    }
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
    if (parsed.cli_game_dir.empty() && embedded_archive_override != nullptr) {
      std::string embed_err;
      auto embedded =
          EmbeddedGameVfs::from_packed(*embedded_archive_override, &embed_err);
      if (!embedded) {
        const std::string err_msg =
            std::string("[pal] Embedded game archive verification failed: ") +
            embed_err + "\n";
        err_stream << err_msg;
        if (show_dialogs) {
          win32_platform::show_error_dialog("OpenPal Native Runtime", err_msg);
        }
        return 1;
      }
      parsed.opts.embedded_vfs = std::move(embedded);
    } else if (verify_manifest) {
      const ManifestCheckResult check =
          resolve_and_verify_game_dir(parsed.cli_game_dir, exe_path);
      if (!check.ok) {
        std::ostringstream oss;
        oss << "[pal] Game data verification failed (Bring-Your-Own-Game required).\n";
        if (!check.resolved_dir.empty()) {
          oss << "      Checked directory: "
              << util::path_to_utf8(check.resolved_dir) << "\n";
        }
        const std::size_t show_n =
            std::min<std::size_t>(check.errors.size(), 8u);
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
        const std::string err_msg = oss.str();
        err_stream << err_msg;
        if (show_dialogs) {
          win32_platform::show_error_dialog("OpenPal Native Runtime", err_msg);
        }
        return 1;
      }
      resolved_game_dir = check.resolved_dir;
      if (parsed.opts.exe_name.empty() && !check.default_exe.empty()) {
        parsed.opts.exe_name = check.default_exe;
      }
    } else {
      resolved_game_dir = util::utf8_to_path(parsed.cli_game_dir);
    }

    struct ScopedHeadlessSaveDir {
      std::filesystem::path path;
      ~ScopedHeadlessSaveDir() {
        if (!path.empty()) {
          std::error_code rm_ec;
          std::filesystem::remove_all(path, rm_ec);
        }
      }
    } scoped_headless_saves;

    HostOptions& opts = parsed.opts;
    std::error_code ec;
    const std::filesystem::path exe_dir =
        std::filesystem::weakly_canonical(exe_path, ec).parent_path();

    // Always isolate saves away from --game-dir by default so original DOS game
    // files stay 100% untouched unless the user explicitly points --save-dir there.
    if (opts.save_dir.empty()) {
      if (opts.headless_script.empty()) {
        std::filesystem::path user_saves =
            win32_platform::select_user_save_dir(exe_dir, resolved_game_dir);
        if (!user_saves.empty()) {
          opts.save_dir = std::move(user_saves);
        } else {
          const std::string err_msg =
              "[pal] Failed to create writable user save directory. Pass --save-dir <DIR>.\n";
          err_stream << err_msg;
          win32_platform::show_error_dialog("OpenPal Native Runtime", err_msg);
          return 1;
        }
      } else {
        ec.clear();
        const std::filesystem::path tmp_root =
            std::filesystem::temp_directory_path(ec);
        if (!ec && !tmp_root.empty()) {
#ifdef _WIN32
          const unsigned long pid =
              static_cast<unsigned long>(GetCurrentProcessId());
#else
          const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
          const auto tick = static_cast<unsigned long long>(
              std::chrono::steady_clock::now().time_since_epoch().count());
          for (unsigned attempt = 0; attempt < 32u; ++attempt) {
            std::filesystem::path cand =
                tmp_root / ("pal_hl_saves_" + std::to_string(pid) + "_" +
                            std::to_string(tick) + "_" +
                            std::to_string(attempt));
            ec.clear();
            if (std::filesystem::create_directories(cand, ec) && !ec) {
              scoped_headless_saves.path = cand;
              opts.save_dir = std::move(cand);
              break;
            }
          }
        }
        if (opts.save_dir.empty()) {
          err_stream
              << "[pal] Failed to create isolated temporary headless save "
                 "directory. Pass --save-dir <DIR>.\n";
          return 1;
        }
      }
    } else {
      ec.clear();
      std::filesystem::create_directories(opts.save_dir, ec);
      if (ec || !win32_platform::is_directory_writable(opts.save_dir)) {
        const std::string err_msg =
            std::string("[pal] Save directory is not writable: ") +
            util::path_to_utf8(opts.save_dir) + "\n";
        err_stream << err_msg;
        if (show_dialogs) {
          win32_platform::show_error_dialog("OpenPal Native Runtime", err_msg);
        }
        return 1;
      }
    }

    opts.game_dir = resolved_game_dir;

    auto host = std::make_unique<SdlHost>(opts);
    return host->run();
  } catch (const std::exception& ex) {
    const std::string msg =
        std::string("[pal] Fatal error: ") + ex.what() + "\n";
    err_stream << msg;
    if (show_dialogs) {
      win32_platform::show_error_dialog("OpenPal Native Runtime - Fatal Error",
                                        msg);
    }
  } catch (...) {
    const std::string msg = "[pal] Fatal error: unknown exception\n";
    err_stream << msg;
    if (show_dialogs) {
      win32_platform::show_error_dialog("OpenPal Native Runtime - Fatal Error",
                                        msg);
    }
  }
  return 1;
}

}  // namespace pal
