#include <iostream>
#include <string>
#include <vector>

#include "runtime_cli.h"
#include "util/win32_platform.h"

int main(int argc, char** argv) {
  pal::win32_platform::attach_parent_console_if_needed();
  pal::win32_platform::init_process();
  const std::vector<std::string> utf8_args =
      pal::win32_platform::get_utf8_args(argc, argv);
  const char* fallback_prog =
      (argc > 0 && argv != nullptr && argv[0] != nullptr) ? argv[0]
                                                          : "pal-linux";
  return pal::run_runtime_cli(utf8_args, fallback_prog, {}, std::cout,
                              std::cerr, true);
}
