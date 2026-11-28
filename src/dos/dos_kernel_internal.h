#pragma once

#include <cstdlib>

#include "x86emu_clean.h"

namespace pal::dos_detail {

inline bool trace_dos_enabled() {
  static const bool enabled = (std::getenv("PAL_TRACE") != nullptr);
  return enabled;
}

inline void set_cf(x86emu_t* emu, bool carry) noexcept {
  if (carry) {
    emu->x86.R_EFLG |= FB_CF;
  } else {
    emu->x86.R_EFLG &= ~static_cast<unsigned>(FB_CF);
  }
}

inline void set_zf(x86emu_t* emu, bool zero) noexcept {
  if (zero) {
    emu->x86.R_EFLG |= FB_ZF;
  } else {
    emu->x86.R_EFLG &= ~static_cast<unsigned>(FB_ZF);
  }
}

inline void set_iret_zf(x86emu_t* emu, bool zero) noexcept {
  set_zf(emu, zero);
}

}  // namespace pal::dos_detail
