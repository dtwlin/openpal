#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "fast_travel.h"

namespace pal {

class Keyboard8042;
class XmsManager;

// CLI-configured cheat/trainer options (optional --cheat-travel unlocks the
// opt-in F8 fast-travel destination picker overlay).
struct CheatConfig {
  bool god_mode = false;       // Max HP/MP + immune to poison/status ailments
  bool inf_hp = false;         // Keep party HP topped up to MaxHP
  bool inf_mp = false;         // Keep party MP topped up to MaxMP
  bool one_hit_kill = false;   // Reduce active battle enemy HP to 1
  std::optional<std::uint32_t> start_cash;  // One-time cash injection
  bool inf_cash = false;       // Keep cash >= 9,999,999
  bool max_stats = false;      // Max Attack/Magic/Defense/Dexterity/Flee + Lv99
  bool all_items = false;      // Populate inventory with 99 of key items
  bool inf_items = false;      // Keep owned item quantities >= 99
  bool all_spells = false;     // Unlock full spellbooks for all party heroes
  bool no_encounters = false;  // Zero enemy chase range (wChaseRange = 0)
  bool noclip = false;         // Walk through obstacles ONLY while Left Shift held
  bool travel = false;         // Unlock F8 in-game fast-travel overlay
  std::optional<WarpRequest> initial_warp;  // One-shot launch warp on overworld entry
  bool warp_run_enter_script = false;       // Run EnterScript for --cheat-warp
  int xp_mult = 1;             // 1..100 EXP gain multiplier
  int gold_mult = 1;           // 1..100 Gold gain multiplier

  bool travel_enabled() const noexcept {
    return travel || initial_warp.has_value();
  }

  bool needs_data_anchors() const noexcept {
    return god_mode || inf_hp || inf_mp || start_cash.has_value() || inf_cash ||
           max_stats || all_items || inf_items || all_spells || no_encounters ||
           xp_mult > 1 || gold_mult > 1;
  }

  bool any_enabled() const noexcept {
    return needs_data_anchors() || one_hit_kill || noclip || travel_enabled();
  }

  // Applies a named preset (`story`, `god`, `rich`, `all`). Returns false if
  // `name` is unrecognized.
  bool apply_preset(std::string_view name);
};

// Runtime trainer engine operating on PAL!.EXE's split conventional RAM / XMS
// game state. Anchors dynamically on assembly-verified invariants (e.g.
// PlayerRoles 6-hero name-ID vector `{36, 37, 38, 40, 39, 41}`) and INT 21h
// save/DATA.MKF read observations, never hardcoding fixed load segments.
class CheatEngine {
 public:
  // Known DOS PAL `SAVEDGAME` structural constants (verified against SAVES/*.rpg).
  static constexpr std::uint32_t kSaveOffSavedTimes = 0x0000u;
  static constexpr std::uint32_t kSaveOffChaseRange = 0x0024u;
  static constexpr std::uint32_t kSaveOffCash = 0x0028u;
  static constexpr std::uint32_t kSaveOffParty = 0x002Cu;
  static constexpr std::uint32_t kSaveOffExp = 0x007Cu;
  static constexpr std::uint32_t kSaveOffPlayerRoles = 0x01FCu;
  static constexpr std::uint32_t kSaveOffPoison = 0x0580u;
  static constexpr std::uint32_t kSaveOffInventory = 0x06C0u;
  static constexpr std::size_t kPlayerRolesBytes = 900u;  // 75 fields * 6 * 2B
  static constexpr int kMaxHeroes = 6;
  static constexpr int kInventorySlots = 256;

  // Unique 6-hero name-ID vector inside PlayerRoles (offset +0x24 = field 3).
  static constexpr std::array<std::uint16_t, 6> kHeroNameIds = {
      36u, 37u, 38u, 40u, 39u, 41u};

  explicit CheatEngine(const CheatConfig& cfg = {});

  void set_config(const CheatConfig& cfg);
  const CheatConfig& config() const noexcept { return cfg_; }
  void set_battle_exp_hooked(bool hooked) noexcept {
    battle_exp_hooked_ = hooked;
  }
  bool battle_exp_hooked() const noexcept { return battle_exp_hooked_; }
  void reset(std::uint8_t* ram = nullptr, std::size_t ram_size = 0);

  // Immediately restores patched obstacle-check bytes if active.
  void restore_noclip(std::uint8_t* ram, std::size_t ram_size);

  // Synchronizes Shift-gated noclip patch state immediately (e.g. before
  // executing guest slices so Shift release/focus-loss takes effect at once).
  void sync_noclip(std::uint8_t* ram, std::size_t ram_size,
                   const Keyboard8042& kbd);

  // Notified by DosKernel on INT 21h file reads/writes (e.g. `*.RPG` loads).
  void on_file_io(std::string_view dos_name_upper, bool is_write,
                  std::uint32_t file_offset, std::uint32_t guest_lin,
                  std::uint16_t count, std::uint8_t* guest_ram,
                  std::size_t ram_size);

  // Called once per host frame by X86Machine to anchor & apply active cheats.
  void tick(std::uint8_t* guest_ram, std::size_t ram_size, XmsManager& xms,
            const Keyboard8042& kbd, std::uint16_t load_seg);

  // Returns true if PlayerRoles was anchored in conventional guest RAM.
  bool anchored() const noexcept { return roles_lin_ != 0u; }
  bool noclip_anchored() const noexcept { return noclip_site_lin_ != 0u; }
  std::uint32_t player_roles_addr() const noexcept { return roles_lin_; }
  std::uint32_t cash_addr() const noexcept { return anchors_.cash_lin; }
  std::uint32_t inventory_addr() const noexcept {
    return anchors_.inventory_lin;
  }
  std::uint32_t noclip_site_addr() const noexcept { return noclip_site_lin_; }

 private:
  struct DataAnchors {
    std::uint32_t cash_lin = 0u;
    std::uint32_t chase_range_lin = 0u;
    std::uint32_t exp_lin = 0u;
    std::uint32_t poison_lin = 0u;
    std::uint32_t inventory_lin = 0u;
  };

  void clear_data_anchors() noexcept;
  void clear_pending_rpg_anchors() noexcept;
  bool try_anchor_conventional_ram(std::uint8_t* guest_ram,
                                   std::size_t ram_size,
                                   std::uint16_t load_seg);
  bool validate_roles_at(const std::uint8_t* ram, std::size_t ram_size,
                         std::uint32_t roles_lin) const noexcept;
  void apply_party_cheats(std::uint8_t* ram, std::size_t ram_size);
  void apply_cash_and_exp_multipliers(std::uint8_t* ram, std::size_t ram_size);
  void apply_inventory_cheats(std::uint8_t* ram, std::size_t ram_size);
  void apply_noclip_patch(std::uint8_t* ram, std::size_t ram_size,
                          bool shift_held);

  CheatConfig cfg_{};
  std::uint64_t tick_count_ = 0u;

  // Dynamically discovered conventional-RAM addresses (0 = unanchored)
  std::uint32_t roles_lin_ = 0u;
  DataAnchors anchors_{};

  // Staged `.RPG` read offsets committed only once PlayerRoles validates so
  // partial save-menu header previews never poison live anchors.
  DataAnchors pending_anchors_{};
  bool rpg_load_committed_ = false;

  // One-shot & delta tracking
  bool start_cash_applied_ = false;
  bool all_items_applied_ = false;
  bool all_spells_applied_ = false;
  bool have_prev_cash_ = false;
  std::uint32_t prev_cash_ = 0u;
  bool have_prev_exp_ = false;
  std::array<std::uint32_t, kMaxHeroes> prev_exp_{};
  bool battle_exp_hooked_ = false;

  // Optional dynamic obstacle-check patch site for Shift-gated --cheat-noclip
  std::uint32_t noclip_site_lin_ = 0u;
  std::array<std::uint8_t, 3> noclip_orig_bytes_{};
  bool noclip_patched_ = false;
};

}  // namespace pal
