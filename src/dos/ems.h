#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

typedef struct x86emu_s x86emu_t;

namespace pal {

class EmsManager {
 public:
  static constexpr std::uint16_t kPageFrameSeg = 0xD000u;
  static constexpr std::uint16_t kDeviceHeaderSeg = 0xE000u;
  static constexpr std::uint16_t kTotalLogicalPages = 256u;  // 4 MB (16 KB/page)
  static constexpr std::size_t kEmsPageBytes = 16384u;
  static constexpr int kPhysSlots = 4;
  static constexpr int kMaxHandles = 64;

  EmsManager();

  // Attaches libx86emu instance, writes "EMMXXXX0" header at E000:000A, and
  // initializes the 64 KB page frame slot pointers (0xD0000..0xDFFFF).
  void attach(x86emu_t* emu, std::uint8_t* guest_ram,
              std::size_t ram_size = 0x110000u);

  // Direct O(1) backing pointer for EMS page-frame slot `0..3` (16 KB each),
  // used by X86Machine::on_memio for 0xD0000..0xDFFFF accesses.
  std::uint8_t* phys_slot_ptr(unsigned phys_slot) const noexcept {
    return phys_slot_ptrs_[phys_slot];
  }

  // Handles INT 67h (LIM EMS 4.0).
  void handle_int67(x86emu_t* emu);

  // Tracks the active DOS PSP owning newly allocated EMS handles.
  void set_current_psp(std::uint16_t psp) noexcept { current_psp_ = psp; }

  // Marks allocated EMS handles (optionally scoped to `owner_psp` when
  // non-zero) as TSR-owned so exit cleanup preserves TSR handles.
  void mark_tsr_watermark(std::uint16_t owner_psp = 0u);
  void free_handles_owned_by(std::uint16_t owner_psp);
  void reset_above_tsr();

  std::uint16_t free_pages() const;

 private:
  struct HandleEntry {
    bool allocated = false;
    bool tsr_owned = false;
    std::uint16_t owner_psp = 0u;
    std::array<char, 8> name{};
    std::vector<std::uint16_t> pages;
    bool has_saved_map = false;
    std::array<std::int32_t, kPhysSlots> saved_phys_pages{-1, -1, -1, -1};
  };

  struct MoveEndpoint {
    std::uint8_t type = 0u;
    std::uint16_t handle = 0u;
    std::uint16_t seg_pg = 0u;
    std::uint16_t off = 0u;
  };

  bool is_valid_pool_page_entry(std::int32_t pool_page) const;
  void remap_phys_slot(int phys_slot, std::int32_t pool_page);
  bool map_handle_page(int phys_slot, std::uint16_t handle,
                       std::uint16_t log_page);
  bool is_direct_conv_range(std::uint32_t lin,
                            std::uint32_t length) const noexcept;
  std::uint8_t check_move_endpoint(const MoveEndpoint& ep,
                                   std::uint32_t length) const;
  bool conv_ems_ranges_overlap(std::uint32_t conv_lin, std::uint16_t ems_h,
                               std::uint64_t ems_pos,
                               std::uint32_t length) const;
  bool detect_move_overlap(const MoveEndpoint& src, const MoveEndpoint& dst,
                           std::uint32_t length) const;
  void read_move_region(x86emu_t* emu, const MoveEndpoint& ep,
                        std::uint8_t* out, std::uint32_t length) const;
  void write_move_region(x86emu_t* emu, const MoveEndpoint& ep,
                         const std::uint8_t* in, std::uint32_t length);

  void handle_page_map_4eh(x86emu_t* emu);
  void handle_map_multiple_50h(x86emu_t* emu);
  void handle_move_exchange_57h(x86emu_t* emu);

  x86emu_t* emu_ = nullptr;
  std::uint8_t* guest_ram_ = nullptr;
  std::size_t ram_size_ = 0u;
  std::uint16_t current_psp_ = 0u;
  alignas(4096) std::vector<std::uint8_t> pool_;
  alignas(4096) std::array<std::uint8_t, kPhysSlots * kEmsPageBytes>
      unmapped_frame_{};
  std::array<bool, kTotalLogicalPages> page_in_use_{};
  std::array<HandleEntry, kMaxHandles> handles_{};
  std::array<std::int32_t, kPhysSlots> active_pool_page_{-1, -1, -1, -1};
  std::array<std::uint8_t*, kPhysSlots> phys_slot_ptrs_{};
  std::vector<std::uint8_t> move_src_buf_;
  std::vector<std::uint8_t> move_dst_buf_;
};

}  // namespace pal
