#include "dos/keyboard.h"

namespace pal {

void Keyboard8042::reset() {
  queue_.clear();
  key_down_.fill(false);
  keys_down_count_ = 0;
  data_latch_ = 0x00u;
  output_full_ = false;
}

void Keyboard8042::push_scancode(std::uint8_t scancode_7bit, bool pressed) {
  const std::uint8_t sc = static_cast<std::uint8_t>(scancode_7bit & 0x7Fu);
  if (sc == 0u) {
    return;
  }
  if (key_down_[sc] != pressed) {
    key_down_[sc] = pressed;
    keys_down_count_ += pressed ? 1 : -1;
  }
  const std::uint8_t byte = pressed ? sc : static_cast<std::uint8_t>(sc | 0x80u);
  if (queue_.size() >= kMaxQueue) {
    queue_.pop_front();
  }
  queue_.push_back(byte);
}

void Keyboard8042::release_all_keys() {
  for (std::uint8_t sc = 1u; sc < 128u; ++sc) {
    if (key_down_[sc]) {
      push_scancode(sc, false);
    }
  }
}

bool Keyboard8042::pop_for_irq1(std::uint8_t& out_scancode) {
  if (queue_.empty()) {
    return false;
  }
  data_latch_ = queue_.front();
  queue_.pop_front();
  output_full_ = true;
  out_scancode = data_latch_;
  return true;
}

std::uint8_t Keyboard8042::port_in8(std::uint16_t port) {
  if (port == 0x0060u) {
    output_full_ = false;
    return data_latch_;
  }
  if (port == 0x0064u) {
    // Bit 0: output buffer full, Bit 2: system flag, Bit 4: keyboard unlocked.
    return static_cast<std::uint8_t>(0x14u | (output_full_ ? 0x01u : 0x00u));
  }
  return 0xFFu;
}

void Keyboard8042::port_out8(std::uint16_t port, std::uint8_t val) {
  if (port == 0x0060u) {
    // Keyboard LED / reset / echo commands -> ACK (0xFA)
    data_latch_ = (val == 0xEEu) ? 0xEEu : 0xFAu;
    output_full_ = true;
  } else if (port == 0x0064u) {
    if (val == 0xAAu) {
      data_latch_ = 0x55u;  // Self-test OK
      output_full_ = true;
    }
  }
}

std::uint8_t Keyboard8042::scancode_to_ascii(std::uint8_t scancode_7bit,
                                             bool shifted) noexcept {
  static constexpr char kUnshifted[128] = {
      0,    27,  '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=',
      '\b', '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']',
      '\r', 0,   'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
      0,    '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,   '*',
      0,    ' ', 0,
  };
  static constexpr char kShifted[128] = {
      0,    27,  '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+',
      '\b', '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}',
      '\r', 0,   'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~',
      0,    '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0,   '*',
      0,    ' ', 0,
  };
  const std::uint8_t sc = static_cast<std::uint8_t>(scancode_7bit & 0x7Fu);
  return static_cast<std::uint8_t>(shifted ? kShifted[sc] : kUnshifted[sc]);
}

}  // namespace pal
