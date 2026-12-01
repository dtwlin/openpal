#include "dos/xms.h"

#include <algorithm>
#include <cstring>

#include "util/byte_util.h"
#include "x86emu_clean.h"

namespace pal {
namespace {

static_assert(static_cast<std::uint64_t>(XmsManager::kPhysBase) +
                      static_cast<std::uint64_t>(XmsManager::kTotalKb) * 1024u <=
                  0x100000000ull,
              "XMS physical pool must fit within 32-bit addresses");

constexpr std::size_t kMaxHandlesSize =
    static_cast<std::size_t>(XmsManager::kMaxHandles);

struct PhysInterval {
  std::uint32_t start_kb = 0u;
  std::uint32_t end_kb = 0u;
};

constexpr std::uint32_t phys_from_offset_kb(std::uint32_t offset_kb) noexcept {
  return static_cast<std::uint32_t>(
      static_cast<std::uint64_t>(XmsManager::kPhysBase) +
      static_cast<std::uint64_t>(offset_kb) * 1024u);
}

std::uint32_t interval_end_kb(std::uint32_t start_kb,
                              std::uint32_t size_kb) noexcept {
  return static_cast<std::uint32_t>(std::min<std::uint64_t>(
      XmsManager::kTotalKb,
      static_cast<std::uint64_t>(start_kb) + static_cast<std::uint64_t>(size_kb)));
}

std::uint32_t max_gap_kb(std::array<PhysInterval, kMaxHandlesSize>& intervals,
                         std::size_t count) noexcept {
  std::sort(intervals.begin(),
            intervals.begin() + static_cast<std::ptrdiff_t>(count),
            [](const PhysInterval& a, const PhysInterval& b) {
              return a.start_kb < b.start_kb;
            });
  std::uint32_t best = 0u;
  std::uint32_t cursor_kb = 0u;
  for (std::size_t i = 0u; i < count; ++i) {
    if (intervals[i].start_kb > cursor_kb) {
      best = std::max(best, intervals[i].start_kb - cursor_kb);
    }
    if (intervals[i].end_kb > cursor_kb) {
      cursor_kb = intervals[i].end_kb;
    }
  }
  if (cursor_kb < XmsManager::kTotalKb) {
    best = std::max(best, XmsManager::kTotalKb - cursor_kb);
  }
  return best;
}

}  // namespace

XmsManager::XmsManager() { reset(); }

void XmsManager::attach(x86emu_t* emu, std::uint8_t* guest_ram,
                        std::size_t ram_size) {
  emu_ = emu;
  guest_ram_ = guest_ram;
  ram_size_ = ram_size;
  if (guest_ram_ != nullptr) {
    const std::uint32_t base = util::real_mode_linear(kEntrySeg, kEntryOff);
    if (base + 4u <= ram_size_) {
      // Standard XMS entry header: `EB 03 90 90 90` or direct trap `CD F2 CB`
      // (`INT F2h; RETF`). Keep compact `INT F2h; RETF` at kEntryOff.
      guest_ram_[base + 0u] = 0xCDu;
      guest_ram_[base + 1u] = kTrapInt;
      guest_ram_[base + 2u] = 0xCBu;  // RETF
    }
  }
}

void XmsManager::reset() {
  a20_global_ = false;
  a20_local_count_ = 0;
  hma_allocated_ = false;
  used_kb_ = 0;
  last_phys_handle_ = 0u;
  for (auto& h : handles_) {
    h = Handle{};
  }
}

void XmsManager::set_emb_min_kb_override(std::uint32_t requested_kb,
                                         std::uint32_t actual_kb) {
  if (requested_kb == 0u || actual_kb <= requested_kb || actual_kb > kTotalKb) {
    return;
  }
  for (EmbMinKbOverride& ov : emb_min_kb_overrides_) {
    if (ov.requested_kb == requested_kb) {
      ov.actual_kb = std::max(ov.actual_kb, actual_kb);
      return;
    }
  }
  emb_min_kb_overrides_.push_back(EmbMinKbOverride{requested_kb, actual_kb});
}

void XmsManager::clear_emb_min_kb_override(std::uint32_t requested_kb) {
  std::erase_if(emb_min_kb_overrides_,
                [requested_kb](const EmbMinKbOverride& ov) {
                  return ov.requested_kb == requested_kb;
                });
}

void XmsManager::clear_emb_min_kb_overrides() {
  emb_min_kb_overrides_.clear();
}

std::uint32_t XmsManager::resolve_emb_min_kb(
    std::uint32_t req_kb) const noexcept {
  for (const EmbMinKbOverride& ov : emb_min_kb_overrides_) {
    if (req_kb == ov.requested_kb && ov.actual_kb > req_kb) {
      return ov.actual_kb;
    }
  }
  return req_kb;
}

bool XmsManager::is_valid_handle(std::uint16_t h) const noexcept {
  return h >= 1u && h <= static_cast<std::uint16_t>(kMaxHandles) &&
         handles_[h].allocated;
}

std::uint32_t XmsManager::free_kb() const {
  return (used_kb_ <= kTotalKb) ? (kTotalKb - used_kb_) : 0u;
}

std::uint16_t XmsManager::free_handle_count() const {
  std::uint16_t cnt = 0;
  for (int i = 1; i <= kMaxHandles; ++i) {
    if (!handles_[i].allocated) {
      ++cnt;
    }
  }
  return cnt;
}

std::span<std::uint8_t> XmsManager::mutable_emb(std::uint16_t handle) {
  if (!is_valid_handle(handle)) {
    return {};
  }
  return handles_[handle].data;
}

std::span<const std::uint8_t> XmsManager::emb(std::uint16_t handle) const {
  if (!is_valid_handle(handle)) {
    return {};
  }
  return handles_[handle].data;
}

std::uint32_t XmsManager::emb_phys_base(std::uint16_t handle) const noexcept {
  if (!is_valid_handle(handle)) {
    return 0u;
  }
  return handles_[handle].phys_base;
}

bool XmsManager::try_find_phys_base(std::uint32_t size_kb,
                                    std::uint16_t ignore_handle,
                                    std::uint32_t& out_phys) const noexcept {
  if (size_kb == 0u) {
    out_phys = kPhysBase;
    return true;
  }
  if (size_kb > kTotalKb) {
    return false;
  }
  std::array<PhysInterval, kMaxHandlesSize> used{};
  std::size_t count = 0u;
  for (std::size_t i = 1u; i <= kMaxHandlesSize; ++i) {
    if (i == static_cast<std::size_t>(ignore_handle)) {
      continue;
    }
    const Handle& h = handles_[i];
    if (h.allocated && h.size_kb > 0u && h.phys_base >= kPhysBase) {
      const std::uint32_t start_kb = (h.phys_base - kPhysBase) / 1024u;
      used[count++] = PhysInterval{start_kb, interval_end_kb(start_kb, h.size_kb)};
    }
  }
  std::sort(used.begin(), used.begin() + static_cast<std::ptrdiff_t>(count),
            [](const PhysInterval& a, const PhysInterval& b) {
              return a.start_kb < b.start_kb;
            });

  std::uint32_t cursor_kb = 0u;
  for (std::size_t i = 0u; i < count; ++i) {
    if (used[i].start_kb >= cursor_kb &&
        (used[i].start_kb - cursor_kb) >= size_kb) {
      out_phys = phys_from_offset_kb(cursor_kb);
      return true;
    }
    if (used[i].end_kb > cursor_kb) {
      cursor_kb = used[i].end_kb;
    }
  }
  if (cursor_kb <= kTotalKb && (kTotalKb - cursor_kb) >= size_kb) {
    out_phys = phys_from_offset_kb(cursor_kb);
    return true;
  }
  return false;
}

bool XmsManager::plan_compacted_placement(
    std::uint32_t size_kb, std::uint16_t ignore_handle, std::uint32_t& out_phys,
    std::array<UnlockedPlacement, kMaxHandlesSize>& out_moves,
    std::size_t& out_move_count) const noexcept {
  out_move_count = 0u;
  if (size_kb == 0u) {
    out_phys = kPhysBase;
    return true;
  }
  if (size_kb > kTotalKb) {
    return false;
  }

  struct UnlockedItem {
    std::size_t handle_idx = 0u;
    std::uint32_t size_kb = 0u;
    std::uint32_t old_start_kb = 0u;
  };

  std::array<PhysInterval, kMaxHandlesSize> locked{};
  std::size_t locked_count = 0u;
  std::array<UnlockedItem, kMaxHandlesSize> unlocked{};
  std::size_t unlocked_count = 0u;
  std::uint64_t total_needed_kb = size_kb;

  for (std::size_t i = 1u; i <= kMaxHandlesSize; ++i) {
    if (i == static_cast<std::size_t>(ignore_handle)) {
      continue;
    }
    const Handle& h = handles_[i];
    if (!h.allocated || h.size_kb == 0u || h.phys_base < kPhysBase) {
      continue;
    }
    const std::uint32_t start_kb = (h.phys_base - kPhysBase) / 1024u;
    total_needed_kb += h.size_kb;
    if (h.lock_count > 0u) {
      locked[locked_count++] =
          PhysInterval{start_kb, interval_end_kb(start_kb, h.size_kb)};
    } else {
      unlocked[unlocked_count++] = UnlockedItem{i, h.size_kb, start_kb};
    }
  }
  if (total_needed_kb > kTotalKb) {
    return false;
  }

  std::sort(locked.begin(),
            locked.begin() + static_cast<std::ptrdiff_t>(locked_count),
            [](const PhysInterval& a, const PhysInterval& b) {
              return a.start_kb < b.start_kb;
            });

  std::array<PhysInterval, kMaxHandlesSize + 1u> base_gaps{};
  std::size_t gap_count = 0u;
  std::uint32_t max_gap = 0u;
  std::uint32_t cursor_kb = 0u;
  for (std::size_t i = 0u; i < locked_count; ++i) {
    if (locked[i].start_kb > cursor_kb) {
      const std::uint32_t len = locked[i].start_kb - cursor_kb;
      max_gap = std::max(max_gap, len);
      base_gaps[gap_count++] = PhysInterval{cursor_kb, locked[i].start_kb};
    }
    if (locked[i].end_kb > cursor_kb) {
      cursor_kb = locked[i].end_kb;
    }
  }
  if (cursor_kb < kTotalKb) {
    const std::uint32_t len = kTotalKb - cursor_kb;
    max_gap = std::max(max_gap, len);
    base_gaps[gap_count++] = PhysInterval{cursor_kb, kTotalKb};
  }
  if (max_gap < size_kb) {
    return false;
  }

  auto by_addr_asc = unlocked;
  std::sort(by_addr_asc.begin(),
            by_addr_asc.begin() + static_cast<std::ptrdiff_t>(unlocked_count),
            [](const UnlockedItem& a, const UnlockedItem& b) {
              return a.old_start_kb < b.old_start_kb;
            });

  auto pack_unlocked =
      [&](const std::array<UnlockedItem, kMaxHandlesSize>& items,
          std::array<PhysInterval, kMaxHandlesSize + 1u>& gaps,
          bool best_fit) -> bool {
    std::size_t m = 0u;
    for (std::size_t ui = 0u; ui < unlocked_count; ++ui) {
      const UnlockedItem& item = items[ui];
      std::size_t chosen = gap_count;
      std::uint32_t best_rem = kTotalKb + 1u;
      for (std::size_t gi = 0u; gi < gap_count; ++gi) {
        const std::uint32_t avail = gaps[gi].end_kb - gaps[gi].start_kb;
        if (avail >= item.size_kb) {
          if (!best_fit) {
            chosen = gi;
            break;
          }
          const std::uint32_t rem = avail - item.size_kb;
          if (rem < best_rem) {
            best_rem = rem;
            chosen = gi;
          }
        }
      }
      if (chosen == gap_count) {
        return false;
      }
      out_moves[m++] = UnlockedPlacement{item.handle_idx, gaps[chosen].start_kb};
      gaps[chosen].start_kb += item.size_kb;
    }
    out_move_count = m;
    return true;
  };

  auto try_compact_then_place =
      [&](const std::array<UnlockedItem, kMaxHandlesSize>& items,
          bool best_fit) -> bool {
    auto gaps = base_gaps;
    if (!pack_unlocked(items, gaps, best_fit)) {
      return false;
    }
    for (std::size_t gi = 0u; gi < gap_count; ++gi) {
      if ((gaps[gi].end_kb - gaps[gi].start_kb) >= size_kb) {
        out_phys = phys_from_offset_kb(gaps[gi].start_kb);
        return true;
      }
    }
    return false;
  };

  if (try_compact_then_place(by_addr_asc, false)) {
    return true;
  }
  if (locked_count == 0u) {
    out_move_count = 0u;
    return false;
  }

  auto by_size_desc = by_addr_asc;
  std::sort(by_size_desc.begin(),
            by_size_desc.begin() + static_cast<std::ptrdiff_t>(unlocked_count),
            [](const UnlockedItem& a, const UnlockedItem& b) {
              if (a.size_kb != b.size_kb) {
                return a.size_kb > b.size_kb;
              }
              return a.old_start_kb < b.old_start_kb;
            });

  if (try_compact_then_place(by_size_desc, false) ||
      try_compact_then_place(by_size_desc, true)) {
    return true;
  }

  for (std::size_t req_gi = 0u; req_gi < gap_count; ++req_gi) {
    if ((base_gaps[req_gi].end_kb - base_gaps[req_gi].start_kb) < size_kb) {
      continue;
    }
    const std::uint32_t req_start = base_gaps[req_gi].start_kb;
    auto try_reserve_then_pack =
        [&](const std::array<UnlockedItem, kMaxHandlesSize>& items,
            bool best_fit) -> bool {
      auto gaps = base_gaps;
      gaps[req_gi].start_kb += size_kb;
      if (pack_unlocked(items, gaps, best_fit)) {
        out_phys = phys_from_offset_kb(req_start);
        return true;
      }
      return false;
    };
    if (try_reserve_then_pack(by_size_desc, false) ||
        try_reserve_then_pack(by_size_desc, true) ||
        try_reserve_then_pack(by_addr_asc, false)) {
      return true;
    }
  }

  out_move_count = 0u;
  return false;
}

bool XmsManager::allocate_phys_base(std::uint32_t size_kb,
                                    std::uint32_t& out_phys,
                                    std::uint16_t ignore_handle) noexcept {
  if (try_find_phys_base(size_kb, ignore_handle, out_phys)) {
    return true;
  }
  std::array<UnlockedPlacement, kMaxHandlesSize> moves{};
  std::size_t move_count = 0u;
  if (!plan_compacted_placement(size_kb, ignore_handle, out_phys, moves,
                                move_count)) {
    return false;
  }
  for (std::size_t i = 0u; i < move_count; ++i) {
    handles_[moves[i].handle_idx].phys_base =
        phys_from_offset_kb(moves[i].start_kb);
  }
  if (move_count > 0u) {
    last_phys_handle_ = 0u;
  }
  return true;
}

std::uint32_t XmsManager::largest_free_kb() const noexcept {
  const std::uint32_t total_free = free_kb();
  if (total_free == 0u) {
    return 0u;
  }
  std::array<PhysInterval, kMaxHandlesSize> locked{};
  std::size_t locked_count = 0u;
  std::array<PhysInterval, kMaxHandlesSize> all{};
  std::size_t all_count = 0u;
  std::size_t unlocked_count = 0u;
  for (std::size_t i = 1u; i <= kMaxHandlesSize; ++i) {
    const Handle& h = handles_[i];
    if (!h.allocated || h.size_kb == 0u || h.phys_base < kPhysBase) {
      continue;
    }
    const std::uint32_t start_kb = (h.phys_base - kPhysBase) / 1024u;
    const PhysInterval iv{start_kb, interval_end_kb(start_kb, h.size_kb)};
    all[all_count++] = iv;
    if (h.lock_count > 0u) {
      locked[locked_count++] = iv;
    } else {
      ++unlocked_count;
    }
  }
  if (locked_count == 0u) {
    return total_free;
  }
  const std::uint32_t hi =
      std::min(total_free, max_gap_kb(locked, locked_count));
  if (unlocked_count == 0u || hi == 0u) {
    return hi;
  }
  const std::uint32_t lo = max_gap_kb(all, all_count);
  if (lo >= hi) {
    return hi;
  }

  std::uint32_t dummy_phys = 0u;
  std::array<UnlockedPlacement, kMaxHandlesSize> moves{};
  std::size_t move_count = 0u;
  if (plan_compacted_placement(hi, 0u, dummy_phys, moves, move_count)) {
    return hi;
  }
  std::uint32_t left = lo;
  std::uint32_t right = hi - 1u;
  while (left < right) {
    const std::uint32_t mid = left + (right - left + 1u) / 2u;
    if (plan_compacted_placement(mid, 0u, dummy_phys, moves, move_count)) {
      left = mid;
    } else {
      right = mid - 1u;
    }
  }
  return left;
}

bool XmsManager::read_physical_byte(std::uint32_t phys,
                                    std::uint8_t& out) const noexcept {
  if (phys < kPhysBase) {
    return false;
  }
  if (is_valid_handle(last_phys_handle_)) {
    const Handle& h = handles_[last_phys_handle_];
    if (phys >= h.phys_base) {
      const std::size_t off = static_cast<std::size_t>(phys - h.phys_base);
      if (off < h.data.size()) {
        out = h.data[off];
        return true;
      }
    }
  }
  for (std::size_t i = 1u; i <= kMaxHandlesSize; ++i) {
    const Handle& h = handles_[i];
    if (!h.allocated || h.data.empty() || phys < h.phys_base) {
      continue;
    }
    const std::size_t off = static_cast<std::size_t>(phys - h.phys_base);
    if (off < h.data.size()) {
      last_phys_handle_ = static_cast<std::uint16_t>(i);
      out = h.data[off];
      return true;
    }
  }
  return false;
}

void XmsManager::for_each_emb(
    const std::function<void(std::uint16_t, std::span<std::uint8_t>)>& fn) {
  for (int i = 1; i <= kMaxHandles; ++i) {
    if (handles_[i].allocated && !handles_[i].data.empty()) {
      fn(static_cast<std::uint16_t>(i), handles_[i].data);
    }
  }
}

bool XmsManager::handle_int2f(x86emu_t* emu) {
  if (emu == nullptr) {
    return false;
  }
  if (emu->x86.R_AX == 0x4300u) {
    emu->x86.R_AL = 0x80u;  // HIMEM / XMS installed
    return true;
  }
  if (emu->x86.R_AX == 0x4310u) {
    x86emu_set_seg_register(emu, emu->x86.R_ES_SEL, kEntrySeg);
    emu->x86.R_BX = kEntryOff;
    return true;
  }
  return false;
}

void XmsManager::handle_move_0bh(x86emu_t* emu) {
  const std::uint32_t desc = util::real_mode_linear(emu->x86.R_DS, emu->x86.R_SI);
  const std::uint32_t len = x86emu_read_dword(emu, desc + 0x00u);
  const std::uint16_t src_h =
      static_cast<std::uint16_t>(x86emu_read_word(emu, desc + 0x04u));
  const std::uint32_t src_off = x86emu_read_dword(emu, desc + 0x06u);
  const std::uint16_t dst_h =
      static_cast<std::uint16_t>(x86emu_read_word(emu, desc + 0x0Au));
  const std::uint32_t dst_off = x86emu_read_dword(emu, desc + 0x0Cu);

  if (len == 0u) {
    emu->x86.R_AX = 1u;
    emu->x86.R_BL = 0u;
    return;
  }
  if ((len & 1u) != 0u) {
    emu->x86.R_AX = 0u;
    emu->x86.R_BL = 0xA7u;  // Invalid length (must be even)
    return;
  }

  auto conv_linear = [](std::uint32_t far_ptr) -> std::uint64_t {
    const std::uint64_t off = far_ptr & 0xFFFFu;
    const std::uint64_t seg = (far_ptr >> 16) & 0xFFFFu;
    return (seg << 4) + off;
  };

  if (src_h != 0u) {
    if (!is_valid_handle(src_h)) {
      emu->x86.R_AX = 0u;
      emu->x86.R_BL = 0xA3u;  // Invalid source handle
      return;
    }
    if (static_cast<std::uint64_t>(src_off) + len >
        handles_[src_h].data.size()) {
      emu->x86.R_AX = 0u;
      emu->x86.R_BL = 0xA4u;  // Invalid source offset
      return;
    }
  } else {
    if (conv_linear(src_off) + len > ram_size_) {
      emu->x86.R_AX = 0u;
      emu->x86.R_BL = 0xA4u;
      return;
    }
  }

  if (dst_h != 0u) {
    if (!is_valid_handle(dst_h)) {
      emu->x86.R_AX = 0u;
      emu->x86.R_BL = 0xA5u;  // Invalid destination handle
      return;
    }
    if (static_cast<std::uint64_t>(dst_off) + len >
        handles_[dst_h].data.size()) {
      emu->x86.R_AX = 0u;
      emu->x86.R_BL = 0xA6u;  // Invalid destination offset
      return;
    }
  } else {
    if (conv_linear(dst_off) + len > ram_size_) {
      emu->x86.R_AX = 0u;
      emu->x86.R_BL = 0xA6u;
      return;
    }
  }

  const auto is_direct_conv = [&](std::uint64_t lin) -> bool {
    return guest_ram_ != nullptr && lin >= 0x01000u && lin + len <= 0xA0000u &&
           lin + len <= ram_size_;
  };

  if (src_h != 0u && dst_h != 0u) {
    std::memmove(handles_[dst_h].data.data() + dst_off,
                 handles_[src_h].data.data() + src_off, len);
  } else if (src_h != 0u) {
    const std::uint64_t dst_lin64 = conv_linear(dst_off);
    const std::uint8_t* src_ptr = handles_[src_h].data.data() + src_off;
    if (is_direct_conv(dst_lin64)) {
      std::memcpy(guest_ram_ + dst_lin64, src_ptr, len);
    } else {
      const auto dst_lin = static_cast<std::uint32_t>(dst_lin64);
      for (std::uint32_t i = 0; i < len; ++i) {
        x86emu_write_byte_noperm(emu, dst_lin + i, src_ptr[i]);
      }
    }
  } else if (dst_h != 0u) {
    const std::uint64_t src_lin64 = conv_linear(src_off);
    std::uint8_t* dst_ptr = handles_[dst_h].data.data() + dst_off;
    if (is_direct_conv(src_lin64)) {
      std::memcpy(dst_ptr, guest_ram_ + src_lin64, len);
    } else {
      const auto src_lin = static_cast<std::uint32_t>(src_lin64);
      for (std::uint32_t i = 0; i < len; ++i) {
        dst_ptr[i] =
            static_cast<std::uint8_t>(x86emu_read_byte_noperm(emu, src_lin + i));
      }
    }
  } else {
    const std::uint64_t src_lin64 = conv_linear(src_off);
    const std::uint64_t dst_lin64 = conv_linear(dst_off);
    if (is_direct_conv(src_lin64) && is_direct_conv(dst_lin64)) {
      std::memmove(guest_ram_ + dst_lin64, guest_ram_ + src_lin64, len);
    } else {
      move_scratch_.resize(len);
      const auto src_lin = static_cast<std::uint32_t>(src_lin64);
      const auto dst_lin = static_cast<std::uint32_t>(dst_lin64);
      for (std::uint32_t i = 0; i < len; ++i) {
        move_scratch_[i] =
            static_cast<std::uint8_t>(x86emu_read_byte_noperm(emu, src_lin + i));
      }
      for (std::uint32_t i = 0; i < len; ++i) {
        x86emu_write_byte_noperm(emu, dst_lin + i, move_scratch_[i]);
      }
    }
  }

  emu->x86.R_AX = 1u;
  emu->x86.R_BL = 0u;
}

void XmsManager::handle_xms_call(x86emu_t* emu) {
  if (emu == nullptr) {
    return;
  }
  const std::uint8_t ah = emu->x86.R_AH;

  switch (ah) {
    case 0x00u:  // Get XMS Version
      emu->x86.R_AX = 0x0300u;  // XMS 3.00
      emu->x86.R_BX = 0x0300u;
      emu->x86.R_DX = 0x0001u;  // HMA present
      break;

    case 0x01u:  // Request HMA
      if (hma_allocated_) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0x91u;
      } else {
        hma_allocated_ = true;
        emu->x86.R_AX = 1u;
        emu->x86.R_BL = 0u;
      }
      break;

    case 0x02u:  // Release HMA
      if (!hma_allocated_) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0x93u;
      } else {
        hma_allocated_ = false;
        emu->x86.R_AX = 1u;
        emu->x86.R_BL = 0u;
      }
      break;

    case 0x03u:  // Global Enable A20
      a20_global_ = true;
      emu->x86.R_AX = 1u;
      emu->x86.R_BL = 0u;
      break;

    case 0x04u:  // Global Disable A20
      a20_global_ = false;
      emu->x86.R_AX = 1u;
      emu->x86.R_BL = 0u;
      break;

    case 0x05u:  // Local Enable A20
      ++a20_local_count_;
      emu->x86.R_AX = 1u;
      emu->x86.R_BL = 0u;
      break;

    case 0x06u:  // Local Disable A20
      if (a20_local_count_ > 0) {
        --a20_local_count_;
      }
      emu->x86.R_AX = 1u;
      emu->x86.R_BL = 0u;
      break;

    case 0x07u:  // Query A20
      emu->x86.R_AX = (a20_global_ || a20_local_count_ > 0) ? 1u : 0u;
      emu->x86.R_BL = 0u;
      break;

    case 0x08u: {  // Query Free Extended Memory (XMS 2.0, 16-bit KB)
      const std::uint16_t max_kb = static_cast<std::uint16_t>(
          std::min<std::uint32_t>(largest_free_kb(), 0x7FFFu));
      const std::uint16_t tot_kb = static_cast<std::uint16_t>(
          std::min<std::uint32_t>(free_kb(), 0x7FFFu));
      emu->x86.R_AX = max_kb;
      emu->x86.R_DX = tot_kb;
      emu->x86.R_BL = (tot_kb == 0u) ? 0xA0u : 0x00u;
      break;
    }

    case 0x88u: {  // Query Any Free Extended Memory (XMS 3.0, 32-bit KB)
      const std::uint32_t max_kb = largest_free_kb();
      const std::uint32_t tot_kb = free_kb();
      emu->x86.R_EAX = max_kb;
      emu->x86.R_EDX = tot_kb;
      emu->x86.R_ECX = kPhysEnd - 1u;
      emu->x86.R_BL = (tot_kb == 0u) ? 0xA0u : 0x00u;
      break;
    }

    case 0x09u:   // Allocate EMB (DX = KB)
    case 0x89u: { // Allocate Any EMB (EDX = KB)
      const std::uint32_t req_kb = resolve_emb_min_kb(
          (ah == 0x89u) ? emu->x86.R_EDX
                        : static_cast<std::uint32_t>(emu->x86.R_DX));
      if (req_kb > free_kb()) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xA0u;  // All extended memory allocated
        break;
      }
      std::size_t idx = 0u;
      for (std::size_t i = 1u; i <= kMaxHandlesSize; ++i) {
        if (!handles_[i].allocated) {
          idx = i;
          break;
        }
      }
      if (idx == 0u) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xA1u;  // No free handles
        break;
      }
      std::uint32_t phys_base = kPhysBase;
      if (!allocate_phys_base(req_kb, phys_base)) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xA0u;  // No contiguous block fits around locked EMBs
        break;
      }
      auto& h = handles_[idx];
      h.allocated = true;
      h.lock_count = 0;
      h.size_kb = req_kb;
      h.phys_base = phys_base;
      h.data.assign(static_cast<std::size_t>(req_kb) * 1024u, 0u);
      used_kb_ += req_kb;
      emu->x86.R_AX = 1u;
      emu->x86.R_DX = static_cast<std::uint16_t>(idx);
      emu->x86.R_BL = 0u;
      break;
    }

    case 0x0Au: {  // Free EMB (DX = handle)
      const std::uint16_t h_id = emu->x86.R_DX;
      if (!is_valid_handle(h_id)) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xA2u;  // Invalid handle
        break;
      }
      if (handles_[h_id].lock_count > 0u) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xABu;  // Handle is locked
        break;
      }
      used_kb_ = (used_kb_ >= handles_[h_id].size_kb)
                     ? (used_kb_ - handles_[h_id].size_kb)
                     : 0u;
      if (last_phys_handle_ == h_id) {
        last_phys_handle_ = 0u;
      }
      handles_[h_id] = Handle{};
      emu->x86.R_AX = 1u;
      emu->x86.R_BL = 0u;
      break;
    }

    case 0x0Bu:  // Move EMB
      handle_move_0bh(emu);
      break;

    case 0x0Cu: {  // Lock EMB
      const std::uint16_t h_id = emu->x86.R_DX;
      if (!is_valid_handle(h_id)) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xA2u;
        break;
      }
      if (handles_[h_id].lock_count == 0xFFu) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xACu;
        break;
      }
      ++handles_[h_id].lock_count;
      const std::uint32_t lin = handles_[h_id].phys_base;
      emu->x86.R_DX = static_cast<std::uint16_t>((lin >> 16) & 0xFFFFu);
      emu->x86.R_BX = static_cast<std::uint16_t>(lin & 0xFFFFu);
      emu->x86.R_AX = 1u;
      break;
    }

    case 0x0Du: {  // Unlock EMB
      const std::uint16_t h_id = emu->x86.R_DX;
      if (!is_valid_handle(h_id)) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xA2u;
        break;
      }
      if (handles_[h_id].lock_count == 0u) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xAAu;  // Not locked
        break;
      }
      --handles_[h_id].lock_count;
      emu->x86.R_AX = 1u;
      emu->x86.R_BL = 0u;
      break;
    }

    case 0x0Eu:   // Get EMB Handle Information
    case 0x8Eu: { // Get Extended EMB Handle Information
      const std::uint16_t h_id = emu->x86.R_DX;
      if (!is_valid_handle(h_id)) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xA2u;
        break;
      }
      const auto free_h = free_handle_count();
      emu->x86.R_BH = handles_[h_id].lock_count;
      if (ah == 0x8Eu) {
        emu->x86.R_CX = free_h;
        emu->x86.R_EDX = handles_[h_id].size_kb;
      } else {
        emu->x86.R_BL = static_cast<std::uint8_t>(std::min<std::uint16_t>(free_h, 255u));
        emu->x86.R_DX = static_cast<std::uint16_t>(
            std::min<std::uint32_t>(handles_[h_id].size_kb, 0xFFFFu));
      }
      emu->x86.R_AX = 1u;
      break;
    }

    case 0x0Fu:   // Reallocate EMB (DX = handle, BX = new KB)
    case 0x8Fu: { // Reallocate Any EMB (DX = handle, EBX = new KB)
      const std::uint16_t h_id = emu->x86.R_DX;
      if (!is_valid_handle(h_id)) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xA2u;
        break;
      }
      if (handles_[h_id].lock_count > 0u) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xABu;
        break;
      }
      const std::uint32_t new_kb = resolve_emb_min_kb(
          (ah == 0x8Fu) ? emu->x86.R_EBX
                        : static_cast<std::uint32_t>(emu->x86.R_BX));
      const std::uint32_t old_kb = handles_[h_id].size_kb;
      if (new_kb > old_kb && (new_kb - old_kb) > free_kb()) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xA0u;
        break;
      }
      std::uint32_t new_phys = handles_[h_id].phys_base;
      if (new_kb > old_kb) {
        if (!allocate_phys_base(new_kb, new_phys, h_id)) {
          emu->x86.R_AX = 0u;
          emu->x86.R_BL = 0xA0u;
          break;
        }
      } else if (new_kb == 0u) {
        new_phys = kPhysBase;
      }
      handles_[h_id].phys_base = new_phys;
      if (last_phys_handle_ == h_id) {
        last_phys_handle_ = 0u;
      }
      handles_[h_id].data.resize(static_cast<std::size_t>(new_kb) * 1024u, 0u);
      handles_[h_id].size_kb = new_kb;
      used_kb_ = used_kb_ - old_kb + new_kb;
      emu->x86.R_AX = 1u;
      emu->x86.R_BL = 0u;
      break;
    }

    default:
      emu->x86.R_AX = 0u;
      emu->x86.R_BL = 0x80u;  // Function not implemented
      break;
  }
}

}  // namespace pal
