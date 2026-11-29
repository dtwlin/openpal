#pragma once

#include <array>
#include <cstdint>
#include <deque>

namespace pal {

// Clean-room 8042 / XT Keyboard Controller (`0x60` data, `0x64` status) for
// PAL!.EXE's direct-IVT `INT 09h` (`0000:0024`) handler.
//
// Emits pure 1-byte XT Set 1 make (`0x01..0x7F`) and break (`sc | 0x80`)
// scancodes (no 0xE0 prefix bytes that would clobber PAL's `%cs:0xA4` table).
class Keyboard8042 {
 public:
  Keyboard8042() = default;

  void reset();

  // Enqueues a 1-byte XT Set 1 make or break scancode (and records pressed state).
  void push_scancode(std::uint8_t scancode_7bit, bool pressed);

  // Releases every currently held key (e.g. on window focus loss).
  void release_all_keys();

  bool has_pending_scancode() const noexcept { return !queue_.empty(); }
  std::size_t pending_count() const noexcept { return queue_.size(); }

  // Pops the next scancode into the 0x60 output latch ready for IRQ 1 delivery.
  bool pop_for_irq1(std::uint8_t& out_scancode);

  // Direct hardware port access (`0x60` data, `0x64` status).
  std::uint8_t port_in8(std::uint16_t port);
  void port_out8(std::uint16_t port, std::uint8_t val);

  // Live physical key state (indexed by 7-bit XT Set 1 scancode).
  bool is_scancode_down(std::uint8_t scancode_7bit) const noexcept {
    return (scancode_7bit < 128u) && key_down_[scancode_7bit];
  }
  bool any_key_down() const noexcept { return keys_down_count_ > 0; }
  bool left_shift_down() const noexcept { return key_down_[0x2Au]; }
  std::uint8_t last_scancode() const noexcept { return data_latch_; }

  // Translates a 1-byte XT Set 1 make scancode + shift state to DOS BIOS ASCII
  // for the BIOS `INT 09h` ROM fallback (`F000:0090`).
  static std::uint8_t scancode_to_ascii(std::uint8_t scancode_7bit,
                                        bool shifted) noexcept;

 private:
  static constexpr std::size_t kMaxQueue = 128u;

  std::deque<std::uint8_t> queue_;
  std::array<bool, 128> key_down_{};
  int keys_down_count_ = 0;
  std::uint8_t data_latch_ = 0x00u;
  bool output_full_ = false;
};

}  // namespace pal
