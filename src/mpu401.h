#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace pal {

// Pure event sink consumed by Mpu401Device when decoding a MIDI 1.0 byte
// stream from port 0x0330/0x0331.
class MidiEventSink {
 public:
  virtual ~MidiEventSink() = default;

  virtual void note_on(std::uint8_t ch, std::uint8_t key, std::uint8_t vel) = 0;
  virtual void note_off(std::uint8_t ch, std::uint8_t key,
                        std::uint8_t vel) = 0;
  virtual void poly_pressure(std::uint8_t ch, std::uint8_t key,
                             std::uint8_t val) = 0;
  virtual void control_change(std::uint8_t ch, std::uint8_t cc,
                              std::uint8_t val) = 0;
  virtual void program_change(std::uint8_t ch, std::uint8_t prog) = 0;
  virtual void channel_pressure(std::uint8_t ch, std::uint8_t val) = 0;
  virtual void pitch_bend(std::uint8_t ch, std::uint16_t value14) = 0;
  virtual void gm_reset() = 0;
  virtual void all_sound_off() = 0;

  virtual void set_volume_percent(int percent) noexcept = 0;
  virtual void set_realtime_output_enabled(bool enabled) noexcept = 0;
  virtual bool renders_to_mixer() const noexcept = 0;
  virtual void render_stereo_f32(float* interleaved_lr,
                                 std::uint32_t frames) = 0;
  virtual std::string_view backend_name() const noexcept = 0;
};

// Clean-room Roland MPU-401 hardware interface (Data 0x0330 / Status & Command
// 0x0331) with UART mode (0x3F), Reset (0xFF -> 0xFE ACK), full MIDI 1.0
// running-status & GM/GS/XG SysEx decoding, and SoftStar MPU401.DRV 16-channel
// track-stop sustain release handling.
class Mpu401Device {
 public:
  static constexpr std::uint16_t kDataPort = 0x0330u;
  static constexpr std::uint16_t kStatusPort = 0x0331u;
  static constexpr std::uint8_t kAckByte = 0xFEu;
  static constexpr std::uint8_t kStatusEmpty = 0x80u;      // DSR=1, DRR=0
  static constexpr std::uint8_t kStatusDataReady = 0x00u;  // DSR=0, DRR=0
  static constexpr std::size_t kMaxSysexBytes = 64u;

  Mpu401Device() = default;

  void set_sink(MidiEventSink* sink) noexcept { sink_ = sink; }
  MidiEventSink* sink() const noexcept { return sink_; }

  void reset(bool reset_sink = false);

  std::uint8_t port_in8(std::uint16_t port) noexcept;
  void port_out8(std::uint16_t port, std::uint8_t val);

  bool uart_mode() const noexcept { return uart_mode_; }
  std::uint64_t event_count() const noexcept { return event_count_; }
  std::uint64_t note_on_count() const noexcept { return note_on_count_; }
  std::uint64_t pitch_bend_count() const noexcept { return pitch_bend_count_; }
  std::uint64_t sysex_reset_count() const noexcept {
    return sysex_reset_count_;
  }

  static bool is_reset_sysex_payload(
      std::span<const std::uint8_t> body) noexcept;

 private:
  void clear_parser_state() noexcept;
  void push_read_byte(std::uint8_t val) noexcept;
  void feed_midi_byte(std::uint8_t b);
  void finish_sysex();
  void dispatch_channel_message();

  MidiEventSink* sink_ = nullptr;

  std::array<std::uint8_t, 16> read_buf_{};
  std::uint8_t read_head_ = 0u;
  std::uint8_t read_count_ = 0u;
  std::uint8_t last_read_ = kAckByte;

  bool uart_mode_ = false;
  bool stop_prelude_active_ = false;

  std::uint8_t running_status_ = 0u;
  std::uint8_t system_common_status_ = 0u;
  std::uint8_t expected_data_len_ = 0u;
  std::uint8_t data_len_ = 0u;
  std::array<std::uint8_t, 2> data_{};

  bool in_sysex_ = false;
  bool sysex_overflow_ = false;
  std::size_t sysex_len_ = 0u;
  std::array<std::uint8_t, kMaxSysexBytes> sysex_buf_{};

  std::uint64_t event_count_ = 0u;
  std::uint64_t note_on_count_ = 0u;
  std::uint64_t pitch_bend_count_ = 0u;
  std::uint64_t sysex_reset_count_ = 0u;
};

}  // namespace pal
