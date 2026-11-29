#pragma once

#include <filesystem>
#include <iosfwd>
#include <string>
#include <vector>

#include "host_options.h"

namespace pal {

struct EmbeddedPackedArchive;

struct ParsedRuntimeCli {
  HostOptions opts;
  std::string cli_game_dir;
  bool explicit_scale = false;
  bool explicit_music = false;
  bool show_help = false;
};

void print_runtime_usage(std::ostream& out, const char* prog);

int parse_runtime_cli(const std::vector<std::string>& utf8_args,
                      const char* fallback_prog_name,
                      ParsedRuntimeCli& out,
                      std::ostream& out_stream,
                      std::ostream& err_stream);

int run_runtime_cli(const std::vector<std::string>& utf8_args,
                    const char* fallback_prog_name,
                    const std::filesystem::path& exe_path_override,
                    std::ostream& out_stream,
                    std::ostream& err_stream,
                    bool verify_manifest = true);

int run_runtime_cli(const std::vector<std::string>& utf8_args,
                    const char* fallback_prog_name,
                    const std::filesystem::path& exe_path_override,
                    std::ostream& out_stream,
                    std::ostream& err_stream,
                    bool verify_manifest,
                    const EmbeddedPackedArchive* embedded_archive_override);

}  // namespace pal
