#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>

#include "mpu401.h"
#include "opl/dbopl.h"

namespace pal {

class EmsManager;
class XmsManager;

// Mixed 44.1 kHz stereo audio synthesizer combining:
//   1. DBOPL YM3812 OPL2 FM music (`0x388`/`0x389`, `0x220..0x223`, `0x228..0x229`)
//      with 80 us / 320 us hardware timers & ISA bus cycle timing
//   2. Optional Roland MPU-401 (`0x330`/`0x331`) General MIDI synthesis
//      (TinySoundFont `.sf2` + Schroeder reverb, or Windows WinMM fallback)
//   3. Sound Blaster 2.0/Pro DSP (`0x224..0x227`, `0x22A..0x22F`) + 8237 DMA
//      Channel 1 (`0x00..0x0F`, `0x83`) with full 24-bit conventional/EMS/XMS
//      reads, live `IN 0x03` count readback, and IRQ 7 (`INT 0Fh`) completion
//      callbacks (required by PAL!.EXE Auto-IRQ)
//   4. PC Speaker (`0x42`, `0x61`) with soft anti-pop envelope
//   5. Lock-free 8192-frame SPSC stereo ring buffer for SDL2 audio playback.
class MixedAudio {
 public:
  static constexpr int kSampleRate = 44100;
  static constexpr std::uint32_t kRingFrames = 8192;         // ~185.8 ms
  static constexpr std::uint32_t kRingMask = kRingFrames - 1;
  static constexpr std::uint32_t kMaxBufferedFrames = 4096;  // ~92.9 ms clamp

  MixedAudio();

  void attach_guest_ram(const std::uint8_t* guest_ram, std::size_t ram_size);
  // Non-owning pointers to EMS/XMS managers for 24-bit ISA DMA reads. Must
  // outlive MixedAudio and are accessed exclusively on the emulation thread.
  void attach_memory_managers(const EmsManager* ems,
                              const XmsManager* xms) noexcept;
  void set_sb_irq_callback(std::function<void()> cb) {
    sb_irq_cb_ = std::move(cb);
  }

  // Startup-only (must be called before audio callback or emulation threads
  // start): attaches or replaces the MIDI synthesizer backend.
  void attach_midi_synth(std::shared_ptr<MidiEventSink> synth);
  void reset_midi();
  // Emulation-thread-only (must not be called concurrently with MIDI rendering
  // or port I/O): silences sounding MIDI voices and clears CC 64 sustain (e.g.,
  // on host pause) without resetting channel programs, other controllers, or
  // MPU-401 state.
  void silence_midi();
  // Resets guest-facing OPL2, Sound Blaster DSP/DMA, PC speaker, and MIDI
  // hardware state for a clean guest boot while preserving host attachments.
  void reset_for_boot();
  bool midi_active() const noexcept { return midi_synth_ != nullptr; }
  std::string_view midi_backend_name() const noexcept {
    return midi_synth_ != nullptr ? midi_synth_->backend_name()
                                  : std::string_view{};
  }
  std::uint64_t midi_event_count() const noexcept {
    return mpu401_.event_count();
  }
  std::uint64_t midi_note_on_count() const noexcept {
    return mpu401_.note_on_count();
  }
  std::uint64_t midi_pitch_bend_count() const noexcept {
    return mpu401_.pitch_bend_count();
  }
  std::uint64_t midi_sysex_reset_count() const noexcept {
    return mpu401_.sysex_reset_count();
  }

  void set_music_volume(int percent) noexcept;
  void set_sfx_volume(int percent) noexcept;
  int music_volume() const noexcept {
    return music_vol_pct_.load(std::memory_order_relaxed);
  }
  int sfx_volume() const noexcept {
    return sfx_vol_pct_.load(std::memory_order_relaxed);
  }

  void set_output_enabled(bool enabled) noexcept;
  bool output_enabled() const noexcept {
    return output_enabled_.load(std::memory_order_acquire);
  }
  // Consumer-side only: discards unread ring frames and resets underrun decay
  // state. Must only be called when no SDL audio callback thread is running.
  void drain_consumer() noexcept;
  // Startup-only (must be called before producer and consumer audio threads
  // start): pushes silent stereo frames into the ring buffer to prevent
  // initial audio backend priming underruns.
  void prefill_silence(std::uint32_t frames) noexcept;
  // Thread-safe: schedules silent stereo frames for the producer thread to
  // emit on its next render pass (used on live audio-device hotplug when
  // the emulation thread is already running).
  void request_prefill_silence(std::uint32_t frames) noexcept;

  bool handles_port(std::uint16_t port) const noexcept {
    return port == 0x0388u || port == 0x0389u ||
           (port >= 0x0220u && port <= 0x022Fu) || port == 0x0042u ||
           port == 0x0061u || port <= 0x000Fu || port == 0x0083u ||
           (midi_synth_ != nullptr &&
            (port == Mpu401Device::kDataPort ||
             port == Mpu401Device::kStatusPort));
  }
  std::uint8_t port_in8(std::uint16_t port);
  void port_out8(std::uint16_t port, std::uint8_t val,
                 bool count_activity = true);
  void on_pit_control(std::uint8_t ctrl);

  // Advances virtual time (in seconds), synthesizing OPL2 + SB DMA + PC
  // speaker stereo frames into the lock-free SPSC ring buffer.
  void advance_seconds(double dt_sec);

  // Advances only Sound Blaster DMA timing slightly during init / Auto-IRQ
  // probes so a 1-byte DMA transfer completes and fires IRQ 7 promptly.
  void step_sb_dma_us(double dt_us);

  bool sb_dma_active() const noexcept {
    return sb_dma_active_ && !sb_dma_paused_;
  }
  bool sb_dma_short_probe() const noexcept {
    return sb_dma_active_ && !sb_dma_paused_ && sb_dma_block_len_ <= 16u;
  }
  bool sb_irq_pending() const noexcept { return sb_irq_pending_; }
  std::uint16_t dma_ch1_remaining() const noexcept { return dma_cur_count_; }
  std::uint8_t port61_state() const noexcept { return port61_; }
  std::uint64_t consume_io_activity() noexcept {
    const std::uint64_t v = io_activity_;
    io_activity_ = 0u;
    return v;
  }

  // Lock-free consumer called from SDL2's audio thread (or unit tests).
  std::uint32_t pull_stereo_s16(std::int16_t* dst_interleaved,
                                std::uint32_t frames);

  std::uint32_t buffered_frames() const;
  std::uint64_t total_rendered_frames() const {
    return total_rendered_frames_.load(std::memory_order_relaxed);
  }
  std::int32_t peak_abs_sample() const {
    return peak_abs_sample_.load(std::memory_order_relaxed);
  }
  std::int32_t peak_music_sample() const {
    return peak_music_sample_.load(std::memory_order_relaxed);
  }
  std::int32_t peak_sfx_sample() const {
    return peak_sfx_sample_.load(std::memory_order_relaxed);
  }
  std::uint64_t sb_irq_count() const {
    return sb_irq_count_.load(std::memory_order_relaxed);
  }
  void reset_peak_samples() {
    peak_abs_sample_.store(0, std::memory_order_relaxed);
    peak_music_sample_.store(0, std::memory_order_relaxed);
    peak_sfx_sample_.store(0, std::memory_order_relaxed);
  }

 private:
  void step_adlib_timers(double dt_us);
  void write_ring_silence(std::uint32_t& w, std::uint32_t count) noexcept;
  void render_frames(std::uint32_t frames);
  void handle_dsp_write(std::uint8_t val);
  void push_dsp_read(std::uint8_t val) noexcept;
  void trigger_sb_irq();
  std::uint8_t read_dma_byte(std::uint32_t phys) const noexcept;
  std::uint8_t consume_one_sb_dma_byte();
  void update_sb_step() noexcept;
  void update_spk_inc() noexcept;
  void start_sb_dma(std::uint32_t len, bool autoinit, bool silence);

  // Guest RAM & EMS/XMS pointers for 24-bit 8237 DMA Channel 1 reads
  const std::uint8_t* guest_ram_ = nullptr;
  std::size_t ram_size_ = 0u;
  const EmsManager* ems_ = nullptr;
  const XmsManager* xms_ = nullptr;
  std::function<void()> sb_irq_cb_;

  // OPL2 FM synthesizer
  DBOPL::Chip chip_{};
  bool opl_written_ = false;
  std::uint32_t reg_index_ = 0u;
  std::uint8_t timer1_preset_ = 0u;
  std::uint8_t timer2_preset_ = 0u;
  std::uint8_t timer_ctrl_ = 0u;
  double timer1_rem_us_ = 0.0;
  double timer2_rem_us_ = 0.0;
  bool timer1_expired_ = false;
  bool timer2_expired_ = false;

  // Optional MPU-401 General MIDI interface & synthesizer backend
  Mpu401Device mpu401_{};
  std::shared_ptr<MidiEventSink> midi_synth_;

  // Sound Blaster 2.0/Pro DSP state (fixed 64-byte FIFO, zero heap allocs)
  bool dsp_in_reset_ = false;
  std::array<std::uint8_t, 64> dsp_read_buf_{};
  std::uint8_t dsp_read_head_ = 0u;
  std::uint8_t dsp_read_count_ = 0u;
  std::uint8_t dsp_last_read_ = 0xAAu;
  std::uint8_t dsp_cmd_ = 0u;
  int dsp_params_needed_ = 0;
  int dsp_params_got_ = 0;
  std::array<std::uint8_t, 4> dsp_params_{};
  std::uint8_t sb_test_reg_ = 0u;
  bool sb_speaker_on_ = false;
  bool sb_irq_pending_ = false;
  std::uint8_t sb_mixer_index_ = 0u;
  std::array<std::uint8_t, 256> sb_mixer_regs_{};

  // Sound Blaster DMA PCM playback
  double sb_sample_rate_ = 11025.0;
  double sb_step_ = 11025.0 / static_cast<double>(kSampleRate);
  double sb_phase_accum_ = 0.0;
  bool sb_dma_active_ = false;
  bool sb_dma_autoinit_ = false;
  bool sb_dma_paused_ = false;
  bool sb_dma_silence_ = false;
  std::uint32_t sb_dma_block_len_ = 0u;
  std::uint32_t sb_dma_remaining_ = 0u;
  std::uint32_t sb_autoinit_block_len_ = 2048u;
  std::uint8_t sb_cur_sample_ = 0x80u;
  std::uint8_t sb_prev_sample_ = 0x80u;

  // 8237 DMA Controller Channel 1 (`0x02`, `0x03`, `0x08`, `0x0A`, `0x0B`,
  // `0x0C`, `0x83`)
  bool dma_flipflop_ = false;
  std::uint8_t dma_page_ = 0u;
  std::uint16_t dma_base_addr_ = 0u;
  std::uint16_t dma_cur_addr_ = 0u;
  std::uint16_t dma_base_count_ = 0u;
  std::uint16_t dma_cur_count_ = 0u;
  bool dma_masked_ = true;
  bool dma_autoinit_ = false;
  std::uint8_t dma_status_ = 0u;

  // PC Speaker (`0x42`, `0x61`)
  std::uint8_t port61_ = 0u;
  std::uint32_t pit_ch2_reload_ = 1193u;
  std::uint8_t pit_ch2_access_mode_ = 3u;
  bool pit_ch2_msb_ = false;
  bool pit_ch2_read_msb_ = false;
  bool pit_ch2_latched_ = false;
  std::uint16_t pit_ch2_latched_val_ = 1193u;
  std::uint8_t pit_ch2_lo_ = 0u;
  double spk_inc_ = 0.0;
  double spk_phase_ = 0.0;
  float spk_env_ = 0.0f;

  double sample_accum_ = 0.0;

  std::atomic<int> music_vol_pct_{100};
  std::atomic<int> sfx_vol_pct_{100};
  std::atomic<bool> output_enabled_{true};
  std::atomic<std::uint32_t> pending_prefill_frames_{0};

  // Lock-free SPSC stereo ring buffer
  alignas(64) std::array<std::int16_t, kRingFrames * 2> ring_{};
  alignas(64) std::atomic<std::uint32_t> write_pos_{0};
  alignas(64) std::atomic<std::uint32_t> read_pos_{0};

  std::int16_t last_sample_l_ = 0;
  std::int16_t last_sample_r_ = 0;
  std::atomic<std::uint64_t> total_rendered_frames_{0};
  std::atomic<std::int32_t> peak_abs_sample_{0};
  std::atomic<std::int32_t> peak_music_sample_{0};
  std::atomic<std::int32_t> peak_sfx_sample_{0};
  std::atomic<std::uint64_t> sb_irq_count_{0};
  std::uint64_t io_activity_ = 0u;
};

}  // namespace pal
