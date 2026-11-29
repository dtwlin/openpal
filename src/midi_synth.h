#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "mpu401.h"

struct tsf;

namespace pal {

enum class MusicMode : std::uint8_t {
  Opl = 0,
  Midi = 1,
};

bool parse_music_mode(std::string_view text, MusicMode& out);
const char* music_mode_name(MusicMode mode) noexcept;

struct SoundFontSearchResult {
  std::filesystem::path path;
  std::vector<std::filesystem::path> candidates;
  std::string warning;  // Populated when PAL_SOUNDFONT is set but invalid
  std::string error;    // Populated when an explicit --soundfont path is invalid
};

// Resolves SoundFont 2 (.sf2) candidates in deterministic priority order:
//   1. Explicit `--soundfont <PATH>` (strictly validated; sets `error` on fail)
//   2. `PAL_SOUNDFONT` environment variable (sets `warning` on invalid path)
//   3. `<exe_dir>` (`soundfont.sf2`, `default.sf2`, `gm.sf2`), then
//      `<exe_dir>/soundfonts` (same priority + sorted `*.sf2`), then sorted
//      `<exe_dir>/*.sf2`
//   4. `<game_dir>` / `<game_dir>/soundfonts` (same priority)
//   5. When `allow_system_paths` is true: user data `pal/soundfonts` and
//      (unless `PAL_NO_SYSTEM_SOUNDFONTS` is set) standard Linux system
//      SoundFont locations (`/usr/share/sounds/sf2/...`,
//      `/usr/share/soundfonts/...`).
SoundFontSearchResult resolve_soundfont_path(
    const std::filesystem::path& explicit_path,
    const std::filesystem::path& exe_dir = {},
    const std::filesystem::path& game_dir = {},
    bool allow_system_paths = true);

// Lightweight, deterministic, zero-allocation stereo Schroeder/Freeverb room
// reverb driven by General MIDI CC 91 (Reverb Send).
class StereoRoomReverb {
 public:
  static constexpr float kMaxWetGain = 0.18f;

  explicit StereoRoomReverb(int sample_rate = 44100);

  void set_sample_rate(int sample_rate) noexcept;
  int sample_rate() const noexcept { return sample_rate_; }
  void reset() noexcept;
  void set_send_level(std::uint8_t cc91_val) noexcept;
  float target_wet() const noexcept { return target_wet_; }
  float tail_energy() const noexcept { return tail_energy_; }

  void process_inplace(float* interleaved_lr, std::uint32_t frames) noexcept;

 private:
  static constexpr std::array<std::size_t, 4> kCombLenL = {1116u, 1188u, 1277u,
                                                           1356u};
  static constexpr std::array<std::size_t, 4> kCombLenR = {1139u, 1211u, 1300u,
                                                           1379u};
  static constexpr std::array<std::size_t, 2> kAllpassLenL = {556u, 441u};
  static constexpr std::array<std::size_t, 2> kAllpassLenR = {579u, 464u};
  static constexpr std::size_t kMaxCombLen = 3072u;
  static constexpr std::size_t kMaxAllpassLen = 1344u;

  struct CombLine {
    std::array<float, kMaxCombLen> buf{};
    std::size_t len = kCombLenL[0];
    std::size_t pos = 0u;
    float filter_store = 0.0f;
  };

  struct AllpassLine {
    std::array<float, kMaxAllpassLen> buf{};
    std::size_t len = kAllpassLenL[0];
    std::size_t pos = 0u;
  };

  static float step_comb(CombLine& c, float input, float feedback,
                         float damp) noexcept;
  static float step_allpass(AllpassLine& a, float input) noexcept;

  std::array<CombLine, 4> comb_l_{};
  std::array<CombLine, 4> comb_r_{};
  std::array<AllpassLine, 2> allpass_l_{};
  std::array<AllpassLine, 2> allpass_r_{};
  int sample_rate_ = 44100;
  float wet_slew_ = 0.002f;
  float energy_decay_ = 0.9995f;
  float target_wet_ = 0.0f;
  float cur_wet_ = 0.0f;
  float tail_energy_ = 0.0f;
};

// Cross-platform SoundFont 2 (.sf2) General MIDI synthesizer backed by
// TinySoundFont (`pal_tsf`) + StereoRoomReverb, mixed sample-accurately into
// MixedAudio's 44.1 kHz stereo ring buffer.
class TsfMidiSynth final : public MidiEventSink {
 public:
  static constexpr std::size_t kMaxSoundFontBytes = 512u * 1024u * 1024u;
  static constexpr int kDefaultMaxVoices = 128;

  ~TsfMidiSynth() override;

  TsfMidiSynth(const TsfMidiSynth&) = delete;
  TsfMidiSynth& operator=(const TsfMidiSynth&) = delete;

  static std::unique_ptr<TsfMidiSynth> create_from_file(
      const std::filesystem::path& sf2_path, int sample_rate = 44100,
      std::string* out_error = nullptr);

  static std::unique_ptr<TsfMidiSynth> create_from_memory(
      std::span<const std::uint8_t> sf2_bytes, int sample_rate = 44100,
      std::string* out_error = nullptr);

  void note_on(std::uint8_t ch, std::uint8_t key, std::uint8_t vel) override;
  void note_off(std::uint8_t ch, std::uint8_t key, std::uint8_t vel) override;
  void poly_pressure(std::uint8_t ch, std::uint8_t key,
                     std::uint8_t val) override;
  void control_change(std::uint8_t ch, std::uint8_t cc,
                      std::uint8_t val) override;
  void program_change(std::uint8_t ch, std::uint8_t prog) override;
  void channel_pressure(std::uint8_t ch, std::uint8_t val) override;
  void pitch_bend(std::uint8_t ch, std::uint16_t value14) override;
  void gm_reset() override;
  void all_sound_off() override;

  void set_volume_percent(int percent) noexcept override;
  void set_realtime_output_enabled(bool enabled) noexcept override;
  bool renders_to_mixer() const noexcept override { return true; }
  void render_stereo_f32(float* interleaved_lr,
                         std::uint32_t frames) override;
  std::string_view backend_name() const noexcept override {
    return "TinySoundFont";
  }

  int preset_count() const noexcept;
  int channel_preset_bank(std::uint8_t ch) const noexcept;
  std::uint8_t channel_reverb_send(std::uint8_t ch) const noexcept {
    return (ch < 16u) ? reverb_send_[ch] : 0u;
  }

 private:
  explicit TsfMidiSynth(tsf* handle, int sample_rate);
  void update_reverb_target() noexcept;

  tsf* tsf_ = nullptr;
  int sample_rate_ = 44100;
  std::array<std::uint8_t, 16> reverb_send_{};
  std::array<bool, 16> channel_active_{};
  std::array<bool, 16> reverb_configured_{};
  StereoRoomReverb reverb_;
};

// Optional Windows 11 zero-SoundFont fallback using inbox `winmm.dll`
// (`MIDI_MAPPER`). Returns nullptr on non-Windows platforms or if no WinMM
// MIDI output device is available.
std::unique_ptr<MidiEventSink> try_create_winmm_midi_synth();

}  // namespace pal
