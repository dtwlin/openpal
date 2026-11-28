#include "dos/dos_kernel.h"

#include "dos/dos_kernel_internal.h"
#include "util/byte_util.h"
#include "x86emu_clean.h"

namespace pal {

bool DosKernel::bda_has_key() const {
  if (guest_ram_ == nullptr || ram_size_ < 0x0500u) {
    return false;
  }
  return ram_read16(0x041Au) != ram_read16(0x041Cu);
}

void DosKernel::pump_bda_keyboard() {
  if (guest_ram_ == nullptr || ram_size_ < 0x0500u || bda_has_key() ||
      key_queue_.empty()) {
    return;
  }
  std::uint16_t head = ram_read16(0x041Au);
  if (head < 0x001Eu || head >= 0x003Eu || (head & 1u) != 0u) {
    head = 0x001Eu;
    ram_write16(0x041Au, head);
  }
  const BiosKey k = key_queue_.front();
  key_queue_.pop_front();
  const std::uint16_t word =
      static_cast<std::uint16_t>(k.ascii) |
      (static_cast<std::uint16_t>(k.scancode) << 8);
  ram_write16(0x0400u + head, word);
  const std::uint16_t next_tail =
      (head + 2u >= 0x003Eu) ? 0x001Eu : static_cast<std::uint16_t>(head + 2u);
  ram_write16(0x041Cu, next_tail);
}

void DosKernel::set_shift_flags(std::uint8_t flags) {
  kbd_shift_flags_ = flags;
  if (guest_ram_ != nullptr && ram_size_ >= 0x0500u) {
    ram_write8(0x0417u, flags);
  }
}

bool DosKernel::has_keys() const {
  return bda_has_key() || !key_queue_.empty();
}

void DosKernel::clear_keys() {
  key_queue_.clear();
  if (guest_ram_ != nullptr && ram_size_ >= 0x0500u) {
    ram_write16(0x041Au, 0x001Eu);
    ram_write16(0x041Cu, 0x001Eu);
  }
}

BiosKey DosKernel::peek_key() {
  pump_bda_keyboard();
  if (bda_has_key()) {
    const std::uint16_t head = ram_read16(0x041Au);
    if (head >= 0x001Eu && head < 0x003Eu) {
      const std::uint16_t w = ram_read16(0x0400u + head);
      return BiosKey{
          .ascii = static_cast<std::uint8_t>(w & 0xFFu),
          .scancode = static_cast<std::uint8_t>(w >> 8),
      };
    }
  }
  if (!key_queue_.empty()) {
    return key_queue_.front();
  }
  return BiosKey{};
}

BiosKey DosKernel::pop_key() {
  pump_bda_keyboard();
  if (bda_has_key()) {
    const std::uint16_t head = ram_read16(0x041Au);
    const std::uint16_t tail = ram_read16(0x041Cu);
    std::uint16_t w = 0u;
    if (head >= 0x001Eu && head < 0x003Eu) {
      w = ram_read16(0x0400u + head);
    }
    const std::uint16_t adv =
        (head + 2u >= 0x003Eu) ? 0x001Eu : static_cast<std::uint16_t>(head + 2u);
    ram_write16(0x041Au, (adv == tail) ? tail : adv);
    pump_bda_keyboard();
    return BiosKey{
        .ascii = static_cast<std::uint8_t>(w & 0xFFu),
        .scancode = static_cast<std::uint8_t>(w >> 8),
    };
  }
  if (!key_queue_.empty()) {
    const BiosKey k = key_queue_.front();
    key_queue_.pop_front();
    return k;
  }
  return BiosKey{};
}

void DosKernel::push_key(std::uint8_t ascii, std::uint8_t scancode) {
  if (key_queue_.size() < 64u) {
    key_queue_.push_back(BiosKey{ascii, scancode});
  }
  pump_bda_keyboard();
}

void DosKernel::handle_int16(x86emu_t* emu, bool& out_was_poll) {
  out_was_poll = false;
  const std::uint8_t ah = emu->x86.R_AH;

  switch (ah) {
    case 0x00u:
    case 0x10u: {
      pump_bda_keyboard();
      if (!has_keys()) {
        out_was_poll = true;
        emu->x86.R_IP = static_cast<std::uint16_t>(emu->x86.R_IP - 2u);
        x86emu_stop(emu);
        return;
      }
      const BiosKey k = pop_key();
      emu->x86.R_AL = k.ascii;
      emu->x86.R_AH = k.scancode;
      break;
    }

    case 0x01u:
    case 0x11u: {
      out_was_poll = true;
      pump_bda_keyboard();
      if (!has_keys()) {
        emu->x86.R_AX = 0x0000u;
        dos_detail::set_iret_zf(emu, true);
      } else {
        const BiosKey k = peek_key();
        emu->x86.R_AL = k.ascii;
        emu->x86.R_AH = k.scancode;
        dos_detail::set_iret_zf(emu, false);
      }
      break;
    }

    case 0x02u:
    case 0x12u:
      emu->x86.R_AL = kbd_shift_flags_;
      emu->x86.R_AH = 0x00u;
      break;

    case 0x03u:
    case 0x05u:
      if (ah == 0x05u) {
        push_key(emu->x86.R_CL, emu->x86.R_CH);
        emu->x86.R_AL = 0x00u;
      }
      break;

    default:
      break;
  }
}

void DosKernel::int21_console_io(x86emu_t* emu, std::uint8_t ah,
                                 std::uint8_t al, bool* out_was_blocked) {
  switch (ah) {
    case 0x01u:
    case 0x07u:
    case 0x08u: {
      pump_bda_keyboard();
      if (!has_keys()) {
        if (out_was_blocked != nullptr) {
          *out_was_blocked = true;
        }
        emu->x86.R_IP = static_cast<std::uint16_t>(emu->x86.R_IP - 2u);
        x86emu_stop(emu);
        return;
      }
      emu->x86.R_AL = pop_key().ascii;
      break;
    }

    case 0x02u:
      emu->x86.R_AL = emu->x86.R_DL;
      break;

    case 0x06u: {
      if (emu->x86.R_DL == 0xFFu) {
        pump_bda_keyboard();
        if (!has_keys()) {
          emu->x86.R_AL = 0x00u;
          dos_detail::set_iret_zf(emu, true);
        } else {
          emu->x86.R_AL = pop_key().ascii;
          dos_detail::set_iret_zf(emu, false);
        }
      } else {
        emu->x86.R_AL = emu->x86.R_DL;
      }
      break;
    }

    case 0x09u:
      emu->x86.R_AL = '$';
      break;

    case 0x0Au: {
      const std::uint32_t buf =
          util::real_mode_linear(emu->x86.R_DS, emu->x86.R_DX);
      const std::uint8_t max_chars = guest_read8(buf + 0u);
      if (max_chars == 0u || buf >= ram_size_) {
        break;
      }
      pump_bda_keyboard();
      if (!has_keys()) {
        if (out_was_blocked != nullptr) {
          *out_was_blocked = true;
        }
        emu->x86.R_IP = static_cast<std::uint16_t>(emu->x86.R_IP - 2u);
        x86emu_stop(emu);
        return;
      }
      const std::size_t cap =
          (max_chars > 1u) ? static_cast<std::size_t>(max_chars - 1u) : 0u;
      std::vector<std::uint8_t> line;
      line.reserve(cap + 1u);
      while (has_keys()) {
        const std::uint8_t ch = pop_key().ascii;
        if (ch == '\r' || ch == '\n') {
          break;
        }
        if (ch == 0x08u) {
          if (!line.empty()) {
            line.pop_back();
          }
          continue;
        }
        if (ch != 0u && line.size() < cap) {
          line.push_back(ch);
        }
      }
      guest_write8(buf + 1u, static_cast<std::uint8_t>(line.size()));
      line.push_back(0x0Du);
      guest_write_block(buf + 2u, line.data(), line.size());
      break;
    }

    case 0x0Bu:
      pump_bda_keyboard();
      emu->x86.R_AL = has_keys() ? 0xFFu : 0x00u;
      break;

    case 0x0Cu:
      clear_keys();
      if (al == 0x01u || al == 0x06u || al == 0x07u || al == 0x08u ||
          al == 0x0Au) {
        emu->x86.R_AH = al;
        int21_console_io(emu, al, al, out_was_blocked);
      }
      break;

    default:
      break;
  }
}

}  // namespace pal
