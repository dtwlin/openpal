#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace pal::util {

inline constexpr std::uint16_t read_le16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(p[0]) |
         static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
}

inline constexpr void write_le16(std::uint8_t* p, std::uint16_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFFu);
  p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}

inline constexpr std::uint32_t read_le32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) |
         (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) |
         (static_cast<std::uint32_t>(p[3]) << 24);
}

inline constexpr void write_le32(std::uint8_t* p, std::uint32_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFFu);
  p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
  p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
  p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

inline constexpr std::uint32_t real_mode_linear(std::uint16_t seg,
                                                std::uint16_t off) noexcept {
  return (static_cast<std::uint32_t>(seg) << 4) +
         static_cast<std::uint32_t>(off);
}

// SIMD-accelerated byte pattern search via std::memchr + std::memcmp.
// Returns `end` if `needle` is not found in `[begin, end)`.
inline const std::uint8_t* find_bytes(
    const std::uint8_t* begin, const std::uint8_t* end,
    std::span<const std::uint8_t> needle) noexcept {
  if (needle.empty()) {
    return begin;
  }
  if (begin >= end ||
      static_cast<std::size_t>(end - begin) < needle.size()) {
    return end;
  }
  const std::uint8_t first = needle[0];
  const std::size_t tail_len = needle.size() - 1u;
  const std::uint8_t* cur = begin;
  const std::uint8_t* const search_end = end - tail_len;
  while (cur < search_end) {
    const void* hit =
        std::memchr(cur, first, static_cast<std::size_t>(search_end - cur));
    if (hit == nullptr) {
      return end;
    }
    cur = static_cast<const std::uint8_t*>(hit);
    if (tail_len == 0u ||
        std::memcmp(cur + 1u, needle.data() + 1u, tail_len) == 0) {
      return cur;
    }
    ++cur;
  }
  return end;
}

}  // namespace pal::util
