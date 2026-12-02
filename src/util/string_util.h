#pragma once

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace pal::util {

inline std::filesystem::path utf8_to_path(std::string_view utf8) {
  if (utf8.empty()) {
    return {};
  }
  const auto* p = reinterpret_cast<const char8_t*>(utf8.data());
  return std::filesystem::path(std::u8string_view(p, utf8.size()));
}

inline std::string path_to_utf8(const std::filesystem::path& p) {
  const std::u8string u8 = p.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

inline std::string ascii_upper(std::string_view sv) {
  std::string out(sv);
  for (char& ch : out) {
    if (ch >= 'a' && ch <= 'z') {
      ch = static_cast<char>(ch - 'a' + 'A');
    }
  }
  return out;
}

inline std::string ascii_lower(std::string_view sv) {
  std::string out(sv);
  for (char& ch : out) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }
  return out;
}

inline std::string_view trim_ascii(std::string_view sv) noexcept {
  while (!sv.empty() &&
         (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' ||
          sv.front() == '\n')) {
    sv.remove_prefix(1u);
  }
  while (!sv.empty() &&
         (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' ||
          sv.back() == '\n')) {
    sv.remove_suffix(1u);
  }
  return sv;
}

inline bool is_ascii_digit(char ch) {
  return ch >= '0' && ch <= '9';
}

inline bool is_ascii_hex_digit(char ch) {
  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
         (ch >= 'A' && ch <= 'F');
}

inline bool parse_int_strict(std::string_view sv, int min_val, int max_val,
                             int& out) {
  if (sv.empty() || min_val > max_val) {
    return false;
  }
  if (sv.front() == '-') {
    if (sv.size() < 2u || !is_ascii_digit(sv[1])) {
      return false;
    }
  } else if (!is_ascii_digit(sv.front())) {
    return false;
  }

  int parsed = 0;
  const char* begin = sv.data();
  const char* end = sv.data() + sv.size();
  const auto [ptr, ec] = std::from_chars(begin, end, parsed, 10);
  if (ec != std::errc{} || ptr != end || parsed < min_val || parsed > max_val) {
    return false;
  }
  out = parsed;
  return true;
}

inline bool parse_u64_hex_strict(std::string_view sv, std::uint64_t& out) {
  if (sv.empty() || !is_ascii_hex_digit(sv.front())) {
    return false;
  }

  std::uint64_t parsed = 0;
  const char* begin = sv.data();
  const char* end = sv.data() + sv.size();
  const auto [ptr, ec] = std::from_chars(begin, end, parsed, 16);
  if (ec != std::errc{} || ptr != end) {
    return false;
  }
  out = parsed;
  return true;
}

inline std::string_view trim_win32_device_stem_raw(
    std::string_view segment) noexcept {
  const std::size_t dot = segment.find('.');
  std::string_view stem =
      (dot == std::string_view::npos) ? segment : segment.substr(0u, dot);
  while (!stem.empty() && (stem.back() == ' ' || stem.back() == '.')) {
    stem.remove_suffix(1u);
  }
  return stem;
}

inline std::string extract_win32_device_stem_upper(std::string_view segment) {
  return ascii_upper(trim_win32_device_stem_raw(segment));
}

// Copies `raw` uppercased into `buf` if `raw.size() <= N`; returns empty view
// when `raw` is empty or exceeds `N`. Zero heap allocation.
template <std::size_t N>
inline std::string_view ascii_upper_stack(std::string_view raw,
                                          char (&buf)[N]) noexcept {
  if (raw.empty() || raw.size() > N) {
    return {};
  }
  for (std::size_t i = 0; i < raw.size(); ++i) {
    char ch = raw[i];
    if (ch >= 'a' && ch <= 'z') {
      ch = static_cast<char>(ch - 'a' + 'A');
    }
    buf[i] = ch;
  }
  return std::string_view(buf, raw.size());
}

inline bool is_win32_reserved_device_upper(std::string_view up) noexcept {
  if (up == "CON" || up == "PRN" || up == "AUX" || up == "NUL" ||
      up == "CLOCK$" || up == "CONIN$" || up == "CONOUT$") {
    return true;
  }
  if (up.size() == 4u && (up.starts_with("COM") || up.starts_with("LPT")) &&
      up[3] >= '1' && up[3] <= '9') {
    return true;
  }
  return false;
}

inline bool is_dos_special_device_upper(std::string_view up) noexcept {
  return is_win32_reserved_device_upper(up) || up == "MS$KANJI" ||
         up == "$DISP" || up == "$FONT" || up == "EMMXXXX0";
}

inline bool is_win32_reserved_device_stem(std::string_view segment) noexcept {
  char buf[16];
  const std::string_view up =
      ascii_upper_stack(trim_win32_device_stem_raw(segment), buf);
  return !up.empty() && is_win32_reserved_device_upper(up);
}

inline bool is_dos_special_device_stem(std::string_view segment) noexcept {
  char buf[16];
  const std::string_view up =
      ascii_upper_stack(trim_win32_device_stem_raw(segment), buf);
  return !up.empty() && is_dos_special_device_upper(up);
}

}  // namespace pal::util
