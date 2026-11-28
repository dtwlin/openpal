#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace pal {

// XT Set 1 scancodes for directional pad / analog stick (Up, Down, Left, Right).
inline constexpr std::array<std::uint8_t, 4> kDirScancodes = {
    0x48u, 0x50u, 0x4Bu, 0x4Du,
};

// Translates an SDL_Keycode + SDL_Keymod into a 1-byte XT Set 1 scancode
// (`0x01..0x58`), or `0x00` if unmapped.
std::uint8_t sdlk_to_xt_scancode(std::int32_t sym, bool wasd_movement,
                                 std::uint16_t mod) noexcept;

// Translates a headless script key name (e.g. "space", "enter", "lshift", "a")
// into a 1-byte XT Set 1 scancode, or `0x00` if unrecognized.
std::uint8_t headless_key_name_to_scancode(std::string_view raw);

}  // namespace pal
