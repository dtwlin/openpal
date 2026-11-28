#include "dos/dos_kernel.h"

#include <algorithm>

#include "dos/dos_kernel_internal.h"
#include "x86emu_clean.h"

namespace pal {

void DosKernel::init_mcb_chain() {
  const std::uint32_t mcb = static_cast<std::uint32_t>(kFirstMcbSeg) << 4;
  const std::uint16_t total_paras =
      static_cast<std::uint16_t>(kConventionalTopSeg - kFirstMcbSeg - 1u);
  ram_write8(mcb + 0u, 'Z');
  ram_write16(mcb + 1u, 0x0000u);
  ram_write16(mcb + 3u, total_paras);
  for (std::uint32_t i = 5; i < 16; ++i) {
    ram_write8(mcb + i, 0u);
  }
}

void DosKernel::coalesce_free_mcbs() {
  std::uint16_t cur = kFirstMcbSeg;
  for (int guard = 0; guard < 4096; ++guard) {
    if (cur < kFirstMcbSeg || cur >= kConventionalTopSeg) {
      break;
    }
    const std::uint32_t addr = static_cast<std::uint32_t>(cur) << 4;
    const std::uint8_t tag = ram_read8(addr + 0u);
    if (tag != 'M' && tag != 'Z') {
      break;
    }
    const std::uint16_t owner = ram_read16(addr + 1u);
    std::uint16_t sz = ram_read16(addr + 3u);
    if (tag == 'Z') {
      break;
    }
    const std::uint32_t next32 = static_cast<std::uint32_t>(cur) + 1u + sz;
    if (next32 >= kConventionalTopSeg) {
      break;
    }
    const auto next = static_cast<std::uint16_t>(next32);
    const std::uint32_t next_addr = static_cast<std::uint32_t>(next) << 4;
    const std::uint8_t next_tag = ram_read8(next_addr + 0u);
    const std::uint16_t next_owner = ram_read16(next_addr + 1u);
    const std::uint16_t next_sz = ram_read16(next_addr + 3u);
    if (owner == 0u && next_owner == 0u &&
        (next_tag == 'M' || next_tag == 'Z')) {
      const std::uint32_t merged32 =
          static_cast<std::uint32_t>(sz) + 1u + next_sz;
      if (static_cast<std::uint32_t>(cur) + 1u + merged32 >
          kConventionalTopSeg) {
        break;
      }
      sz = static_cast<std::uint16_t>(merged32);
      ram_write8(addr + 0u, next_tag);
      ram_write16(addr + 3u, sz);
      continue;
    }
    cur = next;
  }
}

std::optional<std::uint16_t> DosKernel::mcb_alloc(
    std::uint16_t paras, std::uint16_t owner_psp,
    std::uint16_t* out_max_free) {
  coalesce_free_mcbs();
  std::uint16_t max_free = 0;
  std::uint16_t cur = kFirstMcbSeg;
  const std::uint8_t mode =
      static_cast<std::uint8_t>(mcb_alloc_strategy_ & 0x3Fu);

  bool have_cand = false;
  std::uint16_t cand_cur = 0;
  std::uint16_t cand_sz = 0;
  std::uint8_t cand_tag = 'M';

  for (int guard = 0; guard < 4096; ++guard) {
    if (cur < kFirstMcbSeg || cur >= kConventionalTopSeg) {
      break;
    }
    const std::uint32_t addr = static_cast<std::uint32_t>(cur) << 4;
    const std::uint8_t tag = ram_read8(addr + 0u);
    if (tag != 'M' && tag != 'Z') {
      break;
    }
    const std::uint16_t owner = ram_read16(addr + 1u);
    const std::uint16_t sz = ram_read16(addr + 3u);
    const std::uint32_t next32 = static_cast<std::uint32_t>(cur) + 1u + sz;
    if (next32 > kConventionalTopSeg) {
      break;
    }
    if (owner == 0u) {
      max_free = std::max(max_free, sz);
      if (sz >= paras) {
        if (!have_cand) {
          have_cand = true;
          cand_cur = cur;
          cand_sz = sz;
          cand_tag = tag;
        } else if (mode == 1u && sz < cand_sz) {
          cand_cur = cur;
          cand_sz = sz;
          cand_tag = tag;
        } else if (mode >= 2u) {
          cand_cur = cur;
          cand_sz = sz;
          cand_tag = tag;
        }
      }
    }
    if (tag == 'Z' || next32 >= kConventionalTopSeg) {
      break;
    }
    cur = static_cast<std::uint16_t>(next32);
  }

  if (out_max_free) {
    *out_max_free = max_free;
  }
  if (!have_cand) {
    return std::nullopt;
  }

  const std::uint32_t cand_addr = static_cast<std::uint32_t>(cand_cur) << 4;
  if (mode >= 2u && cand_sz >= static_cast<std::uint32_t>(paras) + 1u) {
    const std::uint16_t rem = static_cast<std::uint16_t>(cand_sz - paras - 1u);
    const std::uint16_t alloc_mcb =
        static_cast<std::uint16_t>(cand_cur + 1u + rem);
    const std::uint32_t alloc_addr =
        static_cast<std::uint32_t>(alloc_mcb) << 4;

    ram_write8(cand_addr + 0u, 'M');
    ram_write16(cand_addr + 1u, 0x0000u);
    ram_write16(cand_addr + 3u, rem);

    ram_write8(alloc_addr + 0u, cand_tag);
    ram_write16(alloc_addr + 1u, owner_psp);
    ram_write16(alloc_addr + 3u, paras);
    for (std::uint32_t i = 5; i < 16; ++i) {
      ram_write8(alloc_addr + i, 0u);
    }
    return static_cast<std::uint16_t>(alloc_mcb + 1u);
  }

  ram_write16(cand_addr + 1u, owner_psp);
  if (cand_sz > static_cast<std::uint32_t>(paras) + 1u) {
    const std::uint16_t rem = static_cast<std::uint16_t>(cand_sz - paras - 1u);
    const std::uint16_t split_mcb =
        static_cast<std::uint16_t>(cand_cur + 1u + paras);
    const std::uint32_t split_addr =
        static_cast<std::uint32_t>(split_mcb) << 4;
    ram_write8(cand_addr + 0u, 'M');
    ram_write16(cand_addr + 3u, paras);

    ram_write8(split_addr + 0u, cand_tag);
    ram_write16(split_addr + 1u, 0x0000u);
    ram_write16(split_addr + 3u, rem);
  }
  return static_cast<std::uint16_t>(cand_cur + 1u);
}

bool DosKernel::mcb_free(std::uint16_t block_seg) {
  if (block_seg <= kFirstMcbSeg || block_seg >= kConventionalTopSeg) {
    return false;
  }
  const std::uint32_t mcb_addr =
      static_cast<std::uint32_t>(block_seg - 1u) << 4;
  const std::uint8_t tag = ram_read8(mcb_addr + 0u);
  if (tag != 'M' && tag != 'Z') {
    return false;
  }
  ram_write16(mcb_addr + 1u, 0x0000u);
  coalesce_free_mcbs();
  return true;
}

bool DosKernel::mcb_resize(std::uint16_t block_seg, std::uint16_t new_paras,
                           std::uint16_t* out_max_possible) {
  if (block_seg <= kFirstMcbSeg || block_seg >= kConventionalTopSeg) {
    if (out_max_possible) *out_max_possible = 0;
    return false;
  }
  coalesce_free_mcbs();
  const std::uint16_t mcb_seg = static_cast<std::uint16_t>(block_seg - 1u);
  const std::uint32_t addr = static_cast<std::uint32_t>(mcb_seg) << 4;
  std::uint8_t tag = ram_read8(addr + 0u);
  if (tag != 'M' && tag != 'Z') {
    if (out_max_possible) *out_max_possible = 0;
    return false;
  }
  std::uint16_t cur_sz = ram_read16(addr + 3u);
  if (static_cast<std::uint32_t>(mcb_seg) + 1u + cur_sz > kConventionalTopSeg) {
    if (out_max_possible) *out_max_possible = 0;
    return false;
  }
  std::uint16_t max_possible = cur_sz;

  if (tag == 'M') {
    const std::uint32_t next_seg32 =
        static_cast<std::uint32_t>(mcb_seg) + 1u + cur_sz;
    if (next_seg32 < kConventionalTopSeg) {
      const auto next_seg = static_cast<std::uint16_t>(next_seg32);
      const std::uint32_t next_addr = static_cast<std::uint32_t>(next_seg) << 4;
      const std::uint8_t next_tag = ram_read8(next_addr + 0u);
      const std::uint16_t next_owner = ram_read16(next_addr + 1u);
      const std::uint16_t next_sz = ram_read16(next_addr + 3u);
      if (next_owner == 0u && (next_tag == 'M' || next_tag == 'Z') &&
          next_seg32 + 1u + next_sz <= kConventionalTopSeg) {
        max_possible = static_cast<std::uint16_t>(
            static_cast<std::uint32_t>(cur_sz) + 1u + next_sz);
        if (new_paras > cur_sz && new_paras <= max_possible) {
          tag = next_tag;
          cur_sz = max_possible;
          ram_write8(addr + 0u, tag);
          ram_write16(addr + 3u, cur_sz);
        }
      }
    }
  }

  if (out_max_possible) {
    *out_max_possible = max_possible;
  }
  if (new_paras > cur_sz) {
    return false;
  }

  if (cur_sz > static_cast<std::uint32_t>(new_paras) + 1u) {
    const std::uint16_t rem =
        static_cast<std::uint16_t>(cur_sz - new_paras - 1u);
    const std::uint16_t split_seg =
        static_cast<std::uint16_t>(mcb_seg + 1u + new_paras);
    const std::uint32_t split_addr = static_cast<std::uint32_t>(split_seg) << 4;
    ram_write8(addr + 0u, 'M');
    ram_write16(addr + 3u, new_paras);

    ram_write8(split_addr + 0u, tag);
    ram_write16(split_addr + 1u, 0x0000u);
    ram_write16(split_addr + 3u, rem);
    coalesce_free_mcbs();
  }

  if (block_seg == current_psp_) {
    const std::uint32_t psp_addr = static_cast<std::uint32_t>(block_seg) << 4;
    ram_write16(psp_addr + 0x02u,
                static_cast<std::uint16_t>(block_seg + ram_read16(addr + 3u)));
  }
  return true;
}

void DosKernel::free_mcbs_owned_by(std::uint16_t owner_psp) {
  if (owner_psp == 0u) {
    return;
  }
  std::uint16_t cur = kFirstMcbSeg;
  for (int guard = 0; guard < 4096; ++guard) {
    if (cur < kFirstMcbSeg || cur >= kConventionalTopSeg) {
      break;
    }
    const std::uint32_t addr = static_cast<std::uint32_t>(cur) << 4;
    const std::uint8_t tag = ram_read8(addr + 0u);
    if (tag != 'M' && tag != 'Z') {
      break;
    }
    const std::uint16_t sz = ram_read16(addr + 3u);
    const std::uint32_t next32 = static_cast<std::uint32_t>(cur) + 1u + sz;
    if (next32 > kConventionalTopSeg) {
      break;
    }
    if (ram_read16(addr + 1u) == owner_psp) {
      ram_write16(addr + 1u, 0x0000u);
    }
    if (tag == 'Z' || next32 >= kConventionalTopSeg) {
      break;
    }
    cur = static_cast<std::uint16_t>(next32);
  }
  coalesce_free_mcbs();
}

void DosKernel::int21_memory_ops(x86emu_t* emu, std::uint8_t ah,
                                 std::uint8_t al) {
  if (ah == 0x48u) {
    std::uint16_t max_free = 0;
    if (auto seg = mcb_alloc(emu->x86.R_BX, current_psp_, &max_free)) {
      emu->x86.R_AX = *seg;
      dos_detail::set_cf(emu, false);
    } else {
      emu->x86.R_AX = 8u;
      emu->x86.R_BX = max_free;
      dos_detail::set_cf(emu, true);
    }
  } else if (ah == 0x49u) {
    if (mcb_free(emu->x86.R_ES)) {
      dos_detail::set_cf(emu, false);
    } else {
      emu->x86.R_AX = 9u;
      dos_detail::set_cf(emu, true);
    }
  } else if (ah == 0x4Au) {
    std::uint16_t max_poss = 0;
    if (mcb_resize(emu->x86.R_ES, emu->x86.R_BX, &max_poss)) {
      dos_detail::set_cf(emu, false);
    } else {
      emu->x86.R_AX = 8u;
      emu->x86.R_BX = max_poss;
      dos_detail::set_cf(emu, true);
    }
  } else if (ah == 0x58u) {
    if (al == 0x00u) {
      emu->x86.R_AX = mcb_alloc_strategy_;
      dos_detail::set_cf(emu, false);
    } else if (al == 0x01u) {
      mcb_alloc_strategy_ = static_cast<std::uint8_t>(emu->x86.R_BX & 0xFFu);
      dos_detail::set_cf(emu, false);
    } else if (al == 0x02u) {
      emu->x86.R_AL = umb_link_state_;
      dos_detail::set_cf(emu, false);
    } else if (al == 0x03u) {
      umb_link_state_ = static_cast<std::uint8_t>(emu->x86.R_BX & 0x01u);
      dos_detail::set_cf(emu, false);
    } else {
      emu->x86.R_AX = 1u;
      dos_detail::set_cf(emu, true);
    }
  }
}

}  // namespace pal
