#include "audio.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace pal {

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
}

void MixedAudio::attach_guest_ram(const std::uint8_t* guest_ram,
                                  std::size_t ram_size) {
  guest_ram_ = guest_ram;
  ram_size_ = ram_size;
}

void MixedAudio::set_music_volume(int percent) noexcept {
  music_vol_pct_.store(std::clamp(percent, 0, 100), std::memory_order_relaxed);
}

void MixedAudio::set_sfx_volume(int percent) noexcept {
  sfx_vol_pct_.store(std::clamp(percent, 0, 100), std::memory_order_relaxed);
}

void MixedAudio::set_output_enabled(bool enabled) noexcept {
  output_enabled_.store(enabled, std::memory_order_release);
}

void MixedAudio::drain_consumer() noexcept {
  const std::uint32_t w = write_pos_.load(std::memory_order_acquire);
  read_pos_.store(w, std::memory_order_release);
  last_sample_l_ = 0;
  last_sample_r_ = 0;
}

bool MixedAudio::handles_port(std::uint16_t port) const noexcept {
  return port == 0x0388u || port == 0x0389u ||
         (port >= 0x0220u && port <= 0x022Fu) || port == 0x0042u ||
         port == 0x0061u || port <= 0x000Fu ||
         port == 0x0083u;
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

void MixedAudio::push_dsp_read(std::uint8_t val) {
  if (dsp_read_q_.size() < 64u) {
    dsp_read_q_.push_back(val);
  }
}

void MixedAudio::trigger_sb_irq() {
  sb_irq_pending_ = true;
  sb_irq_count_.fetch_add(1u, std::memory_order_relaxed);
  if (sb_irq_cb_) {
    sb_irq_cb_();
  }
}

std::uint8_t MixedAudio::consume_one_sb_dma_byte() {
  if (!sb_dma_active_ || sb_dma_paused_) {
    return 0x80u;
  }

  std::uint8_t sample = 0x80u;
  if (!sb_dma_silence_ && !dma_masked_ && guest_ram_ != nullptr) {
    const std::uint32_t phys =
        ((static_cast<std::uint32_t>(dma_page_) & 0x0Fu) << 16) |
        static_cast<std::uint32_t>(dma_cur_addr_);
    if (phys < ram_size_) {
      sample = guest_ram_[phys];
    }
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
        flush_accumulated_samples();
        sb_prev_sample_ = sb_cur_sample_;
        sb_cur_sample_ = dsp_params_[0];
        break;

      case 0x14u: {  // 8-bit Single-Cycle DMA PCM
        flush_accumulated_samples();
        const std::uint32_t len =
            (static_cast<std::uint32_t>(dsp_params_[0]) |
             (static_cast<std::uint32_t>(dsp_params_[1]) << 8)) +
            1u;
        sb_dma_block_len_ = len;
        sb_dma_remaining_ = len;
        sb_dma_active_ = true;
        sb_dma_autoinit_ = false;
        sb_dma_paused_ = false;
        sb_dma_silence_ = false;
        sb_phase_accum_ = 0.0;
        break;
      }

      case 0x40u: {  // Set Time Constant
        const std::uint8_t tc = dsp_params_[0];
        const double denom = std::max(1.0, static_cast<double>(256u - tc));
        sb_sample_rate_ = std::clamp(1000000.0 / denom, 4000.0, 44100.0);
        break;
      }

      case 0x48u:  // Set DMA Block Transfer Size
        sb_autoinit_block_len_ =
            (static_cast<std::uint32_t>(dsp_params_[0]) |
             (static_cast<std::uint32_t>(dsp_params_[1]) << 8)) +
            1u;
        break;

      case 0x80u: {  // Silence DAC for len + 1 samples, then IRQ
        flush_accumulated_samples();
        const std::uint32_t len =
            (static_cast<std::uint32_t>(dsp_params_[0]) |
             (static_cast<std::uint32_t>(dsp_params_[1]) << 8)) +
            1u;
        sb_dma_block_len_ = len;
        sb_dma_remaining_ = len;
        sb_dma_active_ = true;
        sb_dma_autoinit_ = false;
        sb_dma_paused_ = false;
        sb_dma_silence_ = true;
        sb_phase_accum_ = 0.0;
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
      flush_accumulated_samples();
      sb_dma_block_len_ = std::max<std::uint32_t>(1u, sb_autoinit_block_len_);
      sb_dma_remaining_ = sb_dma_block_len_;
      sb_dma_active_ = true;
      sb_dma_autoinit_ = true;
      sb_dma_paused_ = false;
      sb_dma_silence_ = false;
      sb_phase_accum_ = 0.0;
      break;

    case 0x91u:  // High-speed single-cycle 8-bit DMA
      flush_accumulated_samples();
      sb_dma_block_len_ = std::max<std::uint32_t>(1u, sb_autoinit_block_len_);
      sb_dma_remaining_ = sb_dma_block_len_;
      sb_dma_active_ = true;
      sb_dma_autoinit_ = false;
      sb_dma_paused_ = false;
      sb_dma_silence_ = false;
      sb_phase_accum_ = 0.0;
      break;

    case 0x20u:  // Direct ADC read
      push_dsp_read(0x80u);
      break;

    case 0xD0u:  // Halt 8-bit DMA
      sb_dma_paused_ = true;
      break;

    case 0xD1u:  // Turn Speaker On
      sb_speaker_on_ = true;
      break;

    case 0xD3u:  // Turn Speaker Off
      sb_speaker_on_ = false;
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
  // 8237 DMA Controller Channel 1 ports
  if (port == 0x0002u) {
    const std::uint8_t b =
        dma_flipflop_ ? static_cast<std::uint8_t>((dma_cur_addr_ >> 8) & 0xFFu)
                      : static_cast<std::uint8_t>(dma_cur_addr_ & 0xFFu);
    dma_flipflop_ = !dma_flipflop_;
    return b;
  }
  if (port == 0x0003u) {
    // PAL!.EXE polls port 0x03 to read live remaining DMA transfer count.
    if (sb_dma_active_ && !sb_dma_paused_) {
      step_sb_dma_us(1.5);
    }
    const std::uint8_t b =
        dma_flipflop_ ? static_cast<std::uint8_t>((dma_cur_count_ >> 8) & 0xFFu)
                      : static_cast<std::uint8_t>(dma_cur_count_ & 0xFFu);
    dma_flipflop_ = !dma_flipflop_;
    return b;
  }
  if (port == 0x0008u) {
    const std::uint8_t st = dma_status_;
    dma_status_ = 0u;
    return st;
  }
  if (port == 0x0083u) {
    return dma_page_;
  }
  if (port <= 0x000Fu) {
    return 0x00u;
  }

  // PC Speaker / XT PPI port 0x61 & PIT ch2 port 0x42
  if (port == 0x0061u) {
    port61_ ^= 0x10u;
    return port61_;
  }
  if (port == 0x0042u) {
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
  if (port == 0x0388u || port == 0x0220u || port == 0x0222u ||
      port == 0x0228u) {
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
  if (port == 0x0225u) {
    return sb_mixer_regs_[sb_mixer_index_];
  }

  // Sound Blaster DSP Read Data (0x22A)
  if (port == 0x022Au) {
    if (!dsp_read_q_.empty()) {
      dsp_last_read_ = dsp_read_q_.front();
      dsp_read_q_.pop_front();
    }
    return dsp_last_read_;
  }

  // Sound Blaster DSP Write Buffer Status (0x22C): bit 7 = 0 -> ready
  if (port == 0x022Cu) {
    return 0x7Fu;
  }

  // Sound Blaster DSP Data Available Status & 8-bit IRQ Acknowledge (0x22E)
  if (port == 0x022Eu) {
    sb_irq_pending_ = false;
    if (sb_dma_active_ && !sb_dma_paused_) {
      step_sb_dma_us(1.5);
    }
    return dsp_read_q_.empty() ? 0x7Fu : 0xFFu;
  }

  return 0xFFu;
}

void MixedAudio::port_out8(std::uint16_t port, std::uint8_t val) {
  // 8237 DMA Controller Channel 1 ports
  if (port == 0x0002u) {
    if (!dma_flipflop_) {
      dma_base_addr_ = (dma_base_addr_ & 0xFF00u) | val;
      dma_cur_addr_ = dma_base_addr_;
      dma_flipflop_ = true;
    } else {
      dma_base_addr_ =
          (dma_base_addr_ & 0x00FFu) | (static_cast<std::uint16_t>(val) << 8);
      dma_cur_addr_ = dma_base_addr_;
      dma_flipflop_ = false;
    }
    return;
  }
  if (port == 0x0003u) {
    if (!dma_flipflop_) {
      dma_base_count_ = (dma_base_count_ & 0xFF00u) | val;
      dma_cur_count_ = dma_base_count_;
      dma_flipflop_ = true;
    } else {
      dma_base_count_ =
          (dma_base_count_ & 0x00FFu) | (static_cast<std::uint16_t>(val) << 8);
      dma_cur_count_ = dma_base_count_;
      dma_flipflop_ = false;
    }
    return;
  }
  if (port == 0x000Au) {
    if ((val & 0x03u) == 1u) {
      dma_masked_ = ((val & 0x04u) != 0u);
    }
    return;
  }
  if (port == 0x000Bu) {
    if ((val & 0x03u) == 1u) {
      dma_autoinit_ = ((val & 0x10u) != 0u);
    }
    return;
  }
  if (port == 0x000Cu) {
    dma_flipflop_ = false;
    return;
  }
  if (port == 0x000Du) {
    dma_flipflop_ = false;
    dma_masked_ = true;
    dma_status_ = 0u;
    return;
  }
  if (port == 0x0083u) {
    dma_page_ = val;
    return;
  }
  if (port <= 0x000Fu) {
    return;
  }

  // PC Speaker / XT PPI port 0x61 & PIT ch2 port 0x42
  if (port == 0x0061u) {
    port61_ = val;
    return;
  }
  if (port == 0x0042u) {
    if (pit_ch2_access_mode_ == 1u) {
      pit_ch2_reload_ = (val == 0u) ? 65536u : static_cast<std::uint32_t>(val);
      return;
    }
    if (pit_ch2_access_mode_ == 2u) {
      const std::uint16_t div = static_cast<std::uint16_t>(val) << 8;
      pit_ch2_reload_ = (div == 0u) ? 65536u : static_cast<std::uint32_t>(div);
      return;
    }
    if (!pit_ch2_msb_) {
      pit_ch2_lo_ = val;
      pit_ch2_msb_ = true;
    } else {
      const std::uint16_t div = static_cast<std::uint16_t>(pit_ch2_lo_) |
                                (static_cast<std::uint16_t>(val) << 8);
      pit_ch2_reload_ = (div == 0u) ? 65536u : static_cast<std::uint32_t>(div);
      pit_ch2_msb_ = false;
    }
    return;
  }

  // OPL2 FM Index / Data
  if (port == 0x0388u || port == 0x0220u || port == 0x0228u) {
    reg_index_ = chip_.WriteAddr(0, val);
    step_adlib_timers(1.0);
    return;
  }
  if (port == 0x0222u) {
    reg_index_ = chip_.WriteAddr(2, val);
    step_adlib_timers(1.0);
    return;
  }
  if (port == 0x0389u || port == 0x0221u || port == 0x0223u ||
      port == 0x0229u) {
    flush_accumulated_samples();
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
      chip_.WriteReg(reg_index_, val);
    }
    return;
  }

  // Sound Blaster Pro Mixer
  if (port == 0x0224u) {
    sb_mixer_index_ = val;
    return;
  }
  if (port == 0x0225u) {
    sb_mixer_regs_[sb_mixer_index_] = val;
    return;
  }

  // Sound Blaster DSP Reset (0x226)
  if (port == 0x0226u) {
    if ((val & 0x01u) != 0u) {
      dsp_in_reset_ = true;
    } else if (dsp_in_reset_) {
      dsp_in_reset_ = false;
      dsp_read_q_.clear();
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
  }

  // Sound Blaster DSP Write Command / Data (0x22C)
  if (port == 0x022Cu) {
    handle_dsp_write(val);
    return;
  }
}

void MixedAudio::flush_accumulated_samples() {
  const auto whole = static_cast<std::uint32_t>(sample_accum_);
  if (whole > 0u) {
    sample_accum_ -= static_cast<double>(whole);
    render_frames(whole);
  }
}

void MixedAudio::advance_seconds(double dt_sec) {
  if (!std::isfinite(dt_sec) || !(dt_sec > 0.0)) {
    return;
  }
  dt_sec = std::min(dt_sec, 0.250);
  step_adlib_timers(dt_sec * 1e6);
  sample_accum_ += dt_sec * static_cast<double>(kSampleRate);
  flush_accumulated_samples();
}

std::uint32_t MixedAudio::buffered_frames() const {
  const std::uint32_t w = write_pos_.load(std::memory_order_acquire);
  const std::uint32_t r = read_pos_.load(std::memory_order_acquire);
  return w - r;
}

void MixedAudio::render_frames(std::uint32_t frames) {
  static constexpr std::uint32_t kChunk = 256;
  Bit32s opl_buf[kChunk * 2];

  const bool spk_on = ((port61_ & 0x03u) == 0x03u);
  const double spk_freq = std::clamp(
      1193182.0 /
          static_cast<double>(std::max<std::uint32_t>(1u, pit_ch2_reload_)),
      40.0, 8000.0);
  const double spk_inc = spk_freq / static_cast<double>(kSampleRate);
  const float env_step = 1.0f / (0.002f * static_cast<float>(kSampleRate));

  const int mvol = music_vol_pct_.load(std::memory_order_relaxed);
  const int svol = sfx_vol_pct_.load(std::memory_order_relaxed);
  const double sb_step = sb_sample_rate_ / static_cast<double>(kSampleRate);

  std::int32_t local_peak = peak_abs_sample_.load(std::memory_order_relaxed);
  std::int32_t local_music_peak =
      peak_music_sample_.load(std::memory_order_relaxed);
  std::int32_t local_sfx_peak =
      peak_sfx_sample_.load(std::memory_order_relaxed);

  while (frames > 0u) {
    const std::uint32_t n = std::min(frames, kChunk);
    frames -= n;

    if (chip_.opl3Active != 0) {
      chip_.GenerateBlock3(n, opl_buf);
    } else {
      chip_.GenerateBlock2(n, opl_buf);
    }

    const bool emit_ring = output_enabled_.load(std::memory_order_acquire);
    std::uint32_t w = write_pos_.load(std::memory_order_relaxed);
    const std::uint32_t r =
        emit_ring ? read_pos_.load(std::memory_order_acquire) : 0u;

    for (std::uint32_t i = 0; i < n; ++i) {
      std::int32_t ml = 0;
      std::int32_t mr = 0;
      if (chip_.opl3Active != 0) {
        ml = (opl_buf[i * 2 + 0] * 2 * mvol) / 100;
        mr = (opl_buf[i * 2 + 1] * 2 * mvol) / 100;
      } else {
        ml = (opl_buf[i] * 2 * mvol) / 100;
        mr = ml;
      }
      local_music_peak =
          std::max(local_music_peak, std::max(std::abs(ml), std::abs(mr)));

      // Sound Blaster 8-bit DMA PCM (linearly interpolated to 44.1 kHz)
      std::int32_t sfx = 0;
      if (sb_dma_active_ && !sb_dma_paused_) {
        sb_phase_accum_ += sb_step;
        while (sb_phase_accum_ >= 1.0 && sb_dma_active_ && !sb_dma_paused_) {
          sb_phase_accum_ -= 1.0;
          sb_prev_sample_ = sb_cur_sample_;
          sb_cur_sample_ = consume_one_sb_dma_byte();
        }
        if (sb_speaker_on_ && !sb_dma_silence_) {
          const double frac = std::clamp(sb_phase_accum_, 0.0, 1.0);
          const double interp =
              static_cast<double>(sb_prev_sample_) * (1.0 - frac) +
              static_cast<double>(sb_cur_sample_) * frac;
          sfx = static_cast<std::int32_t>((interp - 128.0) * 180.0);
        }
      } else if (sb_speaker_on_ && sb_cur_sample_ != 0x80u) {
        // Direct DAC mode (`0x10`) or gentle decay back to DC center (0x80).
        sfx = (static_cast<std::int32_t>(sb_cur_sample_) - 128) * 180;
        if (sb_cur_sample_ > 0x80u) {
          --sb_cur_sample_;
        } else if (sb_cur_sample_ < 0x80u) {
          ++sb_cur_sample_;
        }
      }

      // Soft-envelope PC speaker mix
      if (spk_on) {
        spk_env_ = std::min(1.0f, spk_env_ + env_step);
      } else {
        spk_env_ = std::max(0.0f, spk_env_ - env_step);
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

      const auto cl =
          static_cast<std::int16_t>(std::clamp(ml + sfx, -32768, 32767));
      const auto cr =
          static_cast<std::int16_t>(std::clamp(mr + sfx, -32768, 32767));
      const std::int32_t stereo_abs =
          std::max(std::abs(static_cast<std::int32_t>(cl)),
                   std::abs(static_cast<std::int32_t>(cr)));
      local_peak = std::max(local_peak, stereo_abs);

      if (emit_ring && (w - r) < kMaxBufferedFrames) {
        const std::uint32_t idx = (w & kRingMask) * 2u;
        ring_[idx + 0] = cl;
        ring_[idx + 1] = cr;
        ++w;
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
  std::uint32_t r = read_pos_.load(std::memory_order_relaxed);
  const std::uint32_t w = write_pos_.load(std::memory_order_acquire);
  const std::uint32_t avail = std::min(frames, w - r);

  for (std::uint32_t i = 0; i < avail; ++i) {
    const std::uint32_t idx = ((r + i) & kRingMask) * 2u;
    last_sample_l_ = ring_[idx + 0];
    last_sample_r_ = ring_[idx + 1];
    dst_interleaved[i * 2 + 0] = last_sample_l_;
    dst_interleaved[i * 2 + 1] = last_sample_r_;
  }
  read_pos_.store(r + avail, std::memory_order_release);

  for (std::uint32_t i = avail; i < frames; ++i) {
    last_sample_l_ = static_cast<std::int16_t>((last_sample_l_ * 31) / 32);
    last_sample_r_ = static_cast<std::int16_t>((last_sample_r_ * 31) / 32);
    dst_interleaved[i * 2 + 0] = last_sample_l_;
    dst_interleaved[i * 2 + 1] = last_sample_r_;
  }
  return avail;
}

}  // namespace pal
