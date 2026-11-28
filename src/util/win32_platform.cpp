#include "util/win32_platform.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <guiddef.h>
#include <shellapi.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iostream>
#include <memory>
#else
#include <unistd.h>
#endif

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <system_error>

#include "util/string_util.h"

namespace pal::win32_platform {
namespace {

#ifdef _WIN32
UINT g_saved_console_output_cp = 0;

void restore_console_output_cp_on_exit() noexcept {
  if (g_saved_console_output_cp != 0) {
    SetConsoleOutputCP(g_saved_console_output_cp);
  }
}

std::wstring utf8_to_wide(std::string_view sv) {
  if (sv.empty()) {
    return {};
  }
  const int n = MultiByteToWideChar(
      CP_UTF8, 0, sv.data(), static_cast<int>(sv.size()), nullptr, 0);
  if (n <= 0) {
    return {};
  }
  std::wstring out(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, sv.data(), static_cast<int>(sv.size()),
                      out.data(), n);
  return out;
}

std::string wide_to_utf8(std::wstring_view ws) {
  if (ws.empty()) {
    return {};
  }
  const int len = WideCharToMultiByte(CP_UTF8, 0, ws.data(),
                                      static_cast<int>(ws.size()), nullptr, 0,
                                      nullptr, nullptr);
  if (len <= 0) {
    return {};
  }
  std::string out(static_cast<std::size_t>(len), '\0');
  WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                      out.data(), len, nullptr, nullptr);
  return out;
}

struct ScopedModule {
  HMODULE mod = nullptr;
  bool owned = false;

  ScopedModule(HMODULE m, bool own) noexcept : mod(m), owned(own) {}

  static ScopedModule load(const wchar_t* name) noexcept {
    HMODULE h = GetModuleHandleW(name);
    if (h != nullptr) {
      return ScopedModule(h, false);
    }
    h = LoadLibraryW(name);
    return ScopedModule(h, h != nullptr);
  }

  ~ScopedModule() {
    if (owned && mod != nullptr) {
      FreeLibrary(mod);
    }
  }

  ScopedModule(const ScopedModule&) = delete;
  ScopedModule& operator=(const ScopedModule&) = delete;
};

std::optional<std::filesystem::path> get_known_local_appdata_path() {
  // FOLDERID_LocalAppData = {F1B32785-6FBA-4FCF-9D55-7B8E7F157091}
  static constexpr GUID kFolderIdLocalAppData = {
      0xF1B32785u,
      0x6FBAu,
      0x4FCFu,
      {0x9Du, 0x55u, 0x7Bu, 0x8Eu, 0x7Fu, 0x15u, 0x70u, 0x91u},
  };
  constexpr DWORD kKfFlagCreate = 0x00008000u;

  const auto shell32 = ScopedModule::load(L"shell32.dll");
  if (shell32.mod == nullptr) {
    return std::nullopt;
  }
  const auto ole32 = ScopedModule::load(L"ole32.dll");
  if (ole32.mod == nullptr) {
    return std::nullopt;
  }

  using ShGetKnownFolderPathFn =
      HRESULT(WINAPI*)(const GUID*, DWORD, HANDLE, PWSTR*);
  using CoTaskMemFreeFn = void(WINAPI*)(LPVOID);
  auto get_known = reinterpret_cast<ShGetKnownFolderPathFn>(
      reinterpret_cast<void*>(
          GetProcAddress(shell32.mod, "SHGetKnownFolderPath")));
  auto free_mem = reinterpret_cast<CoTaskMemFreeFn>(
      reinterpret_cast<void*>(GetProcAddress(ole32.mod, "CoTaskMemFree")));
  if (get_known == nullptr || free_mem == nullptr) {
    return std::nullopt;
  }

  PWSTR raw_path = nullptr;
  const HRESULT hr =
      get_known(&kFolderIdLocalAppData, kKfFlagCreate, nullptr, &raw_path);
  struct CoMemGuard {
    CoTaskMemFreeFn fn = nullptr;
    PWSTR ptr = nullptr;
    ~CoMemGuard() {
      if (ptr != nullptr && fn != nullptr) {
        fn(ptr);
      }
    }
  } mem_guard{free_mem, raw_path};

  if (FAILED(hr) || raw_path == nullptr || *raw_path == L'\0') {
    return std::nullopt;
  }
  return std::filesystem::path(raw_path);
}
#endif

bool is_pal_save_slot_name(std::string_view up_name) noexcept {
  return up_name == "1.RPG" || up_name == "2.RPG" || up_name == "3.RPG" ||
         up_name == "4.RPG" || up_name == "5.RPG";
}

bool is_same_or_inside(const std::filesystem::path& cand,
                       const std::filesystem::path& base) {
  if (cand.empty() || base.empty()) {
    return false;
  }
  std::error_code ec1;
  std::error_code ec2;
  const auto c_norm = std::filesystem::weakly_canonical(cand, ec1);
  const auto b_norm = std::filesystem::weakly_canonical(base, ec2);
  if (ec1 || ec2 || c_norm.empty() || b_norm.empty()) {
    return false;
  }
  auto c_it = c_norm.begin();
  auto b_it = b_norm.begin();
  for (; b_it != b_norm.end(); ++b_it, ++c_it) {
    if (c_it == c_norm.end()) {
      return false;
    }
#ifdef _WIN32
    if (util::ascii_lower(util::path_to_utf8(*c_it)) !=
        util::ascii_lower(util::path_to_utf8(*b_it))) {
      return false;
    }
#else
    if (*c_it != *b_it) {
      return false;
    }
#endif
  }
  return true;
}

}  // namespace

unsigned long current_process_id() noexcept {
#ifdef _WIN32
  return static_cast<unsigned long>(GetCurrentProcessId());
#else
  return static_cast<unsigned long>(getpid());
#endif
}

std::filesystem::path create_temp_directory(std::string_view prefix) noexcept {
  try {
    std::error_code ec;
    const std::filesystem::path tmp_root =
        std::filesystem::temp_directory_path(ec);
    if (ec || tmp_root.empty()) {
      return {};
    }
    const unsigned long pid = current_process_id();
    const auto tick = static_cast<unsigned long long>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const std::string base = std::string(prefix) + std::to_string(pid) + "_" +
                             std::to_string(tick) + "_";
    for (unsigned attempt = 0; attempt < 32u; ++attempt) {
      std::filesystem::path cand = tmp_root / (base + std::to_string(attempt));
      ec.clear();
      if (std::filesystem::create_directories(cand, ec) && !ec) {
        return cand;
      }
    }
    return {};
  } catch (...) {
    return {};
  }
}

void init_process() noexcept {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
  HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
  if (kernel32 != nullptr) {
    struct PowerThrottlingState {
      ULONG Version;
      ULONG ControlMask;
      ULONG StateMask;
    };
    using SetProcessInformationFn = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
    auto fn = reinterpret_cast<SetProcessInformationFn>(
        reinterpret_cast<void*>(
            GetProcAddress(kernel32, "SetProcessInformation")));
    if (fn != nullptr) {
      // ProcessPowerThrottling (4): clear EXECUTION_SPEED (0x1) and
      // IGNORE_TIMER_RESOLUTION (0x4) so 1 ms timer resolution stays active
      // when minimized/occluded on Windows 11. Fall back to EXECUTION_SPEED
      // alone on Windows 10 (where bit 0x4 is unsupported).
      PowerThrottlingState throttling{};
      throttling.Version = 1u;
      throttling.ControlMask = 0x5u;
      throttling.StateMask = 0x0u;
      if (!fn(GetCurrentProcess(), 4, &throttling,
              static_cast<DWORD>(sizeof(throttling)))) {
        throttling.ControlMask = 0x1u;
        fn(GetCurrentProcess(), 4, &throttling,
           static_cast<DWORD>(sizeof(throttling)));
      }
    }
  }
#endif
}

void attach_parent_console_if_needed() noexcept {
#ifdef _WIN32
  auto is_unattached = [](HANDLE h) noexcept -> bool {
    return h == nullptr || h == INVALID_HANDLE_VALUE ||
           GetFileType(h) == FILE_TYPE_UNKNOWN;
  };
  const bool need_out = is_unattached(GetStdHandle(STD_OUTPUT_HANDLE));
  const bool need_err = is_unattached(GetStdHandle(STD_ERROR_HANDLE));
  if (!need_out && !need_err) {
    return;
  }
  if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
    return;
  }
  const UINT prev_cp = GetConsoleOutputCP();
  if (prev_cp != 0 && prev_cp != CP_UTF8 && g_saved_console_output_cp == 0) {
    g_saved_console_output_cp = prev_cp;
    std::atexit(&restore_console_output_cp_on_exit);
  }
  SetConsoleOutputCP(CP_UTF8);
  FILE* fp = nullptr;
  if (need_out) {
    freopen_s(&fp, "CONOUT$", "w", stdout);
    std::cout.clear();
  }
  if (need_err) {
    freopen_s(&fp, "CONOUT$", "w", stderr);
    std::cerr.clear();
  }
#endif
}

void show_error_dialog(std::string_view title,
                       std::string_view message) noexcept {
#ifdef _WIN32
  try {
    const wchar_t* no_dlg = _wgetenv(L"PAL_NO_ERROR_DIALOG");
    if (no_dlg != nullptr && *no_dlg != L'\0' &&
        !(no_dlg[0] == L'0' && no_dlg[1] == L'\0')) {
      return;
    }
    const std::wstring wtitle = utf8_to_wide(title);
    const std::wstring wmsg = utf8_to_wide(message);
    MessageBoxW(nullptr, wmsg.c_str(), wtitle.c_str(),
                MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
  } catch (...) {
  }
#else
  (void)title;
  (void)message;
#endif
}

std::vector<std::string> get_utf8_argv(int argc, char** argv) {
#ifdef _WIN32
  int wargc = 0;
  struct LocalFreeDeleter {
    void operator()(LPWSTR* p) const noexcept {
      if (p != nullptr) {
        LocalFree(p);
      }
    }
  };
  std::unique_ptr<LPWSTR[], LocalFreeDeleter> wargv(
      CommandLineToArgvW(GetCommandLineW(), &wargc));
  if (wargv != nullptr && wargc > 0) {
    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(wargc));
    for (int i = 0; i < wargc; ++i) {
      const wchar_t* ws = wargv[i];
      if (ws == nullptr || *ws == L'\0') {
        out.emplace_back();
      } else {
        out.push_back(wide_to_utf8(ws));
      }
    }
    return out;
  }
#endif
  std::vector<std::string> out;
  if (argc > 0 && argv != nullptr) {
    out.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
      out.emplace_back(argv[i] != nullptr ? argv[i] : "");
    }
  }
  return out;
}

std::filesystem::path get_executable_path(const char* argv0) {
#ifdef _WIN32
  std::wstring buf(MAX_PATH, L'\0');
  while (buf.size() <= 65536u) {
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(),
                                       static_cast<DWORD>(buf.size()));
    if (n == 0u) {
      break;
    }
    if (n < buf.size() - 1u) {
      buf.resize(static_cast<std::size_t>(n));
      return std::filesystem::path(buf);
    }
    buf.resize(buf.size() * 2u, L'\0');
  }
#elif defined(__linux__)
  std::error_code ec;
  const std::filesystem::path self_exe =
      std::filesystem::read_symlink("/proc/self/exe", ec);
  if (!ec && !self_exe.empty()) {
    return self_exe;
  }
#endif
  return util::utf8_to_path(argv0 != nullptr ? argv0 : "");
}

std::optional<std::filesystem::path> get_env_path(const char* name) {
  if (name == nullptr || *name == '\0') {
    return std::nullopt;
  }
#ifdef _WIN32
  const std::wstring wname = utf8_to_wide(name);
  if (wname.empty()) {
    return std::nullopt;
  }
  const wchar_t* val = _wgetenv(wname.c_str());
  if (val == nullptr || *val == L'\0') {
    return std::nullopt;
  }
  return std::filesystem::path(val);
#else
  const char* val = std::getenv(name);
  if (val == nullptr || *val == '\0') {
    return std::nullopt;
  }
  return util::utf8_to_path(val);
#endif
}

bool is_directory_writable(const std::filesystem::path& dir) noexcept {
  try {
    std::error_code ec;
    if (dir.empty() || !std::filesystem::is_directory(dir, ec) || ec) {
      return false;
    }

    std::filesystem::directory_iterator it(dir, ec);
    if (ec) {
      return false;
    }
    const std::filesystem::directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
      const auto& ent = *it;
      const std::string up_name =
          util::ascii_upper(util::path_to_utf8(ent.path().filename()));
      if (!is_pal_save_slot_name(up_name)) {
        continue;
      }
#ifdef _WIN32
      const DWORD attr = GetFileAttributesW(ent.path().c_str());
      if (attr != INVALID_FILE_ATTRIBUTES &&
          (attr & FILE_ATTRIBUTE_READONLY) != 0u) {
        return false;
      }
#else
      const auto st = std::filesystem::status(ent.path(), ec);
      if (ec || (st.permissions() & std::filesystem::perms::owner_write) ==
                    std::filesystem::perms::none ||
          ::access(ent.path().c_str(), W_OK) != 0) {
        return false;
      }
#endif
      std::fstream rw_probe(ent.path(),
                            std::ios::in | std::ios::out | std::ios::binary);
      if (!rw_probe.is_open()) {
        return false;
      }
    }
    if (ec) {
      return false;
    }

    const unsigned long pid = current_process_id();
    const auto tick = static_cast<unsigned long long>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const std::filesystem::path probe =
        dir / (".pal_write_probe_" + std::to_string(pid) + "_" +
               std::to_string(tick));
    bool ok = false;
    {
      std::ofstream ofs(probe, std::ios::binary | std::ios::trunc);
      if (ofs) {
        const char byte = 0x34;
        ofs.write(&byte, 1);
        ofs.flush();
        ok = ofs.good();
      }
    }
    std::filesystem::remove(probe, ec);
    return ok;
  } catch (...) {
    return false;
  }
}

bool is_game_dir_writable(const std::filesystem::path& dir) noexcept {
  return is_directory_writable(dir);
}

std::filesystem::path select_user_save_dir(
    const std::filesystem::path& exe_dir,
    const std::filesystem::path& game_dir) noexcept {
  try {
    std::error_code ec;
    auto try_candidate = [&](const std::filesystem::path& cand) -> bool {
      if (cand.empty() || is_same_or_inside(cand, game_dir)) {
        return false;
      }
      ec.clear();
      std::filesystem::create_directories(cand, ec);
      return !ec && is_directory_writable(cand);
    };
#ifdef _WIN32
    if (auto local_appdata = get_env_path("LOCALAPPDATA");
        local_appdata && !local_appdata->empty()) {
      std::filesystem::path cand = *local_appdata / "PAL" / "saves";
      if (try_candidate(cand)) {
        return cand;
      }
    }
    if (auto known_local = get_known_local_appdata_path();
        known_local && !known_local->empty()) {
      std::filesystem::path cand = *known_local / "PAL" / "saves";
      if (try_candidate(cand)) {
        return cand;
      }
    }
#else
    if (auto xdg = get_env_path("XDG_DATA_HOME");
        xdg && !xdg->empty() && xdg->is_absolute()) {
      std::filesystem::path cand = *xdg / "pal" / "saves";
      if (try_candidate(cand)) {
        return cand;
      }
    }
    if (auto home = get_env_path("HOME"); home && !home->empty()) {
      std::filesystem::path cand =
          *home / ".local" / "share" / "pal" / "saves";
      if (try_candidate(cand)) {
        return cand;
      }
    }
#endif
    if (!exe_dir.empty()) {
      std::filesystem::path exe_saves = exe_dir / "saves";
      if (try_candidate(exe_saves)) {
        return exe_saves;
      }
    }
    return {};
  } catch (...) {
    return {};
  }
}

}  // namespace pal::win32_platform
