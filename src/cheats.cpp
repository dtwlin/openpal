#include "cheats.h"

#include <algorithm>
#include <cstring>

#include "dos/keyboard.h"
#include "dos/xms.h"
#include "util/string_util.h"

namespace pal {
namespace {

std::uint16_t read_le16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(p[0]) |
         (static_cast<std::uint16_t>(p[1]) << 8);
}

void write_le16(std::uint8_t* p, std::uint16_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFFu);
  p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}

std::uint32_t read_le32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(read_le16(p)) |
         (static_cast<std::uint32_t>(read_le16(p + 2u)) << 16);
}

void write_le32(std::uint8_t* p, std::uint32_t v) noexcept {
  write_le16(p, static_cast<std::uint16_t>(v & 0xFFFFu));
  write_le16(p + 2u, static_cast<std::uint16_t>((v >> 16) & 0xFFFFu));
}

// PlayerRoles field offsets (each field is 6 x uint16_t = 12 bytes).
constexpr std::uint32_t kRoleOffName = 3u * 12u;          // +0x024
constexpr std::uint32_t kRoleOffLevel = 6u * 12u;         // +0x048
constexpr std::uint32_t kRoleOffMaxHp = 7u * 12u;         // +0x054
constexpr std::uint32_t kRoleOffMaxMp = 8u * 12u;         // +0x060
constexpr std::uint32_t kRoleOffHp = 9u * 12u;            // +0x06C
constexpr std::uint32_t kRoleOffMp = 10u * 12u;           // +0x078
constexpr std::uint32_t kRoleOffAttack = 17u * 12u;       // +0x0CC
constexpr std::uint32_t kRoleOffMagic = 18u * 12u;        // +0x0D8
constexpr std::uint32_t kRoleOffDefense = 19u * 12u;      // +0x0E4
constexpr std::uint32_t kRoleOffDexterity = 20u * 12u;    // +0x0F0
constexpr std::uint32_t kRoleOffFleeRate = 21u * 12u;     // +0x0FC
constexpr std::uint32_t kRoleOffSpellStart = 31u * 12u;   // +0x174 (32 slots)
constexpr int kMaxSpellSlots = 32;

// Curated signature DOS PAL spell IDs (Healing, Sword Arts, Elemental, Buffs)
// from DATA.MKF object table so `--cheat-all-spells` populates usable spells.
constexpr std::array<std::uint16_t, 24> kSignatureSpellIds = {
    256u, 257u, 258u, 259u, 260u, 261u, 262u, 263u,
    264u, 265u, 266u, 267u, 268u, 269u, 270u, 271u,
    272u, 273u, 274u, 275u, 276u, 277u, 278u, 279u,
};

// Curated useful DOS PAL consumable/equipment item IDs for `--cheat-all-items`.
constexpr std::array<std::uint16_t, 32> kSignatureItemIds = {
    63u,  64u,  65u,  66u,  67u,  68u,  69u,  70u,
    71u,  72u,  73u,  74u,  75u,  76u,  77u,  78u,
    79u,  80u,  81u,  82u,  83u,  84u,  85u,  86u,
    87u,  88u,  89u,  90u,  91u,  92u,  93u,  94u,
};

constexpr std::uint8_t kObstacleSig[11] = {
    0x25u, 0x00u, 0x20u, 0x74u, 0x03u, 0xB8u,
    0xFFu, 0xFFu, 0x35u, 0xFFu, 0xFFu,
};

constexpr std::array<std::uint8_t, 3> kNoclipPatchBytes = {0x31u, 0xC0u, 0x90u};

}  // namespace

bool CheatConfig::apply_preset(std::string_view name) {
  const std::string lower = util::ascii_lower(name);
  if (lower == "story") {
    god_mode = true;
    no_encounters = true;
    inf_cash = true;
    return true;
  }
  if (lower == "god") {
    god_mode = true;
    one_hit_kill = true;
    max_stats = true;
    all_spells = true;
    return true;
  }
  if (lower == "rich") {
    inf_cash = true;
    all_items = true;
    inf_items = true;
    return true;
  }
  if (lower == "all") {
    god_mode = true;
    inf_hp = true;
    inf_mp = true;
    one_hit_kill = true;
    inf_cash = true;
    max_stats = true;
    all_items = true;
    inf_items = true;
    all_spells = true;
    no_encounters = true;
    noclip = true;
    xp_mult = std::max(xp_mult, 5);
    gold_mult = std::max(gold_mult, 5);
    return true;
  }
  return false;
}

CheatEngine::CheatEngine(const CheatConfig& cfg) : cfg_(cfg) {}

void CheatEngine::set_config(const CheatConfig& cfg) {
  cfg_ = cfg;
  start_cash_applied_ = false;
  all_items_applied_ = false;
  all_spells_applied_ = false;
}

void CheatEngine::clear_data_anchors() noexcept {
  roles_lin_ = 0u;
  cash_lin_ = 0u;
  chase_range_lin_ = 0u;
  exp_lin_ = 0u;
  poison_lin_ = 0u;
  inventory_lin_ = 0u;
  have_prev_cash_ = false;
  prev_cash_ = 0u;
  have_prev_exp_ = false;
  prev_exp_.fill(0u);
}

void CheatEngine::clear_pending_rpg_anchors() noexcept {
  pending_cash_lin_ = 0u;
  pending_chase_range_lin_ = 0u;
  pending_exp_lin_ = 0u;
  pending_poison_lin_ = 0u;
  pending_inventory_lin_ = 0u;
  rpg_load_committed_ = false;
}

void CheatEngine::reset(std::uint8_t* ram, std::size_t ram_size) {
  restore_noclip(ram, ram_size);
  tick_count_ = 0u;
  clear_data_anchors();
  clear_pending_rpg_anchors();
  start_cash_applied_ = false;
  all_items_applied_ = false;
  all_spells_applied_ = false;
  noclip_site_lin_ = 0u;
  noclip_orig_bytes_.fill(0u);
  noclip_patched_ = false;
}

void CheatEngine::restore_noclip(std::uint8_t* ram, std::size_t ram_size) {
  if (!noclip_patched_) {
    return;
  }
  if (ram != nullptr && noclip_site_lin_ != 0u &&
      static_cast<std::size_t>(noclip_site_lin_) + 3u <= ram_size) {
    if (ram[noclip_site_lin_ + 0u] == kNoclipPatchBytes[0] &&
        ram[noclip_site_lin_ + 1u] == kNoclipPatchBytes[1] &&
        ram[noclip_site_lin_ + 2u] == kNoclipPatchBytes[2]) {
      ram[noclip_site_lin_ + 0u] = noclip_orig_bytes_[0];
      ram[noclip_site_lin_ + 1u] = noclip_orig_bytes_[1];
      ram[noclip_site_lin_ + 2u] = noclip_orig_bytes_[2];
    } else {
      noclip_site_lin_ = 0u;
    }
  }
  noclip_patched_ = false;
}

void CheatEngine::sync_noclip(std::uint8_t* ram, std::size_t ram_size,
                              const Keyboard8042& kbd) {
  if (ram == nullptr) {
    return;
  }
  if (!cfg_.noclip) {
    restore_noclip(ram, ram_size);
    return;
  }
  apply_noclip_patch(ram, ram_size, kbd.left_shift_down());
}

bool CheatEngine::validate_roles_at(const std::uint8_t* ram,
                                    std::size_t ram_size,
                                    std::uint32_t roles_lin) const noexcept {
  if (ram == nullptr || roles_lin == 0u ||
      static_cast<std::size_t>(roles_lin) + kPlayerRolesBytes > ram_size) {
    return false;
  }
  for (int i = 0; i < kMaxHeroes; ++i) {
    const std::uint16_t name_id =
        read_le16(ram + roles_lin + kRoleOffName + static_cast<std::uint32_t>(i * 2));
    if (name_id != kHeroNameIds[static_cast<std::size_t>(i)]) {
      return false;
    }
  }
  // Sanity-check Hero 0 (Li Xiaoyao) stats so we never match a static ROM table
  // with zeroed HP/level.
  const std::uint16_t lv0 = read_le16(ram + roles_lin + kRoleOffLevel);
  const std::uint16_t max_hp0 = read_le16(ram + roles_lin + kRoleOffMaxHp);
  const std::uint16_t hp0 = read_le16(ram + roles_lin + kRoleOffHp);
  const std::uint16_t max_mp0 = read_le16(ram + roles_lin + kRoleOffMaxMp);
  return (lv0 >= 1u && lv0 <= 99u && max_hp0 >= 10u && max_hp0 <= 9999u &&
          hp0 <= 9999u && max_mp0 <= 9999u);
}

void CheatEngine::on_file_io(std::string_view dos_name_upper, bool is_write,
                             std::uint32_t file_offset, std::uint32_t guest_lin,
                             std::uint16_t count, std::uint8_t* guest_ram,
                             std::size_t ram_size) {
  if (is_write || guest_ram == nullptr || count == 0u) {
    return;
  }

  // DATA.MKF chunk 1 (offset 0x01BA, 10,780 bytes = 154 enemies * 70 bytes):
  // patch in-memory enemy HP (`wHealth` at +0x16) to 1 for --cheat-one-hit
  // without ever modifying DATA.MKF on disk.
  if (dos_name_upper == "DATA.MKF" && cfg_.one_hit_kill &&
      file_offset == 0x01BAu && count == 0x2A1Cu &&
      static_cast<std::uint64_t>(guest_lin) + count <= ram_size) {
    constexpr std::uint32_t kEnemyStride = 70u;
    constexpr std::uint32_t kEnemyHpOff = 0x16u;
    const std::uint32_t enemy_count = count / kEnemyStride;
    for (std::uint32_t i = 0; i < enemy_count; ++i) {
      const std::size_t hp_lin =
          static_cast<std::size_t>(guest_lin) +
          static_cast<std::size_t>(i) * kEnemyStride + kEnemyHpOff;
      const std::uint16_t hp = read_le16(guest_ram + hp_lin);
      if (hp > 1u && hp < 60000u) {
        write_le16(guest_ram + hp_lin, 1u);
      }
    }
    return;
  }

  if (!dos_name_upper.ends_with(".RPG")) {
    return;
  }

  // Stage candidate SAVEDGAME sub-block addresses in 64-bit arithmetic and
  // commit them ONLY once PlayerRoles validates, so partial save-menu header
  // preview reads into temporary buffers cannot poison live anchors or reset
  // one-shot cheats.
  if (file_offset == 0u) {
    clear_pending_rpg_anchors();
  }

  const std::uint64_t file_off64 = file_offset;
  const std::uint64_t file_end64 = file_off64 + static_cast<std::uint64_t>(count);
  auto capture_if_inside = [&](std::uint32_t save_off, std::uint32_t span,
                               std::uint32_t& out_lin) {
    const std::uint64_t save_off64 = save_off;
    const std::uint64_t span64 = span;
    if (file_off64 <= save_off64 && save_off64 + span64 <= file_end64) {
      const std::uint64_t lin64 =
          static_cast<std::uint64_t>(guest_lin) + (save_off64 - file_off64);
      if (lin64 <= 0xFFFFFFFFu && lin64 + span64 <= ram_size) {
        out_lin = static_cast<std::uint32_t>(lin64);
      }
    }
  };

  capture_if_inside(kSaveOffChaseRange, 2u, pending_chase_range_lin_);
  capture_if_inside(kSaveOffCash, 4u, pending_cash_lin_);
  capture_if_inside(kSaveOffExp, 0x90u, pending_exp_lin_);
  capture_if_inside(kSaveOffPoison, 0x140u, pending_poison_lin_);
  capture_if_inside(kSaveOffInventory, kInventorySlots * 6u,
                    pending_inventory_lin_);

  const std::uint64_t roles_off64 = kSaveOffPlayerRoles;
  if (file_off64 <= roles_off64 &&
      roles_off64 + kPlayerRolesBytes <= file_end64) {
    const std::uint64_t cand64 =
        static_cast<std::uint64_t>(guest_lin) + (roles_off64 - file_off64);
    if (cand64 <= 0xFFFFFFFFu &&
        validate_roles_at(guest_ram, ram_size,
                          static_cast<std::uint32_t>(cand64))) {
      clear_data_anchors();
      roles_lin_ = static_cast<std::uint32_t>(cand64);
      chase_range_lin_ = pending_chase_range_lin_;
      cash_lin_ = pending_cash_lin_;
      exp_lin_ = pending_exp_lin_;
      poison_lin_ = pending_poison_lin_;
      inventory_lin_ = pending_inventory_lin_;
      rpg_load_committed_ = true;
      // Reset one-shot flags on confirmed save load so --cheat-cash /
      // --cheat-all-items / --cheat-all-spells re-apply cleanly.
      start_cash_applied_ = false;
      all_items_applied_ = false;
      all_spells_applied_ = false;
      return;
    }
  }

  // If this `.RPG` read is a subsequent chunk of an already-committed load
  // (after PlayerRoles validated), propagate newly read trailing blocks.
  if (rpg_load_committed_) {
    capture_if_inside(kSaveOffChaseRange, 2u, chase_range_lin_);
    capture_if_inside(kSaveOffCash, 4u, cash_lin_);
    capture_if_inside(kSaveOffExp, 0x90u, exp_lin_);
    capture_if_inside(kSaveOffPoison, 0x140u, poison_lin_);
    capture_if_inside(kSaveOffInventory, kInventorySlots * 6u, inventory_lin_);
  }
}

bool CheatEngine::try_anchor_conventional_ram(std::uint8_t* guest_ram,
                                              std::size_t ram_size,
                                              std::uint16_t load_seg) {
  if (guest_ram == nullptr || ram_size < 0xA0000u) {
    return false;
  }
  const std::uint32_t scan_start =
      (load_seg >= 0x0200u) ? (static_cast<std::uint32_t>(load_seg) << 4)
                            : 0x02000u;
  constexpr std::uint32_t kScanEnd = 0x9F800u;
  if (scan_start >= kScanEnd) {
    return false;
  }

  // Discover PAL!.EXE's unique map-tile obstacle check (`and ax, 0x2000;
  // je +3; mov ax, 0xFFFF; xor ax, 0xFFFF`) dynamically for Shift-gated noclip.
  if (cfg_.noclip && noclip_site_lin_ == 0u) {
    const auto* obs_hit = std::search(guest_ram + scan_start,
                                      guest_ram + kScanEnd,
                                      std::begin(kObstacleSig),
                                      std::end(kObstacleSig));
    if (obs_hit != guest_ram + kScanEnd) {
      noclip_site_lin_ = static_cast<std::uint32_t>(obs_hit - guest_ram);
    }
  }

  if (roles_lin_ != 0u && validate_roles_at(guest_ram, ram_size, roles_lin_)) {
    return true;
  }

  static constexpr std::uint8_t kNamePattern[12] = {
      36u, 0u, 37u, 0u, 38u, 0u, 40u, 0u, 39u, 0u, 41u, 0u,
  };

  const std::uint8_t* cur = guest_ram + scan_start;
  const std::uint8_t* const end = guest_ram + kScanEnd;
  while (cur < end) {
    const auto* hit =
        std::search(cur, end, std::begin(kNamePattern), std::end(kNamePattern));
    if (hit == end) {
      break;
    }
    const auto hit_lin = static_cast<std::uint32_t>(hit - guest_ram);
    if (hit_lin >= kRoleOffName) {
      const std::uint32_t cand_roles = hit_lin - kRoleOffName;
      if (validate_roles_at(guest_ram, ram_size, cand_roles)) {
        roles_lin_ = cand_roles;
        // Check whether live PAL!.EXE DGROUP is present (anchored via "MUS.MKF"
        // at DGROUP+0x11D0) so New Game also anchors dwCash at DGROUP+0x0E08
        // and AllExperience immediately preceding PlayerRoles (-0x180).
        static constexpr std::uint8_t kMusTag[7] = {'M', 'U', 'S', '.', 'M', 'K', 'F'};
        const auto* mus_hit = std::search(guest_ram + scan_start,
                                          guest_ram + kScanEnd,
                                          std::begin(kMusTag), std::end(kMusTag));
        if (mus_hit != guest_ram + kScanEnd) {
          const auto mus_lin = static_cast<std::uint32_t>(mus_hit - guest_ram);
          if (mus_lin >= 0x11D0u) {
            const std::uint32_t dgroup_lin = mus_lin - 0x11D0u;
            if (cash_lin_ == 0u && dgroup_lin + 0x0E0Cu <= 0xA0000u) {
              cash_lin_ = dgroup_lin + 0x0E08u;
            }
          }
          if (exp_lin_ == 0u && cand_roles >= 0x180u) {
            exp_lin_ = cand_roles - 0x180u;
          }
        } else if (cand_roles >= kSaveOffPlayerRoles) {
          // Contiguous SAVEDGAME layout fallback (used by synthetic tests).
          const std::uint32_t save_base = cand_roles - kSaveOffPlayerRoles;
          if (chase_range_lin_ == 0u) {
            chase_range_lin_ = save_base + kSaveOffChaseRange;
          }
          if (cash_lin_ == 0u) {
            cash_lin_ = save_base + kSaveOffCash;
          }
          if (exp_lin_ == 0u) {
            exp_lin_ = save_base + kSaveOffExp;
          }
          if (poison_lin_ == 0u) {
            poison_lin_ = save_base + kSaveOffPoison;
          }
          if (inventory_lin_ == 0u &&
              save_base + kSaveOffInventory + kInventorySlots * 6u <= 0xA0000u) {
            inventory_lin_ = save_base + kSaveOffInventory;
          }
        }
        return true;
      }
    }
    cur = hit + 2u;
  }
  return false;
}

void CheatEngine::apply_party_cheats(std::uint8_t* ram, std::size_t ram_size) {
  if (roles_lin_ == 0u ||
      static_cast<std::size_t>(roles_lin_) + kPlayerRolesBytes > ram_size) {
    return;
  }

  for (int i = 0; i < kMaxHeroes; ++i) {
    const auto off = static_cast<std::uint32_t>(i * 2);
    const std::uint16_t max_hp = read_le16(ram + roles_lin_ + kRoleOffMaxHp + off);
    const std::uint16_t max_mp = read_le16(ram + roles_lin_ + kRoleOffMaxMp + off);

    if (cfg_.max_stats) {
      write_le16(ram + roles_lin_ + kRoleOffLevel + off, 99u);
      write_le16(ram + roles_lin_ + kRoleOffMaxHp + off, 999u);
      write_le16(ram + roles_lin_ + kRoleOffMaxMp + off, 999u);
      write_le16(ram + roles_lin_ + kRoleOffAttack + off, 999u);
      write_le16(ram + roles_lin_ + kRoleOffMagic + off, 999u);
      write_le16(ram + roles_lin_ + kRoleOffDefense + off, 999u);
      write_le16(ram + roles_lin_ + kRoleOffDexterity + off, 999u);
      write_le16(ram + roles_lin_ + kRoleOffFleeRate + off, 999u);
    }

    const std::uint16_t eff_max_hp =
        cfg_.max_stats ? 999u : std::max<std::uint16_t>(1u, max_hp);
    const std::uint16_t eff_max_mp = cfg_.max_stats ? 999u : max_mp;

    if (cfg_.god_mode || cfg_.inf_hp) {
      write_le16(ram + roles_lin_ + kRoleOffHp + off, eff_max_hp);
    }
    if (cfg_.god_mode || cfg_.inf_mp) {
      write_le16(ram + roles_lin_ + kRoleOffMp + off, eff_max_mp);
    }

    if (cfg_.all_spells && !all_spells_applied_) {
      for (int s = 0; s < static_cast<int>(kSignatureSpellIds.size()) &&
                      s < kMaxSpellSlots;
           ++s) {
        const std::uint32_t slot_lin =
            roles_lin_ + kRoleOffSpellStart +
            static_cast<std::uint32_t>(s * 12) + off;
        if (read_le16(ram + slot_lin) == 0u) {
          write_le16(ram + slot_lin,
                     kSignatureSpellIds[static_cast<std::size_t>(s)]);
        }
      }
    }
  }

  if (cfg_.all_spells) {
    all_spells_applied_ = true;
  }

  // Clear poison slots in god mode
  if (cfg_.god_mode && poison_lin_ != 0u &&
      static_cast<std::size_t>(poison_lin_) + 0x140u <= ram_size) {
    std::memset(ram + poison_lin_, 0, 0x140u);
  }

  // Suppress overworld enemy chase range when --cheat-no-encounters is active
  if (cfg_.no_encounters && chase_range_lin_ != 0u &&
      static_cast<std::size_t>(chase_range_lin_) + 2u <= ram_size) {
    write_le16(ram + chase_range_lin_, 0u);
  }
}

void CheatEngine::apply_cash_and_exp_multipliers(std::uint8_t* ram,
                                                 std::size_t ram_size) {
  if (cash_lin_ != 0u &&
      static_cast<std::size_t>(cash_lin_) + 4u <= ram_size) {
    std::uint32_t cash = read_le32(ram + cash_lin_);
    if (cfg_.start_cash.has_value() && !start_cash_applied_) {
      cash = *cfg_.start_cash;
      write_le32(ram + cash_lin_, cash);
      start_cash_applied_ = true;
      prev_cash_ = cash;
      have_prev_cash_ = true;
    }
    if (cfg_.inf_cash) {
      constexpr std::uint32_t kRichCash = 9999999u;
      if (cash < kRichCash) {
        cash = kRichCash;
        write_le32(ram + cash_lin_, cash);
      }
      prev_cash_ = cash;
      have_prev_cash_ = true;
    } else if (cfg_.gold_mult > 1) {
      if (have_prev_cash_ && cash > prev_cash_ &&
          (cash - prev_cash_) < 500000u) {
        const std::uint32_t delta = cash - prev_cash_;
        const std::uint64_t boosted =
            static_cast<std::uint64_t>(prev_cash_) +
            static_cast<std::uint64_t>(delta) *
                static_cast<std::uint64_t>(cfg_.gold_mult);
        cash = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(boosted, 9999999u));
        write_le32(ram + cash_lin_, cash);
      }
      prev_cash_ = cash;
      have_prev_cash_ = true;
    }
  }

  // Primary EXP table at SAVEDGAME+0x7C: 6 heroes x 8 bytes (first word =
  // primary EXP counter). Multiply positive EXP gains cleanly in 64-bit math.
  if (cfg_.xp_mult > 1 && exp_lin_ != 0u &&
      static_cast<std::size_t>(exp_lin_) + 48u <= ram_size) {
    for (int i = 0; i < kMaxHeroes; ++i) {
      const std::uint32_t slot = exp_lin_ + static_cast<std::uint32_t>(i * 8);
      std::uint16_t cur = read_le16(ram + slot);
      if (have_prev_exp_ && cur > prev_exp_[static_cast<std::size_t>(i)] &&
          static_cast<std::uint32_t>(cur - prev_exp_[static_cast<std::size_t>(i)]) <
              20000u) {
        const std::uint64_t delta =
            static_cast<std::uint64_t>(cur - prev_exp_[static_cast<std::size_t>(i)]);
        const std::uint64_t boosted = std::min<std::uint64_t>(
            65000u,
            static_cast<std::uint64_t>(prev_exp_[static_cast<std::size_t>(i)]) +
                delta * static_cast<std::uint64_t>(cfg_.xp_mult));
        cur = static_cast<std::uint16_t>(boosted);
        write_le16(ram + slot, cur);
      }
      prev_exp_[static_cast<std::size_t>(i)] = cur;
    }
    have_prev_exp_ = true;
  }
}

void CheatEngine::apply_inventory_cheats(std::uint8_t* ram,
                                         std::size_t ram_size) {
  if (inventory_lin_ == 0u ||
      static_cast<std::size_t>(inventory_lin_) +
              static_cast<std::size_t>(kInventorySlots * 6) >
          ram_size) {
    return;
  }

  if (cfg_.all_items && !all_items_applied_) {
    for (std::uint16_t item_id : kSignatureItemIds) {
      int empty_slot = -1;
      bool found = false;
      for (int s = 0; s < kInventorySlots; ++s) {
        const std::uint32_t slot_lin =
            inventory_lin_ + static_cast<std::uint32_t>(s * 6);
        const std::uint16_t cur_id = read_le16(ram + slot_lin);
        if (cur_id == item_id) {
          write_le16(ram + slot_lin + 2u, 99u);
          found = true;
          break;
        }
        if (cur_id == 0u && empty_slot < 0) {
          empty_slot = s;
        }
      }
      if (!found && empty_slot >= 0) {
        const std::uint32_t slot_lin =
            inventory_lin_ + static_cast<std::uint32_t>(empty_slot * 6);
        write_le16(ram + slot_lin + 0u, item_id);
        write_le16(ram + slot_lin + 2u, 99u);
        write_le16(ram + slot_lin + 4u, 0u);
      }
    }
    all_items_applied_ = true;
  }

  if (cfg_.inf_items) {
    for (int s = 0; s < kInventorySlots; ++s) {
      const std::uint32_t slot_lin =
          inventory_lin_ + static_cast<std::uint32_t>(s * 6);
      const std::uint16_t item_id = read_le16(ram + slot_lin + 0u);
      const std::uint16_t amount = read_le16(ram + slot_lin + 2u);
      if (item_id != 0u && amount > 0u && amount < 99u) {
        write_le16(ram + slot_lin + 2u, 99u);
      }
    }
  }
}

void CheatEngine::apply_noclip_patch(std::uint8_t* ram, std::size_t ram_size,
                                     bool shift_held) {
  if (!cfg_.noclip) {
    restore_noclip(ram, ram_size);
    return;
  }
  if (ram == nullptr || noclip_site_lin_ == 0u ||
      static_cast<std::size_t>(noclip_site_lin_) + sizeof(kObstacleSig) >
          ram_size) {
    return;
  }
  if (shift_held && !noclip_patched_) {
    if (std::memcmp(ram + noclip_site_lin_, kObstacleSig,
                    sizeof(kObstacleSig)) != 0) {
      noclip_site_lin_ = 0u;
      return;
    }
    noclip_orig_bytes_ = {ram[noclip_site_lin_ + 0u],
                          ram[noclip_site_lin_ + 1u],
                          ram[noclip_site_lin_ + 2u]};
    // xor ax, ax; nop (`31 C0 90`) -> obstacle test returns 0 (passable)
    ram[noclip_site_lin_ + 0u] = kNoclipPatchBytes[0];
    ram[noclip_site_lin_ + 1u] = kNoclipPatchBytes[1];
    ram[noclip_site_lin_ + 2u] = kNoclipPatchBytes[2];
    noclip_patched_ = true;
  } else if (!shift_held && noclip_patched_) {
    restore_noclip(ram, ram_size);
  }
}

void CheatEngine::tick(std::uint8_t* guest_ram, std::size_t ram_size,
                       XmsManager& /*xms*/, const Keyboard8042& kbd,
                       std::uint16_t load_seg) {
  if (!cfg_.noclip && noclip_patched_) {
    restore_noclip(guest_ram, ram_size);
  }
  if (!cfg_.any_enabled() || guest_ram == nullptr) {
    return;
  }
  ++tick_count_;

  // Re-anchor at most every 30 frames when not yet anchored.
  if ((roles_lin_ == 0u || (cfg_.noclip && noclip_site_lin_ == 0u)) &&
      (tick_count_ == 1u || (tick_count_ % 30u) == 0u)) {
    try_anchor_conventional_ram(guest_ram, ram_size, load_seg);
  } else if (roles_lin_ != 0u && (tick_count_ % 60u) == 0u) {
    if (!validate_roles_at(guest_ram, ram_size, roles_lin_)) {
      clear_data_anchors();
      try_anchor_conventional_ram(guest_ram, ram_size, load_seg);
    }
  }

  if (roles_lin_ != 0u) {
    apply_party_cheats(guest_ram, ram_size);
    apply_cash_and_exp_multipliers(guest_ram, ram_size);
    apply_inventory_cheats(guest_ram, ram_size);
  }
  sync_noclip(guest_ram, ram_size, kbd);
}

}  // namespace pal
