#include "machine.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>

#include "game_manifest.h"
#include "util/byte_util.h"

namespace pal {
namespace {

constexpr std::uint16_t kRomInt08Off = 0x0080u;
constexpr std::uint16_t kRomInt09Off = 0x00C0u;
constexpr std::uint16_t kRomInt1COff = 0x01C0u;
constexpr std::uint16_t kRomInt33Off = 0x0330u;
constexpr std::uint16_t kRomDefaultIretOff = 0x0400u;
constexpr std::uint16_t kRomFont8x16Off = 0xB000u;

// Real-mode PC memory map boundaries.
constexpr std::uint32_t kConvRamStart = 0x01000u;
constexpr std::uint32_t kVramBase = 0xA0000u;
constexpr std::uint32_t kVramEnd = 0xB0000u;
constexpr std::uint32_t kEmsFrameBase = 0xD0000u;
constexpr std::uint32_t kEmsFrameEnd = 0xE0000u;
constexpr std::uint32_t kBiosRomBase = 0xF0000u;
constexpr std::uint32_t kConvMemEnd = 0x100000u;

// BIOS Data Area (BDA) linear addresses.
constexpr std::uint32_t kBdaEquipWord = 0x0410u;
constexpr std::uint32_t kBdaConvMemKb = 0x0413u;
constexpr std::uint32_t kBdaKbdHead = 0x041Au;
constexpr std::uint32_t kBdaKbdTail = 0x041Cu;
constexpr std::uint32_t kBdaVideoMode = 0x0449u;
constexpr std::uint32_t kBdaScreenCols = 0x044Au;
constexpr std::uint32_t kBdaCrtcPort = 0x0463u;
constexpr std::uint32_t kBdaTimerTicks = 0x046Cu;
constexpr std::uint32_t kBdaKbdBufStart = 0x0480u;
constexpr std::uint32_t kBdaKbdBufEnd = 0x0482u;
constexpr std::uint32_t kBdaScreenRows = 0x0484u;

bool trace_enabled() {
  static const bool enabled = (std::getenv("PAL_TRACE") != nullptr);
  return enabled;
}

inline void access_ram_bytes(std::uint8_t* ptr, std::uint32_t* val, unsigned op,
                             unsigned sz) noexcept {
  if (op != X86EMU_MEMIO_W) [[likely]] {
    switch (sz) {
      case X86EMU_MEMIO_8:
      case X86EMU_MEMIO_8_NOPERM:
        *val = ptr[0];
        return;
      case X86EMU_MEMIO_16:
        *val = util::read_le16(ptr);
        return;
      case X86EMU_MEMIO_32:
        *val = util::read_le32(ptr);
        return;
      default:
        return;
    }
  }
  const std::uint32_t v = *val;
  switch (sz) {
    case X86EMU_MEMIO_8:
    case X86EMU_MEMIO_8_NOPERM:
      ptr[0] = static_cast<std::uint8_t>(v & 0xFFu);
      return;
    case X86EMU_MEMIO_16:
      util::write_le16(ptr, static_cast<std::uint16_t>(v & 0xFFFFu));
      return;
    case X86EMU_MEMIO_32:
      util::write_le32(ptr, v);
      return;
    default:
      return;
  }
}

}  // namespace

X86Machine::X86Machine(const MachineConfig& cfg)
    : guest_ram_(kGuestRamBytes, 0u),
      vfs_(cfg.game_dir, cfg.save_dir, cfg.embedded_vfs),
      dos_(vfs_, ems_),
      cheats_(cfg.cheats),
      default_exe_(cfg.exe_name),
      configured_music_mode_(cfg.music_mode),
      endings_mode_(cfg.endings_mode),
      skip_intro_(cfg.skip_intro) {
  set_base_speed_multiplier(cfg.speed_multiplier);
  set_deterministic(cfg.deterministic);
  dos_.set_skip_intro(cfg.skip_intro);
  mouse_.set_warp_enabled(cfg.mouse_warp);
  glyph_layer_.set_mode(cfg.font_scale_mode);
  audio_.set_music_volume(cfg.music_vol);
  audio_.set_sfx_volume(cfg.sfx_vol);
  if (cfg.midi_synth != nullptr) {
    audio_.attach_midi_synth(cfg.midi_synth);
  } else if (cfg.music_mode == MusicMode::Midi &&
             !cfg.soundfont_path.empty()) {
    if (auto synth = TsfMidiSynth::create_from_file(cfg.soundfont_path,
                                                    MixedAudio::kSampleRate)) {
      audio_.attach_midi_synth(std::move(synth));
    }
  }

  if (!cfg.game_dir.empty() || cfg.embedded_vfs != nullptr) {
    configure_overrides_for_target(cfg.exe_name);
    if (!cfg.load_save_spec.empty()) {
      std::string err;
      if (!vfs_.stage_bookmark_save(cfg.load_save_spec, &err)) {
        std::cerr << "[pal] warning: " << err << "\n";
      }
    }
  }

  // All guest memory/port accesses route through `memio_thunk` -> `on_memio`
  // directly against `guest_ram_`, `video_`, and `ems_` (avoiding libx86emu's
  // per-byte page-table walks and shadow permission RMW overhead).
  emu_ = x86emu_new(X86EMU_PERM_RWX, X86EMU_PERM_RW);
  emu_->_private = this;
  default_memio_ = x86emu_set_memio_handler(emu_, &X86Machine::memio_thunk);
  x86emu_set_intr_handler(emu_, &X86Machine::intr_thunk);

  ems_.attach(emu_, guest_ram_.data(), guest_ram_.size());
  xms_.attach(emu_, guest_ram_.data(), guest_ram_.size());
  dos_.attach(emu_, guest_ram_.data(), guest_ram_.size());
  audio_.attach_guest_ram(guest_ram_.data(), guest_ram_.size());
  audio_.attach_memory_managers(&ems_, &xms_);
  audio_.set_sb_irq_callback([this]() { irq7_pending_ = true; });
  dos_.set_file_io_callback([this](std::string_view name, bool is_write,
                                   std::uint32_t file_off,
                                   std::uint32_t guest_lin,
                                   std::uint16_t count) {
    cheats_.on_file_io(name, is_write, file_off, guest_lin, count,
                       guest_ram_.data(), guest_ram_.size());
  });

  install_bios_rom();
}

X86Machine::~X86Machine() {
  cheats_.restore_noclip(guest_ram_.data(), guest_ram_.size());
  if (emu_ != nullptr) {
    x86emu_done(emu_);
    emu_ = nullptr;
  }
}

void X86Machine::install_bios_rom() {
  auto set_ivt = [&](std::uint8_t vec, std::uint16_t seg, std::uint16_t off) {
    const std::uint32_t addr = static_cast<std::uint32_t>(vec) * 4u;
    util::write_le16(guest_ram_.data() + addr + 0u, off);
    util::write_le16(guest_ram_.data() + addr + 2u, seg);
  };

  // Default IRET stub at F000:0400
  guest_ram_[kBiosRomBase + kRomDefaultIretOff] = 0xCFu;
  for (unsigned vec = 0; vec < 256u; ++vec) {
    set_ivt(static_cast<std::uint8_t>(vec), kBiosRomSeg, kRomDefaultIretOff);
  }

  // BIOS INT 08h at F000:0080:
  //   push ax; push ds; xor ax, ax; mov ds, ax;
  //   add word [0x046C], 1; adc word [0x046E], 0;
  //   int 0x1C; mov al, 0x20; out 0x20, al; pop ds; pop ax; iret
  static constexpr std::uint8_t kInt08Stub[] = {
      0x50, 0x1E, 0x31, 0xC0, 0x8E, 0xD8, 0x83, 0x06, 0x6C, 0x04, 0x01,
      0x83, 0x16, 0x6E, 0x04, 0x00, 0xCD, 0x1C, 0xB0, 0x20, 0xE6, 0x20,
      0x1F, 0x58, 0xCF,
  };
  std::memcpy(guest_ram_.data() + kBiosRomBase + kRomInt08Off, kInt08Stub,
              sizeof(kInt08Stub));
  set_ivt(0x08u, kBiosRomSeg, kRomInt08Off);

  // BIOS INT 09h at F000:00C0:
  //   push ax; int 0xF3; mov al, 0x20; out 0x20, al; pop ax; iret
  static constexpr std::uint8_t kInt09Stub[] = {
      0x50, 0xCD, kTrapBiosInt09, 0xB0, 0x20, 0xE6, 0x20, 0x58, 0xCF,
  };
  std::memcpy(guest_ram_.data() + kBiosRomBase + kRomInt09Off, kInt09Stub,
              sizeof(kInt09Stub));
  set_ivt(0x09u, kBiosRomSeg, kRomInt09Off);

  // BIOS INT 1Ch at F000:01C0: iret
  guest_ram_[kBiosRomBase + kRomInt1COff] = 0xCFu;
  set_ivt(0x1Cu, kBiosRomSeg, kRomInt1COff);

  // Boot INT 33h at F000:0330 (`int 0x33; iret`)
  guest_ram_[kBiosRomBase + kRomInt33Off + 0u] = 0xCDu;
  guest_ram_[kBiosRomBase + kRomInt33Off + 1u] = 0x33u;
  guest_ram_[kBiosRomBase + kRomInt33Off + 2u] = 0xCFu;
  set_ivt(0x33u, kBiosRomSeg, kRomInt33Off);

  // EMS INT 67h vector -> E000:0000 (XMS entry thunk at F000:0430 is installed
  // by `xms_.attach()`).
  set_ivt(0x67u, EmsManager::kDeviceHeaderSeg, 0x0000u);

  // Copy 4096-byte 8x16 VGA ROM font into F000:B000
  const auto font = VgaMode13Video::builtin_font_8x16();
  std::memcpy(guest_ram_.data() + kBiosRomBase + kRomFont8x16Off, font.data(),
              font.size());

  // Populate BIOS Data Area (BDA 0x0400):
  // CRITICAL: Equipment Word at 0x0410 MUST be 0x0024 (bit 1 = 0, NO 8087 FPU)
  // so QuickBASIC 4.5 installs its software FPU emulator on INT 34h..3Eh!
  util::write_le16(guest_ram_.data() + kBdaEquipWord, 0x0024u);
  util::write_le16(guest_ram_.data() + kBdaConvMemKb, 640u);
  util::write_le16(guest_ram_.data() + kBdaKbdHead, 0x001Eu);
  util::write_le16(guest_ram_.data() + kBdaKbdTail, 0x001Eu);
  guest_ram_[kBdaVideoMode] = 0x03u;
  guest_ram_[kBdaScreenCols] = 80u;
  util::write_le16(guest_ram_.data() + kBdaCrtcPort, 0x03D4u);
  util::write_le16(guest_ram_.data() + kBdaKbdBufStart, 0x001Eu);
  util::write_le16(guest_ram_.data() + kBdaKbdBufEnd, 0x003Eu);
  guest_ram_[kBdaScreenRows] = 24u;
}

void X86Machine::configure_overrides_for_target(std::string_view target) {
  if (vfs_.root_dir().empty() && vfs_.embedded_vfs() == nullptr) {
    return;
  }
  if (CaseInsensitiveVfs::dos_basename_upper(target) == "INSTALL.EXE") {
    vfs_.clear_memory_override("SETUP.DAT");
    vfs_.clear_memory_override("SSS.MKF");
    vfs_.clear_memory_override("M.MSG");
    xms_.clear_emb_min_kb_override(52u);
    xms_.clear_emb_min_kb_override(78u);
    xms_.clear_emb_min_kb_override(332u);
    endings_overrides_installed_ = false;
    return;
  }
  const MusicMode eff_music =
      audio_.midi_active() ? configured_music_mode_ : MusicMode::Opl;
  vfs_.ensure_audio_setup_override(eff_music);
  if (endings_mode_ != EndingsMode::Canonical &&
      (!endings_overrides_installed_ ||
       !vfs_.resolve_memory_override("SSS.MKF").has_value() ||
       !vfs_.resolve_memory_override("M.MSG").has_value())) {
    std::string err;
    if (install_endings_vfs_overrides(vfs_, endings_mode_, &err, &xms_)) {
      endings_overrides_installed_ = true;
    } else {
      endings_overrides_installed_ = false;
      std::cerr << "[pal] warning: branching endings patch skipped: " << err
                << "\n";
    }
  }
  // Vanilla `PAL!.EXE` truncates `WOR16.FON` bitmap payload size
  // (`80,640 / 1024 = 78` KiB = 79,872 B < 80,640 B) when requesting its
  // XMS EMB, causing the final 15 KiB `AH=0Bh` copy (503 Big5 glyphs with
  // `gidx >= 2185`, e.g. `暖`/`境`) to fail XMS bounds checks (`BL=0xA6`).
  // Grant 80 KiB so every Big5 glyph loads cleanly in all modes.
  xms_.set_emb_min_kb_override(78u, 80u);
}

bool X86Machine::boot(std::string_view program, std::string_view cmd_tail) {
  std::string target(program);
  if (target.empty()) {
    target = default_exe_;
  }
  if (target.empty()) {
    for (const ManifestEntry& e : supported_exe_manifest()) {
      if (vfs_.resolve_for_read(e.filename).has_value() ||
          vfs_.resolve_embedded_for_read(e.filename).has_value()) {
        target = e.filename;
        break;
      }
    }
    if (target.empty()) {
      target = "PAL!.EXE";
    }
  }
  pal_ticks_found_ = false;
  pal_tick_seg_ = 0u;
  pal_tick_a_lin_ = 0u;
  pal_tick_b_lin_ = 0u;
  pal_delay_loop_ = {};
  pal_wait_frame_loop_ = {};
  pal_key_poll_hooked_ = false;
  pal_key_poll_scanned_seg_ = 0u;
  pal_glyph_hooked_ = false;
  pal_glyph_fn_lin_ = 0u;
  pal_screen_hooks_installed_ = false;
  pal_rle_num_hooked_ = false;
  pal_rle_num_target_seg_ = 0u;
  pal_rle_num_target_off_ = 0u;
  pal_battle_exp_hooked_ = false;
  pal_mpu401_pb_hooked_ = false;
  pal_mpu401_drv_seg_ = 0u;
  pal_overworld_hooked_ = false;
  pal_overworld_scanned_ = false;
  pal_overworld_layout_idx_ = 0u;
  travel_hook_requested_ = false;
  travel_catalog_.reset();
  has_default_day_palette_ = false;
  default_day_palette_bytes_ = 0u;
  overworld_age_sec_ = kOverworldAgeSentinelSec;
  current_scene_ = 0u;
  current_tile_x_ = 0u;
  current_tile_y_ = 0u;
  warp_completed_gen_ = 0u;
  pending_warp_ = cheats_.config().initial_warp;
  intro_skip_sent_ = false;
  intro_skip_boosting_ = false;
  intro_skip_space_held_ = false;
  intro_skip_countdown_ = skip_intro_ ? 450 : 0;
  intro_skip_accum_sec_ = 0.0;
  xms_.reset();
  ems_.reset_above_tsr();
  configure_overrides_for_target(target);
  if (travel_hook_needed()) {
    build_travel_catalog();
  }
  audio_.reset_for_boot();
  glyph_layer_.reset();
  cheats_.reset(guest_ram_.data(), guest_ram_.size());
  return dos_.boot_program(target, cmd_tail);
}

void X86Machine::load_synthetic_code(std::uint16_t seg, std::uint16_t off,
                                     std::span<const std::uint8_t> code,
                                     std::uint16_t stack_seg,
                                     std::uint16_t stack_sp) {
  const std::uint32_t lin = util::real_mode_linear(seg, off);
  if (lin + code.size() <= guest_ram_.size()) {
    std::memcpy(guest_ram_.data() + lin, code.data(), code.size());
  }
  x86emu_set_seg_register(emu_, emu_->x86.R_CS_SEL, seg);
  x86emu_set_seg_register(emu_, emu_->x86.R_DS_SEL, seg);
  x86emu_set_seg_register(emu_, emu_->x86.R_ES_SEL, seg);
  x86emu_set_seg_register(emu_, emu_->x86.R_SS_SEL, stack_seg);
  emu_->x86.R_EIP = off;
  emu_->x86.R_ESP = stack_sp;
  emu_->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
}

void X86Machine::set_base_speed_multiplier(int mult) {
  if (mult <= 1) {
    base_speed_mult_ = 1;
  } else if (mult <= 2) {
    base_speed_mult_ = 2;
  } else {
    base_speed_mult_ = 4;
  }
}

void X86Machine::set_deterministic(bool enabled) {
  deterministic_ = enabled;
  dos_.set_deterministic_clock(enabled);
}

int X86Machine::cycle_base_speed_multiplier() {
  if (base_speed_mult_ == 1) {
    base_speed_mult_ = 2;
  } else if (base_speed_mult_ == 2) {
    base_speed_mult_ = 4;
  } else {
    base_speed_mult_ = 1;
  }
  return base_speed_mult_;
}

bool X86Machine::guest_hooked_int09() const {
  const std::uint16_t off = util::read_le16(guest_ram_.data() + 0x09u * 4u + 0u);
  const std::uint16_t seg = util::read_le16(guest_ram_.data() + 0x09u * 4u + 2u);
  return (seg != kBiosRomSeg || off != kRomInt09Off);
}

void X86Machine::inject_key_scancode(std::uint8_t scancode_7bit, bool pressed) {
  scancode_7bit &= 0x7Fu;
  if (scancode_7bit == 0u) {
    return;
  }
  keyboard_.push_scancode(scancode_7bit, pressed);

  // Keep BIOS shift flags synchronized for both BIOS & direct keyboard readers.
  std::uint8_t shift_flags = 0u;
  if (keyboard_.is_scancode_down(0x36u)) shift_flags |= 0x01u;  // Right Shift
  if (keyboard_.is_scancode_down(0x2Au)) shift_flags |= 0x02u;  // Left Shift
  if (keyboard_.is_scancode_down(0x1Du)) shift_flags |= 0x04u;  // Ctrl
  if (keyboard_.is_scancode_down(0x38u)) shift_flags |= 0x08u;  // Alt
  dos_.set_shift_flags(shift_flags);
}

void X86Machine::release_all_keys() {
  keyboard_.release_all_keys();
  dos_.set_shift_flags(0u);
}

void X86Machine::handle_bios_int09_trap() {
  const std::uint8_t raw = keyboard_.port_in8(0x0060u);
  if ((raw & 0x80u) != 0u) {
    return;  // Key release
  }
  const std::uint8_t sc = static_cast<std::uint8_t>(raw & 0x7Fu);
  // Modifier and lock keys update BDA shift flags only; BIOS INT 09h never
  // enqueues them into the keyboard character buffer.
  if (sc == 0x1Du || sc == 0x2Au || sc == 0x36u || sc == 0x38u ||
      sc == 0x3Au || sc == 0x45u || sc == 0x46u) {
    return;
  }
  const bool shifted =
      keyboard_.is_scancode_down(0x2Au) || keyboard_.is_scancode_down(0x36u);
  const std::uint8_t ascii = Keyboard8042::scancode_to_ascii(sc, shifted);
  dos_.push_key(ascii, sc);
}

void X86Machine::update_pit_period() noexcept {
  const double div =
      (pit_ch0_divisor_ == 0u) ? 65536.0 : static_cast<double>(pit_ch0_divisor_);
  pit_period_sec_ = div / kPitBaseHz;
}

std::uint16_t X86Machine::current_pit_ch0_count() const {
  const std::uint32_t eff_div =
      (pit_ch0_divisor_ == 0u) ? 65536u
                               : static_cast<std::uint32_t>(pit_ch0_divisor_);
  const std::uint64_t tsc_delta =
      (emu_ != nullptr && emu_->x86.R_TSC >= pit_tsc_anchor_)
          ? (emu_->x86.R_TSC - pit_tsc_anchor_)
          : 0u;
  const double accum_ticks =
      (pit_accum_sec_ > 0.0) ? (pit_accum_sec_ * kPitBaseHz) : 0.0;
  const std::uint64_t total_ticks =
      static_cast<std::uint64_t>(accum_ticks) + tsc_delta;
  const std::uint32_t elapsed =
      static_cast<std::uint32_t>(total_ticks % eff_div);
  return static_cast<std::uint16_t>((eff_div - elapsed) & 0xFFFFu);
}

void X86Machine::vector_hardware_irq(std::uint8_t vec) {
  if (emu_ == nullptr) {
    return;
  }
  const std::uint32_t ivt_addr = static_cast<std::uint32_t>(vec) * 4u;
  const auto new_ip =
      static_cast<std::uint16_t>(x86emu_read_word(emu_, ivt_addr));
  const auto new_cs =
      static_cast<std::uint16_t>(x86emu_read_word(emu_, ivt_addr + 2u));

  auto push16 = [&](std::uint16_t v) {
    const std::uint16_t sp = static_cast<std::uint16_t>(emu_->x86.R_SP - 2u);
    emu_->x86.R_SP = sp;
    const std::uint32_t ss_base = static_cast<std::uint32_t>(emu_->x86.R_SS) << 4;
    if (sp == 0xFFFFu) {
      // Real-mode 16-bit stack wrap: low byte at SS:FFFF, high byte at SS:0000.
      x86emu_write_byte_noperm(emu_, ss_base + 0xFFFFu,
                               static_cast<unsigned>(v & 0xFFu));
      x86emu_write_byte_noperm(emu_, ss_base + 0x0000u,
                               static_cast<unsigned>((v >> 8) & 0xFFu));
    } else {
      x86emu_write_word(emu_, ss_base + sp, v);
    }
  };

  push16(static_cast<std::uint16_t>(emu_->x86.R_FLG & 0xFFFFu));
  push16(emu_->x86.R_CS);
  push16(emu_->x86.R_IP);

  emu_->x86.R_EFLG &= ~static_cast<unsigned>(FB_IF | FB_TF);
  x86emu_set_seg_register(emu_, emu_->x86.R_CS_SEL, new_cs);
  emu_->x86.R_EIP = new_ip;
  emu_->x86.intr_stats[vec]++;
}

bool X86Machine::try_dispatch_pending_irq(double pit_period) {
  const bool if_enabled = (emu_->x86.R_EFLG & FB_IF) != 0u;
  // Vector hardware IRQs directly at the real-mode instruction boundary before
  // x86emu_run() rather than via x86emu_intr_raise(), which defers delivery
  // until after the next instruction and collides with software INTs / CLI.
  const bool clean_boundary =
      ((emu_->x86.R_CR0 & 1u) == 0u) && (emu_->x86.intr_type == 0u);

  // Priority 0: PIT IRQ 0 (INT 08h)
  if (pit_accum_sec_ >= pit_period) {
    if (if_enabled && clean_boundary && (pic_isr_ & 0x01u) == 0u &&
        (pic_imr_ & 0x01u) == 0u) {
      pit_accum_sec_ -= pit_period;
      pit_tsc_anchor_ = emu_->x86.R_TSC;
      if (audio_accum_sec_ > pit_accum_sec_) {
        const double step = audio_accum_sec_ - pit_accum_sec_;
        audio_.advance_seconds(step);
        audio_accum_sec_ -= step;
      }
      advance_pal_speed_counters();
      pic_isr_ |= 0x01u;
      irq_service_instrs_ = 0u;
      ++irq0_count_;
      if (trace_enabled() && irq0_count_ <= 8u) {
        std::cerr << "[irq0] #" << irq0_count_ << " CS:IP=" << std::hex
                  << emu_->x86.R_CS << ":" << emu_->x86.R_IP
                  << " SS:SP=" << emu_->x86.R_SS << ":" << emu_->x86.R_SP
                  << " mode=" << emu_->x86.mode << " tsc=" << std::dec
                  << emu_->x86.R_TSC << "\n";
      }
      vector_hardware_irq(0x08u);
      return true;
    }
    if (pit_accum_sec_ > pit_period * 8.0) {
      // Guest held CLI for an extended stretch: bound PIT backlog (end-of-frame
      // audio advance keeps audio flowing at standard PIT rates, while high
      // PIT rates with `pit_period < dt_sec / 7` also step audio here).
      pit_accum_sec_ -= pit_period;
      pit_tsc_anchor_ = emu_->x86.R_TSC;
      if (audio_accum_sec_ > pit_accum_sec_) {
        const double step = audio_accum_sec_ - pit_accum_sec_;
        audio_.advance_seconds(step);
        audio_accum_sec_ -= step;
      }
    }
  }

  // Priority 1: Keyboard IRQ 1 (INT 09h)
  if (if_enabled && clean_boundary && keyboard_.has_pending_scancode() &&
      (pic_isr_ & 0x03u) == 0u && (pic_imr_ & 0x02u) == 0u) {
    std::uint8_t sc = 0u;
    if (keyboard_.pop_for_irq1(sc)) {
      pic_isr_ |= 0x02u;
      irq_service_instrs_ = 0u;
      ++irq1_count_;
      vector_hardware_irq(0x09u);
      return true;
    }
  }

  // Priority 7: Sound Blaster IRQ 7 (INT 0Fh)
  if (if_enabled && clean_boundary && irq7_pending_ && pic_isr_ == 0u &&
      (pic_imr_ & 0x80u) == 0u) {
    irq7_pending_ = false;
    pic_isr_ |= 0x80u;
    irq_service_instrs_ = 0u;
    ++irq7_count_;
    vector_hardware_irq(0x0Fu);
    return true;
  }

  return false;
}

void X86Machine::step_instructions(std::uint64_t max_instructions) {
  if (max_instructions == 0u || dos_.program_exited()) {
    return;
  }
  emu_->max_instr = emu_->x86.R_TSC + max_instructions;
  x86emu_run(emu_, X86EMU_RUN_MAX_INSTR);
}

void X86Machine::run_frame(double dt_sec, double max_cpu_budget_sec) {
  last_frame_stats_ = GuestFrameStats{};
  if (dos_.program_exited()) {
    cheats_.restore_noclip(guest_ram_.data(), guest_ram_.size());
    overworld_age_sec_ = kOverworldAgeSentinelSec;
    last_frame_stats_.yield_reason = GuestYieldReason::Exited;
    return;
  }
  const std::uint64_t frame_start_tsc = emu_->x86.R_TSC;
  GuestYieldReason reason = GuestYieldReason::Exited;
  dt_sec = std::clamp(dt_sec, 0.0, 0.050);
  if (overworld_age_sec_ < kOverworldAgeSentinelSec) {
    overworld_age_sec_ =
        std::min(overworld_age_sec_ + dt_sec, kOverworldAgeSentinelSec);
  }

  step_intro_skip(dt_sec);

  // Synchronize Shift-gated noclip before guest execution so Shift release or
  // focus loss restores original bytes immediately prior to the next frame.
  cheats_.sync_noclip(guest_ram_.data(), guest_ram_.size(), keyboard_);

  pit_accum_sec_ += dt_sec;
  audio_accum_sec_ += dt_sec;
  pit_tsc_anchor_ = emu_->x86.R_TSC;
  consecutive_idle_polls_ = 0;
  yield_burst_now_ = false;
  video_.consume_vram_activity();
  dos_.consume_file_activity();
  audio_.consume_io_activity();

  const auto start_tp = deterministic_ ? std::chrono::steady_clock::time_point{}
                                       : std::chrono::steady_clock::now();
  const double det_budget_instrs =
      max_cpu_budget_sec * kDeterministicInstrsPerSec;
  static constexpr std::uint64_t kSliceInstrs = 6000u;

  auto has_deliverable_irq = [&](double pit_period) noexcept -> bool {
    return (emu_->x86.R_EFLG & FB_IF) != 0u &&
           ((pit_accum_sec_ >= pit_period && (pic_isr_ & 0x01u) == 0u &&
             (pic_imr_ & 0x01u) == 0u) ||
            (keyboard_.has_pending_scancode() && (pic_isr_ & 0x03u) == 0u &&
             (pic_imr_ & 0x02u) == 0u) ||
            (irq7_pending_ && pic_isr_ == 0u && (pic_imr_ & 0x80u) == 0u));
  };

  while (!dos_.program_exited()) {
    const double pit_period = current_pit_period_sec();
    if (try_dispatch_pending_irq(pit_period) && !deterministic_) {
      // A newly dispatched IRQ can wake a previously quiescent loop (e.g.,
      // timer threshold or audio DMA completion); never carry a stale yield
      // flag across the IRQ into post-ISR rendering.
      yield_burst_now_ = false;
      consecutive_idle_polls_ = 0;
    }

    const bool irq_pending_and_deliverable = has_deliverable_irq(pit_period);

    if (yield_burst_now_ && !irq_pending_and_deliverable && pic_isr_ == 0u &&
        (deterministic_ || (emu_->x86.R_EFLG & FB_IF) != 0u)) {
      reason = GuestYieldReason::Idle;
      break;
    }

    const auto prev_tsc = emu_->x86.R_TSC;
    emu_->max_instr = prev_tsc + kSliceInstrs;
    x86emu_run(emu_, X86EMU_RUN_MAX_INSTR);
    const auto ran = emu_->x86.R_TSC - prev_tsc;
    if (ran == 0u) {
      reason = GuestYieldReason::Stalled;
      break;
    }

    // Sub-slice Sound Blaster Auto-IRQ DMA progression: PAL!.EXE tests SB IRQ 7
    // with a 1-byte DMA transfer while spinning 0x2000 loops. Advancing short
    // DMA transfers within slices ensures IRQ 7 always arrives before timeout.
    if (audio_.sb_dma_short_probe()) {
      audio_.step_sb_dma_us(250.0);
    }

    if (pic_isr_ != 0u) {
      irq_service_instrs_ += ran;
      if (irq_service_instrs_ > 128000u) {
        pic_isr_ = 0u;
        irq_service_instrs_ = 0u;
      }
    }

    const bool irq_after_slice = has_deliverable_irq(current_pit_period_sec());
    if (!deterministic_ && pic_isr_ == 0u &&
        (emu_->x86.R_EFLG & FB_IF) != 0u && !irq_after_slice &&
        !audio_.sb_dma_short_probe() && is_in_pal_timer_wait_loop()) {
      // Do not set `yield_burst_now_`: timed delays/frame-waits are not
      // waiting for user input (`is_waiting_for_input()` / headless wait_idle).
      reason = GuestYieldReason::Idle;
      break;
    }

    const bool budget_spent =
        deterministic_
            ? static_cast<double>(emu_->x86.R_TSC - frame_start_tsc) >=
                  det_budget_instrs
            : std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                            start_tp)
                      .count() >= max_cpu_budget_sec;
    const bool irq_defers_budget =
        deterministic_ ? irq_pending_and_deliverable : irq_after_slice;
    if (budget_spent && !irq_defers_budget) {
      reason = GuestYieldReason::Budget;
      break;
    }
  }

  last_frame_stats_.guest_instrs = emu_->x86.R_TSC - frame_start_tsc;
  last_frame_stats_.yield_reason = reason;

  // Keep audio synthesis continuously paced to wall-clock dt_sec without
  // starving PIT IRQ 0 accumulation (especially at 18.2 Hz where 54.9ms > 16.7ms).
  if (audio_accum_sec_ > 0.0) {
    audio_.advance_seconds(audio_accum_sec_);
    audio_accum_sec_ = 0.0;
  }

  if ((!pal_ticks_found_ || !pal_key_poll_hooked_ ||
       (travel_hook_needed() && !pal_overworld_hooked_ &&
        !pal_overworld_scanned_)) &&
      video_.current_mode() == 0x13u) {
    scan_and_install_pal_hooks();
  }

  // Apply CLI-configured cheats (no-op if no cheats enabled), or restore noclip
  // bytes cleanly if the guest exited during this frame.
  if (dos_.program_exited()) {
    cheats_.restore_noclip(guest_ram_.data(), guest_ram_.size());
    overworld_age_sec_ = kOverworldAgeSentinelSec;
  } else if (cheats_.config().any_enabled()) {
    cheats_.tick(guest_ram_.data(), guest_ram_.size(), xms_, keyboard_,
                 dos_.root_load_seg());
  }

  video_.latch_frame();
  glyph_layer_.sync_and_latch(video_);
}

unsigned X86Machine::memio_thunk(x86emu_t* emu, std::uint32_t addr,
                                 std::uint32_t* val, unsigned type) {
  auto* self = static_cast<X86Machine*>(emu->_private);
  return self->on_memio(addr, val, type);
}

int X86Machine::intr_thunk(x86emu_t* emu, std::uint8_t num, unsigned type) {
  auto* self = static_cast<X86Machine*>(emu->_private);
  return self->on_interrupt(num, type);
}

void X86Machine::record_idle_poll(bool stop_emu_immediately) {
  if (video_.consume_vram_activity() == 0u &&
      dos_.consume_file_activity() == 0u) {
    if (++consecutive_idle_polls_ >= 2) {
      yield_burst_now_ = true;
      if (stop_emu_immediately) {
        x86emu_stop(emu_);
      } else {
        emu_->max_instr = std::min(emu_->max_instr, emu_->x86.R_TSC + 16u);
      }
    }
  } else {
    consecutive_idle_polls_ = 0;
  }
}

void X86Machine::on_bda_byte_read(std::uint32_t addr) {
  if (addr == kBdaKbdHead) {
    dos_.pump_bda_keyboard();
  } else if (addr == kBdaKbdTail) {
    dos_.pump_bda_keyboard();
    if (!dos_.bda_has_key()) {
      record_idle_poll(false);
    } else {
      consecutive_idle_polls_ = 0;
    }
  }
}

unsigned X86Machine::on_memio(std::uint32_t addr, std::uint32_t* val,
                              unsigned type) {
  const unsigned op = type & 0xFF00u;
  const unsigned sz = type & 0xFFu;

  // Hot path 1 (~95%+ of all calls): Conventional RAM [0x01000, 0x9FFFC],
  // where even a 32-bit access stays strictly below VRAM (0xA0000) and A20
  // wraparound (>= 0x100000) cannot apply. Kept leaf-only so the prologue
  // avoids callee-saved register spills.
  if (op <= X86EMU_MEMIO_X &&
      (addr - kConvRamStart) < (kVramBase - kConvRamStart - 3u)) [[likely]] {
    access_ram_bytes(guest_ram_.data() + addr, val, op, sz);
    return 0u;
  }
  return on_memio_slow(addr, val, type);
}

unsigned X86Machine::on_memio_slow(std::uint32_t addr, std::uint32_t* val,
                                   unsigned type) {
  const unsigned op = type & 0xFF00u;
  const unsigned sz = type & 0xFFu;
  const unsigned nbytes =
      (sz == X86EMU_MEMIO_32) ? 4u : ((sz == X86EMU_MEMIO_16) ? 2u : 1u);

  if (op <= X86EMU_MEMIO_X) {
    const bool a20_on = xms_.a20_enabled();
    if (!a20_on && addr >= kConvMemEnd) {
      addr &= 0xFFFFFu;
    }
    const std::uint64_t end_addr = static_cast<std::uint64_t>(addr) + nbytes;

    // Hot path 2: Linear VGA Mode 13h VRAM [0xA0000, 0xB0000) with native
    // 8/16/32-bit fast paths for PAL!.EXE's `rep movsd` / `rep stosd` blits.
    if (addr >= kVramBase && end_addr <= kVramEnd) {
      const std::uint32_t off = addr - kVramBase;
      if (op == X86EMU_MEMIO_W) {
        if (sz == X86EMU_MEMIO_32) {
          video_.vram_write32(off, *val);
        } else if (sz == X86EMU_MEMIO_16) {
          video_.vram_write16(off, static_cast<std::uint16_t>(*val & 0xFFFFu));
        } else {
          video_.vram_write8(off, static_cast<std::uint8_t>(*val & 0xFFu));
        }
      } else {
        if (sz == X86EMU_MEMIO_32) {
          *val = video_.vram_read32(off);
        } else if (sz == X86EMU_MEMIO_16) {
          *val = video_.vram_read16(off);
        } else {
          *val = video_.vram_read8(off);
        }
      }
      return 0u;
    }

    // Conventional RAM tail (A20-wrapped into [0x01000, 0xA0000), or 1/2-byte
    // access at 0x9FFFD..0x9FFFF not straddling VRAM).
    if (addr >= kConvRamStart && end_addr <= kVramBase) {
      access_ram_bytes(guest_ram_.data() + addr, val, op, sz);
      return 0u;
    }

    // Page 0 [0x00000, 0x01000): IVT + BDA (1/2/4-byte fast path with exact
    // 0x041A / 0x041C keyboard idle-poll hooks).
    if (end_addr <= kConvRamStart) {
      if (op == X86EMU_MEMIO_R && addr <= kBdaKbdTail &&
          end_addr > kBdaKbdHead) [[unlikely]] {
        if (addr <= kBdaKbdHead && end_addr > kBdaKbdHead) {
          on_bda_byte_read(kBdaKbdHead);
        }
        if (addr <= kBdaKbdTail && end_addr > kBdaKbdTail) {
          on_bda_byte_read(kBdaKbdTail);
        }
      }
      access_ram_bytes(guest_ram_.data() + addr, val, op, sz);
      return 0u;
    }

    // EMS 4.0 64 KB Page Frame [0xD0000, 0xE0000) via O(1) slot pointers.
    if (addr >= kEmsFrameBase && end_addr <= kEmsFrameEnd) {
      const unsigned slot = (addr - kEmsFrameBase) >> 14;
      const unsigned slot_off = addr & 0x3FFFu;
      if (slot_off + nbytes <= EmsManager::kEmsPageBytes) [[likely]] {
        access_ram_bytes(ems_.phys_slot_ptr(slot) + slot_off, val, op, sz);
        return 0u;
      }
    }

    // Upper memory [0xB0000, 0xD0000) and [0xE0000, 0xF0000).
    if ((addr >= kVramEnd && end_addr <= kEmsFrameBase) ||
        (addr >= kEmsFrameEnd && end_addr <= kBiosRomBase)) {
      access_ram_bytes(guest_ram_.data() + addr, val, op, sz);
      return 0u;
    }

    // BIOS ROM [0xF0000, 0x100000): read/exec allowed, writes ignored.
    if (addr >= kBiosRomBase && end_addr <= kConvMemEnd) {
      if (op != X86EMU_MEMIO_W) {
        access_ram_bytes(guest_ram_.data() + addr, val, op, sz);
      }
      return 0u;
    }

    // HMA [0x100000, kGuestRamBytes) when A20 is enabled.
    if (a20_on && addr >= kConvMemEnd && end_addr <= kGuestRamBytes) {
      access_ram_bytes(guest_ram_.data() + addr, val, op, sz);
      return 0u;
    }

    // Cross-boundary / straddle / out-of-range byte-granular fallback.
    if (op == X86EMU_MEMIO_W) {
      const std::uint32_t v = *val;
      for (unsigned i = 0; i < nbytes; ++i) {
        std::uint64_t a64 = static_cast<std::uint64_t>(addr) + i;
        if (!a20_on && a64 >= kConvMemEnd) {
          a64 &= 0xFFFFFu;
        }
        if (a64 >= kGuestRamBytes) {
          continue;
        }
        const auto a = static_cast<std::uint32_t>(a64);
        const auto b = static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu);
        if (a >= kVramBase && a < kVramEnd) {
          video_.vram_write8(a - kVramBase, b);
        } else if (a >= kEmsFrameBase && a < kEmsFrameEnd) {
          ems_.phys_slot_ptr((a - kEmsFrameBase) >> 14)[a & 0x3FFFu] = b;
        } else if (a >= kBiosRomBase && a < kConvMemEnd) {
          // BIOS ROM write-protected.
        } else {
          guest_ram_[a] = b;
        }
      }
      return 0u;
    }

    std::uint32_t out = 0u;
    for (unsigned i = 0; i < nbytes; ++i) {
      std::uint64_t a64 = static_cast<std::uint64_t>(addr) + i;
      if (!a20_on && a64 >= kConvMemEnd) {
        a64 &= 0xFFFFFu;
      }
      std::uint8_t b = 0xFFu;
      if (a64 < kGuestRamBytes) {
        const auto a = static_cast<std::uint32_t>(a64);
        if (a < kConvRamStart) {
          if (op == X86EMU_MEMIO_R) {
            on_bda_byte_read(a);
          }
          b = guest_ram_[a];
        } else if (a >= kVramBase && a < kVramEnd) {
          b = video_.vram_read8(a - kVramBase);
        } else if (a >= kEmsFrameBase && a < kEmsFrameEnd) {
          b = ems_.phys_slot_ptr((a - kEmsFrameBase) >> 14)[a & 0x3FFFu];
        } else {
          b = guest_ram_[a];
        }
      }
      out |= (static_cast<std::uint32_t>(b) << (i * 8u));
    }
    *val = out;
    return 0u;
  }

  if (op == X86EMU_MEMIO_O) {
    if (nbytes == 1u) [[likely]] {
      port_out8(static_cast<std::uint16_t>(addr),
                static_cast<std::uint8_t>(*val & 0xFFu));
      return 0u;
    }
    const std::uint32_t v = *val;
    for (unsigned i = 0; i < nbytes; ++i) {
      port_out8(static_cast<std::uint16_t>(addr + i),
                static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
    return 0u;
  }

  if (op == X86EMU_MEMIO_I) {
    if (nbytes == 1u) [[likely]] {
      *val = port_in8(static_cast<std::uint16_t>(addr));
      return 0u;
    }
    std::uint32_t out = 0u;
    for (unsigned i = 0; i < nbytes; ++i) {
      const std::uint8_t b = port_in8(static_cast<std::uint16_t>(addr + i));
      out |= (static_cast<std::uint32_t>(b) << (i * 8u));
    }
    *val = out;
    return 0u;
  }

  return default_memio_(emu_, addr, val, type);
}

std::uint8_t X86Machine::port_in8(std::uint16_t port) {
  if (video_.handles_port(port)) {
    return video_.port_in8(port);
  }
  if (audio_.handles_port(port)) {
    return audio_.port_in8(port);
  }
  switch (port) {
    case 0x0020u:
      return pic_isr_;
    case 0x0021u:
      return pic_imr_;
    case 0x0040u: {
      if (pit_ch0_access_mode_ == 1u) {
        const std::uint16_t v =
            pit_ch0_latched_ ? pit_ch0_latched_count_ : current_pit_ch0_count();
        pit_ch0_latched_ = false;
        return static_cast<std::uint8_t>(v & 0xFFu);
      }
      if (pit_ch0_access_mode_ == 2u) {
        const std::uint16_t v =
            pit_ch0_latched_ ? pit_ch0_latched_count_ : current_pit_ch0_count();
        pit_ch0_latched_ = false;
        return static_cast<std::uint8_t>((v >> 8) & 0xFFu);
      }
      if (!pit_ch0_read_msb_) {
        if (!pit_ch0_latched_) {
          pit_ch0_unlatched_snap_ = current_pit_ch0_count();
        }
        pit_ch0_read_msb_ = true;
        const std::uint16_t v =
            pit_ch0_latched_ ? pit_ch0_latched_count_ : pit_ch0_unlatched_snap_;
        return static_cast<std::uint8_t>(v & 0xFFu);
      }
      const std::uint16_t v =
          pit_ch0_latched_ ? pit_ch0_latched_count_ : pit_ch0_unlatched_snap_;
      pit_ch0_read_msb_ = false;
      pit_ch0_latched_ = false;
      return static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    }
    case 0x0060u:
    case 0x0064u:
      return keyboard_.port_in8(port);
    case 0x0201u:  // Gameport / Joystick (no joystick attached)
      return 0xFFu;
    default:
      return 0xFFu;
  }
}

void X86Machine::port_out8(std::uint16_t port, std::uint8_t val) {
  if (video_.handles_port(port)) {
    video_.port_out8(port, val);
    return;
  }
  if (audio_.handles_port(port)) {
    if (port == Mpu401Device::kStatusPort && val == 0x3Fu) {
      try_install_mpu401_pitch_bend_hook();
    }
    // Background RIX/OPL2 and MPU-401 writes inside INT 08h and port 0x61 acks
    // inside INT 09h execute with `pic_isr_ != 0` and must not prevent mainline
    // idle-poll yielding or clobber prior mainline audio activity on EOI.
    audio_.port_out8(port, val, /*count_activity=*/pic_isr_ == 0u);
    return;
  }
  switch (port) {
    case 0x0020u:
      if (val == 0x20u) {
        // Non-specific EOI: clear highest-priority active ISR bit.
        if ((pic_isr_ & 0x01u) != 0u) {
          pic_isr_ &= ~static_cast<std::uint8_t>(0x01u);
        } else if ((pic_isr_ & 0x02u) != 0u) {
          pic_isr_ &= ~static_cast<std::uint8_t>(0x02u);
        } else if ((pic_isr_ & 0x80u) != 0u) {
          pic_isr_ &= ~static_cast<std::uint8_t>(0x80u);
        } else {
          pic_isr_ = 0u;
        }
      } else if ((val & 0xE0u) == 0x60u) {
        // Specific EOI for IRQ (val & 7)
        const std::uint8_t irq = static_cast<std::uint8_t>(val & 0x07u);
        pic_isr_ &= static_cast<std::uint8_t>(~(1u << irq));
      }
      break;
    case 0x0021u:
      pic_imr_ = val;
      break;
    case 0x0040u:
      if (pit_ch0_access_mode_ == 1u) {
        pit_ch0_divisor_ = val;
        update_pit_period();
        pit_tsc_anchor_ = emu_ ? emu_->x86.R_TSC : 0u;
      } else if (pit_ch0_access_mode_ == 2u) {
        pit_ch0_divisor_ = static_cast<std::uint16_t>(val) << 8;
        update_pit_period();
        pit_tsc_anchor_ = emu_ ? emu_->x86.R_TSC : 0u;
      } else if (!pit_ch0_write_msb_) {
        pit_ch0_lo_ = val;
        pit_ch0_write_msb_ = true;
      } else {
        pit_ch0_divisor_ = static_cast<std::uint16_t>(pit_ch0_lo_) |
                           (static_cast<std::uint16_t>(val) << 8);
        pit_ch0_write_msb_ = false;
        update_pit_period();
        pit_tsc_anchor_ = emu_ ? emu_->x86.R_TSC : 0u;
      }
      break;
    case 0x0043u: {
      const std::uint8_t sc = static_cast<std::uint8_t>((val >> 6) & 3u);
      const std::uint8_t rl = static_cast<std::uint8_t>((val >> 4) & 3u);
      if (sc == 0u) {
        if (rl == 0u) {
          if (!pit_ch0_latched_) {
            pit_ch0_latched_ = true;
            pit_ch0_latched_count_ = current_pit_ch0_count();
            pit_ch0_read_msb_ = false;
          }
        } else {
          pit_ch0_access_mode_ = rl;
          pit_ch0_write_msb_ = false;
          pit_ch0_read_msb_ = false;
          pit_ch0_latched_ = false;
        }
      } else if (sc == 2u) {
        audio_.on_pit_control(val);
      }
      break;
    }
    case 0x0060u:
    case 0x0064u:
      keyboard_.port_out8(port, val);
      break;
    default:
      break;
  }
}

int X86Machine::on_interrupt(std::uint8_t num, unsigned type) {
  if ((type & 0xFFu) == INTR_TYPE_FAULT && num != 0x00u) {
    if (trace_enabled()) {
      const std::uint32_t lin =
          util::real_mode_linear(emu_->x86.R_CS, emu_->x86.R_IP);
      std::cerr << "[x86-fault] num=0x" << std::hex << static_cast<int>(num)
                << " type=0x" << type << " CS:IP=" << emu_->x86.R_CS << ":"
                << emu_->x86.R_IP << " SS:SP=" << emu_->x86.R_SS << ":"
                << emu_->x86.R_SP << " DS=" << emu_->x86.R_DS
                << " ES=" << emu_->x86.R_ES << " AX=" << emu_->x86.R_AX
                << " bytes=";
      for (int i = -4; i < 12; ++i) {
        const std::int64_t p = static_cast<std::int64_t>(lin) + i;
        if (p >= 0 && static_cast<std::size_t>(p) < guest_ram_.size()) {
          if (i == 0) std::cerr << "[";
          std::cerr << static_cast<unsigned>(
                           guest_ram_[static_cast<std::size_t>(p)])
                    << " ";
          if (i == 0) std::cerr << "]";
        }
      }
      std::cerr << std::dec << "\n";
    }
    return 1;
  }

  switch (num) {
    case 0x10u: {
      std::uint16_t ax = emu_->x86.R_AX;
      std::uint16_t bx = emu_->x86.R_BX;
      std::uint16_t cx = emu_->x86.R_CX;
      std::uint16_t dx = emu_->x86.R_DX;
      std::uint16_t es = emu_->x86.R_ES;
      std::uint16_t bp = emu_->x86.R_BP;
      const std::uint16_t di = emu_->x86.R_DI;
      video_.handle_int10(ax, bx, cx, dx, es, bp, di, guest_ram_, kBiosRomSeg,
                          kRomFont8x16Off, emu_);
      if ((ax & 0xFF00u) == 0x0000u && (ax & 0x7Fu) == 0x13u) {
        glyph_layer_.reset();
        scan_and_install_pal_hooks();
      }
      emu_->x86.R_AX = ax;
      emu_->x86.R_BX = bx;
      emu_->x86.R_CX = cx;
      emu_->x86.R_DX = dx;
      if (es != emu_->x86.R_ES) {
        x86emu_set_seg_register(emu_, emu_->x86.R_ES_SEL, es);
      }
      emu_->x86.R_BP = bp;
      return 1;
    }

    case 0x11u:
      // CRITICAL: bit 1 = 0 (NO 8087 FPU!) so QuickBASIC 4.5 uses software FP.
      emu_->x86.R_AX = 0x0024u;
      return 1;

    case 0x12u:
      emu_->x86.R_AX = 640u;
      return 1;

    case 0x13u:
      emu_->x86.R_AH = 0x00u;
      emu_->x86.R_EFLG &= ~static_cast<unsigned>(FB_CF);
      return 1;

    case 0x15u:
      if (emu_->x86.R_AH == 0x88u) {
        // Extended memory size above 1 MB: report 0 KB since XMS manages it.
        emu_->x86.R_AX = 0u;
        emu_->x86.R_EFLG &= ~static_cast<unsigned>(FB_CF);
      } else {
        emu_->x86.R_AH = 0x86u;
        emu_->x86.R_EFLG |= FB_CF;
      }
      return 1;

    case 0x16u: {
      bool was_poll = false;
      dos_.handle_int16(emu_, was_poll);
      if (was_poll) {
        record_idle_poll(true);
      } else {
        consecutive_idle_polls_ = 0;
      }
      return 1;
    }

    case 0x1Au:
      if (emu_->x86.R_AH == 0x00u) {
        emu_->x86.R_DX = util::read_le16(guest_ram_.data() + kBdaTimerTicks);
        emu_->x86.R_CX =
            util::read_le16(guest_ram_.data() + kBdaTimerTicks + 2u);
        emu_->x86.R_AL = 0u;
      }
      emu_->x86.R_EFLG &= ~static_cast<unsigned>(FB_CF);
      return 1;

    case 0x20u:
      dos_.handle_int20(emu_);
      return 1;

    case 0x21u: {
      bool was_blocked = false;
      dos_.handle_int21(emu_, &was_blocked);
      if (was_blocked) {
        record_idle_poll(true);
      } else {
        consecutive_idle_polls_ = 0;
      }
      return 1;
    }

    case 0x2Fu: {
      // Multiplex interrupt: XMS (4300h/4310h) and MSCDEX (1500h/150Bh/1510h).
      if (xms_.handle_int2f(emu_)) {
        return 1;
      }
      if (emu_->x86.R_AX == 0x1500u) {
        // MSCDEX installation check -> 0 CD-ROM drives (force OPL2 RIX music)
        emu_->x86.R_BX = 0u;
        return 1;
      }
      if (emu_->x86.R_AX == 0x150Bu) {
        emu_->x86.R_AX = 0u;
        return 1;
      }
      if (emu_->x86.R_AX == 0x1510u) {
        emu_->x86.R_AX = 15u;
        emu_->x86.R_EFLG |= FB_CF;
        return 1;
      }
      return 1;
    }

    case 0x33u: {
      bool was_poll = false;
      mouse_.handle_int33(emu_, was_poll);
      if (was_poll) {
        record_idle_poll(true);
      }
      return 1;
    }

    case 0x67u:
      ems_.handle_int67(emu_);
      return 1;

    case XmsManager::kTrapInt:
      xms_.handle_xms_call(emu_);
      return 1;

    case kTrapBiosInt09:
      handle_bios_int09_trap();
      return 1;

    case kTrapPalBig5Glyph:
      handle_pal_big5_glyph_trap();
      return 1;

    case kTrapPalSaveScreen:
      handle_pal_save_screen_trap();
      return 1;

    case kTrapPalRestoreScreen:
      handle_pal_restore_screen_trap();
      return 1;

    case kTrapPalRleNum:
      handle_pal_rle_num_trap();
      return 1;

    case kTrapPalBattleExp:
      handle_pal_battle_exp_trap();
      return 1;

    case kTrapPalKeyPoll:
      handle_pal_key_poll_trap();
      return 1;

    case kTrapPalMidiPitchBendMsb:
      if (!pal_mpu401_pb_hooked_ || emu_->x86.R_CS != pal_mpu401_drv_seg_) {
        return 0;
      }
      handle_pal_midi_pitch_bend_trap();
      return 1;

    case kTrapPalOverworldFrame:
      if (!pal_overworld_hooked_) {
        return 0;
      }
      handle_pal_overworld_frame_trap();
      return 1;

    // Vector guest-hooked interrupts through guest IVT:
    //   08h (PAL 100 Hz PIT), 09h (PAL direct XT keyboard), 0Fh (SB IRQ 7),
    //   1Ch, 23h, 24h, 34h..3Eh (QuickBASIC software 8087 FPU emulator!)
    default:
      return 0;
  }
}

}  // namespace pal
