#include "dos/xms.h"

#include <algorithm>
#include <cstring>

#include "util/byte_util.h"
#include "x86emu_clean.h"

namespace pal {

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
      const std::uint16_t kb =
          static_cast<std::uint16_t>(std::min<std::uint32_t>(free_kb(), 0x7FFFu));
      emu->x86.R_AX = kb;
      emu->x86.R_DX = kb;
      emu->x86.R_BL = (kb == 0u) ? 0xA0u : 0x00u;
      break;
    }

    case 0x88u: {  // Query Any Free Extended Memory (XMS 3.0, 32-bit KB)
      const std::uint32_t kb = free_kb();
      emu->x86.R_EAX = kb;
      emu->x86.R_EDX = kb;
      emu->x86.R_ECX = 0x00100000u + kTotalKb * 1024u - 1u;
      emu->x86.R_BL = (kb == 0u) ? 0xA0u : 0x00u;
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
      int idx = -1;
      for (int i = 1; i <= kMaxHandles; ++i) {
        if (!handles_[i].allocated) {
          idx = i;
          break;
        }
      }
      if (idx < 0) {
        emu->x86.R_AX = 0u;
        emu->x86.R_BL = 0xA1u;  // No free handles
        break;
      }
      auto& h = handles_[idx];
      h.allocated = true;
      h.lock_count = 0;
      h.size_kb = req_kb;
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
      const std::uint32_t lin =
          0x00200000u + static_cast<std::uint32_t>(h_id) * 0x00100000u;
      emu->x86.R_DX = static_cast<std::uint16_t>((lin >> 16) & 0xFFFFu);
      emu->x86.R_BX = static_cast<std::uint16_t>(lin & 0xFFFFu);
      emu->x86.R_AX = 1u;
      emu->x86.R_BL = 0u;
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
