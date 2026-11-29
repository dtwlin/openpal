#include "midi_synth.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <mutex>
#include <utility>
#include <vector>

#define TSF_NO_STDIO
#include "tsf.h"

#include "util/string_util.h"
#include "util/win32_platform.h"

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#endif

namespace pal {
namespace {

inline float flush_denorm(float v) noexcept {
  return (!std::isfinite(v) || std::fabs(v) < 1e-18f) ? 0.0f : v;
}

bool is_valid_sf2_candidate(const std::filesystem::path& p) noexcept {
  if (p.empty()) {
    return false;
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(p, ec) || ec) {
    return false;
  }
  const auto sz = std::filesystem::file_size(p, ec);
  return !ec && sz > 0u && sz <= TsfMidiSynth::kMaxSoundFontBytes;
}

constexpr std::array<std::string_view, 3> kPreferredSf2Names = {
    "SOUNDFONT.SF2",
    "DEFAULT.SF2",
    "GM.SF2",
};

struct Sf2Entry {
  std::string upper;
  std::string orig_name;
  std::filesystem::path path;
};

void sort_sf2_entries(std::vector<Sf2Entry>& entries) {
  std::sort(entries.begin(), entries.end(),
            [](const Sf2Entry& a, const Sf2Entry& b) {
              if (a.upper != b.upper) {
                return a.upper < b.upper;
              }
              return a.orig_name < b.orig_name;
            });
}

template <typename EmitFn>
void emit_ordered_sf2_entries(const std::vector<Sf2Entry>& entries,
                              EmitFn&& emit) {
  for (std::string_view pref : kPreferredSf2Names) {
    for (const Sf2Entry& e : entries) {
      if (e.upper == pref) {
        emit(e.path);
      }
    }
  }
  for (const Sf2Entry& e : entries) {
    if (e.upper != kPreferredSf2Names[0] && e.upper != kPreferredSf2Names[1] &&
        e.upper != kPreferredSf2Names[2]) {
      emit(e.path);
    }
  }
}

template <typename EmitFn>
void collect_sf2_in_dir(const std::filesystem::path& dir, EmitFn&& emit) {
  if (dir.empty()) {
    return;
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    return;
  }

  std::vector<Sf2Entry> entries;
  for (const auto& ent : std::filesystem::directory_iterator(dir, ec)) {
    if (ec) {
      break;
    }
    const std::filesystem::path p = ent.path();
    if (!is_valid_sf2_candidate(p)) {
      continue;
    }
    std::string fname_utf8 = util::path_to_utf8(p.filename());
    std::string upper = util::ascii_upper(fname_utf8);
    if (upper.size() >= 4u && upper.ends_with(".SF2")) {
      entries.push_back(
          Sf2Entry{std::move(upper), std::move(fname_utf8), p});
    }
  }
  if (entries.empty()) {
    return;
  }
  sort_sf2_entries(entries);
  emit_ordered_sf2_entries(entries, emit);
}

template <typename EmitFn>
void collect_bundle_root(const std::filesystem::path& root, EmitFn&& emit) {
  if (root.empty()) {
    return;
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec) || ec) {
    return;
  }

  std::vector<Sf2Entry> direct_sf2;
  std::vector<std::pair<int, std::filesystem::path>> soundfont_dirs;
  for (const auto& ent : std::filesystem::directory_iterator(root, ec)) {
    if (ec) {
      break;
    }
    const std::filesystem::path p = ent.path();
    std::string fname_utf8 = util::path_to_utf8(p.filename());
    std::string upper = util::ascii_upper(fname_utf8);
    std::error_code dir_ec;
    if (upper == "SOUNDFONTS" && std::filesystem::is_directory(p, dir_ec) &&
        !dir_ec) {
      const int rank =
          (fname_utf8 == "soundfonts") ? 0 : (fname_utf8 == "SOUNDFONTS" ? 1 : 2);
      soundfont_dirs.emplace_back(rank, p);
      continue;
    }
    if (upper.size() >= 4u && upper.ends_with(".SF2") &&
        is_valid_sf2_candidate(p)) {
      direct_sf2.push_back(
          Sf2Entry{std::move(upper), std::move(fname_utf8), p});
    }
  }

  sort_sf2_entries(direct_sf2);
  std::sort(soundfont_dirs.begin(), soundfont_dirs.end(),
            [](const auto& a, const auto& b) {
              if (a.first != b.first) {
                return a.first < b.first;
              }
              return util::path_to_utf8(a.second.filename()) <
                     util::path_to_utf8(b.second.filename());
            });

  // 1. Direct preferred names in `<root>` (`soundfont.sf2`, `default.sf2`,
  //    `gm.sf2`, case-insensitive)
  for (std::string_view pref : kPreferredSf2Names) {
    for (const Sf2Entry& e : direct_sf2) {
      if (e.upper == pref) {
        emit(e.path);
      }
    }
  }
  // 2. `<root>/soundfonts/*.sf2` (preferred names first, then sorted `*.sf2`)
  for (const auto& [rank, sub_dir] : soundfont_dirs) {
    (void)rank;
    collect_sf2_in_dir(sub_dir, emit);
  }
  // 3. Remaining sorted `<root>/*.sf2`
  for (const Sf2Entry& e : direct_sf2) {
    if (e.upper != kPreferredSf2Names[0] && e.upper != kPreferredSf2Names[1] &&
        e.upper != kPreferredSf2Names[2]) {
      emit(e.path);
    }
  }
}

struct IfstreamTsfCtx {
  std::ifstream* ifs = nullptr;
  std::uint64_t remaining = 0u;
};

int tsf_ifstream_read(void* data, void* ptr, unsigned int size) {
  auto* ctx = static_cast<IfstreamTsfCtx*>(data);
  if (ctx == nullptr || ctx->ifs == nullptr || size == 0u ||
      size > ctx->remaining || size > 0x7FFFFFFFu) {
    return 0;
  }
  if (!ctx->ifs->read(static_cast<char*>(ptr),
                      static_cast<std::streamsize>(size))) {
    return 0;
  }
  ctx->remaining -= size;
  return static_cast<int>(size);
}

int tsf_ifstream_skip(void* data, unsigned int count) {
  auto* ctx = static_cast<IfstreamTsfCtx*>(data);
  if (ctx == nullptr || ctx->ifs == nullptr || count > ctx->remaining) {
    return 0;
  }
  if (count == 0u) {
    return 1;
  }
  ctx->ifs->seekg(static_cast<std::streamoff>(count), std::ios::cur);
  if (!(*ctx->ifs)) {
    return 0;
  }
  ctx->remaining -= count;
  return 1;
}

#ifdef _WIN32
class WinMmMidiSynth final : public MidiEventSink {
 public:
  explicit WinMmMidiSynth(HMIDIOUT hmo) noexcept : hmo_(hmo) {
    reset_shadow_state_locked();
    gm_reset();
  }

  ~WinMmMidiSynth() override {
    std::lock_guard<std::mutex> lock(mu_);
    if (hmo_ != nullptr) {
      midiOutReset(hmo_);
      midiOutClose(hmo_);
      hmo_ = nullptr;
    }
  }

  void note_on(std::uint8_t ch, std::uint8_t key, std::uint8_t vel) override {
    if (ch >= 16u) return;
    std::lock_guard<std::mutex> lock(mu_);
    send_short_locked(static_cast<std::uint8_t>(0x90u | ch), key & 0x7Fu,
                      vel & 0x7Fu);
  }

  void note_off(std::uint8_t ch, std::uint8_t key, std::uint8_t vel) override {
    if (ch >= 16u) return;
    std::lock_guard<std::mutex> lock(mu_);
    send_short_locked(static_cast<std::uint8_t>(0x80u | ch), key & 0x7Fu,
                      vel & 0x7Fu);
  }

  void poly_pressure(std::uint8_t ch, std::uint8_t key,
                     std::uint8_t val) override {
    if (ch >= 16u) return;
    std::lock_guard<std::mutex> lock(mu_);
    send_short_locked(static_cast<std::uint8_t>(0xA0u | ch), key & 0x7Fu,
                      val & 0x7Fu);
  }

  void control_change(std::uint8_t ch, std::uint8_t cc,
                      std::uint8_t val) override {
    if (ch >= 16u) return;
    std::lock_guard<std::mutex> lock(mu_);
    const std::uint8_t c7 = cc & 0x7Fu;
    std::uint8_t v7 = val & 0x7Fu;
    if (ch == 9u && (c7 == 0u || c7 == 32u)) {
      return;
    }
    switch (c7) {
      case 0u:
        ch_bank_msb_[ch] = v7;
        ch_has_bank_msb_[ch] = true;
        break;
      case 32u:
        ch_bank_lsb_[ch] = v7;
        ch_has_bank_lsb_[ch] = true;
        break;
      case 7u:
        raw_ch_vol_[ch] = v7;
        v7 = scale_vol_locked(v7);
        break;
      case 10u:
        ch_pan_[ch] = v7;
        break;
      case 11u:
        ch_expr_[ch] = v7;
        break;
      case 64u:
        ch_sustain_[ch] = v7;
        break;
      case 91u:
        ch_reverb_[ch] = v7;
        break;
      case 93u:
        ch_chorus_[ch] = v7;
        break;
      case 121u:
        // MMA RP-015: reset Expression, Sustain, and Pitch Bend while
        // preserving Volume (CC 7), Pan (CC 10), Reverb (CC 91), and Bank.
        ch_expr_[ch] = 127u;
        ch_sustain_[ch] = 0u;
        ch_pitch_bend_[ch] = 8192u;
        break;
      default:
        break;
    }
    send_short_locked(static_cast<std::uint8_t>(0xB0u | ch), c7, v7);
    if (c7 == 121u) {
      send_short_locked(static_cast<std::uint8_t>(0xB0u | ch), 7u,
                        scale_vol_locked(raw_ch_vol_[ch]));
    }
  }

  void program_change(std::uint8_t ch, std::uint8_t prog) override {
    if (ch >= 16u) return;
    std::lock_guard<std::mutex> lock(mu_);
    ch_prog_[ch] = prog & 0x7Fu;
    send_short_locked(static_cast<std::uint8_t>(0xC0u | ch), ch_prog_[ch], 0u);
  }

  void channel_pressure(std::uint8_t ch, std::uint8_t val) override {
    if (ch >= 16u) return;
    std::lock_guard<std::mutex> lock(mu_);
    send_short_locked(static_cast<std::uint8_t>(0xD0u | ch), val & 0x7Fu, 0u);
  }

  void pitch_bend(std::uint8_t ch, std::uint16_t value14) override {
    if (ch >= 16u) return;
    std::lock_guard<std::mutex> lock(mu_);
    const std::uint16_t clamped = std::min<std::uint16_t>(value14, 16383u);
    ch_pitch_bend_[ch] = clamped;
    send_short_locked(static_cast<std::uint8_t>(0xE0u | ch),
                      static_cast<std::uint8_t>(clamped & 0x7Fu),
                      static_cast<std::uint8_t>((clamped >> 7) & 0x7Fu));
  }

  void gm_reset() override {
    std::lock_guard<std::mutex> lock(mu_);
    reset_shadow_state_locked();
    if (hmo_ == nullptr || !realtime_enabled_) {
      pending_gm_reset_ = true;
      return;
    }
    pending_gm_reset_ = false;
    send_gm_reset_sysex_locked();
    apply_all_channel_volumes_locked();
  }

  void all_sound_off() override {
    std::lock_guard<std::mutex> lock(mu_);
    ch_sustain_.fill(0u);
    if (hmo_ != nullptr) {
      midiOutReset(hmo_);
    }
  }

  void set_volume_percent(int percent) noexcept override {
    std::lock_guard<std::mutex> lock(mu_);
    const int clamped = std::clamp(percent, 0, 100);
    if (clamped == vol_pct_) {
      return;
    }
    vol_pct_ = clamped;
    if (hmo_ != nullptr && realtime_enabled_) {
      apply_all_channel_volumes_locked();
    }
  }

  void set_realtime_output_enabled(bool enabled) noexcept override {
    std::lock_guard<std::mutex> lock(mu_);
    if (enabled == realtime_enabled_) {
      return;
    }
    realtime_enabled_ = enabled;
    if (hmo_ != nullptr) {
      if (!enabled) {
        midiOutReset(hmo_);
      } else {
        if (pending_gm_reset_) {
          pending_gm_reset_ = false;
          send_gm_reset_sysex_locked();
        }
        replay_shadow_state_locked();
      }
    }
  }

  bool renders_to_mixer() const noexcept override { return false; }

  void render_stereo_f32(float* interleaved_lr,
                         std::uint32_t frames) override {
    if (interleaved_lr != nullptr && frames > 0u) {
      std::fill_n(interleaved_lr, static_cast<std::size_t>(frames) * 2u, 0.0f);
    }
  }

  std::string_view backend_name() const noexcept override { return "WinMM"; }

 private:
  void reset_shadow_state_locked() noexcept {
    raw_ch_vol_.fill(100u);
    ch_expr_.fill(127u);
    ch_pan_.fill(64u);
    ch_reverb_.fill(40u);
    ch_chorus_.fill(0u);
    ch_sustain_.fill(0u);
    ch_bank_msb_.fill(0u);
    ch_bank_lsb_.fill(0u);
    ch_has_bank_msb_.fill(false);
    ch_has_bank_lsb_.fill(false);
    ch_prog_.fill(0u);
    ch_pitch_bend_.fill(8192u);
  }

  void send_gm_reset_sysex_locked() noexcept {
    if (hmo_ == nullptr || !realtime_enabled_) {
      return;
    }
    midiOutReset(hmo_);
    std::array<char, 6> gm_on = {
        static_cast<char>(0xF0), static_cast<char>(0x7E),
        static_cast<char>(0x7F), static_cast<char>(0x09),
        static_cast<char>(0x01), static_cast<char>(0xF7),
    };
    MIDIHDR hdr{};
    hdr.lpData = gm_on.data();
    hdr.dwBufferLength = static_cast<DWORD>(gm_on.size());
    hdr.dwBytesRecorded = hdr.dwBufferLength;
    if (midiOutPrepareHeader(hmo_, &hdr, sizeof(hdr)) == MMSYSERR_NOERROR) {
      if (midiOutLongMsg(hmo_, &hdr, sizeof(hdr)) == MMSYSERR_NOERROR) {
        for (int wait_ms = 0;
             wait_ms < 50 && (hdr.dwFlags & MHDR_DONE) == 0u; ++wait_ms) {
          Sleep(1);
        }
        if ((hdr.dwFlags & MHDR_DONE) == 0u) {
          midiOutReset(hmo_);
        }
      }
      midiOutUnprepareHeader(hmo_, &hdr, sizeof(hdr));
    }
  }

  void replay_shadow_state_locked() noexcept {
    for (std::uint8_t ch = 0u; ch < 16u; ++ch) {
      const auto b0 = static_cast<std::uint8_t>(0xB0u | ch);
      if (ch != 9u) {
        if (ch_has_bank_msb_[ch]) {
          send_short_locked(b0, 0u, ch_bank_msb_[ch]);
        }
        if (ch_has_bank_lsb_[ch]) {
          send_short_locked(b0, 32u, ch_bank_lsb_[ch]);
        }
      }
      send_short_locked(static_cast<std::uint8_t>(0xC0u | ch), ch_prog_[ch],
                        0u);
      send_short_locked(b0, 7u, scale_vol_locked(raw_ch_vol_[ch]));
      send_short_locked(b0, 11u, ch_expr_[ch]);
      send_short_locked(b0, 10u, ch_pan_[ch]);
      send_short_locked(b0, 91u, ch_reverb_[ch]);
      send_short_locked(b0, 93u, ch_chorus_[ch]);
      send_short_locked(b0, 64u, ch_sustain_[ch]);
      const std::uint16_t pb = ch_pitch_bend_[ch];
      send_short_locked(static_cast<std::uint8_t>(0xE0u | ch),
                        static_cast<std::uint8_t>(pb & 0x7Fu),
                        static_cast<std::uint8_t>((pb >> 7) & 0x7Fu));
    }
  }

  std::uint8_t scale_vol_locked(std::uint8_t raw) const noexcept {
    if (vol_pct_ <= 0 || raw == 0u) {
      return 0u;
    }
    if (vol_pct_ >= 100) {
      return std::min<std::uint8_t>(raw, 127u);
    }
    // GM / DLS2 `gm.dls` applies a quadratic `(cc7 / 127)^2` amplitude curve;
    // scaling CC 7 by sqrt(vol_pct / 100) matches MixedAudio's linear amplitude
    // `--music-vol`.
    const double gain = std::sqrt(static_cast<double>(vol_pct_) / 100.0);
    const int scaled =
        static_cast<int>(std::lround(static_cast<double>(raw) * gain));
    return static_cast<std::uint8_t>(std::clamp(scaled, 0, 127));
  }

  void send_short_locked(std::uint8_t status, std::uint8_t d1,
                         std::uint8_t d2) noexcept {
    if (hmo_ == nullptr || !realtime_enabled_) {
      return;
    }
    const DWORD msg = static_cast<DWORD>(status) |
                      (static_cast<DWORD>(d1) << 8) |
                      (static_cast<DWORD>(d2) << 16);
    midiOutShortMsg(hmo_, msg);
  }

  void apply_all_channel_volumes_locked() noexcept {
    for (std::uint8_t ch = 0u; ch < 16u; ++ch) {
      send_short_locked(static_cast<std::uint8_t>(0xB0u | ch), 7u,
                        scale_vol_locked(raw_ch_vol_[ch]));
    }
  }

  std::mutex mu_;
  HMIDIOUT hmo_ = nullptr;
  std::array<std::uint8_t, 16> raw_ch_vol_{};
  std::array<std::uint8_t, 16> ch_expr_{};
  std::array<std::uint8_t, 16> ch_pan_{};
  std::array<std::uint8_t, 16> ch_reverb_{};
  std::array<std::uint8_t, 16> ch_chorus_{};
  std::array<std::uint8_t, 16> ch_sustain_{};
  std::array<std::uint8_t, 16> ch_bank_msb_{};
  std::array<std::uint8_t, 16> ch_bank_lsb_{};
  std::array<bool, 16> ch_has_bank_msb_{};
  std::array<bool, 16> ch_has_bank_lsb_{};
  std::array<std::uint8_t, 16> ch_prog_{};
  std::array<std::uint16_t, 16> ch_pitch_bend_{};
  int vol_pct_ = 100;
  bool realtime_enabled_ = true;
  bool pending_gm_reset_ = false;
};
#endif

}  // namespace

bool parse_music_mode(std::string_view text, MusicMode& out) {
  const std::string lower = util::ascii_lower(text);
  if (lower == "opl" || lower == "opl2" || lower == "fm" || lower == "rix") {
    out = MusicMode::Opl;
    return true;
  }
  if (lower == "midi" || lower == "gm" || lower == "mpu401") {
    out = MusicMode::Midi;
    return true;
  }
  return false;
}

const char* music_mode_name(MusicMode mode) noexcept {
  return (mode == MusicMode::Midi) ? "midi" : "opl";
}

SoundFontSearchResult resolve_soundfont_path(
    const std::filesystem::path& explicit_path,
    const std::filesystem::path& exe_dir,
    const std::filesystem::path& game_dir,
    bool allow_system_paths) {
  SoundFontSearchResult res;
  if (!explicit_path.empty()) {
    if (!is_valid_sf2_candidate(explicit_path)) {
      res.error = "SoundFont (.sf2) file not found or invalid: " +
                  util::path_to_utf8(explicit_path);
      return res;
    }
    res.path = explicit_path;
    res.candidates.push_back(explicit_path);
    return res;
  }

  auto add_candidate = [&](const std::filesystem::path& cand) {
    if (!is_valid_sf2_candidate(cand)) {
      return;
    }
    for (const auto& existing : res.candidates) {
      if (existing == cand) {
        return;
      }
      std::error_code eq_ec;
      if (std::filesystem::equivalent(existing, cand, eq_ec) && !eq_ec) {
        return;
      }
    }
    res.candidates.push_back(cand);
  };

  if (auto env_sf = win32_platform::get_env_path("PAL_SOUNDFONT");
      env_sf && !env_sf->empty()) {
    if (is_valid_sf2_candidate(*env_sf)) {
      add_candidate(*env_sf);
    } else {
      res.warning = "PAL_SOUNDFONT file not found or invalid: " +
                    util::path_to_utf8(*env_sf);
    }
  }

  collect_bundle_root(exe_dir, add_candidate);
  collect_bundle_root(game_dir, add_candidate);

  if (allow_system_paths) {
#ifdef _WIN32
    const auto user_profile = win32_platform::get_env_path("USERPROFILE");
    if (auto local_appdata = win32_platform::get_env_path("LOCALAPPDATA");
        local_appdata && !local_appdata->empty()) {
      collect_sf2_in_dir(*local_appdata / "PAL" / "soundfonts", add_candidate);
    } else if (user_profile && !user_profile->empty()) {
      collect_sf2_in_dir(
          *user_profile / "AppData" / "Local" / "PAL" / "soundfonts",
          add_candidate);
    }
    if (auto appdata = win32_platform::get_env_path("APPDATA");
        appdata && !appdata->empty()) {
      collect_sf2_in_dir(*appdata / "PAL" / "soundfonts", add_candidate);
    } else if (user_profile && !user_profile->empty()) {
      collect_sf2_in_dir(
          *user_profile / "AppData" / "Roaming" / "PAL" / "soundfonts",
          add_candidate);
    }
#else
    if (auto xdg = win32_platform::get_env_path("XDG_DATA_HOME");
        xdg && !xdg->empty() && xdg->is_absolute()) {
      collect_sf2_in_dir(*xdg / "pal" / "soundfonts", add_candidate);
    } else if (auto home = win32_platform::get_env_path("HOME");
               home && !home->empty()) {
      collect_sf2_in_dir(*home / ".local" / "share" / "pal" / "soundfonts",
                         add_candidate);
    }

    bool skip_host_system_sf2 = false;
    if (auto no_sys =
            win32_platform::get_env_path("PAL_NO_SYSTEM_SOUNDFONTS");
        no_sys && !no_sys->empty() && util::path_to_utf8(*no_sys) != "0") {
      skip_host_system_sf2 = true;
    }
    if (!skip_host_system_sf2) {
      static constexpr std::array<std::string_view, 7> kLinuxSystemSf2Paths = {
          "/usr/share/sounds/sf2/default-GM.sf2",
          "/usr/share/sounds/sf2/FluidR3_GM.sf2",
          "/usr/share/sounds/sf2/GeneralUser_GS.sf2",
          "/usr/share/sounds/sf2/TimGM6mb.sf2",
          "/usr/share/soundfonts/default.sf2",
          "/usr/share/soundfonts/FluidR3_GM.sf2",
          "/usr/share/soundfonts/freepats-general-midi.sf2",
      };
      for (std::string_view sys_p : kLinuxSystemSf2Paths) {
        add_candidate(std::filesystem::path(sys_p));
      }
    }
#endif
  }

  if (!res.candidates.empty()) {
    res.path = res.candidates.front();
  }
  return res;
}

StereoRoomReverb::StereoRoomReverb(int sample_rate) {
  set_send_level(40u);
  set_sample_rate(sample_rate);
}

void StereoRoomReverb::set_sample_rate(int sample_rate) noexcept {
  const int clamped_sr = std::clamp(sample_rate, 8000, 96000);
  sample_rate_ = clamped_sr;
  auto scale_len = [clamped_sr](std::size_t base_len,
                                std::size_t max_len) noexcept {
    const auto scaled =
        (static_cast<std::uint64_t>(base_len) *
             static_cast<std::uint64_t>(clamped_sr) +
         22050u) /
        44100u;
    return static_cast<std::size_t>(
        std::clamp<std::uint64_t>(scaled, 16u, max_len));
  };
  for (std::size_t i = 0u; i < 4u; ++i) {
    comb_l_[i].len = scale_len(kCombLenL[i], kMaxCombLen);
    comb_r_[i].len = scale_len(kCombLenR[i], kMaxCombLen);
  }
  for (std::size_t i = 0u; i < 2u; ++i) {
    allpass_l_[i].len = scale_len(kAllpassLenL[i], kMaxAllpassLen);
    allpass_r_[i].len = scale_len(kAllpassLenR[i], kMaxAllpassLen);
  }
  if (clamped_sr == 44100) {
    wet_slew_ = 0.002f;
    energy_decay_ = 0.9995f;
  } else {
    const float ratio = 44100.0f / static_cast<float>(clamped_sr);
    wet_slew_ = std::clamp(1.0f - std::pow(1.0f - 0.002f, ratio), 1e-5f, 0.05f);
    energy_decay_ = std::clamp(std::pow(0.9995f, ratio), 0.99f, 0.99995f);
  }
  reset();
}

void StereoRoomReverb::reset() noexcept {
  for (auto& c : comb_l_) {
    c.buf.fill(0.0f);
    c.pos = 0u;
    c.filter_store = 0.0f;
  }
  for (auto& c : comb_r_) {
    c.buf.fill(0.0f);
    c.pos = 0u;
    c.filter_store = 0.0f;
  }
  for (auto& a : allpass_l_) {
    a.buf.fill(0.0f);
    a.pos = 0u;
  }
  for (auto& a : allpass_r_) {
    a.buf.fill(0.0f);
    a.pos = 0u;
  }
  tail_energy_ = 0.0f;
  cur_wet_ = target_wet_;
}

void StereoRoomReverb::set_send_level(std::uint8_t cc91_val) noexcept {
  const float norm =
      static_cast<float>(std::min<std::uint8_t>(cc91_val, 127u)) / 127.0f;
  target_wet_ = norm * kMaxWetGain;
}

float StereoRoomReverb::step_comb(CombLine& c, float input, float feedback,
                                  float damp) noexcept {
  const float output = c.buf[c.pos];
  c.filter_store =
      flush_denorm(output * (1.0f - damp) + c.filter_store * damp);
  c.buf[c.pos] = flush_denorm(input + c.filter_store * feedback);
  if (++c.pos >= c.len) {
    c.pos = 0u;
  }
  return output;
}

float StereoRoomReverb::step_allpass(AllpassLine& a, float input) noexcept {
  static constexpr float kAllpassFeedback = 0.5f;
  const float buf_out = a.buf[a.pos];
  const float output = buf_out - input;
  a.buf[a.pos] = flush_denorm(input + buf_out * kAllpassFeedback);
  if (++a.pos >= a.len) {
    a.pos = 0u;
  }
  return output;
}

void StereoRoomReverb::process_inplace(float* interleaved_lr,
                                       std::uint32_t frames) noexcept {
  if (interleaved_lr == nullptr || frames == 0u) {
    return;
  }
  if (target_wet_ <= 1e-6f && cur_wet_ <= 1e-6f) {
    for (std::size_t idx = 0u, n = static_cast<std::size_t>(frames) * 2u;
         idx < n; ++idx) {
      if (!std::isfinite(interleaved_lr[idx])) {
        interleaved_lr[idx] = 0.0f;
      }
    }
    if (tail_energy_ > 0.0f) {
      reset();
    }
    return;
  }

  static constexpr float kFeedback = 0.78f;
  static constexpr float kDamp = 0.32f;
  static constexpr float kInputGain = 0.030f;
  const float wet_slew = wet_slew_;
  const float energy_decay = energy_decay_;

  float energy = tail_energy_;
  for (std::uint32_t i = 0u; i < frames; ++i) {
    cur_wet_ += (target_wet_ - cur_wet_) * wet_slew;
    const float raw_l = interleaved_lr[i * 2u + 0u];
    const float raw_r = interleaved_lr[i * 2u + 1u];
    const float dry_l = std::isfinite(raw_l) ? raw_l : 0.0f;
    const float dry_r = std::isfinite(raw_r) ? raw_r : 0.0f;
    const float mono_in = (dry_l + dry_r) * kInputGain;

    float wet_l = 0.0f;
    float wet_r = 0.0f;
    for (std::size_t k = 0u; k < 4u; ++k) {
      wet_l += step_comb(comb_l_[k], mono_in, kFeedback, kDamp);
      wet_r += step_comb(comb_r_[k], mono_in, kFeedback, kDamp);
    }
    for (std::size_t k = 0u; k < 2u; ++k) {
      wet_l = step_allpass(allpass_l_[k], wet_l);
      wet_r = step_allpass(allpass_r_[k], wet_r);
    }

    const float abs_wet = std::max(std::fabs(wet_l), std::fabs(wet_r));
    energy = flush_denorm(std::max(abs_wet, energy * energy_decay));

    interleaved_lr[i * 2u + 0u] = dry_l + wet_l * cur_wet_;
    interleaved_lr[i * 2u + 1u] = dry_r + wet_r * cur_wet_;
  }
  tail_energy_ = energy;
  if (std::fabs(cur_wet_ - target_wet_) < 1e-6f) {
    cur_wet_ = target_wet_;
  }
  if (target_wet_ <= 1e-6f && cur_wet_ <= 1e-6f && tail_energy_ > 0.0f) {
    reset();
  }
}

TsfMidiSynth::TsfMidiSynth(tsf* handle, int sample_rate)
    : tsf_(handle),
      sample_rate_(std::clamp(sample_rate, 8000, 96000)),
      reverb_(sample_rate_) {
  tsf_set_output(tsf_, TSF_STEREO_INTERLEAVED, sample_rate_, -2.0f);
  tsf_set_max_voices(tsf_, kDefaultMaxVoices);
  gm_reset();
}

TsfMidiSynth::~TsfMidiSynth() {
  if (tsf_ != nullptr) {
    tsf_close(tsf_);
    tsf_ = nullptr;
  }
}

std::unique_ptr<TsfMidiSynth> TsfMidiSynth::create_from_memory(
    std::span<const std::uint8_t> sf2_bytes, int sample_rate,
    std::string* out_error) {
  if (sf2_bytes.empty() || sf2_bytes.size() > kMaxSoundFontBytes) {
    if (out_error != nullptr) {
      *out_error = "SoundFont buffer is empty or exceeds 512 MB.";
    }
    return nullptr;
  }
  tsf* handle =
      tsf_load_memory(sf2_bytes.data(), static_cast<int>(sf2_bytes.size()));
  if (handle == nullptr) {
    if (out_error != nullptr) {
      *out_error = "Invalid or unsupported SoundFont 2 (.sf2) archive.";
    }
    return nullptr;
  }
  return std::unique_ptr<TsfMidiSynth>(new TsfMidiSynth(handle, sample_rate));
}

std::unique_ptr<TsfMidiSynth> TsfMidiSynth::create_from_file(
    const std::filesystem::path& sf2_path, int sample_rate,
    std::string* out_error) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(sf2_path, ec) || ec) {
    if (out_error != nullptr) {
      *out_error = "SoundFont file does not exist: " +
                   util::path_to_utf8(sf2_path);
    }
    return nullptr;
  }
  const auto fsize = std::filesystem::file_size(sf2_path, ec);
  if (ec || fsize == 0u || fsize > kMaxSoundFontBytes) {
    if (out_error != nullptr) {
      *out_error = "SoundFont file is empty or exceeds 512 MB: " +
                   util::path_to_utf8(sf2_path);
    }
    return nullptr;
  }

  std::ifstream ifs(sf2_path, std::ios::binary);
  if (!ifs) {
    if (out_error != nullptr) {
      *out_error =
          "Failed to open SoundFont file: " + util::path_to_utf8(sf2_path);
    }
    return nullptr;
  }

  IfstreamTsfCtx ctx{&ifs, static_cast<std::uint64_t>(fsize)};
  tsf_stream stream{};
  stream.data = &ctx;
  stream.read = &tsf_ifstream_read;
  stream.skip = &tsf_ifstream_skip;
  tsf* handle = tsf_load(&stream);
  if (handle == nullptr) {
    if (out_error != nullptr) {
      *out_error = "Invalid or unsupported SoundFont 2 (.sf2) archive: " +
                   util::path_to_utf8(sf2_path);
    }
    return nullptr;
  }
  return std::unique_ptr<TsfMidiSynth>(new TsfMidiSynth(handle, sample_rate));
}

void TsfMidiSynth::update_reverb_target() noexcept {
  int sum = 0;
  int count = 0;
  std::uint8_t peak = 0u;
  for (std::size_t ch = 0u; ch < 16u; ++ch) {
    if (channel_active_[ch]) {
      sum += reverb_send_[ch];
      peak = std::max(peak, reverb_send_[ch]);
      ++count;
    }
  }
  if (count == 0) {
    for (std::size_t ch = 0u; ch < 16u; ++ch) {
      if (reverb_configured_[ch]) {
        sum += reverb_send_[ch];
        peak = std::max(peak, reverb_send_[ch]);
        ++count;
      }
    }
  }
  if (count == 0) {
    reverb_.set_send_level(40u);
    return;
  }
  const int avg = (sum + count / 2) / count;
  const auto blended =
      static_cast<std::uint8_t>(std::clamp((avg + static_cast<int>(peak)) / 2,
                                           0, 127));
  reverb_.set_send_level(blended);
}

void TsfMidiSynth::note_on(std::uint8_t ch, std::uint8_t key,
                           std::uint8_t vel) {
  if (tsf_ == nullptr || ch >= 16u || key >= 128u || vel == 0u) {
    return;
  }
  if (!channel_active_[ch]) {
    channel_active_[ch] = true;
    update_reverb_target();
  }
  const float norm_vel =
      static_cast<float>(std::min<std::uint8_t>(vel, 127u)) / 127.0f;
  tsf_channel_note_on(tsf_, static_cast<int>(ch), static_cast<int>(key),
                      norm_vel);
}

void TsfMidiSynth::note_off(std::uint8_t ch, std::uint8_t key,
                            std::uint8_t /*vel*/) {
  if (tsf_ == nullptr || ch >= 16u || key >= 128u) {
    return;
  }
  tsf_channel_note_off(tsf_, static_cast<int>(ch), static_cast<int>(key));
}

void TsfMidiSynth::poly_pressure(std::uint8_t /*ch*/, std::uint8_t /*key*/,
                                 std::uint8_t /*val*/) {}

void TsfMidiSynth::control_change(std::uint8_t ch, std::uint8_t cc,
                                  std::uint8_t val) {
  if (tsf_ == nullptr || ch >= 16u || cc >= 128u || val >= 128u) {
    return;
  }
  if (cc == 91u) {
    reverb_send_[ch] = val;
    reverb_configured_[ch] = true;
    update_reverb_target();
    return;
  }
  // Preserve Bank 128 on GM percussion channel 9 across Bank Select MSB/LSB.
  if (ch == 9u && (cc == 0u || cc == 32u)) {
    return;
  }
  tsf_channel_midi_control(tsf_, static_cast<int>(ch), static_cast<int>(cc),
                           static_cast<int>(val));
  if (cc == 120u || cc == 123u) {
    if (channel_active_[ch]) {
      channel_active_[ch] = false;
      update_reverb_target();
    }
  }
}

void TsfMidiSynth::program_change(std::uint8_t ch, std::uint8_t prog) {
  if (tsf_ == nullptr || ch >= 16u || prog >= 128u) {
    return;
  }
  tsf_channel_set_presetnumber(tsf_, static_cast<int>(ch),
                               static_cast<int>(prog), (ch == 9u) ? 1 : 0);
}

void TsfMidiSynth::channel_pressure(std::uint8_t /*ch*/, std::uint8_t /*val*/) {
}

void TsfMidiSynth::pitch_bend(std::uint8_t ch, std::uint16_t value14) {
  if (tsf_ == nullptr || ch >= 16u) {
    return;
  }
  const int clamped = static_cast<int>(std::min<std::uint16_t>(value14, 16383u));
  tsf_channel_set_pitchwheel(tsf_, static_cast<int>(ch), clamped);
}

void TsfMidiSynth::gm_reset() {
  if (tsf_ == nullptr) {
    return;
  }
  tsf_reset(tsf_);
  // Pre-allocate all 16 MIDI channels in a single allocation right after
  // tsf_reset() frees prior channel state.
  tsf_channel_set_bank(tsf_, 15, 0);
  for (int ch = 0; ch < 16; ++ch) {
    tsf_channel_set_sustain(tsf_, ch, 0);
    tsf_channel_set_pitchwheel(tsf_, ch, 8192);
    tsf_channel_set_pitchrange(tsf_, ch, 2.0f);
    tsf_channel_set_tuning(tsf_, ch, 0.0f);
    tsf_channel_set_bank(tsf_, ch, (ch == 9) ? 128 : 0);
    tsf_channel_set_presetindex(tsf_, ch, -1);
    tsf_channel_set_presetnumber(tsf_, ch, 0, (ch == 9) ? 1 : 0);
    tsf_channel_midi_control(tsf_, ch, 121, 0);
    tsf_channel_midi_control(tsf_, ch, 7, 100);
    tsf_channel_midi_control(tsf_, ch, 11, 127);
    tsf_channel_midi_control(tsf_, ch, 10, 64);
    reverb_send_[static_cast<std::size_t>(ch)] = 40u;
    channel_active_[static_cast<std::size_t>(ch)] = false;
    reverb_configured_[static_cast<std::size_t>(ch)] = false;
  }
  reverb_.set_send_level(40u);
  reverb_.reset();
}

void TsfMidiSynth::all_sound_off() {
  if (tsf_ == nullptr) {
    return;
  }
  for (int ch = 0; ch < 16; ++ch) {
    tsf_channel_set_sustain(tsf_, ch, 0);
    tsf_channel_sounds_off_all(tsf_, ch);
  }
  // Drain TinySoundFont's 10 ms anti-click fast-release ramp immediately so
  // hard resets (`reset_midi()` / shutdown) leave zero active voices.
  std::array<float, 64u * 2u> discard{};
  for (int guard = 0; guard < 64 && tsf_active_voice_count(tsf_) > 0; ++guard) {
    tsf_render_float(tsf_, discard.data(), 64, 0);
  }
  channel_active_.fill(false);
  reverb_.reset();
}

void TsfMidiSynth::set_volume_percent(int /*percent*/) noexcept {
  // Volume scaling is applied in MixedAudio::render_frames() identically to
  // OPL2 (`music_vol_pct_`).
}

void TsfMidiSynth::set_realtime_output_enabled(bool /*enabled*/) noexcept {
  // No-op: TsfMidiSynth renders into MixedAudio's ring buffer so headless
  // sessions (`audio_dev_ == 0`) still compute accurate peak_music_sample().
}

void TsfMidiSynth::render_stereo_f32(float* interleaved_lr,
                                     std::uint32_t frames) {
  if (interleaved_lr == nullptr || frames == 0u) {
    return;
  }
  if (tsf_ == nullptr) {
    std::fill_n(interleaved_lr, static_cast<std::size_t>(frames) * 2u, 0.0f);
    return;
  }
  static constexpr std::uint32_t kMaxRenderChunk = 65536u;
  while (frames > 0u) {
    const std::uint32_t step = std::min(frames, kMaxRenderChunk);
    tsf_render_float(tsf_, interleaved_lr, static_cast<int>(step), 0);
    reverb_.process_inplace(interleaved_lr, step);
    interleaved_lr += static_cast<std::size_t>(step) * 2u;
    frames -= step;
  }
}

int TsfMidiSynth::preset_count() const noexcept {
  return (tsf_ != nullptr) ? tsf_get_presetcount(tsf_) : 0;
}

int TsfMidiSynth::channel_preset_bank(std::uint8_t ch) const noexcept {
  return (tsf_ != nullptr && ch < 16u)
             ? tsf_channel_get_preset_bank(tsf_, static_cast<int>(ch))
             : 0;
}

std::unique_ptr<MidiEventSink> try_create_winmm_midi_synth() {
#ifdef _WIN32
  HMIDIOUT hmo = nullptr;
  if (midiOutOpen(&hmo, MIDI_MAPPER, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR ||
      hmo == nullptr) {
    return nullptr;
  }
  return std::make_unique<WinMmMidiSynth>(hmo);
#else
  return nullptr;
#endif
}

}  // namespace pal
