#include "mpu401.h"

namespace pal {

void Mpu401Device::clear_parser_state() noexcept {
  running_status_ = 0u;
  system_common_status_ = 0u;
  expected_data_len_ = 0u;
  data_len_ = 0u;
  data_.fill(0u);
  in_sysex_ = false;
  sysex_overflow_ = false;
  sysex_len_ = 0u;
}

void Mpu401Device::reset(bool reset_sink) {
  read_buf_.fill(0u);
  read_head_ = 0u;
  read_count_ = 0u;
  last_read_ = kAckByte;
  uart_mode_ = false;
  stop_prelude_active_ = false;
  clear_parser_state();
  event_count_ = 0u;
  note_on_count_ = 0u;
  pitch_bend_count_ = 0u;
  sysex_reset_count_ = 0u;
  if (reset_sink && sink_ != nullptr) {
    sink_->gm_reset();
  }
}

void Mpu401Device::push_read_byte(std::uint8_t val) noexcept {
  if (read_count_ < read_buf_.size()) {
    const std::size_t idx =
        (static_cast<std::size_t>(read_head_) + read_count_) & 15u;
    read_buf_[idx] = val;
    ++read_count_;
  }
}

std::uint8_t Mpu401Device::port_in8(std::uint16_t port) noexcept {
  switch (port) {
    case kDataPort:
      if (read_count_ > 0u) {
        last_read_ = read_buf_[read_head_];
        read_head_ = static_cast<std::uint8_t>((read_head_ + 1u) & 15u);
        --read_count_;
      }
      return last_read_;

    case kStatusPort:
      return (read_count_ > 0u) ? kStatusDataReady : kStatusEmpty;

    default:
      return 0xFFu;
  }
}

void Mpu401Device::port_out8(std::uint16_t port, std::uint8_t val) {
  if (port == kStatusPort) {
    if (val == 0xFFu) {
      // Hardware Reset: exit UART mode, reset MIDI state, queue 0xFE ACK.
      uart_mode_ = false;
      stop_prelude_active_ = false;
      clear_parser_state();
      read_head_ = 0u;
      read_count_ = 0u;
      push_read_byte(kAckByte);
      if (sink_ != nullptr) {
        sink_->gm_reset();
      }
      return;
    }
    if (val == 0x3Fu) {
      // Enter UART ("dumb") pass-through mode and queue 0xFE ACK.
      uart_mode_ = true;
      stop_prelude_active_ = false;
      clear_parser_state();
      push_read_byte(kAckByte);
      return;
    }
    if (val == 0x05u) {
      // SoftStar MPU401.DRV (0x05bc) sends 0x05 to 0x0331 once before looping
      // ch = 0..15 with CC 123 on 0x0330 and (mistakenly) CC 64=0 on 0x0331.
      stop_prelude_active_ = true;
      if (!uart_mode_) {
        push_read_byte(kAckByte);
      }
      return;
    }
    if (!uart_mode_) {
      push_read_byte(kAckByte);
    }
    return;
  }

  if (port == kDataPort) {
    feed_midi_byte(val);
  }
}

bool Mpu401Device::is_reset_sysex_payload(
    std::span<const std::uint8_t> body) noexcept {
  // SoftStar MPU401.DRV (0x04e8) forwards SMF SysEx events directly from MTrk
  // without stripping the 1-byte VLQ length (`len == payload_bytes + 1_for_F7`,
  // which equals `body.size()` when `body` includes the VLQ byte).
  if (body.size() >= 2u && body[0] == static_cast<std::uint8_t>(body.size())) {
    body = body.subspan(1u);
  }

  // 1. GM1 / GM2 System On or GM System Off: 7E <dev> 09 01|02|03
  if (body.size() == 4u && body[0] == 0x7Eu && body[2] == 0x09u &&
      (body[3] == 0x01u || body[3] == 0x02u || body[3] == 0x03u)) {
    return true;
  }

  // 2. Roland GS Reset: 41 <dev> 42 12 40 00 7F 00 41
  if (body.size() == 9u && body[0] == 0x41u && body[2] == 0x42u &&
      body[3] == 0x12u && body[4] == 0x40u && body[5] == 0x00u &&
      body[6] == 0x7Fu && body[7] == 0x00u && body[8] == 0x41u) {
    return true;
  }

  // 3. Yamaha XG System On: 43 <dev> 4C 00 00 7E 00
  if (body.size() == 7u && body[0] == 0x43u && body[2] == 0x4Cu &&
      body[3] == 0x00u && body[4] == 0x00u && body[5] == 0x7Eu &&
      body[6] == 0x00u) {
    return true;
  }

  return false;
}

void Mpu401Device::finish_sysex() {
  if (!sysex_overflow_) {
    const std::span<const std::uint8_t> body(sysex_buf_.data(), sysex_len_);
    if (is_reset_sysex_payload(body)) {
      stop_prelude_active_ = false;
      ++event_count_;
      ++sysex_reset_count_;
      if (sink_ != nullptr) {
        sink_->gm_reset();
      }
    }
  }
  sysex_overflow_ = false;
  sysex_len_ = 0u;
}

void Mpu401Device::dispatch_channel_message() {
  const std::uint8_t status = running_status_;
  const auto ch = static_cast<std::uint8_t>(status & 0x0Fu);
  ++event_count_;

  switch (status & 0xF0u) {
    case 0x80u:
      if (sink_ != nullptr) {
        sink_->note_off(ch, data_[0], data_[1]);
      }
      break;

    case 0x90u:
      if (data_[1] == 0u) {
        if (sink_ != nullptr) {
          sink_->note_off(ch, data_[0], 0u);
        }
      } else {
        stop_prelude_active_ = false;
        ++note_on_count_;
        if (sink_ != nullptr) {
          sink_->note_on(ch, data_[0], data_[1]);
        }
      }
      break;

    case 0xA0u:
      if (sink_ != nullptr) {
        sink_->poly_pressure(ch, data_[0], data_[1]);
      }
      break;

    case 0xB0u:
      if (stop_prelude_active_) {
        if (data_[0] == 123u) {
          // Release sustain BEFORE All Notes Off so held-sustain voices
          // terminate cleanly across all 16 channels on track stop/fade-out.
          if (sink_ != nullptr) {
            sink_->control_change(ch, 64u, 0u);
          }
          if (ch == 15u) {
            stop_prelude_active_ = false;
          }
        } else if (data_[0] == 64u) {
          stop_prelude_active_ = false;
        }
      }
      if (sink_ != nullptr) {
        sink_->control_change(ch, data_[0], data_[1]);
      }
      break;

    case 0xC0u:
      if (sink_ != nullptr) {
        sink_->program_change(ch, data_[0]);
      }
      break;

    case 0xD0u:
      if (sink_ != nullptr) {
        sink_->channel_pressure(ch, data_[0]);
      }
      break;

    case 0xE0u: {
      ++pitch_bend_count_;
      const auto value14 = static_cast<std::uint16_t>(
          static_cast<std::uint16_t>(data_[0]) |
          (static_cast<std::uint16_t>(data_[1]) << 7));
      if (sink_ != nullptr) {
        sink_->pitch_bend(ch, value14);
      }
      break;
    }

    default:
      break;
  }
}

void Mpu401Device::feed_midi_byte(std::uint8_t b) {
  // System Real-Time (0xF8..0xFF): 0xF8..0xFE are completely transparent to
  // running status and SysEx; 0xFF acts as wire-level System Reset.
  if (b >= 0xF8u) {
    if (b == 0xFFu) {
      stop_prelude_active_ = false;
      clear_parser_state();
      ++event_count_;
      if (sink_ != nullptr) {
        sink_->gm_reset();
      }
    }
    return;
  }

  // Status byte (0x80..0xF7)
  if ((b & 0x80u) != 0u) {
    if (in_sysex_) {
      in_sysex_ = false;
      if (b == 0xF7u) {
        finish_sysex();
        return;
      }
      // Prematurely terminated SysEx: discard partial SysEx and process `b`.
      sysex_overflow_ = false;
      sysex_len_ = 0u;
    }

    if (b == 0xF0u) {
      running_status_ = 0u;
      system_common_status_ = 0u;
      expected_data_len_ = 0u;
      data_len_ = 0u;
      in_sysex_ = true;
      sysex_overflow_ = false;
      sysex_len_ = 0u;
      return;
    }

    if (b >= 0xF1u) {
      running_status_ = 0u;
      data_len_ = 0u;
      if (b == 0xF1u || b == 0xF3u) {
        system_common_status_ = b;
        expected_data_len_ = 1u;
      } else if (b == 0xF2u) {
        system_common_status_ = b;
        expected_data_len_ = 2u;
      } else {
        system_common_status_ = 0u;
        expected_data_len_ = 0u;
      }
      return;
    }

    // Channel Voice status (0x80..0xEF): resets partial data_len_ cleanly (so
    // an aborted 2-byte message never desynchronizes subsequent events).
    running_status_ = b;
    system_common_status_ = 0u;
    data_len_ = 0u;
    const std::uint8_t hi = static_cast<std::uint8_t>(b & 0xF0u);
    expected_data_len_ = (hi == 0xC0u || hi == 0xD0u) ? 1u : 2u;
    return;
  }

  // Data byte (0x00..0x7F)
  if (in_sysex_) {
    if (!sysex_overflow_) {
      if (sysex_len_ < kMaxSysexBytes) {
        sysex_buf_[sysex_len_++] = b;
      } else {
        sysex_overflow_ = true;
      }
    }
    return;
  }

  if (expected_data_len_ == 0u) {
    return;
  }

  data_[data_len_++] = b;
  if (data_len_ < expected_data_len_) {
    return;
  }

  data_len_ = 0u;
  if (system_common_status_ != 0u) {
    system_common_status_ = 0u;
    expected_data_len_ = 0u;
    return;
  }

  dispatch_channel_message();
}

}  // namespace pal
