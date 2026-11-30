#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

typedef struct x86emu_s x86emu_t;

namespace pal {

// Clean-room HIMEM.SYS XMS 2.0/3.0 manager (`INT 2Fh` AX=4300h/4310h).
// Keeps total free pool at 16,384 KB (`0x4000`, positive as signed int16_t
// since PAL!.EXE tests DX with `or ax, ax; jge`!).
class XmsManager {
 public:
  static constexpr std::uint16_t kEntrySeg = 0xF000u;
  static constexpr std::uint16_t kEntryOff = 0x0430u;
  static constexpr std::uint8_t kTrapInt = 0xF2u;
  static constexpr std::uint32_t kTotalKb = 16384u;  // 16 MiB
  static constexpr int kMaxHandles = 128;

  XmsManager();

  void attach(x86emu_t* emu, std::uint8_t* guest_ram, std::size_t ram_size);
  // Resets A20/HMA state and frees all allocated EMB handles.
  // Preserves configured `emb_min_kb_overrides_` across reboots.
  void reset();

  // Optional EMB allocation floor (used when virtual VFS patches such as
  // `--endings` grow `SSS.MKF` Chunk 3 / Chunk 4 past `PAL!.EXE`'s compile-time
  // 52 KB / 332 KB `AH=09h` allocation request, or to lift vanilla `PAL!.EXE`'s
  // truncated 78 KB `WOR16.FON` allocation to 80 KB).
  void set_emb_min_kb_override(std::uint32_t requested_kb,
                               std::uint32_t actual_kb);
  void clear_emb_min_kb_override(std::uint32_t requested_kb);
  void clear_emb_min_kb_overrides();

  // Handles INT 2Fh AX=4300h (install check) and AX=4310h (entry pointer).
  // Returns true if handled.
  bool handle_int2f(x86emu_t* emu);

  // Handles the far-call XMS API invoked through the F000:0430 ROM thunk.
  void handle_xms_call(x86emu_t* emu);

  std::uint32_t free_kb() const;
  std::uint16_t free_handle_count() const;
  bool a20_enabled() const noexcept {
    return a20_global_ || a20_local_count_ > 0;
  }

  // Read/write EMB inspection for CheatEngine & unit tests.
  std::span<std::uint8_t> mutable_emb(std::uint16_t handle);
  std::span<const std::uint8_t> emb(std::uint16_t handle) const;
  void for_each_emb(
      const std::function<void(std::uint16_t handle, std::span<std::uint8_t>)>&
          fn);

 private:
  struct Handle {
    bool allocated = false;
    std::uint8_t lock_count = 0;
    std::uint32_t size_kb = 0;
    std::vector<std::uint8_t> data;
  };

  void handle_move_0bh(x86emu_t* emu);
  bool is_valid_handle(std::uint16_t h) const noexcept;
  std::uint32_t resolve_emb_min_kb(std::uint32_t req_kb) const noexcept;

  x86emu_t* emu_ = nullptr;
  std::uint8_t* guest_ram_ = nullptr;
  std::size_t ram_size_ = 0;

  bool a20_global_ = false;
  int a20_local_count_ = 0;
  bool hma_allocated_ = false;
  std::uint32_t used_kb_ = 0;
  std::array<Handle, kMaxHandles + 1> handles_{};
  std::vector<std::uint8_t> move_scratch_;
  struct EmbMinKbOverride {
    std::uint32_t requested_kb = 0u;
    std::uint32_t actual_kb = 0u;
  };
  std::vector<EmbMinKbOverride> emb_min_kb_overrides_;
};

}  // namespace pal
