#include "audio.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "dos/ems.h"
#include "dos/xms.h"

namespace pal {
namespace {

// Linear pass-through up to ~80% full scale (-1.9 dBFS); C1-continuous
// parabolic soft-knee between 26214 and ~39320; exact S16 rail clamp beyond.
inline std::int16_t soft_limit_s16(std::int32_t x) noexcept {
  constexpr std::int32_t kKnee = 26214;
  if (x >= -kKnee && x <= kKnee) {
    return static_cast<std::int16_t>(x);
  }
  if (x > 0) {
    constexpr std::int32_t kMax = 32767;
    constexpr std::int32_t kHead = kMax - kKnee;
    constexpr std::int32_t kCeil = kMax + kHead;
    if (x >= kCeil) {
      return static_cast<std::int16_t>(kMax);
    }
    const std::int64_t d = static_cast<std::int64_t>(kCeil - x);
    return static_cast<std::int16_t>(
        kMax - static_cast<std::int32_t>((d * d) / (4 * kHead)));
  }
  constexpr std::int32_t kMinAbs = 32768;
  constexpr std::int32_t kHead = kMinAbs - kKnee;
  constexpr std::int32_t kCeil = kMinAbs + kHead;
  const std::int64_t ax = -static_cast<std::int64_t>(x);
  if (ax >= kCeil) {
    return static_cast<std::int16_t>(-32768);
  }
  const std::int64_t d = static_cast<std::int64_t>(kCeil) - ax;
  return static_cast<std::int16_t>(
      -(kMinAbs - static_cast<std::int32_t>((d * d) / (4 * kHead))));
}

inline std::uint8_t read_dma_flipflop_byte(std::uint16_t reg,
                                           bool& flipflop) noexcept {
  const std::uint8_t b =
      flipflop ? static_cast<std::uint8_t>((reg >> 8) & 0xFFu)
               : static_cast<std::uint8_t>(reg & 0xFFu);
  flipflop = !flipflop;
  return b;
}

inline void write_dma_flipflop_byte(std::uint16_t& base_reg,
                                    std::uint16_t& cur_reg, std::uint8_t val,
                                    bool& flipflop) noexcept {
  if (!flipflop) {
    base_reg = (base_reg & 0xFF00u) | val;
    flipflop = true;
  } else {
    base_reg = (base_reg & 0x00FFu) | (static_cast<std::uint16_t>(val) << 8);
    flipflop = false;
  }
  cur_reg = base_reg;
}

}  // namespace

MixedAudio::MixedAudio() {
  [[maybe_unused]] static const bool kTablesInitialized = []() {
    DBOPL::InitTables();
    return true;
  }();
  chip_.Setup(kSampleRate);
  sb_mixer_regs_.fill(0u);
  sb_mixer_regs_[0x04u] = 0xEEu;  // Voice volume
  sb_mixer_regs_[0x22u] = 0xEEu;  // Master volume
  sb_mixer_regs_[0x26u] = 0xEEu;  // FM volume
  update_sb_step();
  update_spk_inc();
}

void MixedAudio::update_sb_step() noexcept {
  sb_step_ = sb_sample_rate_ / static_cast<double>(kSampleRate);
}

void MixedAudio::update_spk_inc() noexcept {
  const double spk_freq = std::clamp(
      1193182.0 /
          static_cast<double>(std::max<std::uint32_t>(1u, pit_ch2_reload_)),
      40.0, 8000.0);
  spk_inc_ = spk_freq / static_cast<double>(kSampleRate);
}

void MixedAudio::attach_guest_ram(const std::uint8_t* guest_ram,
                                  std::size_t ram_size) {
  guest_ram_ = guest_ram;
  ram_size_ = ram_size;
}

void MixedAudio::attach_memory_managers(const EmsManager* ems,
                                        const XmsManager* xms) noexcept {
  ems_ = ems;
  xms_ = xms;
}

void MixedAudio::attach_midi_synth(std::shared_ptr<MidiEventSink> synth) {
  if (midi_synth_ != nullptr && midi_synth_ != synth) {
    midi_synth_->all_sound_off();
  }
  midi_synth_ = std::move(synth);
  mpu401_.set_sink(midi_synth_.get());
  mpu401_.reset(/*reset_sink=*/false);
  if (midi_synth_ != nullptr) {
    midi_synth_->set_volume_percent(
        music_vol_pct_.load(std::memory_order_relaxed));
    midi_synth_->set_realtime_output_enabled(
        output_enabled_.load(std::memory_order_acquire));
  }
}

void MixedAudio::reset_midi() {
  if (midi_synth_ != nullptr) {
    midi_synth_->all_sound_off();
  }
  mpu401_.reset(/*reset_sink=*/true);
}

void MixedAudio::silence_midi() {
  if (midi_synth_ != nullptr) {
    midi_synth_->all_sound_off();
  }
}

void MixedAudio::reset_for_boot() {
  chip_ = DBOPL::Chip{};
  chip_.Setup(kSampleRate);
  opl_written_ = false;
  reg_index_ = 0u;
  timer1_preset_ = 0u;
  timer2_preset_ = 0u;
  timer_ctrl_ = 0u;
  timer1_rem_us_ = 0.0;
  timer2_rem_us_ = 0.0;
  timer1_expired_ = false;
  timer2_expired_ = false;

  dsp_in_reset_ = false;
  dsp_read_buf_.fill(0u);
  dsp_read_head_ = 0u;
  dsp_read_count_ = 0u;
  dsp_last_read_ = 0xAAu;
  dsp_cmd_ = 0u;
  dsp_params_needed_ = 0;
  dsp_params_got_ = 0;
  dsp_params_.fill(0u);
  sb_test_reg_ = 0u;
  sb_speaker_on_ = false;
  sb_irq_pending_ = false;
  sb_mixer_index_ = 0u;
  sb_mixer_regs_.fill(0u);
  sb_mixer_regs_[0x04u] = 0xEEu;
  sb_mixer_regs_[0x22u] = 0xEEu;
  sb_mixer_regs_[0x26u] = 0xEEu;

  sb_sample_rate_ = 11025.0;
  sb_phase_accum_ = 0.0;
  sb_dma_active_ = false;
  sb_dma_autoinit_ = false;
  sb_dma_paused_ = false;
  sb_dma_silence_ = false;
  sb_dma_block_len_ = 0u;
  sb_dma_remaining_ = 0u;
  sb_autoinit_block_len_ = 2048u;
  sb_cur_sample_ = 0x80u;
  sb_prev_sample_ = 0x80u;
  update_sb_step();

  dma_flipflop_ = false;
  dma_page_ = 0u;
  dma_base_addr_ = 0u;
  dma_cur_addr_ = 0u;
  dma_base_count_ = 0u;
  dma_cur_count_ = 0u;
  dma_masked_ = true;
  dma_autoinit_ = false;
  dma_status_ = 0u;

  port61_ = 0u;
  pit_ch2_reload_ = 1193u;
  pit_ch2_access_mode_ = 3u;
  pit_ch2_msb_ = false;
  pit_ch2_read_msb_ = false;
  pit_ch2_latched_ = false;
  pit_ch2_latched_val_ = 1193u;
  pit_ch2_lo_ = 0u;
  spk_phase_ = 0.0;
  spk_env_ = 0.0f;
  update_spk_inc();

  sample_accum_ = 0.0;
  io_activity_ = 0u;
  reset_midi();
}

void MixedAudio::set_music_volume(int percent) noexcept {
  const int clamped = std::clamp(percent, 0, 100);
  music_vol_pct_.store(clamped, std::memory_order_relaxed);
  if (midi_synth_ != nullptr) {
    midi_synth_->set_volume_percent(clamped);
  }
}

void MixedAudio::set_sfx_volume(int percent) noexcept {
  sfx_vol_pct_.store(std::clamp(percent, 0, 100), std::memory_order_relaxed);
}

void MixedAudio::set_output_enabled(bool enabled) noexcept {
  output_enabled_.store(enabled, std::memory_order_release);
  if (midi_synth_ != nullptr) {
    midi_synth_->set_realtime_output_enabled(enabled);
  }
}

void MixedAudio::drain_consumer() noexcept {
  pending_prefill_frames_.store(0u, std::memory_order_release);
  const std::uint32_t w = write_pos_.load(std::memory_order_acquire);
  read_pos_.store(w, std::memory_order_release);
  last_sample_l_ = 0;
  last_sample_r_ = 0;
}

void MixedAudio::write_ring_silence(std::uint32_t& w,
                                    std::uint32_t count) noexcept {
  std::uint32_t i = 0u;
  while (i < count) {
    const std::uint32_t start = w & kRingMask;
    const std::uint32_t batch = std::min(count - i, kRingFrames - start);
    std::fill_n(ring_.data() + static_cast<std::size_t>(start) * 2u,
                static_cast<std::size_t>(batch) * 2u,
                static_cast<std::int16_t>(0));
    w += batch;
    i += batch;
  }
}

void MixedAudio::prefill_silence(std::uint32_t frames) noexcept {
  if (frames == 0u || !output_enabled_.load(std::memory_order_acquire)) {
    return;
  }
  std::uint32_t w = write_pos_.load(std::memory_order_relaxed);
  const std::uint32_t r = read_pos_.load(std::memory_order_acquire);
  const std::uint32_t buffered = w - r;
  const std::uint32_t writable =
      (buffered < kMaxBufferedFrames)
          ? std::min(frames, kMaxBufferedFrames - buffered)
          : 0u;
  if (writable == 0u) {
    return;
  }
  write_ring_silence(w, writable);
  write_pos_.store(w, std::memory_order_release);
}

void MixedAudio::request_prefill_silence(std::uint32_t frames) noexcept {
  pending_prefill_frames_.store(frames, std::memory_order_release);
}

void MixedAudio::on_pit_control(std::uint8_t ctrl) {
  if (((ctrl >> 6) & 3u) != 2u) {
    return;
  }
  const std::uint8_t rl = static_cast<std::uint8_t>((ctrl >> 4) & 3u);
  if (rl == 0u) {
    if (!pit_ch2_latched_) {
      pit_ch2_latched_ = true;
      pit_ch2_latched_val_ =
          static_cast<std::uint16_t>(pit_ch2_reload_ & 0xFFFFu);
      pit_ch2_read_msb_ = false;
    }
    return;
  }
  pit_ch2_access_mode_ = rl;
  pit_ch2_msb_ = false;
  pit_ch2_read_msb_ = false;
  pit_ch2_latched_ = false;
}

void MixedAudio::step_adlib_timers(double dt_us) {
  if (dt_us <= 0.0) {
    return;
  }
  if ((timer_ctrl_ & 0x01u) != 0u) {
    timer1_rem_us_ -= dt_us;
    if (timer1_rem_us_ <= 0.0) {
      if ((timer_ctrl_ & 0x40u) == 0u) {
        timer1_expired_ = true;
      }
      const double period = static_cast<double>(256u - timer1_preset_) * 80.0;
      timer1_rem_us_ = std::max(80.0, period);
    }
  }
  if ((timer_ctrl_ & 0x02u) != 0u) {
    timer2_rem_us_ -= dt_us;
    if (timer2_rem_us_ <= 0.0) {
      if ((timer_ctrl_ & 0x20u) == 0u) {
        timer2_expired_ = true;
      }
      const double period = static_cast<double>(256u - timer2_preset_) * 320.0;
      timer2_rem_us_ = std::max(320.0, period);
    }
  }
}

void MixedAudio::push_dsp_read(std::uint8_t val) noexcept {
  if (dsp_read_count_ < dsp_read_buf_.size()) {
    const std::size_t idx =
        (static_cast<std::size_t>(dsp_read_head_) + dsp_read_count_) & 63u;
    dsp_read_buf_[idx] = val;
    ++dsp_read_count_;
  }
}

void MixedAudio::trigger_sb_irq() {
  sb_irq_pending_ = true;
  sb_irq_count_.fetch_add(1u, std::memory_order_relaxed);
  if (sb_irq_cb_) {
    sb_irq_cb_();
  }
}

void MixedAudio::start_sb_dma(std::uint32_t len, bool autoinit, bool silence) {
  sb_dma_block_len_ = std::max<std::uint32_t>(1u, len);
  sb_dma_remaining_ = sb_dma_block_len_;
  sb_dma_active_ = true;
  sb_dma_autoinit_ = autoinit;
  sb_dma_paused_ = false;
  sb_dma_silence_ = silence;
  sb_phase_accum_ = 0.0;
  if (silence) {
    sb_cur_sample_ = 0x80u;
    sb_prev_sample_ = 0x80u;
  }
}

std::uint8_t MixedAudio::read_dma_byte(std::uint32_t phys) const noexcept {
  constexpr std::uint32_t kEmsFrameBase =
      static_cast<std::uint32_t>(EmsManager::kPageFrameSeg) << 4;
  constexpr std::uint32_t kEmsPageBytes =
      static_cast<std::uint32_t>(EmsManager::kEmsPageBytes);
  constexpr std::uint32_t kEmsFrameEnd =
      kEmsFrameBase +
      static_cast<std::uint32_t>(EmsManager::kPhysSlots) * kEmsPageBytes;
  if (ems_ != nullptr && phys >= kEmsFrameBase && phys < kEmsFrameEnd) {
    const std::uint32_t rel = phys - kEmsFrameBase;
    const unsigned slot = static_cast<unsigned>(rel / kEmsPageBytes);
    const std::uint32_t off = rel % kEmsPageBytes;
    if (const std::uint8_t* ptr = ems_->phys_slot_ptr(slot)) {
      return ptr[off];
    }
  }
  if (xms_ != nullptr && phys >= XmsManager::kPhysBase) {
    std::uint8_t b = 0x80u;
    if (xms_->read_physical_byte(phys, b)) {
      return b;
    }
    return 0x80u;
  }
  if (guest_ram_ != nullptr && phys < ram_size_) {
    return guest_ram_[phys];
  }
  return 0x80u;
}

std::uint8_t MixedAudio::consume_one_sb_dma_byte() {
  if (!sb_dma_active_ || sb_dma_paused_) {
    return 0x80u;
  }

  std::uint8_t sample = 0x80u;
  if (!sb_dma_silence_ && !dma_masked_) {
    const std::uint32_t phys =
        (static_cast<std::uint32_t>(dma_page_) << 16) |
        static_cast<std::uint32_t>(dma_cur_addr_);
    sample = read_dma_byte(phys);
    dma_cur_addr_ = static_cast<std::uint16_t>(dma_cur_addr_ + 1u);
    if (dma_cur_count_ == 0u) {
      dma_status_ |= 0x02u;  // Channel 1 TC reached
      if (dma_autoinit_) {
        dma_cur_addr_ = dma_base_addr_;
        dma_cur_count_ = dma_base_count_;
      } else {
        dma_cur_count_ = 0xFFFFu;
        dma_masked_ = true;
      }
    } else {
      dma_cur_count_ = static_cast<std::uint16_t>(dma_cur_count_ - 1u);
    }
  }

  if (sb_dma_remaining_ > 0u) {
    --sb_dma_remaining_;
    if (sb_dma_remaining_ == 0u) {
      trigger_sb_irq();
      if (sb_dma_autoinit_) {
        sb_dma_remaining_ = std::max<std::uint32_t>(1u, sb_autoinit_block_len_);
      } else {
        sb_dma_active_ = false;
        sb_dma_silence_ = false;
      }
    }
  }
  return sample;
}

void MixedAudio::step_sb_dma_us(double dt_us) {
  if (!sb_dma_active_ || sb_dma_paused_ || !std::isfinite(dt_us) ||
      !(dt_us > 0.0)) {
    return;
  }
  dt_us = std::min(dt_us, 250000.0);
  sb_phase_accum_ += (dt_us * 1e-6) * sb_sample_rate_;
  while (sb_phase_accum_ >= 1.0 && sb_dma_active_ && !sb_dma_paused_) {
    sb_phase_accum_ -= 1.0;
    sb_prev_sample_ = sb_cur_sample_;
    sb_cur_sample_ = consume_one_sb_dma_byte();
  }
}

void MixedAudio::handle_dsp_write(std::uint8_t val) {
  if (dsp_params_needed_ > 0) {
    dsp_params_[static_cast<std::size_t>(dsp_params_got_++)] = val;
    if (dsp_params_got_ < dsp_params_needed_) {
      return;
    }
    const std::uint8_t cmd = dsp_cmd_;
    dsp_params_needed_ = 0;
    dsp_params_got_ = 0;

    switch (cmd) {
      case 0x10u:  // Direct 8-bit DAC sample
        sb_prev_sample_ = sb_cur_sample_;
        sb_cur_sample_ = dsp_params_[0];
        break;

      case 0x14u: {  // 8-bit Single-Cycle DMA PCM
        const std::uint32_t len =
            (static_cast<std::uint32_t>(dsp_params_[0]) |
             (static_cast<std::uint32_t>(dsp_params_[1]) << 8)) +
            1u;
        start_sb_dma(len, /*autoinit=*/false, /*silence=*/false);
        break;
      }

      case 0x40u: {  // Set Time Constant
        const std::uint8_t tc = dsp_params_[0];
        const double denom = std::max(1.0, static_cast<double>(256u - tc));
        sb_sample_rate_ = std::clamp(1000000.0 / denom, 4000.0, 44100.0);
        update_sb_step();
        break;
      }

      case 0x48u:  // Set DMA Block Transfer Size
        sb_autoinit_block_len_ =
            (static_cast<std::uint32_t>(dsp_params_[0]) |
             (static_cast<std::uint32_t>(dsp_params_[1]) << 8)) +
            1u;
        break;

      case 0x80u: {  // Silence DAC for len + 1 samples, then IRQ
        const std::uint32_t len =
            (static_cast<std::uint32_t>(dsp_params_[0]) |
             (static_cast<std::uint32_t>(dsp_params_[1]) << 8)) +
            1u;
        start_sb_dma(len, /*autoinit=*/false, /*silence=*/true);
        break;
      }

      case 0xE0u:  // DSP Identification -> bitwise invert (verified in PAL!.EXE)
        push_dsp_read(static_cast<std::uint8_t>(~dsp_params_[0]));
        break;

      case 0xE4u:  // Write Test Register (verified in PAL!.EXE)
        sb_test_reg_ = dsp_params_[0];
        break;

      default:
        break;
    }
    return;
  }

  dsp_cmd_ = val;
  dsp_params_got_ = 0;
  switch (val) {
    case 0x10u:  // Direct DAC (1 param)
    case 0x40u:  // Time constant (1 param)
    case 0xE0u:  // DSP ID (1 param)
    case 0xE2u:  // DMA identification (1 param; param-only stub, no DMA writeback)
    case 0xE4u:  // Write test register (1 param)
      dsp_params_needed_ = 1;
      break;

    case 0x14u:  // Single-cycle 8-bit DMA (2 params)
    case 0x48u:  // Set block size (2 params)
    case 0x80u:  // Silence DAC (2 params)
      dsp_params_needed_ = 2;
      break;

    case 0x1Cu:  // Auto-init 8-bit DMA
    case 0x90u:  // High-speed auto-init 8-bit DMA
      start_sb_dma(sb_autoinit_block_len_, /*autoinit=*/true,
                   /*silence=*/false);
      break;

    case 0x91u:  // High-speed single-cycle 8-bit DMA
      start_sb_dma(sb_autoinit_block_len_, /*autoinit=*/false,
                   /*silence=*/false);
      break;

    case 0x20u:  // Direct ADC read
      push_dsp_read(0x80u);
      break;

    case 0xD0u:  // Halt 8-bit DMA
      sb_dma_paused_ = true;
      break;

    case 0xD1u: {  // Turn Speaker On
      const bool was_off = !sb_speaker_on_;
      sb_speaker_on_ = true;
      if (was_off && (!sb_dma_active_ || sb_dma_paused_)) {
        // Discard any muted probe sample latched while speaker was off.
        sb_cur_sample_ = 0x80u;
        sb_prev_sample_ = 0x80u;
      }
      break;
    }

    case 0xD3u:  // Turn Speaker Off
      sb_speaker_on_ = false;
      sb_cur_sample_ = 0x80u;
      sb_prev_sample_ = 0x80u;
      break;

    case 0xD4u:  // Continue 8-bit DMA
      sb_dma_paused_ = false;
      break;

    case 0xD8u:  // Get Speaker Status
      push_dsp_read(sb_speaker_on_ ? 0xFFu : 0x00u);
      break;

    case 0xDAu:  // Exit Auto-Init DMA
      sb_dma_autoinit_ = false;
      break;

    case 0xE1u:  // Get DSP Version -> SB 2.01
      push_dsp_read(0x02u);
      push_dsp_read(0x01u);
      break;

    case 0xE8u:  // Read Test Register (verified in PAL!.EXE)
      push_dsp_read(sb_test_reg_);
      break;

    case 0xF2u:  // Trigger IRQ 7 immediately
      trigger_sb_irq();
      break;

    default:
      break;
  }
}

std::uint8_t MixedAudio::port_in8(std::uint16_t port) {
  switch (port) {
    // 8237 DMA Controller Channel 1 ports
    case 0x0002u:
      return read_dma_flipflop_byte(dma_cur_addr_, dma_flipflop_);
    case 0x0003u:
      // PAL!.EXE polls port 0x03 to read live remaining DMA transfer count.
      if (sb_dma_active_ && !sb_dma_paused_) {
        step_sb_dma_us(1.5);
      }
      return read_dma_flipflop_byte(dma_cur_count_, dma_flipflop_);
    case 0x0008u: {
      const std::uint8_t st = dma_status_;
      dma_status_ = 0u;
      return st;
    }
    case 0x0083u:
      return dma_page_;

    // PC Speaker / XT PPI port 0x61 & PIT ch2 port 0x42
    case 0x0061u:
      port61_ ^= 0x10u;
      return port61_;
    case 0x0042u: {
      const std::uint16_t v =
          pit_ch2_latched_ ? pit_ch2_latched_val_
                           : static_cast<std::uint16_t>(pit_ch2_reload_ & 0xFFFFu);
      if (pit_ch2_access_mode_ == 1u) {
        pit_ch2_latched_ = false;
        return static_cast<std::uint8_t>(v & 0xFFu);
      }
      if (pit_ch2_access_mode_ == 2u) {
        pit_ch2_latched_ = false;
        return static_cast<std::uint8_t>((v >> 8) & 0xFFu);
      }
      if (!pit_ch2_read_msb_) {
        pit_ch2_read_msb_ = true;
        return static_cast<std::uint8_t>(v & 0xFFu);
      }
      pit_ch2_read_msb_ = false;
      pit_ch2_latched_ = false;
      return static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    }

    // OPL2 FM Status (0x388, 0x220, 0x222, 0x228)
    case 0x0388u:
    case 0x0220u:
    case 0x0222u:
    case 0x0228u: {
      step_adlib_timers(1.5);
      std::uint8_t status = 0x00u;
      if (timer1_expired_) {
        status |= 0xC0u;
      }
      if (timer2_expired_) {
        status |= 0xA0u;
      }
      return status;
    }

    // Sound Blaster Pro Mixer Data
    case 0x0225u:
      return sb_mixer_regs_[sb_mixer_index_];

    // Sound Blaster DSP Read Data (0x22A)
    case 0x022Au:
      if (dsp_read_count_ > 0u) {
        dsp_last_read_ = dsp_read_buf_[dsp_read_head_];
        dsp_read_head_ = static_cast<std::uint8_t>((dsp_read_head_ + 1u) & 63u);
        --dsp_read_count_;
      }
      return dsp_last_read_;

    // Sound Blaster DSP Write Buffer Status (0x22C): bit 7 = 0 -> ready
    case 0x022Cu:
      return 0x7Fu;

    // Sound Blaster DSP Data Available Status & 8-bit IRQ Acknowledge (0x22E)
    case 0x022Eu:
      sb_irq_pending_ = false;
      if (sb_dma_active_ && !sb_dma_paused_) {
        step_sb_dma_us(1.5);
      }
      return (dsp_read_count_ == 0u) ? 0x7Fu : 0xFFu;

    // Roland MPU-401 MIDI Data (0x330) & Status (0x331)
    case Mpu401Device::kDataPort:
    case Mpu401Device::kStatusPort:
      return (midi_synth_ != nullptr) ? mpu401_.port_in8(port) : 0xFFu;

    default:
      return (port <= 0x000Fu) ? 0x00u : 0xFFu;
  }
}

void MixedAudio::port_out8(std::uint16_t port, std::uint8_t val,
                           bool count_activity) {
  if (count_activity) {
    ++io_activity_;
  }
  switch (port) {
    // 8237 DMA Controller Channel 1 ports
    case 0x0002u:
      write_dma_flipflop_byte(dma_base_addr_, dma_cur_addr_, val, dma_flipflop_);
      return;
    case 0x0003u:
      write_dma_flipflop_byte(dma_base_count_, dma_cur_count_, val,
                              dma_flipflop_);
      return;
    case 0x000Au:
      if ((val & 0x03u) == 1u) {
        dma_masked_ = ((val & 0x04u) != 0u);
      }
      return;
    case 0x000Bu:
      if ((val & 0x03u) == 1u) {
        dma_autoinit_ = ((val & 0x10u) != 0u);
      }
      return;
    case 0x000Cu:
      dma_flipflop_ = false;
      return;
    case 0x000Du:
      dma_flipflop_ = false;
      dma_masked_ = true;
      dma_status_ = 0u;
      return;
    case 0x0083u:
      dma_page_ = val;
      return;

    // PC Speaker / XT PPI port 0x61 & PIT ch2 port 0x42
    case 0x0061u:
      port61_ = val;
      return;
    case 0x0042u:
      if (pit_ch2_access_mode_ == 1u) {
        pit_ch2_reload_ = (val == 0u) ? 65536u : static_cast<std::uint32_t>(val);
        update_spk_inc();
        return;
      }
      if (pit_ch2_access_mode_ == 2u) {
        const std::uint16_t div = static_cast<std::uint16_t>(val) << 8;
        pit_ch2_reload_ =
            (div == 0u) ? 65536u : static_cast<std::uint32_t>(div);
        update_spk_inc();
        return;
      }
      if (!pit_ch2_msb_) {
        pit_ch2_lo_ = val;
        pit_ch2_msb_ = true;
      } else {
        const std::uint16_t div = static_cast<std::uint16_t>(pit_ch2_lo_) |
                                  (static_cast<std::uint16_t>(val) << 8);
        pit_ch2_reload_ =
            (div == 0u) ? 65536u : static_cast<std::uint32_t>(div);
        pit_ch2_msb_ = false;
        update_spk_inc();
      }
      return;

    // OPL2 FM Index / Data
    case 0x0388u:
    case 0x0220u:
    case 0x0228u:
      reg_index_ = chip_.WriteAddr(0, val);
      step_adlib_timers(1.0);
      return;
    case 0x0222u:
      reg_index_ = chip_.WriteAddr(2, val);
      step_adlib_timers(1.0);
      return;
    case 0x0389u:
    case 0x0221u:
    case 0x0223u:
    case 0x0229u:
      if (reg_index_ == 0x02u) {
        timer1_preset_ = val;
      } else if (reg_index_ == 0x03u) {
        timer2_preset_ = val;
      } else if (reg_index_ == 0x04u) {
        if ((val & 0x80u) != 0u) {
          timer1_expired_ = false;
          timer2_expired_ = false;
        } else {
          const std::uint8_t prev = timer_ctrl_;
          timer_ctrl_ = val;
          if ((val & 0x01u) != 0u && (prev & 0x01u) == 0u) {
            timer1_rem_us_ = static_cast<double>(256u - timer1_preset_) * 80.0;
          }
          if ((val & 0x02u) != 0u && (prev & 0x02u) == 0u) {
            timer2_rem_us_ = static_cast<double>(256u - timer2_preset_) * 320.0;
          }
        }
      } else {
        opl_written_ = true;
        chip_.WriteReg(reg_index_, val);
      }
      return;

    // Roland MPU-401 MIDI Data (0x330) & Command (0x331)
    case Mpu401Device::kDataPort:
    case Mpu401Device::kStatusPort:
      if (midi_synth_ != nullptr) {
        mpu401_.port_out8(port, val);
      }
      return;

    // Sound Blaster Pro Mixer
    case 0x0224u:
      sb_mixer_index_ = val;
      return;
    case 0x0225u:
      sb_mixer_regs_[sb_mixer_index_] = val;
      return;

    // Sound Blaster DSP Reset (0x226)
    case 0x0226u:
      if ((val & 0x01u) != 0u) {
        dsp_in_reset_ = true;
      } else if (dsp_in_reset_) {
        dsp_in_reset_ = false;
        dsp_read_head_ = 0u;
        dsp_read_count_ = 0u;
        push_dsp_read(0xAAu);
        dsp_params_needed_ = 0;
        dsp_params_got_ = 0;
        sb_dma_active_ = false;
        sb_dma_autoinit_ = false;
        sb_dma_paused_ = false;
        sb_dma_silence_ = false;
        sb_irq_pending_ = false;
        sb_cur_sample_ = 0x80u;
        sb_prev_sample_ = 0x80u;
      }
      return;

    // Sound Blaster DSP Write Command / Data (0x22C)
    case 0x022Cu:
      handle_dsp_write(val);
      return;

    default:
      return;
  }
}

void MixedAudio::advance_seconds(double dt_sec) {
  if (!std::isfinite(dt_sec) || !(dt_sec > 0.0)) {
    return;
  }
  dt_sec = std::min(dt_sec, 0.250);
  step_adlib_timers(dt_sec * 1e6);
  sample_accum_ += dt_sec * static_cast<double>(kSampleRate);
  const auto whole = static_cast<std::uint32_t>(sample_accum_);
  if (whole > 0u) {
    sample_accum_ -= static_cast<double>(whole);
    render_frames(whole);
  }
}

std::uint32_t MixedAudio::buffered_frames() const {
  const std::uint32_t w = write_pos_.load(std::memory_order_acquire);
  const std::uint32_t r = read_pos_.load(std::memory_order_acquire);
  return w - r;
}

void MixedAudio::render_frames(std::uint32_t frames) {
  static constexpr std::uint32_t kChunk = 256;
  static constexpr float kEnvStep = 1.0f / (0.002f * static_cast<float>(kSampleRate));
  Bit32s opl_buf[kChunk * 2];
  float midi_buf[kChunk * 2];

  const bool spk_on = ((port61_ & 0x03u) == 0x03u);
  const double spk_inc = spk_inc_;
  const double sb_step = sb_step_;

  const int mvol = music_vol_pct_.load(std::memory_order_relaxed);
  const int svol = sfx_vol_pct_.load(std::memory_order_relaxed);
  // 1.20x DBOPL gain keeps full-ensemble OPL2 battle tracks cleanly below S16
  // clipping while matching General MIDI loudness.
  const int mscale = 6 * mvol;
  const float midi_scale = (32767.0f * static_cast<float>(mvol)) / 100.0f;
  const bool has_midi =
      (midi_synth_ != nullptr && midi_synth_->renders_to_mixer());

  std::int32_t local_peak = peak_abs_sample_.load(std::memory_order_relaxed);
  std::int32_t local_music_peak =
      peak_music_sample_.load(std::memory_order_relaxed);
  std::int32_t local_sfx_peak =
      peak_sfx_sample_.load(std::memory_order_relaxed);

  while (frames > 0u) {
    const std::uint32_t n = std::min(frames, kChunk);
    frames -= n;

    const bool opl3_active = (chip_.opl3Active != 0);
    const bool run_opl = opl_written_;
    if (run_opl) {
      if (opl3_active) {
        chip_.GenerateBlock3(n, opl_buf);
      } else {
        chip_.GenerateBlock2(n, opl_buf);
      }
    }
    if (has_midi) {
      midi_synth_->render_stereo_f32(midi_buf, n);
    }

    const bool emit_ring = output_enabled_.load(std::memory_order_acquire);
    std::uint32_t w = write_pos_.load(std::memory_order_relaxed);
    const std::uint32_t r =
        emit_ring ? read_pos_.load(std::memory_order_acquire) : 0u;
    if (emit_ring &&
        pending_prefill_frames_.load(std::memory_order_relaxed) != 0u) {
      const std::uint32_t pending =
          pending_prefill_frames_.exchange(0u, std::memory_order_acquire);
      const std::uint32_t cur_buffered = w - r;
      const std::uint32_t prefill_n =
          (cur_buffered < kMaxBufferedFrames)
              ? std::min(pending, kMaxBufferedFrames - cur_buffered)
              : 0u;
      if (prefill_n > 0u) {
        write_ring_silence(w, prefill_n);
      }
    }
    const std::uint32_t buffered = emit_ring ? (w - r) : kMaxBufferedFrames;
    const std::uint32_t writable =
        (buffered < kMaxBufferedFrames)
            ? std::min(n, kMaxBufferedFrames - buffered)
            : 0u;

    const bool has_sfx = (sb_dma_active_ && !sb_dma_paused_) ||
                         (sb_speaker_on_ && sb_cur_sample_ != 0x80u) ||
                         spk_on || (spk_env_ > 0.0f);

    if (!run_opl && !has_midi && !has_sfx) {
      // Pure silent fast path (before any OPL2 write or when an external
      // non-mixer MIDI backend is active with no SFX/speaker output).
      write_ring_silence(w, writable);
    } else if (run_opl && !has_sfx && !opl3_active && !has_midi) {
      // Fast mono OPL2-only path (common gameplay case): no SFX/speaker work.
      std::uint32_t i = 0u;
      while (i < writable) {
        const std::uint32_t start = w & kRingMask;
        const std::uint32_t batch =
            std::min(writable - i, kRingFrames - start);
        std::int16_t* dst = ring_.data() + start * 2u;
        for (std::uint32_t k = 0u; k < batch; ++k) {
          const std::int32_t m = (opl_buf[i + k] * mscale) / 500;
          const std::int32_t abs_m = std::abs(m);
          if (abs_m > local_music_peak) local_music_peak = abs_m;
          const std::int16_t c = soft_limit_s16(m);
          const std::int32_t abs_c = std::abs(static_cast<std::int32_t>(c));
          if (abs_c > local_peak) local_peak = abs_c;
          dst[k * 2u + 0u] = c;
          dst[k * 2u + 1u] = c;
        }
        w += batch;
        i += batch;
      }
      for (; i < n; ++i) {
        const std::int32_t m = (opl_buf[i] * mscale) / 500;
        const std::int32_t abs_m = std::abs(m);
        if (abs_m > local_music_peak) local_music_peak = abs_m;
        const std::int32_t abs_c =
            std::abs(static_cast<std::int32_t>(soft_limit_s16(m)));
        if (abs_c > local_peak) local_peak = abs_c;
      }
    } else {
      for (std::uint32_t i = 0u; i < n; ++i) {
        std::int32_t ml = 0;
        std::int32_t mr = 0;
        if (run_opl) {
          if (opl3_active) {
            ml = (opl_buf[i * 2u + 0u] * mscale) / 500;
            mr = (opl_buf[i * 2u + 1u] * mscale) / 500;
          } else {
            ml = (opl_buf[i] * mscale) / 500;
            mr = ml;
          }
        }
        if (has_midi) {
          const float raw_l = midi_buf[i * 2u + 0u];
          const float raw_r = midi_buf[i * 2u + 1u];
          const float safe_l =
              std::isfinite(raw_l) ? std::clamp(raw_l, -4.0f, 4.0f) : 0.0f;
          const float safe_r =
              std::isfinite(raw_r) ? std::clamp(raw_r, -4.0f, 4.0f) : 0.0f;
          ml += static_cast<std::int32_t>(safe_l * midi_scale);
          mr += static_cast<std::int32_t>(safe_r * midi_scale);
        }
        local_music_peak =
            std::max(local_music_peak, std::max(std::abs(ml), std::abs(mr)));

        // Sound Blaster 8-bit DMA PCM (linearly interpolated to 44.1 kHz)
        std::int32_t sfx = 0;
        if (sb_dma_active_ && !sb_dma_paused_) {
          const bool was_silence = sb_dma_silence_;
          sb_phase_accum_ += sb_step;
          while (sb_phase_accum_ >= 1.0 && sb_dma_active_ && !sb_dma_paused_) {
            sb_phase_accum_ -= 1.0;
            sb_prev_sample_ = sb_cur_sample_;
            sb_cur_sample_ = consume_one_sb_dma_byte();
          }
          if (sb_speaker_on_ && !was_silence && !sb_dma_silence_) {
            const double frac = std::clamp(sb_phase_accum_, 0.0, 1.0);
            const double interp =
                static_cast<double>(sb_prev_sample_) * (1.0 - frac) +
                static_cast<double>(sb_cur_sample_) * frac;
            sfx = static_cast<std::int32_t>((interp - 128.0) * 150.0);
          }
        } else if (sb_speaker_on_ && sb_cur_sample_ != 0x80u) {
          // Direct DAC mode (`0x10`) or gentle decay back to DC center (0x80).
          sfx = (static_cast<std::int32_t>(sb_cur_sample_) - 128) * 150;
          if (sb_cur_sample_ > 0x80u) {
            --sb_cur_sample_;
          } else {
            ++sb_cur_sample_;
          }
        }

        // Soft-envelope PC speaker mix
        if (spk_on) {
          spk_env_ = std::min(1.0f, spk_env_ + kEnvStep);
        } else if (spk_env_ > 0.0f) {
          spk_env_ = std::max(0.0f, spk_env_ - kEnvStep);
        }
        if (spk_env_ > 0.001f) {
          spk_phase_ += spk_inc;
          if (spk_phase_ >= 1.0) {
            spk_phase_ -= 1.0;
          }
          const float wave = (spk_phase_ < 0.5) ? 1.0f : -1.0f;
          sfx += static_cast<std::int32_t>(wave * spk_env_ * 1600.0f);
        }

        sfx = (sfx * svol) / 100;
        local_sfx_peak = std::max(local_sfx_peak, std::abs(sfx));

        const std::int16_t cl = soft_limit_s16(ml + sfx);
        const std::int16_t cr = soft_limit_s16(mr + sfx);
        const std::int32_t stereo_abs =
            std::max(std::abs(static_cast<std::int32_t>(cl)),
                     std::abs(static_cast<std::int32_t>(cr)));
        local_peak = std::max(local_peak, stereo_abs);

        if (i < writable) {
          const std::uint32_t idx = (w & kRingMask) * 2u;
          ring_[idx + 0u] = cl;
          ring_[idx + 1u] = cr;
          ++w;
        }
      }
    }

    if (emit_ring) {
      write_pos_.store(w, std::memory_order_release);
    }
    total_rendered_frames_.fetch_add(n, std::memory_order_relaxed);
  }

  peak_abs_sample_.store(local_peak, std::memory_order_relaxed);
  peak_music_sample_.store(local_music_peak, std::memory_order_relaxed);
  peak_sfx_sample_.store(local_sfx_peak, std::memory_order_relaxed);
}

std::uint32_t MixedAudio::pull_stereo_s16(std::int16_t* dst_interleaved,
                                          std::uint32_t frames) {
  const std::uint32_t r = read_pos_.load(std::memory_order_relaxed);
  const std::uint32_t w = write_pos_.load(std::memory_order_acquire);
  const std::uint32_t avail = std::min(frames, w - r);

  if (avail > 0u) {
    const std::uint32_t start = r & kRingMask;
    const std::uint32_t first = std::min(avail, kRingFrames - start);
    std::memcpy(dst_interleaved, ring_.data() + start * 2u,
                static_cast<std::size_t>(first) * 2u * sizeof(std::int16_t));
    if (avail > first) {
      std::memcpy(dst_interleaved + first * 2u, ring_.data(),
                  static_cast<std::size_t>(avail - first) * 2u *
                      sizeof(std::int16_t));
    }
    last_sample_l_ = dst_interleaved[(avail - 1u) * 2u + 0u];
    last_sample_r_ = dst_interleaved[(avail - 1u) * 2u + 1u];
  }
  read_pos_.store(r + avail, std::memory_order_release);

  for (std::uint32_t i = avail; i < frames; ++i) {
    last_sample_l_ = static_cast<std::int16_t>((last_sample_l_ * 31) / 32);
    last_sample_r_ = static_cast<std::int16_t>((last_sample_r_ * 31) / 32);
    dst_interleaved[i * 2u + 0u] = last_sample_l_;
    dst_interleaved[i * 2u + 1u] = last_sample_r_;
  }
  return avail;
}

}  // namespace pal
