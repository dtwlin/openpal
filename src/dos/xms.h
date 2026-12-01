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
  // Extended memory physical base address (1 MiB + 64 KiB HMA, matching
  // HIMEM.SYS). Keeps PAL!.EXE's locked EMBs well below the 16 MiB 24-bit ISA
  // DMA ceiling while the full 16 MiB XMS pool spans [kPhysBase, kPhysEnd)
  // (0x00110000..0x01110000).
  static constexpr std::uint32_t kPhysBase = 0x00110000u;
  static constexpr std::uint32_t kPhysEnd = kPhysBase + kTotalKb * 1024u;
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
  std::uint32_t largest_free_kb() const noexcept;
  std::uint16_t free_handle_count() const;
  bool a20_enabled() const noexcept {
    return a20_global_ || a20_local_count_ > 0;
  }

  // Read/write EMB inspection for CheatEngine & unit tests.
  std::span<std::uint8_t> mutable_emb(std::uint16_t handle);
  std::span<const std::uint8_t> emb(std::uint16_t handle) const;
  std::uint32_t emb_phys_base(std::uint16_t handle) const noexcept;
  // Resolves a 32-bit physical address into the matching allocated EMB for
  // ISA DMA transfers (e.g., Sound Blaster reading locked VOC.MKF buffers).
  bool read_physical_byte(std::uint32_t phys,
                          std::uint8_t& out) const noexcept;
  void for_each_emb(
      const std::function<void(std::uint16_t handle, std::span<std::uint8_t>)>&
          fn);

 private:
  struct Handle {
    bool allocated = false;
    std::uint8_t lock_count = 0;
    std::uint32_t size_kb = 0;
    std::uint32_t phys_base = 0;
    std::vector<std::uint8_t> data;
  };

  static constexpr std::size_t kMaxHandlesSize =
      static_cast<std::size_t>(kMaxHandles);

  struct UnlockedPlacement {
    std::size_t handle_idx = 0u;
    std::uint32_t start_kb = 0u;
  };

  void handle_move_0bh(x86emu_t* emu);
  bool is_valid_handle(std::uint16_t h) const noexcept;
  std::uint32_t resolve_emb_min_kb(std::uint32_t req_kb) const noexcept;
  bool try_find_phys_base(std::uint32_t size_kb, std::uint16_t ignore_handle,
                          std::uint32_t& out_phys) const noexcept;
  bool plan_compacted_placement(
      std::uint32_t size_kb, std::uint16_t ignore_handle,
      std::uint32_t& out_phys,
      std::array<UnlockedPlacement, kMaxHandlesSize>& out_moves,
      std::size_t& out_move_count) const noexcept;
  bool allocate_phys_base(std::uint32_t size_kb, std::uint32_t& out_phys,
                          std::uint16_t ignore_handle = 0u) noexcept;

  x86emu_t* emu_ = nullptr;
  std::uint8_t* guest_ram_ = nullptr;
  std::size_t ram_size_ = 0;

  bool a20_global_ = false;
  int a20_local_count_ = 0;
  bool hma_allocated_ = false;
  std::uint32_t used_kb_ = 0;
  std::array<Handle, kMaxHandles + 1> handles_{};
  mutable std::uint16_t last_phys_handle_ = 0u;
  std::vector<std::uint8_t> move_scratch_;
  struct EmbMinKbOverride {
    std::uint32_t requested_kb = 0u;
    std::uint32_t actual_kb = 0u;
  };
  std::vector<EmbMinKbOverride> emb_min_kb_overrides_;
};

}  // namespace pal
